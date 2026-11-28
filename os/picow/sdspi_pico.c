/*
 * Bit-banged SIO SPI microSD card block driver for Pimoroni Pico VGA Demo Base.
 *
 * Pinout (from Pico SDK boards/vgaboard.h):
 *   GP5  = SD_CLK  (shared position in VGA bus, NOT claimed by VGA PIO1)
 *   GP18 = SD_CMD  (MOSI)
 *   GP19 = SD_DAT0 (MISO)
 *   GP20 = SD_DAT1 (pulled high in SPI mode)
 *   GP21 = SD_DAT2 (pulled high in SPI mode)
 *   GP22 = SD_DAT3 (CS)
 *
 * These pins are not on RP2040 hardware SPI0/SPI1 alternate functions, so we
 * drive SPI Mode 0 (CPOL=0, CPHA=0, MSB-first) via direct SIO registers.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "timer.h"
#include "hardware_structs/sio.h"

#define SD_PIN_SCK	5
#define SD_PIN_MOSI	18
#define SD_PIN_MISO	19
#define SD_PIN_DAT1	20
#define SD_PIN_DAT2	21
#define SD_PIN_CS	22

#define SD_MASK_SCK	(1u << SD_PIN_SCK)
#define SD_MASK_MOSI	(1u << SD_PIN_MOSI)
#define SD_MASK_MISO	(1u << SD_PIN_MISO)
#define SD_MASK_CS	(1u << SD_PIN_CS)

/* SD SPI commands */
#define CMD0	0	/* GO_IDLE_STATE */
#define CMD1	1	/* SEND_OP_COND */
#define CMD8	8	/* SEND_IF_COND */
#define CMD9	9	/* SEND_CSD */
#define CMD10	10	/* SEND_CID */
#define CMD12	12	/* STOP_TRANSMISSION */
#define CMD16	16	/* SET_BLOCKLEN */
#define CMD17	17	/* READ_SINGLE_BLOCK */
#define CMD24	24	/* WRITE_BLOCK */
#define CMD55	55	/* APP_CMD */
#define CMD58	58	/* READ_OCR */
#define ACMD41	41	/* SD_SEND_OP_COND */

#define R1_IDLE		0x01
#define R1_ILLEGAL	0x04

static int g_hw_inited = 0;
static int g_sdhc = 0;
static int g_slow = 1;
static uint32_t g_baud = 250000u;

static inline void
cs_high(void)
{
	sio_hw->gpio_set = SD_MASK_CS;
}

static inline void
cs_low(void)
{
	sio_hw->gpio_clr = SD_MASK_CS;
}

static uint8_t
spi_xfer_slow(uint8_t tx)
{
	uint8_t rx = 0;
	for(int i = 7; i >= 0; i--){
		if(tx & (1u << i))
			sio_hw->gpio_set = SD_MASK_MOSI;
		else
			sio_hw->gpio_clr = SD_MASK_MOSI;
		busy_wait_us(2);
		sio_hw->gpio_set = SD_MASK_SCK;
		busy_wait_us(2);
		rx = (uint8_t)((rx << 1) | ((sio_hw->gpio_in & SD_MASK_MISO) ? 1u : 0u));
		sio_hw->gpio_clr = SD_MASK_SCK;
	}
	return rx;
}

static uint8_t
spi_xfer_fast(uint8_t tx)
{
	uint8_t rx = 0;
	for(int i = 0; i < 8; i++){
		if(tx & 0x80)
			sio_hw->gpio_set = SD_MASK_MOSI;
		else
			sio_hw->gpio_clr = SD_MASK_MOSI;
		tx <<= 1;
		__asm volatile("nop; nop");
		sio_hw->gpio_set = SD_MASK_SCK;
		__asm volatile("nop; nop");
		rx = (uint8_t)((rx << 1) | ((sio_hw->gpio_in & SD_MASK_MISO) ? 1u : 0u));
		sio_hw->gpio_clr = SD_MASK_SCK;
	}
	return rx;
}

static inline uint8_t
spi_xfer(uint8_t tx)
{
	return g_slow ? spi_xfer_slow(tx) : spi_xfer_fast(tx);
}

static void
spi_write_buf(const uint8_t *buf, size_t len)
{
	for(size_t i = 0; i < len; i++)
		spi_xfer(buf[i]);
}

static void
spi_read_buf(uint8_t *buf, size_t len)
{
	if(!g_slow){
		sio_hw->gpio_set = SD_MASK_MOSI;
		for(size_t i = 0; i < len; i++){
			uint8_t rx = 0;
			for(int b = 0; b < 8; b++){
				sio_hw->gpio_set = SD_MASK_SCK;
				__asm volatile("nop; nop");
				rx = (uint8_t)((rx << 1) | ((sio_hw->gpio_in & SD_MASK_MISO) ? 1u : 0u));
				sio_hw->gpio_clr = SD_MASK_SCK;
				__asm volatile("nop; nop");
			}
			buf[i] = rx;
		}
		return;
	}
	for(size_t i = 0; i < len; i++)
		buf[i] = spi_xfer(0xFF);
}

static void
sd_deselect(void)
{
	cs_high();
	spi_xfer(0xFF);
}

static int
sd_wait_ready(uint32_t timeout_us)
{
	uint64_t deadline = time_us_64() + timeout_us;
	while(time_us_64() < deadline){
		if(spi_xfer(0xFF) == 0xFF)
			return 0;
	}
	return -1;
}

static int
sd_select(void)
{
	cs_low();
	spi_xfer(0xFF);
	if(sd_wait_ready(500000) == 0)
		return 0;
	sd_deselect();
	return -1;
}

static uint8_t
sd_send_cmd_raw(uint8_t cmd, uint32_t arg, uint8_t crc)
{
	uint8_t frame[6];
	uint8_t r1;
	int i;

	frame[0] = (uint8_t)(0x40 | (cmd & 0x3F));
	frame[1] = (uint8_t)(arg >> 24);
	frame[2] = (uint8_t)(arg >> 16);
	frame[3] = (uint8_t)(arg >> 8);
	frame[4] = (uint8_t)(arg);
	frame[5] = crc;

	spi_write_buf(frame, 6);

	if(cmd == CMD12)
		spi_xfer(0xFF);

	for(i = 0; i < 16; i++){
		r1 = spi_xfer(0xFF);
		if((r1 & 0x80) == 0)
			return r1;
	}
	return 0xFF;
}

static uint8_t
sd_cmd(uint8_t cmd, uint32_t arg, uint8_t crc)
{
	if(cmd != CMD0){
		if(sd_wait_ready(500000) < 0)
			return 0xFF;
	}
	return sd_send_cmd_raw(cmd, arg, crc);
}

static int
sd_recv_datablock(uint8_t *buf, size_t len)
{
	uint64_t deadline = time_us_64() + 250000;
	uint8_t token = 0xFF;

	while(time_us_64() < deadline){
		token = spi_xfer(0xFF);
		if(token != 0xFF)
			break;
	}
	if(token != 0xFE)
		return -1;

	spi_read_buf(buf, len);
	/* discard 16-bit CRC */
	spi_xfer(0xFF);
	spi_xfer(0xFF);
	return 0;
}

static int
sd_send_datablock(const uint8_t *buf, uint8_t token)
{
	uint8_t crc[2] = { 0xFF, 0xFF };
	uint8_t resp;

	if(sd_wait_ready(500000) < 0)
		return -1;

	spi_xfer(token);
	spi_write_buf(buf, 512);
	spi_write_buf(crc, 2);

	resp = spi_xfer(0xFF);
	if((resp & 0x1F) != 0x05)
		return -1;

	if(sd_wait_ready(500000) < 0)
		return -1;
	return 0;
}

int
sdspi_hw_init(void)
{
	if(g_hw_inited)
		return 0;

	/* GP5 = SD_CLK, GP18 = SD_CMD(MOSI), GP19 = SD_DAT0(MISO), GP22 = SD_DAT3(CS) */
	gpio_init(SD_PIN_SCK);
	gpio_set_dir(SD_PIN_SCK, GPIO_OUT);
	sio_hw->gpio_clr = SD_MASK_SCK;

	gpio_init(SD_PIN_MOSI);
	gpio_set_dir(SD_PIN_MOSI, GPIO_OUT);
	sio_hw->gpio_set = SD_MASK_MOSI;
	gpio_pull_up(SD_PIN_MOSI);

	gpio_init(SD_PIN_MISO);
	gpio_set_dir(SD_PIN_MISO, GPIO_IN);
	gpio_pull_up(SD_PIN_MISO);

	gpio_init(SD_PIN_CS);
	gpio_set_dir(SD_PIN_CS, GPIO_OUT);
	cs_high();
	gpio_pull_up(SD_PIN_CS);

	/* Keep unused SDIO lines DAT1/DAT2 pulled high in SPI mode */
	gpio_init(SD_PIN_DAT1);
	gpio_set_dir(SD_PIN_DAT1, GPIO_IN);
	gpio_pull_up(SD_PIN_DAT1);

	gpio_init(SD_PIN_DAT2);
	gpio_set_dir(SD_PIN_DAT2, GPIO_IN);
	gpio_pull_up(SD_PIN_DAT2);

	g_hw_inited = 1;
	return 0;
}

int
sdspi_hw_card_init(uint32_t *sectors_out, int *sdhc_out, uint8_t cid_out[16], uint32_t *baud_out)
{
	uint8_t dummy[16];
	uint8_t r7[4], ocr[4], csd[16];
	uint8_t r1;
	uint64_t deadline;
	uint32_t sectors = 0;
	int i, v2 = 0;

	sdspi_hw_init();
	g_sdhc = 0;
	g_slow = 1;
	g_baud = 250000u;

	/* At least 74 clock pulses with CS and MOSI high */
	cs_high();
	memset(dummy, 0xFF, sizeof(dummy));
	spi_write_buf(dummy, sizeof(dummy));

	/* CMD0: GO_IDLE_STATE */
	r1 = 0xFF;
	for(i = 0; i < 10; i++){
		cs_low();
		spi_xfer(0xFF);
		r1 = sd_send_cmd_raw(CMD0, 0, 0x95);
		sd_deselect();
		if(r1 == R1_IDLE)
			break;
		busy_wait_us(5000);
	}
	if(r1 != R1_IDLE)
		return -1;

	/* CMD8: SEND_IF_COND (2.7-3.6V, check pattern 0xAA) */
	cs_low();
	r1 = sd_cmd(CMD8, 0x000001AAu, 0x87);
	if(r1 == R1_IDLE){
		spi_read_buf(r7, 4);
		sd_deselect();
		if((r7[2] & 0x0F) == 0x01 && r7[3] == 0xAA)
			v2 = 1;
		else
			return -1;
	}else{
		sd_deselect();
	}

	/* ACMD41 (or CMD1 fallback) until card leaves idle state */
	deadline = time_us_64() + 1500000;
	r1 = R1_IDLE;
	while(time_us_64() < deadline){
		cs_low();
		r1 = sd_cmd(CMD55, 0, 0x65);
		sd_deselect();
		if(r1 <= 1){
			cs_low();
			r1 = sd_cmd(ACMD41, v2 ? 0x40000000u : 0u, v2 ? 0x77 : 0xE5);
			sd_deselect();
			if(r1 == 0x00)
				break;
		}
		busy_wait_us(10000);
	}
	if(r1 != 0x00)
		return -1;

	/* CMD58: READ_OCR (check CCS bit 30 for SDHC/SDXC) */
	if(v2){
		cs_low();
		r1 = sd_cmd(CMD58, 0, 0xFD);
		if(r1 == 0x00){
			spi_read_buf(ocr, 4);
			if(ocr[0] & 0x40)
				g_sdhc = 1;
		}
		sd_deselect();
	}

	/* Force 512-byte block length for SDSC cards */
	if(!g_sdhc){
		cs_low();
		r1 = sd_cmd(CMD16, 512, 0x15);
		sd_deselect();
		if(r1 != 0x00)
			return -1;
	}

	/* CMD9: SEND_CSD to compute sector count */
	cs_low();
	r1 = sd_cmd(CMD9, 0, 0xAF);
	if(r1 != 0x00 || sd_recv_datablock(csd, 16) < 0){
		sd_deselect();
		return -1;
	}
	sd_deselect();

	if((csd[0] >> 6) == 1){
		/* CSD Version 2.0 (SDHC / SDXC) */
		uint32_t c_size = ((uint32_t)(csd[7] & 0x3F) << 16)
				| ((uint32_t)csd[8] << 8)
				| (uint32_t)csd[9];
		sectors = (c_size + 1u) * 1024u;
	}else{
		/* CSD Version 1.0 (SDSC) */
		uint32_t read_bl_len = csd[5] & 0x0F;
		uint32_t c_size = ((uint32_t)(csd[6] & 0x03) << 10)
				| ((uint32_t)csd[7] << 2)
				| ((uint32_t)(csd[8] >> 6) & 0x03);
		uint32_t c_size_mult = ((uint32_t)(csd[9] & 0x03) << 1)
				     | ((uint32_t)(csd[10] >> 7) & 0x01);
		uint32_t shift = c_size_mult + 2u + read_bl_len - 9u;
		sectors = (c_size + 1u) << shift;
	}

	/* CMD10: SEND_CID (optional, best-effort) */
	if(cid_out != NULL){
		memset(cid_out, 0, 16);
		cs_low();
		r1 = sd_cmd(CMD10, 0, 0x1B);
		if(r1 == 0x00)
			sd_recv_datablock(cid_out, 16);
		sd_deselect();
	}

	/* Ramp up to fast SIO SPI for data transfers */
	g_slow = 0;
	g_baud = 6000000u;

	if(sectors_out)
		*sectors_out = sectors;
	if(sdhc_out)
		*sdhc_out = g_sdhc;
	if(baud_out)
		*baud_out = g_baud;
	return 0;
}

int
sdspi_hw_read(uint32_t lba, uint8_t *buf, uint32_t count)
{
	uint32_t i;

	for(i = 0; i < count; i++){
		uint32_t addr = g_sdhc ? (lba + i) : ((lba + i) * 512u);
		uint8_t r1;

		if(sd_select() < 0)
			return -1;
		r1 = sd_cmd(CMD17, addr, 0xFF);
		if(r1 != 0x00 || sd_recv_datablock(buf + i * 512u, 512) < 0){
			sd_deselect();
			return -1;
		}
		sd_deselect();
	}
	return 0;
}

int
sdspi_hw_write(uint32_t lba, const uint8_t *buf, uint32_t count)
{
	uint32_t i;

	for(i = 0; i < count; i++){
		uint32_t addr = g_sdhc ? (lba + i) : ((lba + i) * 512u);
		uint8_t r1;

		if(sd_select() < 0)
			return -1;
		r1 = sd_cmd(CMD24, addr, 0xFF);
		if(r1 != 0x00 || sd_send_datablock(buf + i * 512u, 0xFE) < 0){
			sd_deselect();
			return -1;
		}
		sd_deselect();
	}
	return 0;
}

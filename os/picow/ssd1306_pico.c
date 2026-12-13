/*
 * SSD1306 128x64 I2C OLED display driver for Raspberry Pi Pico W
 *
 * Wiring (hardware I2C0):
 *   GP4 (Pin 6)  -> SDA
 *   GP5 (Pin 7)  -> SCL
 *   3V3 (Pin 36) -> VCC
 *   GND (Pin 8)  -> GND
 *
 * Sends each command individually ([0x00, cmd]) at 100 kHz Standard Mode I2C
 * for maximum reliability across breadboard jumpers and SSD1306/SH1106 clones,
 * and always flushes complete 128-column pages starting at column 0 in Page
 * Addressing Mode so the column pointer can never drift.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "i2c.h"
#include "timer.h"

extern int print(char*, ...);

#define OLED_I2C	i2c0
#define OLED_PIN_SDA	4
#define OLED_PIN_SCL	5
#define OLED_BAUD	100000u		/* 100 kHz Standard Mode I2C */
#define OLED_WIDTH	128
#define OLED_HEIGHT	64
#define OLED_PAGES	(OLED_HEIGHT / 8)
#define OLED_TIMEOUT_US	100000u

static int oled_ready = 0;
static uint8_t oled_addr = 0;
static unsigned long oled_i2c_errs = 0;

static int
oled_probe_addr(uint8_t addr)
{
	uint8_t dummy = 0;
	int ret;

	ret = i2c_read_timeout_us(OLED_I2C, addr, &dummy, 1, false, 10000u);
	return ret >= 0;
}

static int
oled_cmd(uint8_t c)
{
	uint8_t buf[2];
	int ret;

	buf[0] = 0x00;	/* Co=0, D/C#=0 (single command) */
	buf[1] = c;
	ret = i2c_write_timeout_us(OLED_I2C, oled_addr, buf, 2, false, OLED_TIMEOUT_US);
	if(ret != 2){
		oled_i2c_errs++;
		return -1;
	}
	return 0;
}

static int
oled_cmd2(uint8_t c0, uint8_t c1)
{
	uint8_t buf[3];
	int ret;

	buf[0] = 0x00;
	buf[1] = c0;
	buf[2] = c1;
	ret = i2c_write_timeout_us(OLED_I2C, oled_addr, buf, 3, false, OLED_TIMEOUT_US);
	if(ret != 3){
		oled_i2c_errs++;
		return -1;
	}
	return 0;
}

static int
oled_cmd3(uint8_t c0, uint8_t c1, uint8_t c2)
{
	uint8_t buf[4];
	int ret;

	buf[0] = 0x00;
	buf[1] = c0;
	buf[2] = c1;
	buf[3] = c2;
	ret = i2c_write_timeout_us(OLED_I2C, oled_addr, buf, 4, false, OLED_TIMEOUT_US);
	if(ret != 4){
		oled_i2c_errs++;
		return -1;
	}
	return 0;
}

static int
oled_write_page(int page, const uint8_t *col128)
{
	uint8_t pkt[1 + OLED_WIDTH];
	int ret;

	if(oled_cmd((uint8_t)(0xB0 | (page & 0x07))) < 0)
		return -1;
	if(oled_cmd(0x00) < 0)		/* lower column start = 0 */
		return -1;
	if(oled_cmd(0x10) < 0)		/* upper column start = 0 */
		return -1;

	pkt[0] = 0x40;			/* Co=0, D/C#=1 (GDDRAM data stream) */
	memcpy(pkt + 1, col128, OLED_WIDTH);
	ret = i2c_write_timeout_us(OLED_I2C, oled_addr, pkt, sizeof(pkt), false, OLED_TIMEOUT_US);
	if(ret != (int)sizeof(pkt)){
		oled_i2c_errs++;
		return -1;
	}
	return 0;
}

int
ssd1306_ok(void)
{
	return oled_ready;
}

int
ssd1306_init(void)
{
	uint actual_baud;
	uint8_t zero[OLED_WIDTH];
	int p, err;

	if(oled_ready)
		return 0;

	actual_baud = i2c_init(OLED_I2C, OLED_BAUD);
	gpio_set_function(OLED_PIN_SDA, GPIO_FUNC_I2C);
	gpio_set_function(OLED_PIN_SCL, GPIO_FUNC_I2C);
	gpio_pull_up(OLED_PIN_SDA);
	gpio_pull_up(OLED_PIN_SCL);
	busy_wait_ms(50);

	if(oled_probe_addr(0x3C)){
		oled_addr = 0x3C;
	}else if(oled_probe_addr(0x3D)){
		oled_addr = 0x3D;
	}else{
		int found = 0;
		uint8_t a;
		print("ssd1306: no device at 0x3C/0x3D on I2C0 (GP4/GP5); scanning:");
		for(a = 0x08; a <= 0x77; a++){
			if(oled_probe_addr(a)){
				print(" 0x%2.2ux", a);
				if(!found)
					oled_addr = a;
				found++;
			}
		}
		if(!found){
			print(" none\n");
			return -1;
		}
		print("\n");
	}

	/* Send each command cleanly in its own I2C transaction */
	err = 0;
	err |= oled_cmd(0xAE);			/* Display OFF */
	err |= oled_cmd(0x2E);			/* Deactivate scroll */
	err |= oled_cmd2(0xD5, 0x80);		/* Display clock divide / osc freq */
	err |= oled_cmd2(0xA8, 0x3F);		/* Multiplex ratio = 64 */
	err |= oled_cmd2(0xD3, 0x00);		/* Display offset = 0 */
	err |= oled_cmd(0x40);			/* Display start line = 0 */
	err |= oled_cmd2(0x8D, 0x14);		/* Enable internal charge pump */
	err |= oled_cmd3(0x21, 0x00, 0x7F);	/* Column address range 0..127 */
	err |= oled_cmd3(0x22, 0x00, 0x07);	/* Page address range 0..7 */
	err |= oled_cmd2(0x20, 0x02);		/* Memory addressing mode: Page */
	err |= oled_cmd(0xA1);			/* Segment remap: col 127 -> SEG0 */
	err |= oled_cmd(0xC8);			/* COM output scan: remapped */
	err |= oled_cmd2(0xDA, 0x12);		/* COM pins: alternative (128x64) */
	err |= oled_cmd2(0x81, 0xCF);		/* Contrast */
	err |= oled_cmd2(0xD9, 0xF1);		/* Pre-charge period */
	err |= oled_cmd2(0xDB, 0x40);		/* VCOMH deselect level */
	err |= oled_cmd(0xA4);			/* Entire display resume from RAM */
	err |= oled_cmd(0xA6);			/* Normal display (1 = ON) */
	err |= oled_cmd(0xAF);			/* Display ON */
	if(err != 0){
		print("ssd1306: init failed at 0x%2.2ux (errs=%lud)\n", oled_addr, oled_i2c_errs);
		return -1;
	}

	/* Clear all 8 pages cleanly */
	memset(zero, 0, sizeof(zero));
	for(p = 0; p < OLED_PAGES; p++)
		oled_write_page(p, zero);

	oled_ready = 1;
	print("ssd1306: 128x64 OLED ready at 0x%2.2ux on I2C0 (GP%d/GP%d, %ud Hz, errs=%lud)\n",
		oled_addr, OLED_PIN_SDA, OLED_PIN_SCL, actual_baud, oled_i2c_errs);
	return 0;
}

void
ssd1306_blank(int blank)
{
	if(!oled_ready)
		return;
	oled_cmd(blank ? 0xAE : 0xAF);
}

void
ssd1306_flush_grey1(int x0, int y0, int x1, int y1, const unsigned char *fb, int bwidth)
{
	uint8_t cols[OLED_WIDTH];
	int p0, p1, p, x;

	if(!oled_ready || fb == NULL)
		return;
	if(x0 < 0) x0 = 0;
	if(y0 < 0) y0 = 0;
	if(x1 > OLED_WIDTH) x1 = OLED_WIDTH;
	if(y1 > OLED_HEIGHT) y1 = OLED_HEIGHT;
	if(x0 >= x1 || y0 >= y1)
		return;

	/* Always flush complete 128-column pages starting at col 0 */
	p0 = y0 >> 3;
	p1 = (y1 - 1) >> 3;

	for(p = p0; p <= p1; p++){
		int ybase = p << 3;

		for(x = 0; x < OLED_WIDTH; x++){
			int bx = x >> 3;
			unsigned char mask = (unsigned char)(0x80 >> (x & 7));
			uint8_t col = 0;
			int b;

			for(b = 0; b < 8; b++){
				if(fb[(ybase + b) * bwidth + bx] & mask)
					col |= (uint8_t)(1u << b);
			}
			cols[x] = col;
		}
		oled_write_page(p, cols);
	}
}

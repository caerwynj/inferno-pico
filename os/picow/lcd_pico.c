/*
 * ClockworkPi PicoCalc 320x320 IPS TFT LCD driver (ST7365P / ILI9488)
 * over RP2040 hardware SPI1.
 *
 * Pinout (PicoCalc v2.0):
 *   GP10 = SPI1 SCK
 *   GP11 = SPI1 TX (MOSI)
 *   GP12 = SPI1 RX (MISO)
 *   GP13 = LCD CS  (active low)
 *   GP14 = LCD DC  (0 = command, 1 = data)
 *   GP15 = LCD RST (active low)
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "spi.h"
#include "timer.h"

#define LCD_SPI_PORT	spi1
#define LCD_PIN_SCK	10
#define LCD_PIN_MOSI	11
#define LCD_PIN_MISO	12
#define LCD_PIN_CS	13
#define LCD_PIN_DC	14
#define LCD_PIN_RST	15

#define LCD_WIDTH	320
#define LCD_HEIGHT	320
#define LCD_BAUD	25000000u

extern int printf(const char *, ...);
extern void psram_read(unsigned long addr, void *buf, unsigned long len);

static int g_lcd_inited = 0;

/* Software cursor overlay rendered on-the-fly during SPI1 line flush */
static int g_curs_vis = 0;
static int g_curs_x = 160;
static int g_curs_y = 160;
static int g_curs_ox = -1;
static int g_curs_oy = -1;
static int g_curs_mode = 0;
static uint8_t g_curs_clr[32];
static uint8_t g_curs_set[32];

void
lcd_pico_set_cursor_shape(int ox, int oy, const uint8_t *clr, const uint8_t *set)
{
	g_curs_ox = ox;
	g_curs_oy = oy;
	if(clr)
		memcpy(g_curs_clr, clr, 32);
	else
		memset(g_curs_clr, 0, 32);
	if(set)
		memcpy(g_curs_set, set, 32);
	else
		memset(g_curs_set, 0, 32);
}

void
lcd_pico_set_cursor_pos(int x, int y, int visible, int mousemode)
{
	g_curs_x = x;
	g_curs_y = y;
	g_curs_vis = visible;
	g_curs_mode = mousemode;
}

static inline void
lcd_cs_low(void)
{
	gpio_put(LCD_PIN_CS, 0);
}

static inline void
lcd_cs_high(void)
{
	gpio_put(LCD_PIN_CS, 1);
}

static inline void
lcd_dc_cmd(void)
{
	gpio_put(LCD_PIN_DC, 0);
}

static inline void
lcd_dc_data(void)
{
	gpio_put(LCD_PIN_DC, 1);
}

static void
lcd_write_cmd(uint8_t cmd)
{
	lcd_dc_cmd();
	lcd_cs_low();
	spi_write_blocking(LCD_SPI_PORT, &cmd, 1);
	lcd_cs_high();
}

static void
lcd_write_cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
	lcd_dc_cmd();
	lcd_cs_low();
	spi_write_blocking(LCD_SPI_PORT, &cmd, 1);
	if(len > 0){
		lcd_dc_data();
		spi_write_blocking(LCD_SPI_PORT, data, len);
	}
	lcd_cs_high();
}

static void
lcd_write_cmd1(uint8_t cmd, uint8_t arg)
{
	lcd_write_cmd_data(cmd, &arg, 1);
}

static void
lcd_set_window(int x0, int y0, int x1, int y1)
{
	uint8_t buf[4];

	buf[0] = (uint8_t)(x0 >> 8);
	buf[1] = (uint8_t)(x0 & 0xFF);
	buf[2] = (uint8_t)(x1 >> 8);
	buf[3] = (uint8_t)(x1 & 0xFF);
	lcd_write_cmd_data(0x2A, buf, 4);	/* CASET */

	buf[0] = (uint8_t)(y0 >> 8);
	buf[1] = (uint8_t)(y0 & 0xFF);
	buf[2] = (uint8_t)(y1 >> 8);
	buf[3] = (uint8_t)(y1 & 0xFF);
	lcd_write_cmd_data(0x2B, buf, 4);	/* RASET */
}

int
lcd_pico_init(void)
{
	uint32_t actual;
	static const uint8_t d6_b6[] = { 0x80, 0x02, 0x3B };
	static const uint8_t d8_e8[] = { 0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33 };
	static const uint8_t gamma_pos[] = {
		0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F,
		0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B
	};
	static const uint8_t gamma_neg[] = {
		0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B,
		0x43, 0x42, 0x3B, 0x16, 0x14, 0x17, 0x1B
	};

	if(g_lcd_inited)
		return 0;

	actual = spi_init(LCD_SPI_PORT, LCD_BAUD);
	spi_set_format(LCD_SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

	gpio_set_function(LCD_PIN_SCK, GPIO_FUNC_SPI);
	gpio_set_function(LCD_PIN_MOSI, GPIO_FUNC_SPI);
	gpio_set_function(LCD_PIN_MISO, GPIO_FUNC_SPI);

	gpio_init(LCD_PIN_CS);
	gpio_set_dir(LCD_PIN_CS, GPIO_OUT);
	gpio_put(LCD_PIN_CS, 1);

	gpio_init(LCD_PIN_DC);
	gpio_set_dir(LCD_PIN_DC, GPIO_OUT);
	gpio_put(LCD_PIN_DC, 1);

	gpio_init(LCD_PIN_RST);
	gpio_set_dir(LCD_PIN_RST, GPIO_OUT);

	/* Hardware reset */
	gpio_put(LCD_PIN_RST, 1);
	busy_wait_us(10000);
	gpio_put(LCD_PIN_RST, 0);
	busy_wait_us(20000);
	gpio_put(LCD_PIN_RST, 1);
	busy_wait_us(120000);

	/* ST7365P / PicoCalc 320x320 IPS initialization sequence */
	lcd_write_cmd(0x01);		/* SWRESET */
	busy_wait_us(120000);

	lcd_write_cmd1(0xF0, 0xC3);	/* Unlock extended commands */
	lcd_write_cmd1(0xF0, 0x96);
	lcd_write_cmd1(0x36, 0x48);	/* MADCTL: MX=1, BGR=1 */
	lcd_write_cmd1(0x3A, 0x55);	/* COLMOD: 16-bit RGB565 */
	lcd_write_cmd1(0xB4, 0x01);	/* 1-dot inversion */
	lcd_write_cmd_data(0xB6, d6_b6, sizeof(d6_b6));
	lcd_write_cmd_data(0xE8, d8_e8, sizeof(d8_e8));
	lcd_write_cmd1(0xC1, 0x06);
	lcd_write_cmd1(0xC2, 0xA7);
	lcd_write_cmd1(0xC5, 0x18);
	lcd_write_cmd_data(0xE0, gamma_pos, sizeof(gamma_pos));
	lcd_write_cmd_data(0xE1, gamma_neg, sizeof(gamma_neg));
	lcd_write_cmd1(0xF0, 0x3C);	/* Lock extended commands */
	lcd_write_cmd1(0xF0, 0x69);

	lcd_write_cmd(0x21);		/* Display Inversion ON (IPS) */
	lcd_write_cmd(0x11);		/* Sleep Out */
	busy_wait_us(120000);
	lcd_write_cmd(0x29);		/* Display On */
	busy_wait_us(20000);

	g_lcd_inited = 1;
	printf("lcd: PicoCalc 320x320 SPI1 ready (%lu Hz)\n", (unsigned long)actual);
	return 0;
}

void
lcd_pico_blank(int blank)
{
	if(!g_lcd_inited)
		return;
	lcd_write_cmd(blank ? 0x28 : 0x29);
}

/*
 * Flush a rectangle from a 16-bit RGB565 (little-endian) framebuffer located
 * either in SPI PSRAM (is_psram != 0) or internal SRAM (is_psram == 0).
 * Streams one scanline at a time using a 640-byte staging buffer and swaps
 * each pixel to big-endian RGB565 for the SPI TFT.
 */
void
lcd_pico_flush_rgb565(int x0, int y0, int x1, int y1,
	unsigned long fb_addr, int stride_bytes, int is_psram)
{
	static uint8_t linebuf[LCD_WIDTH * 2];
	uint8_t cmd = 0x2C;	/* RAMWR */
	int y, w, nbytes, i;

	if(!g_lcd_inited)
		return;
	if(x0 < 0) x0 = 0;
	if(y0 < 0) y0 = 0;
	if(x1 > LCD_WIDTH) x1 = LCD_WIDTH;
	if(y1 > LCD_HEIGHT) y1 = LCD_HEIGHT;
	if(x0 >= x1 || y0 >= y1)
		return;

	w = x1 - x0;
	nbytes = w * 2;

	lcd_set_window(x0, y0, x1 - 1, y1 - 1);

	lcd_dc_cmd();
	lcd_cs_low();
	spi_write_blocking(LCD_SPI_PORT, &cmd, 1);
	lcd_dc_data();

	for(y = y0; y < y1; y++){
		unsigned long row_addr = fb_addr + (unsigned long)y * (unsigned long)stride_bytes + (unsigned long)x0 * 2UL;
		if(is_psram)
			psram_read(row_addr, linebuf, (unsigned long)nbytes);
		else
			memcpy(linebuf, (const void*)row_addr, (size_t)nbytes);

		/* Inferno RGB16 is little-endian; ST7365P expects big-endian RGB565 */
		for(i = 0; i < nbytes; i += 2){
			uint8_t lo = linebuf[i];
			linebuf[i] = linebuf[i + 1];
			linebuf[i + 1] = lo;
		}

		/* On-the-fly 16x16 software cursor overlay (zero PSRAM writes) */
		if(g_curs_vis){
			int cy0 = g_curs_y + g_curs_oy;
			int crow = y - cy0;
			if(crow >= 0 && crow < 16){
				int cx0 = g_curs_x + g_curs_ox;
				int c0 = (cx0 < x0) ? (x0 - cx0) : 0;
				int c1 = (cx0 + 16 > x1) ? (x1 - cx0) : 16;
				uint16_t clr16 = ((uint16_t)g_curs_clr[crow * 2] << 8) | g_curs_clr[crow * 2 + 1];
				uint16_t set16 = ((uint16_t)g_curs_set[crow * 2] << 8) | g_curs_set[crow * 2 + 1];
				uint8_t hi = g_curs_mode ? 0x07 : 0xFF;
				uint8_t lo = 0xFF;
				int col;
				for(col = c0; col < c1; col++){
					uint16_t bit = (uint16_t)(0x8000u >> col);
					int off = (cx0 + col - x0) * 2;
					if(set16 & bit){
						linebuf[off] = 0x00;
						linebuf[off + 1] = 0x00;
					}else if(clr16 & bit){
						linebuf[off] = hi;
						linebuf[off + 1] = lo;
					}
				}
			}
		}

		spi_write_blocking(LCD_SPI_PORT, linebuf, (size_t)nbytes);
	}

	lcd_cs_high();
}

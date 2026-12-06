/*
 * RP2040 hardware SPI0 driver for ILI9225 220x176 (landscape) 16-bit RGB565 TFT LCD
 * on HouseBoy (Pico-GB wiring on Raspberry Pi Pico W).
 *
 * Pinout:
 *   GP17 = LCD_CS   (GPIO output, active-low)
 *   GP18 = LCD_CLK  (SPI0 SCK)
 *   GP19 = LCD_SDI  (SPI0 TX / MOSI)
 *   GP20 = LCD_RS   (GPIO output: 0 = register index, 1 = data)
 *   GP21 = LCD_RST  (GPIO output, active-low reset)
 *   GP22 = LCD_LED  (GPIO output, backlight enable: 1 = on)
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "spi.h"
#include "timer.h"

#define LCD_SPI_PORT	spi0
#define LCD_PIN_CS	17
#define LCD_PIN_CLK	18
#define LCD_PIN_SDI	19
#define LCD_PIN_RS	20
#define LCD_PIN_RST	21
#define LCD_PIN_LED	22

#define LCD_SPI_BAUD	20000000u	/* 20 MHz SPI0 */

#define LCD_NATIVE_W	176
#define LCD_NATIVE_H	220
#define LCD_WID		220
#define LCD_HT		176

/* Set to 1 to rotate landscape 180 degrees (90 CW vs 270 CW) */
#define LCD_LANDSCAPE_FLIP	1

/* ILI9225 register addresses */
#define ILI9225_DRIVER_OUTPUT_CTRL	0x01
#define ILI9225_LCD_AC_DRIVING_CTRL	0x02
#define ILI9225_ENTRY_MODE		0x03
#define ILI9225_DISP_CTRL1		0x07
#define ILI9225_BLANK_PERIOD_CTRL1	0x08
#define ILI9225_FRAME_CYCLE_CTRL	0x0B
#define ILI9225_INTERFACE_CTRL		0x0C
#define ILI9225_OSC_CTRL		0x0F
#define ILI9225_POWER_CTRL1		0x10
#define ILI9225_POWER_CTRL2		0x11
#define ILI9225_POWER_CTRL3		0x12
#define ILI9225_POWER_CTRL4		0x13
#define ILI9225_POWER_CTRL5		0x14
#define ILI9225_VCI_RECYCLING		0x15
#define ILI9225_RAM_ADDR_SET1		0x20
#define ILI9225_RAM_ADDR_SET2		0x21
#define ILI9225_GRAM_DATA_REG		0x22
#define ILI9225_GATE_SCAN_CTRL		0x30
#define ILI9225_VERTICAL_SCROLL_CTRL1	0x31
#define ILI9225_VERTICAL_SCROLL_CTRL2	0x32
#define ILI9225_VERTICAL_SCROLL_CTRL3	0x33
#define ILI9225_PARTIAL_DRIVING_POS1	0x34
#define ILI9225_PARTIAL_DRIVING_POS2	0x35
#define ILI9225_HORIZONTAL_WINDOW_ADDR1	0x36
#define ILI9225_HORIZONTAL_WINDOW_ADDR2	0x37
#define ILI9225_VERTICAL_WINDOW_ADDR1	0x38
#define ILI9225_VERTICAL_WINDOW_ADDR2	0x39
#define ILI9225_GAMMA_CTRL1		0x50
#define ILI9225_GAMMA_CTRL2		0x51
#define ILI9225_GAMMA_CTRL3		0x52
#define ILI9225_GAMMA_CTRL4		0x53
#define ILI9225_GAMMA_CTRL5		0x54
#define ILI9225_GAMMA_CTRL6		0x55
#define ILI9225_GAMMA_CTRL7		0x56
#define ILI9225_GAMMA_CTRL8		0x57
#define ILI9225_GAMMA_CTRL9		0x58
#define ILI9225_GAMMA_CTRL10		0x59

static int g_lcd_inited = 0;

/* Optional software cursor overlay (16x16 Plan 9 clr/set bitmap) */
static volatile int g_curs_vis = 0;
static volatile int g_curs_x = LCD_WID / 2;
static volatile int g_curs_y = LCD_HT / 2;
static volatile int g_curs_ox = -1;
static volatile int g_curs_oy = -1;
static uint8_t g_curs_clr[32];
static uint8_t g_curs_set[32];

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

static void
ili9225_write_reg(uint8_t reg, uint16_t val)
{
	uint8_t data[2];
	data[0] = (uint8_t)(val >> 8);
	data[1] = (uint8_t)(val & 0xFFu);

	lcd_cs_low();
	gpio_put(LCD_PIN_RS, 0);
	spi_write_blocking(LCD_SPI_PORT, &reg, 1);
	gpio_put(LCD_PIN_RS, 1);
	spi_write_blocking(LCD_SPI_PORT, data, 2);
	lcd_cs_high();
}

static void
ili9225_set_window(int x0, int y0, int x1, int y1)
{
#if LCD_LANDSCAPE_FLIP
	/* ENTRY_MODE 0x1018: BGR=1, ID1=0 (V dec), ID0=1 (H inc), AM=1 (V fast) */
	uint16_t hsa = (uint16_t)y0;
	uint16_t hea = (uint16_t)(y1 - 1);
	uint16_t vsa = (uint16_t)(LCD_NATIVE_H - 1 - (x1 - 1));
	uint16_t vea = (uint16_t)(LCD_NATIVE_H - 1 - x0);

	ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR1, hea);
	ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR2, hsa);
	ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR1, vea);
	ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR2, vsa);
	ili9225_write_reg(ILI9225_RAM_ADDR_SET1, hsa);
	ili9225_write_reg(ILI9225_RAM_ADDR_SET2, vea);
#else
	/* ENTRY_MODE 0x1028: BGR=1, ID1=1 (V inc), ID0=0 (H dec), AM=1 (V fast) */
	uint16_t hsa = (uint16_t)(LCD_NATIVE_W - 1 - (y1 - 1));
	uint16_t hea = (uint16_t)(LCD_NATIVE_W - 1 - y0);
	uint16_t vsa = (uint16_t)x0;
	uint16_t vea = (uint16_t)(x1 - 1);

	ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR1, hea);
	ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR2, hsa);
	ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR1, vea);
	ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR2, vsa);
	ili9225_write_reg(ILI9225_RAM_ADDR_SET1, hea);
	ili9225_write_reg(ILI9225_RAM_ADDR_SET2, vsa);
#endif
}

int
ili9225_init(void)
{
	if(g_lcd_inited)
		return 0;

	gpio_init(LCD_PIN_CS);
	gpio_set_dir(LCD_PIN_CS, GPIO_OUT);
	gpio_put(LCD_PIN_CS, 1);

	gpio_init(LCD_PIN_RS);
	gpio_set_dir(LCD_PIN_RS, GPIO_OUT);
	gpio_put(LCD_PIN_RS, 1);

	gpio_init(LCD_PIN_RST);
	gpio_set_dir(LCD_PIN_RST, GPIO_OUT);
	gpio_put(LCD_PIN_RST, 1);

	gpio_init(LCD_PIN_LED);
	gpio_set_dir(LCD_PIN_LED, GPIO_OUT);
	gpio_put(LCD_PIN_LED, 1);

	spi_init(LCD_SPI_PORT, LCD_SPI_BAUD);
	spi_set_format(LCD_SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
	gpio_set_function(LCD_PIN_CLK, GPIO_FUNC_SPI);
	gpio_set_function(LCD_PIN_SDI, GPIO_FUNC_SPI);

	/* Hardware reset pulse */
	gpio_put(LCD_PIN_RST, 1);
	busy_wait_us(10000);
	gpio_put(LCD_PIN_RST, 0);
	busy_wait_us(20000);
	gpio_put(LCD_PIN_RST, 1);
	busy_wait_us(50000);

	/* Power-on sequence (ILI9225 datasheet / standard init) */
	ili9225_write_reg(ILI9225_POWER_CTRL1, 0x0000);
	ili9225_write_reg(ILI9225_POWER_CTRL2, 0x0000);
	ili9225_write_reg(ILI9225_POWER_CTRL3, 0x0000);
	ili9225_write_reg(ILI9225_POWER_CTRL4, 0x0000);
	ili9225_write_reg(ILI9225_POWER_CTRL5, 0x0000);
	busy_wait_us(40000);

	ili9225_write_reg(ILI9225_POWER_CTRL2, 0x0018);
	ili9225_write_reg(ILI9225_POWER_CTRL3, 0x6121);
	ili9225_write_reg(ILI9225_POWER_CTRL4, 0x006F);
	ili9225_write_reg(ILI9225_POWER_CTRL5, 0x495F);
	ili9225_write_reg(ILI9225_POWER_CTRL1, 0x0800);
	busy_wait_us(10000);
	ili9225_write_reg(ILI9225_POWER_CTRL2, 0x103B);
	busy_wait_us(50000);

	/* Display and entry mode: 220x176 landscape, RGB565 (BGR=1), AM=1 */
	ili9225_write_reg(ILI9225_DRIVER_OUTPUT_CTRL, 0x011C);
	ili9225_write_reg(ILI9225_LCD_AC_DRIVING_CTRL, 0x0100);
#if LCD_LANDSCAPE_FLIP
	ili9225_write_reg(ILI9225_ENTRY_MODE, 0x1018);
#else
	ili9225_write_reg(ILI9225_ENTRY_MODE, 0x1028);
#endif
	ili9225_write_reg(ILI9225_DISP_CTRL1, 0x0000);
	ili9225_write_reg(ILI9225_BLANK_PERIOD_CTRL1, 0x0808);
	ili9225_write_reg(ILI9225_FRAME_CYCLE_CTRL, 0x1100);
	ili9225_write_reg(ILI9225_INTERFACE_CTRL, 0x0000);
	ili9225_write_reg(ILI9225_OSC_CTRL, 0x0D01);
	ili9225_write_reg(ILI9225_VCI_RECYCLING, 0x0020);
	ili9225_write_reg(ILI9225_RAM_ADDR_SET1, 0x0000);
	ili9225_write_reg(ILI9225_RAM_ADDR_SET2, 0x0000);

	/* Gate scan and full window */
	ili9225_write_reg(ILI9225_GATE_SCAN_CTRL, 0x0000);
	ili9225_write_reg(ILI9225_VERTICAL_SCROLL_CTRL1, 0x00DB);
	ili9225_write_reg(ILI9225_VERTICAL_SCROLL_CTRL2, 0x0000);
	ili9225_write_reg(ILI9225_VERTICAL_SCROLL_CTRL3, 0x0000);
	ili9225_write_reg(ILI9225_PARTIAL_DRIVING_POS1, 0x00DB);
	ili9225_write_reg(ILI9225_PARTIAL_DRIVING_POS2, 0x0000);
	ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR1, 0x00AF);
	ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR2, 0x0000);
	ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR1, 0x00DB);
	ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR2, 0x0000);

	/* Gamma curve */
	ili9225_write_reg(ILI9225_GAMMA_CTRL1, 0x0000);
	ili9225_write_reg(ILI9225_GAMMA_CTRL2, 0x0808);
	ili9225_write_reg(ILI9225_GAMMA_CTRL3, 0x080A);
	ili9225_write_reg(ILI9225_GAMMA_CTRL4, 0x000A);
	ili9225_write_reg(ILI9225_GAMMA_CTRL5, 0x0A08);
	ili9225_write_reg(ILI9225_GAMMA_CTRL6, 0x0808);
	ili9225_write_reg(ILI9225_GAMMA_CTRL7, 0x0000);
	ili9225_write_reg(ILI9225_GAMMA_CTRL8, 0x0A00);
	ili9225_write_reg(ILI9225_GAMMA_CTRL9, 0x0710);
	ili9225_write_reg(ILI9225_GAMMA_CTRL10, 0x0710);

	/* Turn display on */
	ili9225_write_reg(ILI9225_DISP_CTRL1, 0x0012);
	busy_wait_us(50000);
	ili9225_write_reg(ILI9225_DISP_CTRL1, 0x1017);

	g_lcd_inited = 1;
	return 0;
}

void
ili9225_blank(int blank)
{
	if(!g_lcd_inited)
		return;
	if(blank){
		gpio_put(LCD_PIN_LED, 0);
		ili9225_write_reg(ILI9225_DISP_CTRL1, 0x0000);
	}else{
		ili9225_write_reg(ILI9225_DISP_CTRL1, 0x1017);
		gpio_put(LCD_PIN_LED, 1);
	}
}

void
ili9225_set_cursor_shape(int ox, int oy, const uint8_t *clr, const uint8_t *set)
{
	g_curs_ox = ox;
	g_curs_oy = oy;
	if(clr)
		memcpy(g_curs_clr, clr, 32);
	if(set)
		memcpy(g_curs_set, set, 32);
}

void
ili9225_set_cursor_pos(int x, int y, int vis)
{
	g_curs_x = x;
	g_curs_y = y;
	g_curs_vis = vis ? 1 : 0;
}

/*
 * Flush rectangle [x0..x1), [y0..y1) from an 8-bit CMAP8 SRAM framebuffer to the
 * ILI9225 via SPI0 using a 256-entry pre-swapped big-endian RGB565 LUT.
 */
void
ili9225_flush_cmap8(int x0, int y0, int x1, int y1,
                    const uint8_t *fb, int stride, const uint16_t *pal_be)
{
	static uint16_t rowbuf[LCD_WID];

	if(!g_lcd_inited || fb == NULL || pal_be == NULL)
		return;

	if(x0 < 0) x0 = 0;
	if(y0 < 0) y0 = 0;
	if(x1 > LCD_WID) x1 = LCD_WID;
	if(y1 > LCD_HT) y1 = LCD_HT;
	if(x0 >= x1 || y0 >= y1)
		return;

	int w = x1 - x0;
	int cvis = g_curs_vis;
	int cx0 = g_curs_x + g_curs_ox;
	int cy0 = g_curs_y + g_curs_oy;

	ili9225_set_window(x0, y0, x1, y1);

	uint8_t cmd = ILI9225_GRAM_DATA_REG;
	lcd_cs_low();
	gpio_put(LCD_PIN_RS, 0);
	spi_write_blocking(LCD_SPI_PORT, &cmd, 1);
	gpio_put(LCD_PIN_RS, 1);

	for(int y = y0; y < y1; y++){
		const uint8_t *src = fb + y * stride + x0;
		for(int i = 0; i < w; i++)
			rowbuf[i] = pal_be[src[i]];

		/* Overlay software cursor if active and intersecting this row */
		if(cvis && y >= cy0 && y < cy0 + 16){
			int cy = y - cy0;
			uint16_t clr_bits = ((uint16_t)g_curs_clr[cy * 2] << 8) | g_curs_clr[cy * 2 + 1];
			uint16_t set_bits = ((uint16_t)g_curs_set[cy * 2] << 8) | g_curs_set[cy * 2 + 1];
			for(int cx = 0; cx < 16; cx++){
				int sx = cx0 + cx;
				if(sx < x0 || sx >= x1)
					continue;
				uint16_t bit = (uint16_t)(0x8000u >> cx);
				if(set_bits & bit)
					rowbuf[sx - x0] = 0x0000u; /* black */
				else if(clr_bits & bit)
					rowbuf[sx - x0] = 0xFFFFu; /* white */
			}
		}

		spi_write_blocking(LCD_SPI_PORT, (const uint8_t *)rowbuf, (size_t)(w * 2));
	}

	lcd_cs_high();
}

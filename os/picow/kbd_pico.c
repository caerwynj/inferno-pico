/*
 * ClockworkPi PicoCalc I2C keyboard and power controller driver
 * targeting the onboard STM32F103 southbridge at 7-bit I2C address 0x1F.
 *
 * Pinout (PicoCalc v2.0):
 *   GP6 = I2C1 SDA
 *   GP7 = I2C1 SCL
 *
 * Registers:
 *   0x01 = REG_ID_VER  (firmware version)
 *   0x04 = REG_ID_KEY  (FIFO pending count in bits [4:0])
 *   0x05 = REG_ID_BKL  (LCD backlight 0..255; write with 0x80 | reg)
 *   0x09 = REG_ID_FIF  (pop 2-byte event: [0]=state, [1]=keycode)
 *   0x0A = REG_ID_BK2  (keyboard backlight 0..255; write with 0x80 | reg)
 *   0x0B = REG_ID_BAT  (battery level: bits [6:0]=pct, bit 7=charging)
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "pico.h"
#include "gpio.h"
#include "i2c.h"
#include "timer.h"

#define KBD_I2C_PORT	i2c1
#define KBD_PIN_SDA	6
#define KBD_PIN_SCL	7
#define KBD_I2C_ADDR	0x1F
#define KBD_I2C_BAUD	10000u
#define KBD_I2C_TIMEOUT	50000u	/* 50 ms (handles STM32 clock stretching at 10 kHz) */

/* Southbridge registers */
#define REG_ID_VER	0x01
#define REG_ID_CFG	0x02
#define REG_ID_KEY	0x04
#define REG_ID_BKL	0x05
#define REG_ID_FIF	0x09
#define REG_ID_BK2	0x0A
#define REG_ID_BAT	0x0B
#define REG_WRITE_BIT	0x80

/* Key states returned in buf[0] of REG_ID_FIF */
#define KEY_STATE_IDLE		0
#define KEY_STATE_PRESSED	1
#define KEY_STATE_HOLD		2
#define KEY_STATE_RELEASED	3

/* PicoCalc special / modifier keycodes returned in buf[1] of REG_ID_FIF */
#define KEY_MOD_ALT	0xA1
#define KEY_MOD_SHL	0xA2
#define KEY_MOD_SHR	0xA3
#define KEY_MOD_SYM	0xA4
#define KEY_MOD_CTRL	0xA5
#define KEY_CAPS_LOCK	0xC1

#define KEY_ESC		0xB1
#define KEY_LEFT	0xB4
#define KEY_UP		0xB5
#define KEY_DOWN	0xB6
#define KEY_RIGHT	0xB7

#define KEY_BREAK	0xD0
#define KEY_INSERT	0xD1
#define KEY_HOME	0xD2
#define KEY_DEL		0xD4
#define KEY_END		0xD5
#define KEY_PAGE_UP	0xD6
#define KEY_PAGE_DOWN	0xD7

#define KEY_F1		0x81
#define KEY_F10		0x8A

/* Inferno special Runes (matching include/keyboard.h) */
#define INF_ESC		0x1B
#define INF_SPEC	0xE000
#define INF_VIEW	(INF_SPEC | 0x10)
#define INF_KF		(INF_SPEC | 0x40)
#define INF_HOME	(INF_VIEW | 0)
#define INF_END		(INF_VIEW | 1)
#define INF_UP		(INF_VIEW | 2)
#define INF_DOWN	(INF_VIEW | 3)
#define INF_LEFT	(INF_VIEW | 4)
#define INF_RIGHT	(INF_VIEW | 5)
#define INF_PGUP	(INF_VIEW | 6)
#define INF_PGDOWN	(INF_VIEW | 7)
#define INF_INS		(INF_SPEC | 0x63)
#define INF_DEL		0x7F

/* Custom private-use Runes handled by wm/wm */
#define INF_WM_NEXT	0xE070		/* Alt+Tab: cycle open windows */
#define INF_WM_EXIT	0xE071		/* Alt+Esc: exit wm/wm */
#define INF_WM_CLOSE	0xE072		/* Alt+Q: close focused window */

typedef struct Queue Queue;
extern Queue *kbdq;
extern int kbdputc(Queue *q, int ch);
extern void mousetrack(int b, int x, int y, int isdelta);
extern void cursormode(int on);
extern int printf(const char *, ...);

static int g_kbd_ok = 0;
static uint8_t g_mod_ctrl = 0;
static uint8_t g_mod_alt = 0;
static uint8_t g_mod_shift = 0;
static uint8_t g_mod_sym = 0;
static uint8_t g_capslock = 0;
static uint8_t g_mouse_mode = 0;
static int g_mouse_btns = 0;
static uint8_t g_mouse_dir_key = 0;
static int g_mouse_accel = 0;
static int g_bkl_level = 200;
static int g_kbdbkl_level = 0;
static uint8_t g_hold_key = 0;
static uint64_t g_hold_since = 0;
static uint64_t g_hold_last = 0;

static int
sb_read_reg16_delay(uint8_t reg, uint8_t buf[2], uint32_t delay_us)
{
	int r;

	r = i2c_write_timeout_us(KBD_I2C_PORT, KBD_I2C_ADDR, &reg, 1, false, KBD_I2C_TIMEOUT);
	if(r != 1)
		return -1;
	if(delay_us > 0)
		busy_wait_us(delay_us);
	r = i2c_read_timeout_us(KBD_I2C_PORT, KBD_I2C_ADDR, buf, 2, false, KBD_I2C_TIMEOUT);
	if(r != 2)
		return -1;
	return 0;
}

static int
sb_read_reg16(uint8_t reg, uint8_t buf[2])
{
	return sb_read_reg16_delay(reg, buf, 500);
}

static int
sb_write_reg(uint8_t reg, uint8_t val)
{
	uint8_t pkt[2];

	pkt[0] = (uint8_t)(reg | REG_WRITE_BIT);
	pkt[1] = val;
	if(i2c_write_timeout_us(KBD_I2C_PORT, KBD_I2C_ADDR, pkt, 2, false, KBD_I2C_TIMEOUT) != 2)
		return -1;
	return 0;
}

int
picocalc_battery(void)
{
	uint8_t buf[2] = {0, 0};

	if(!g_kbd_ok)
		return -1;
	if(sb_read_reg16_delay(REG_ID_BAT, buf, 16000) < 0)
		return -1;
	return (int)buf[1];
}

int
picocalc_backlight(int level)
{
	if(!g_kbd_ok)
		return -1;
	if(level < 0) level = 0;
	if(level > 255) level = 255;
	return sb_write_reg(REG_ID_BKL, (uint8_t)level);
}

int
picocalc_kbd_backlight(int level)
{
	if(!g_kbd_ok)
		return -1;
	if(level < 0) level = 0;
	if(level > 255) level = 255;
	return sb_write_reg(REG_ID_BK2, (uint8_t)level);
}

static int
translate_key(uint8_t state, uint8_t key)
{
	int down = (state == KEY_STATE_PRESSED || state == KEY_STATE_HOLD);
	uint64_t now;

	/* Track modifier keys */
	switch(key){
	case KEY_MOD_CTRL:
		g_mod_ctrl = down ? 1 : 0;
		return -1;
	case KEY_MOD_ALT:
		g_mod_alt = down ? 1 : 0;
		return -1;
	case KEY_MOD_SHL:
		if(down)
			g_mod_shift |= 1;
		else
			g_mod_shift &= ~1;
		return -1;
	case KEY_MOD_SHR:
		if(down)
			g_mod_shift |= 2;
		else
			g_mod_shift &= ~2;
		return -1;
	case KEY_MOD_SYM:
		g_mod_sym = down ? 1 : 0;
		if(!g_mod_sym && !g_mouse_mode && g_mouse_btns != 0){
			g_mouse_btns = 0;
			mousetrack(0, 0, 0, 1);
		}
		if(!g_mod_sym)
			g_mouse_dir_key = 0;
		return -1;
	case KEY_CAPS_LOCK:
		if(state == KEY_STATE_PRESSED)
			g_capslock ^= 1;
		return -1;
	}

	/* Alt shortcuts (work in both normal and Mouse Mode) */
	if(g_mod_alt){
		if(key == 'm' || key == 'M'){
			if(state == KEY_STATE_PRESSED){
				g_mouse_mode = !g_mouse_mode;
				if(!g_mouse_mode && g_mouse_btns != 0){
					g_mouse_btns = 0;
					mousetrack(0, 0, 0, 1);
				}
				g_mouse_dir_key = 0;
				g_mouse_accel = 0;
				cursormode(g_mouse_mode);
			}
			return -1;
		}
		if(key == '\t')
			return (state == KEY_STATE_PRESSED) ? INF_WM_NEXT : -1;
		if(key == KEY_ESC)
			return (state == KEY_STATE_PRESSED) ? INF_WM_EXIT : -1;
		if(key == 'q' || key == 'Q')
			return (state == KEY_STATE_PRESSED) ? INF_WM_CLOSE : -1;
		if(key == KEY_UP){
			if(state == KEY_STATE_PRESSED || state == KEY_STATE_HOLD){
				g_bkl_level += 25;
				if(g_bkl_level > 255) g_bkl_level = 255;
				picocalc_backlight(g_bkl_level);
			}
			return -1;
		}
		if(key == KEY_DOWN){
			if(state == KEY_STATE_PRESSED || state == KEY_STATE_HOLD){
				g_bkl_level -= 25;
				if(g_bkl_level < 20) g_bkl_level = 20;
				picocalc_backlight(g_bkl_level);
			}
			return -1;
		}
		if(key == KEY_RIGHT){
			if(state == KEY_STATE_PRESSED){
				g_kbdbkl_level = g_kbdbkl_level ? 0 : 128;
				picocalc_kbd_backlight(g_kbdbkl_level);
			}
			return -1;
		}
	}

	/*
	 * Simulated pointer & mouse buttons (active when Mouse Mode is toggled
	 * ON via Alt+M, or momentarily while Sym is held).
	 *   Arrows: move cursor (Shift = 2 px fine step, held = accelerates 5..12 px)
	 *   Enter/Space/1: Left click (Button 1, supports click-and-drag)
	 *   Backspace/2:   Middle click (Button 2)
	 *   Tab/3:         Right click (Button 3)
	 *   Esc (in Mouse Mode): exit Mouse Mode
	 */
	if(g_mouse_mode || g_mod_sym){
		int dx = 0, dy = 0, btn = 0;

		if(g_mouse_mode && key == KEY_ESC){
			if(state == KEY_STATE_PRESSED){
				g_mouse_mode = 0;
				if(g_mouse_btns != 0){
					g_mouse_btns = 0;
					mousetrack(0, 0, 0, 1);
				}
				g_mouse_dir_key = 0;
				g_mouse_accel = 0;
				cursormode(0);
			}
			return -1;
		}

		if(key == KEY_UP || key == KEY_DOWN || key == KEY_LEFT || key == KEY_RIGHT){
			if(state == KEY_STATE_RELEASED){
				if(key == g_mouse_dir_key){
					g_mouse_dir_key = 0;
					g_mouse_accel = 0;
				}
				return -1;
			}
			if(state == KEY_STATE_PRESSED || state == KEY_STATE_HOLD){
				int step;
				if(g_mod_shift){
					step = 2;
				}else{
					if(key == g_mouse_dir_key){
						if(g_mouse_accel < 7)
							g_mouse_accel++;
					}else{
						g_mouse_dir_key = key;
						g_mouse_accel = 0;
					}
					step = 5 + g_mouse_accel;
				}
				if(key == KEY_LEFT)  dx = -step;
				if(key == KEY_RIGHT) dx = step;
				if(key == KEY_UP)    dy = -step;
				if(key == KEY_DOWN)  dy = step;
				mousetrack(g_mouse_btns, dx, dy, 1);
			}
			return -1;
		}

		if(key == '\r' || key == '\n' || key == ' ' || (g_mouse_mode && key == '1'))
			btn = 1;
		else if(key == '\b' || (g_mouse_mode && key == '2'))
			btn = 2;
		else if(key == '\t' || (g_mouse_mode && key == '3'))
			btn = 4;

		if(btn != 0){
			if(state == KEY_STATE_PRESSED){
				g_mouse_btns |= btn;
				mousetrack(g_mouse_btns, 0, 0, 1);
			}else if(state == KEY_STATE_RELEASED){
				if(g_mouse_btns & btn){
					g_mouse_btns &= ~btn;
					mousetrack(g_mouse_btns, 0, 0, 1);
				}
			}
			return -1;
		}
		if(g_mouse_mode)
			return -1;	/* consume stray keys while in Mouse Mode */
	}

	/*
	 * Debounce/throttle STM32 KEY_STATE_HOLD: emit immediately on PRESSED,
	 * then only auto-repeat after 500 ms hold at 100 ms intervals.
	 */
	if(state == KEY_STATE_RELEASED){
		if(key == g_hold_key)
			g_hold_key = 0;
		return -1;
	}
	now = time_us_64();
	if(state == KEY_STATE_PRESSED){
		g_hold_key = key;
		g_hold_since = now;
		g_hold_last = now;
	}else if(state == KEY_STATE_HOLD){
		if(key != g_hold_key){
			g_hold_key = key;
			g_hold_since = now;
			g_hold_last = now;
			return -1;
		}
		if(now - g_hold_since < 500000ULL || now - g_hold_last < 100000ULL)
			return -1;
		g_hold_last = now;
	}else{
		return -1;
	}

	/* Special and navigation keys */
	switch(key){
	case '\r':
	case '\n':
		return '\n';
	case '\b':
		return '\b';
	case '\t':
		return '\t';
	case KEY_ESC:
		return INF_ESC;
	case KEY_LEFT:
		return INF_LEFT;
	case KEY_UP:
		return INF_UP;
	case KEY_DOWN:
		return INF_DOWN;
	case KEY_RIGHT:
		return INF_RIGHT;
	case KEY_HOME:
		return INF_HOME;
	case KEY_END:
		return INF_END;
	case KEY_PAGE_UP:
		return INF_PGUP;
	case KEY_PAGE_DOWN:
		return INF_PGDOWN;
	case KEY_INSERT:
		return INF_INS;
	case KEY_DEL:
		return INF_DEL;
	case KEY_BREAK:
		return 0x03;	/* Ctrl-C / interrupt */
	}

	/* Function keys F1..F10 */
	if(key >= KEY_F1 && key <= KEY_F10)
		return INF_KF | (key - KEY_F1 + 1);

	/* Printable ASCII (0x20..0x7E) with Ctrl and CapsLock handling */
	if(key >= 0x20 && key <= 0x7E){
		if(g_mod_ctrl){
			if(key >= 'a' && key <= 'z')
				return key - 'a' + 1;
			if(key >= 'A' && key <= 'Z')
				return key - 'A' + 1;
			if(key == '[')
				return 0x1B;
			if(key == '\\')
				return 0x1C;
			if(key == ']')
				return 0x1D;
			if(key == '^' || key == '6')
				return 0x1E;
			if(key == '_' || key == '-')
				return 0x1F;
		}
		if(g_capslock && !g_mod_shift){
			if(key >= 'a' && key <= 'z')
				key = (uint8_t)(key - 'a' + 'A');
		}
		return (int)key;
	}

	/* Pass through raw control chars if sent directly */
	if(key >= 0x01 && key < 0x20)
		return (int)key;

	return -1;
}

/*
 * Poll all queued key events from southbridge register 0x09 (REG_ID_FIF)
 * and feed translated runes into Inferno's kbdputc().
 */
void
picocalc_kbd_poll(void)
{
	uint8_t buf[2];
	int i, rune;

	if(!g_kbd_ok || kbdq == NULL)
		return;

	/* Drain up to 16 queued events per poll tick */
	for(i = 0; i < 16; i++){
		buf[0] = 0;
		buf[1] = 0;
		if(sb_read_reg16(REG_ID_FIF, buf) < 0)
			break;
		if(buf[0] == KEY_STATE_IDLE && buf[1] == 0)
			break;
		rune = translate_key(buf[0], buf[1]);
		if(rune >= 0)
			kbdputc(kbdq, rune);
	}
}

int
picocalc_kbd_init(void)
{
	uint32_t actual;
	uint8_t buf[2];
	int i, bat;

	if(g_kbd_ok)
		return 0;

	actual = i2c_init(KBD_I2C_PORT, KBD_I2C_BAUD);
	gpio_set_function(KBD_PIN_SDA, GPIO_FUNC_I2C);
	gpio_set_function(KBD_PIN_SCL, GPIO_FUNC_I2C);
	gpio_pull_up(KBD_PIN_SDA);
	gpio_pull_up(KBD_PIN_SCL);

	busy_wait_us(16000);

	if(sb_read_reg16(REG_ID_FIF, buf) < 0){
		printf("kbd: PicoCalc STM32 southbridge at 0x%02x not responding on I2C1\n",
			KBD_I2C_ADDR);
		return -1;
	}

	g_kbd_ok = 1;

	/* Drain any stale key events queued before boot */
	for(i = 0; i < 16; i++){
		if(buf[0] == KEY_STATE_IDLE && buf[1] == 0)
			break;
		if(sb_read_reg16(REG_ID_FIF, buf) < 0)
			break;
	}

	/* Ensure LCD backlight is on */
	picocalc_backlight(g_bkl_level);
	busy_wait_us(2000);

	bat = picocalc_battery();
	if(bat >= 0){
		printf("kbd: PicoCalc STM32 0x%02x ready (%lu Hz, bat %u%%%s)\n",
			KBD_I2C_ADDR, (unsigned long)actual,
			(unsigned)(bat & 0x7F), (bat & 0x80) ? " chg" : "");
	}else{
		printf("kbd: PicoCalc STM32 0x%02x ready (%lu Hz)\n",
			KBD_I2C_ADDR, (unsigned long)actual);
	}
	return 0;
}

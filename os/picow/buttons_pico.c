/*
 * HouseBoy (Pico-GB) Game Boy GPIO button driver for Inferno /dev/keyboard.
 *
 * Pinout (active-low to GND with internal RP2040 pull-ups):
 *   GP2 = UP       -> Inferno Keyboard->Up    (0xE012)
 *   GP3 = DOWN     -> Inferno Keyboard->Down  (0xE013)
 *   GP4 = LEFT     -> Inferno Keyboard->Left  (0xE014)
 *   GP5 = RIGHT    -> Inferno Keyboard->Right (0xE015)
 *   GP6 = BUTTON A -> 'a'
 *   GP7 = BUTTON B -> 'b'
 *   GP8 = SELECT   -> '\t'
 *   GP9 = START    -> '\n'
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "pico.h"
#include "gpio.h"
#include "timer.h"

/* Inferno keyboard Runes (matching include/keyboard.h & module/keyboard.m) */
#define INF_SPEC	0xE000
#define INF_VIEW	(INF_SPEC | 0x10)
#define INF_UP		(INF_VIEW | 2)
#define INF_DOWN	(INF_VIEW | 3)
#define INF_LEFT	(INF_VIEW | 4)
#define INF_RIGHT	(INF_VIEW | 5)

typedef struct Queue Queue;
extern Queue *kbdq;
extern int kbdputc(Queue *q, int ch);

typedef struct {
	uint8_t  pin;
	uint16_t rune;
	uint8_t  repeat;     /* 1 = auto-repeat when held (D-pad) */
	uint8_t  stable;     /* debounced pressed state (0/1) */
	uint8_t  raw_prev;   /* previous raw sample */
	uint8_t  cnt;        /* consecutive matching samples */
	uint64_t next_rep_us;
} Btn;

static Btn g_btns[8] = {
	{ 2, INF_UP,    1, 0, 0, 0, 0 }, /* UP */
	{ 3, INF_DOWN,  1, 0, 0, 0, 0 }, /* DOWN */
	{ 4, INF_LEFT,  1, 0, 0, 0, 0 }, /* LEFT */
	{ 5, INF_RIGHT, 1, 0, 0, 0, 0 }, /* RIGHT */
	{ 6, 'a',       0, 0, 0, 0, 0 }, /* BUTTON A */
	{ 7, 'b',       0, 0, 0, 0, 0 }, /* BUTTON B */
	{ 8, '\t',      0, 0, 0, 0, 0 }, /* SELECT */
	{ 9, '\n',      0, 0, 0, 0, 0 }, /* START */
};

static int g_btns_inited = 0;
volatile uint32_t g_btn_state = 0; /* live debounced bitmask (bits 0..7) */

void
buttons_pico_init(void)
{
	if(g_btns_inited)
		return;
	for(int i = 0; i < 8; i++){
		uint pin = g_btns[i].pin;
		gpio_init(pin);
		gpio_set_dir(pin, GPIO_IN);
		gpio_pull_up(pin);
		g_btns[i].stable = 0;
		g_btns[i].raw_prev = 0;
		g_btns[i].cnt = 0;
		g_btns[i].next_rep_us = 0;
	}
	g_btn_state = 0;
	g_btns_inited = 1;
}

/* Called every ~10 ms from the buttons kproc */
void
buttons_pico_poll(void)
{
	if(!g_btns_inited)
		return;

	uint64_t now = time_us_64();
	uint32_t mask = 0;

	for(int i = 0; i < 8; i++){
		Btn *b = &g_btns[i];
		uint8_t raw = gpio_get(b->pin) ? 0u : 1u; /* active-low */

		if(raw == b->raw_prev){
			if(b->cnt < 2)
				b->cnt++;
		}else{
			b->raw_prev = raw;
			b->cnt = 1;
		}

		if(b->cnt >= 2 && raw != b->stable){
			b->stable = raw;
			if(raw){
				if(kbdq != NULL)
					kbdputc(kbdq, (int)b->rune);
				if(b->repeat)
					b->next_rep_us = now + 300000u; /* 300 ms initial delay */
			}
		}else if(b->stable && b->repeat && now >= b->next_rep_us){
			if(kbdq != NULL)
				kbdputc(kbdq, (int)b->rune);
			b->next_rep_us = now + 80000u; /* 80 ms repeat (~12.5 Hz) */
		}

		if(b->stable)
			mask |= (1u << i);
	}

	g_btn_state = mask;
}

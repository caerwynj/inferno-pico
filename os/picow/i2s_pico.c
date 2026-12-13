/*
 * RP2040 PIO0 + DMA I2S audio output driver for MAX98357A on Raspberry Pi Pico W.
 *
 * Wiring:
 *   GP26 = DIN  (PIO0 out pin)
 *   GP27 = BCLK (PIO0 sideset bit 0)
 *   GP28 = LRC  (PIO0 sideset bit 1, must be BCLK + 1)
 *   VIN  = VBUS (5V), GND = GND
 *
 * Uses Philips standard I2S format, 16-bit signed stereo (32 BCLKs / frame),
 * 64 PIO cycles per stereo sample frame. Leaves PIO1 for CYW43439 Wi-Fi,
 * SPI0 for microSD, and SPI1 for 8 MB PSRAM.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "pio.h"
#include "dma.h"
#include "timer.h"

#define I2S_PIN_DIN	26
#define I2S_PIN_BCLK	27
#define I2S_PIN_LRC	28	/* must be I2S_PIN_BCLK + 1 */

#define I2S_SYS_HZ	125000000ULL
#define I2S_DEF_RATE	22050u
#define I2S_MIN_RATE	8000u
#define I2S_MAX_RATE	48000u

#define I2S_BUF_FRAMES	256	/* 256 stereo frames = 1024 bytes per ping-pong buf */

extern int printf(const char *, ...);

/*
 * Standard RP2040 8-instruction Philips I2S PIO program (2-bit sideset):
 *   bit 0 = BCLK (GP27), bit 1 = LRC (GP28)
 *   Each 32-bit TX FIFO word is (L << 16) | (R & 0xFFFF), shifted MSB-first.
 *
 * .wrap_target
 *   0: out pins, 1       side 0b10  ; 0x7001  Right bits 15..1, LRC=1, BCLK=0
 *   1: jmp x-- 0         side 0b11  ; 0x1840  latch Right bit,  LRC=1, BCLK=1
 *   2: out pins, 1       side 0b00  ; 0x6001  Right bit 0,      LRC=0, BCLK=0
 *   3: set x, 14         side 0b01  ; 0xE82E  latch Right LSB,  LRC=0, BCLK=1
 *   4: out pins, 1       side 0b00  ; 0x6001  Left  bits 15..1, LRC=0, BCLK=0
 *   5: jmp x-- 4         side 0b01  ; 0x0844  latch Left  bit,  LRC=0, BCLK=1
 *   6: out pins, 1       side 0b10  ; 0x7001  Left  bit 0,      LRC=1, BCLK=0
 *   7: set x, 14         side 0b11  ; 0xF82E  latch Left  LSB,  LRC=1, BCLK=1
 * .wrap
 */
static const uint16_t i2s_pio_insns[] = {
	0x7001,
	0x1840,
	0x6001,
	0xE82E,
	0x6001,
	0x0844,
	0x7001,
	0xF82E,
};

static const pio_program_t i2s_pio_program = {
	.instructions = i2s_pio_insns,
	.length = 8,
	.origin = -1,
};

/* 64-entry full-period sine lookup table in Flash (amplitude +/- 30000) */
static const int16_t sin64[64] = {
	     0,   2940,   5853,   8709,  11480,  14142,  16667,  19032,
	 21213,  23190,  24944,  26458,  27716,  28708,  29424,  29856,
	 30000,  29856,  29424,  28708,  27716,  26458,  24944,  23190,
	 21213,  19032,  16667,  14142,  11480,   8709,   5853,   2940,
	     0,  -2940,  -5853,  -8709, -11480, -14142, -16667, -19032,
	-21213, -23190, -24944, -26458, -27716, -28708, -29424, -29856,
	-30000, -29856, -29424, -28708, -27716, -26458, -24944, -23190,
	-21213, -19032, -16667, -14142, -11480,  -8709,  -5853,  -2940,
};

static pio_hw_t *g_pio = pio0;
static int g_sm = -1;
static int g_dma = -1;
static int g_ok = 0;
static uint32_t g_rate = I2S_DEF_RATE;
static dma_channel_config g_dmacfg;

static uint32_t g_buf[2][I2S_BUF_FRAMES];
static int g_curbuf = 0;

static void
i2s_apply_rate(uint32_t hz)
{
	uint64_t div256;
	uint16_t div_int;
	uint8_t div_frac;

	if(hz < I2S_MIN_RATE)
		hz = I2S_MIN_RATE;
	if(hz > I2S_MAX_RATE)
		hz = I2S_MAX_RATE;

	div256 = (I2S_SYS_HZ << 8) / ((uint64_t)hz * 64ULL);
	div_int = (uint16_t)(div256 >> 8);
	div_frac = (uint8_t)(div256 & 0xFF);
	if(div_int < 1){
		div_int = 1;
		div_frac = 0;
	}
	pio_sm_set_clkdiv_int_frac(g_pio, (uint)g_sm, div_int, div_frac);
	g_rate = hz;
}

static void
i2s_submit_buf(const uint32_t *buf, uint32_t nframes)
{
	if(!g_ok || nframes == 0)
		return;
	dma_channel_wait_for_finish_blocking((uint)g_dma);
	dma_channel_configure(
		(uint)g_dma,
		&g_dmacfg,
		&g_pio->txf[g_sm],
		buf,
		nframes,
		true
	);
}

int
i2s_init(unsigned long rate)
{
	uint offset;
	pio_sm_config cfg;

	if(g_ok)
		return 0;

	if(rate == 0)
		rate = I2S_DEF_RATE;

	g_pio = pio0;
	g_sm = pio_claim_unused_sm(g_pio, false);
	if(g_sm < 0){
		printf("i2s: no free PIO0 state machine\n");
		return -1;
	}
	if(!pio_can_add_program(g_pio, &i2s_pio_program)){
		printf("i2s: cannot add PIO0 program\n");
		pio_sm_unclaim(g_pio, (uint)g_sm);
		g_sm = -1;
		return -1;
	}
	offset = pio_add_program(g_pio, &i2s_pio_program);

	g_dma = dma_claim_unused_channel(false);
	if(g_dma < 0){
		printf("i2s: no free DMA channel\n");
		pio_remove_program(g_pio, &i2s_pio_program, offset);
		pio_sm_unclaim(g_pio, (uint)g_sm);
		g_sm = -1;
		return -1;
	}

	pio_gpio_init(g_pio, I2S_PIN_DIN);
	pio_gpio_init(g_pio, I2S_PIN_BCLK);
	pio_gpio_init(g_pio, I2S_PIN_LRC);

	pio_sm_set_consecutive_pindirs(g_pio, (uint)g_sm, I2S_PIN_DIN, 1, true);
	pio_sm_set_consecutive_pindirs(g_pio, (uint)g_sm, I2S_PIN_BCLK, 2, true);

	cfg = pio_get_default_sm_config();
	sm_config_set_wrap(&cfg, offset, offset + 7);
	sm_config_set_out_pins(&cfg, I2S_PIN_DIN, 1);
	sm_config_set_sideset(&cfg, 2, false, false);
	sm_config_set_sideset_pins(&cfg, I2S_PIN_BCLK);
	sm_config_set_out_shift(&cfg, false, true, 32);	/* shift left, autopull 32 */
	sm_config_set_fifo_join(&cfg, PIO_FIFO_JOIN_TX);

	pio_sm_init(g_pio, (uint)g_sm, offset, &cfg);
	i2s_apply_rate((uint32_t)rate);

	/* Preload X=14 via instruction 7 before enabling */
	pio_sm_exec(g_pio, (uint)g_sm, pio_encode_jmp(offset + 7));

	g_dmacfg = dma_channel_get_default_config((uint)g_dma);
	channel_config_set_transfer_data_size(&g_dmacfg, DMA_SIZE_32);
	channel_config_set_read_increment(&g_dmacfg, true);
	channel_config_set_write_increment(&g_dmacfg, false);
	channel_config_set_dreq(&g_dmacfg, pio_get_dreq(g_pio, (uint)g_sm, true));

	memset(g_buf, 0, sizeof(g_buf));
	pio_sm_set_enabled(g_pio, (uint)g_sm, true);

	g_ok = 1;
	/* Push brief silence so MAX98357A locks onto BCLK/LRC cleanly */
	i2s_submit_buf(g_buf[0], 32);
	dma_channel_wait_for_finish_blocking((uint)g_dma);

	printf("i2s: MAX98357A ready on GP%d(DIN)/GP%d(BCLK)/GP%d(LRC) @ %lu Hz (PIO0 SM%d DMA%d)\n",
		I2S_PIN_DIN, I2S_PIN_BCLK, I2S_PIN_LRC, (unsigned long)g_rate, g_sm, g_dma);
	return 0;
}

int
i2s_ok(void)
{
	return g_ok;
}

unsigned long
i2s_rate(void)
{
	return (unsigned long)g_rate;
}

int
i2s_set_rate(unsigned long hz)
{
	if(!g_ok)
		return -1;
	if(hz < I2S_MIN_RATE || hz > I2S_MAX_RATE)
		return -1;
	dma_channel_wait_for_finish_blocking((uint)g_dma);
	i2s_apply_rate((uint32_t)hz);
	return 0;
}

void
i2s_write_pcm(const short *pcm, int nframes, int chans, int vol)
{
	int pos = 0;

	if(!g_ok || pcm == NULL || nframes <= 0)
		return;
	if(vol < 0) vol = 0;
	if(vol > 100) vol = 100;

	while(pos < nframes){
		int chunk = nframes - pos;
		uint32_t *dst;
		int i;

		if(chunk > I2S_BUF_FRAMES)
			chunk = I2S_BUF_FRAMES;

		dst = g_buf[g_curbuf];
		if(chans == 2){
			for(i = 0; i < chunk; i++){
				int32_t l = ((int32_t)pcm[(pos + i) * 2] * vol) / 100;
				int32_t r = ((int32_t)pcm[(pos + i) * 2 + 1] * vol) / 100;
				dst[i] = ((uint32_t)(uint16_t)l << 16) | (uint32_t)(uint16_t)r;
			}
		}else{
			for(i = 0; i < chunk; i++){
				int32_t s = ((int32_t)pcm[pos + i] * vol) / 100;
				uint16_t u = (uint16_t)s;
				dst[i] = ((uint32_t)u << 16) | (uint32_t)u;
			}
		}
		i2s_submit_buf(dst, (uint32_t)chunk);
		g_curbuf ^= 1;
		pos += chunk;
	}
}

void
i2s_flush_silence(void)
{
	uint32_t *dst;

	if(!g_ok)
		return;
	dst = g_buf[g_curbuf];
	memset(dst, 0, 32 * sizeof(uint32_t));
	i2s_submit_buf(dst, 32);
	g_curbuf ^= 1;
	dma_channel_wait_for_finish_blocking((uint)g_dma);
}

void
i2s_tone(int freq_hz, int ms, int vol)
{
	uint32_t total, pos, phase, step, fade;

	if(!g_ok || freq_hz <= 0 || ms <= 0)
		return;
	if(vol < 0) vol = 0;
	if(vol > 100) vol = 100;

	total = (uint32_t)(((uint64_t)g_rate * (uint64_t)ms) / 1000ULL);
	if(total == 0)
		return;

	/* 32-bit phase accumulator: top 6 bits index sin64[64] */
	step = (uint32_t)(((uint64_t)freq_hz << 32) / (uint64_t)g_rate);
	fade = g_rate / 200u;	/* 5 ms smooth fade-in / fade-out */
	if(fade * 2u > total)
		fade = total / 2u;
	if(fade == 0)
		fade = 1;

	phase = 0;
	pos = 0;
	while(pos < total){
		uint32_t chunk = total - pos;
		uint32_t *dst;
		uint32_t i;

		if(chunk > I2S_BUF_FRAMES)
			chunk = I2S_BUF_FRAMES;

		dst = g_buf[g_curbuf];
		for(i = 0; i < chunk; i++){
			uint32_t n = pos + i;
			uint32_t idx = phase >> 26;
			int32_t frac = (int32_t)((phase >> 18) & 0xFFu);
			int32_t s0 = sin64[idx];
			int32_t s1 = sin64[(idx + 1u) & 63u];
			int32_t s = s0 + (((s1 - s0) * frac) >> 8);
			int32_t env = vol;

			if(n < fade)
				env = (int32_t)((vol * n) / fade);
			else if(total - n < fade)
				env = (int32_t)((vol * (total - n)) / fade);

			s = (s * env) / 100;
			dst[i] = ((uint32_t)(uint16_t)s << 16) | (uint32_t)(uint16_t)s;
			phase += step;
		}
		i2s_submit_buf(dst, chunk);
		g_curbuf ^= 1;
		pos += chunk;
	}
	i2s_flush_silence();
}

void
i2s_melody(int vol)
{
	/* Short C-major chime: C5, E5, G5, C6 */
	static const int notes[4] = { 523, 659, 784, 1047 };
	static const int durs[4]  = { 110, 110, 110, 220 };
	int i;

	for(i = 0; i < 4; i++)
		i2s_tone(notes[i], durs[i], vol);
}

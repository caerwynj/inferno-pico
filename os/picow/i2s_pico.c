/*
 * RP2040 PIO0 + DMA full-duplex I2S audio driver for Raspberry Pi Pico W:
 *   Speaker TX (MAX98357A, PIO0 SM0 + 1 DMA channel):
 *     GP26 = DIN  (PIO0 out pin)
 *     GP27 = BCLK (PIO0 sideset bit 0)
 *     GP28 = LRC  (PIO0 sideset bit 1, BCLK + 1)
 *   Microphone RX (INMP441, PIO0 SM1 + 2 chained ping-pong DMA channels):
 *     GP2  = SCK  (PIO0 sideset bit 0)
 *     GP3  = WS   (PIO0 sideset bit 1, SCK + 1)
 *     GP4  = SD   (PIO0 in pin, pull-down)
 *
 * Leaves PIO1 for CYW43439 Wi-Fi and SPI1 for 8 MB PSRAM.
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

/* Speaker TX pins (MAX98357A) */
#define I2S_PIN_DIN	26
#define I2S_PIN_BCLK	27
#define I2S_PIN_LRC	28	/* must be I2S_PIN_BCLK + 1 */

/* Microphone RX pins (INMP441) */
#define MIC_PIN_SCK	2
#define MIC_PIN_WS	3	/* must be MIC_PIN_SCK + 1 */
#define MIC_PIN_SD	4

#define I2S_SYS_HZ	125000000ULL
#define I2S_DEF_RATE	22050u
#define MIC_DEF_RATE	16000u
#define I2S_MIN_RATE	8000u
#define I2S_MAX_RATE	48000u

#define I2S_BUF_FRAMES	128	/* 128 stereo frames = 512 bytes per TX ping-pong buf */
#define MIC_BUF_FRAMES	128	/* 128 stereo frames = 8 ms @ 16 kHz per RX ping-pong buf */

extern int printf(const char *, ...);

/*
 * Standard RP2040 8-instruction Philips I2S TX PIO program (2-bit sideset):
 *   bit 0 = BCLK (GP27), bit 1 = LRC (GP28)
 *   Each 32-bit TX FIFO word is (L << 16) | (R & 0xFFFF), shifted MSB-first.
 *   64 PIO cycles per stereo frame.
 */
static const uint16_t i2s_pio_insns[] = {
	0x7001,	/* 0: out pins, 1  side 0b10 */
	0x1840,	/* 1: jmp x-- 0    side 0b11 */
	0x6001,	/* 2: out pins, 1  side 0b00 */
	0xE82E,	/* 3: set x, 14    side 0b01 */
	0x6001,	/* 4: out pins, 1  side 0b00 */
	0x0844,	/* 5: jmp x-- 4    side 0b01 */
	0x7001,	/* 6: out pins, 1  side 0b10 */
	0xF82E,	/* 7: set x, 14    side 0b11 */
};

static const pio_program_t i2s_pio_program = {
	.instructions = i2s_pio_insns,
	.length = 8,
	.origin = -1,
};

/*
 * 12-instruction Philips standard I2S 32-bit/channel RX PIO program (2-bit sideset):
 *   sideset bit 0 = SCK (GP2), bit 1 = WS (GP3)
 *   in pin 0      = SD  (GP4)
 *   Shift left (MSB first), autopush at 32 bits, RX FIFO joined (8 words).
 *   64 SCK cycles = 128 PIO cycles per stereo frame (exact 50% SCK and WS duty).
 *   WS flips 1 SCK before MSB (Philips 1-SCK delay), placing the INMP441's
 *   24-bit signed sample cleanly in bits [31:8] of each 32-bit FIFO word.
 *
 * .wrap_target
 *   0: in pins, 1       side 0b01  ; WS=0, SCK=1  Left  bits 31..2 (30x)
 *   1: jmp x-- 0        side 0b00  ; WS=0, SCK=0
 *   2: in pins, 1       side 0b01  ; WS=0, SCK=1  Left  bit 1
 *   3: set x, 29        side 0b10  ; WS=1, SCK=0  WS 0->1 on falling SCK
 *   4: in pins, 1       side 0b11  ; WS=1, SCK=1  Left  bit 0 -> autopush Left
 *   5: nop              side 0b10  ; WS=1, SCK=0  INMP441 drives Right MSB
 *   6: in pins, 1       side 0b11  ; WS=1, SCK=1  Right bits 31..2 (30x)
 *   7: jmp x-- 6        side 0b10  ; WS=1, SCK=0
 *   8: in pins, 1       side 0b11  ; WS=1, SCK=1  Right bit 1
 *   9: set x, 29        side 0b00  ; WS=0, SCK=0  WS 1->0 on falling SCK
 *  10: in pins, 1       side 0b01  ; WS=0, SCK=1  Right bit 0 -> autopush Right
 *  11: nop              side 0b00  ; WS=0, SCK=0  INMP441 drives Left MSB
 * .wrap
 */
static const uint16_t i2s_mic_pio_insns[] = {
	0x4801,
	0x0040,
	0x4801,
	0xF03D,
	0x5801,
	0xB042,
	0x5801,
	0x1046,
	0x5801,
	0xE03D,
	0x4801,
	0xA042,
};

static const pio_program_t i2s_mic_pio_program = {
	.instructions = i2s_mic_pio_insns,
	.length = 12,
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

/* --- Speaker TX state --- */
static pio_hw_t *g_pio = pio0;
static int g_sm = -1;
static int g_dma = -1;
static int g_ok = 0;
static uint32_t g_rate = I2S_DEF_RATE;
static dma_channel_config g_dmacfg;

static uint32_t g_buf[2][I2S_BUF_FRAMES];
static int g_curbuf = 0;

/* --- Microphone RX state --- */
static pio_hw_t *g_mic_pio = pio0;
static int g_mic_sm = -1;
static uint g_mic_offset = 0;
static int g_mic_dma[2] = { -1, -1 };
static int g_mic_ok = 0;
static int g_mic_running = 0;
static uint32_t g_mic_rate = MIC_DEF_RATE;
static dma_channel_config g_mic_dmacfg[2];

static uint32_t g_mic_buf[2][MIC_BUF_FRAMES * 2] __attribute__((aligned(1024)));
static int64_t g_dc_l = 0;
static int64_t g_dc_r = 0;
static int32_t g_mic_peak = 0;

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

/* =========================================================================
 * INMP441 I2S MEMS Microphone RX (PIO0 SM1 + 2 chained ping-pong DMAs)
 * ========================================================================= */

static void
i2s_mic_apply_rate(uint32_t hz)
{
	uint64_t div256;
	uint16_t div_int;
	uint8_t div_frac;

	if(hz < I2S_MIN_RATE)
		hz = I2S_MIN_RATE;
	if(hz > I2S_MAX_RATE)
		hz = I2S_MAX_RATE;

	/* 128 PIO cycles per stereo frame (64 SCK cycles * 2 PIO cycles/SCK) */
	div256 = (I2S_SYS_HZ << 8) / ((uint64_t)hz * 128ULL);
	div_int = (uint16_t)(div256 >> 8);
	div_frac = (uint8_t)(div256 & 0xFF);
	if(div_int < 1){
		div_int = 1;
		div_frac = 0;
	}
	pio_sm_set_clkdiv_int_frac(g_mic_pio, (uint)g_mic_sm, div_int, div_frac);
	g_mic_rate = hz;
}

int
i2s_mic_init(unsigned long rate)
{
	pio_sm_config cfg;
	int i;

	if(g_mic_ok)
		return 0;

	if(rate == 0)
		rate = MIC_DEF_RATE;

	g_mic_pio = pio0;
	g_mic_sm = pio_claim_unused_sm(g_mic_pio, false);
	if(g_mic_sm < 0){
		printf("i2s_mic: no free PIO0 state machine\n");
		return -1;
	}
	if(!pio_can_add_program(g_mic_pio, &i2s_mic_pio_program)){
		printf("i2s_mic: cannot add PIO0 RX program\n");
		pio_sm_unclaim(g_mic_pio, (uint)g_mic_sm);
		g_mic_sm = -1;
		return -1;
	}
	g_mic_offset = pio_add_program(g_mic_pio, &i2s_mic_pio_program);

	g_mic_dma[0] = dma_claim_unused_channel(false);
	g_mic_dma[1] = dma_claim_unused_channel(false);
	if(g_mic_dma[0] < 0 || g_mic_dma[1] < 0){
		printf("i2s_mic: no free DMA channels\n");
		if(g_mic_dma[0] >= 0) dma_channel_unclaim((uint)g_mic_dma[0]);
		if(g_mic_dma[1] >= 0) dma_channel_unclaim((uint)g_mic_dma[1]);
		g_mic_dma[0] = g_mic_dma[1] = -1;
		pio_remove_program(g_mic_pio, &i2s_mic_pio_program, g_mic_offset);
		pio_sm_unclaim(g_mic_pio, (uint)g_mic_sm);
		g_mic_sm = -1;
		return -1;
	}

	pio_gpio_init(g_mic_pio, MIC_PIN_SCK);
	pio_gpio_init(g_mic_pio, MIC_PIN_WS);
	pio_gpio_init(g_mic_pio, MIC_PIN_SD);
	gpio_pull_down(MIC_PIN_SD);

	pio_sm_set_consecutive_pindirs(g_mic_pio, (uint)g_mic_sm, MIC_PIN_SCK, 2, true);
	pio_sm_set_consecutive_pindirs(g_mic_pio, (uint)g_mic_sm, MIC_PIN_SD, 1, false);

	cfg = pio_get_default_sm_config();
	sm_config_set_wrap(&cfg, g_mic_offset, g_mic_offset + 11);
	sm_config_set_in_pins(&cfg, MIC_PIN_SD);
	sm_config_set_sideset(&cfg, 2, false, false);
	sm_config_set_sideset_pins(&cfg, MIC_PIN_SCK);
	sm_config_set_in_shift(&cfg, false, true, 32);	/* shift left MSB-first, autopush 32 */
	sm_config_set_fifo_join(&cfg, PIO_FIFO_JOIN_RX);

	pio_sm_init(g_mic_pio, (uint)g_mic_sm, g_mic_offset, &cfg);
	i2s_mic_apply_rate((uint32_t)rate);

	for(i = 0; i < 2; i++){
		g_mic_dmacfg[i] = dma_channel_get_default_config((uint)g_mic_dma[i]);
		channel_config_set_transfer_data_size(&g_mic_dmacfg[i], DMA_SIZE_32);
		channel_config_set_read_increment(&g_mic_dmacfg[i], false);
		channel_config_set_write_increment(&g_mic_dmacfg[i], true);
		/* Hardware 1024-byte (2^10) write-address ring wrap: DMA can never escape g_mic_buf[i] */
		channel_config_set_ring(&g_mic_dmacfg[i], true, 10);
		channel_config_set_dreq(&g_mic_dmacfg[i], pio_get_dreq(g_mic_pio, (uint)g_mic_sm, false));
		channel_config_set_chain_to(&g_mic_dmacfg[i], (uint)g_mic_dma[i ^ 1]);
	}

	memset(g_mic_buf, 0, sizeof(g_mic_buf));
	g_mic_ok = 1;

	printf("i2s_mic: INMP441 ready on GP%d(SCK)/GP%d(WS)/GP%d(SD) @ %lu Hz (PIO0 SM%d DMA%d/%d)\n",
		MIC_PIN_SCK, MIC_PIN_WS, MIC_PIN_SD, (unsigned long)g_mic_rate,
		g_mic_sm, g_mic_dma[0], g_mic_dma[1]);
	return 0;
}

int
i2s_mic_ok(void)
{
	return g_mic_ok;
}

unsigned long
i2s_mic_rate(void)
{
	return (unsigned long)g_mic_rate;
}

int
i2s_mic_set_rate(unsigned long hz)
{
	if(!g_mic_ok)
		return -1;
	if(hz < I2S_MIN_RATE || hz > I2S_MAX_RATE)
		return -1;
	i2s_mic_apply_rate((uint32_t)hz);
	return 0;
}

void
i2s_mic_start(void)
{
	int i;

	if(!g_mic_ok || g_mic_running)
		return;

	pio_sm_set_enabled(g_mic_pio, (uint)g_mic_sm, false);
	pio_sm_clear_fifos(g_mic_pio, (uint)g_mic_sm);
	pio_sm_restart(g_mic_pio, (uint)g_mic_sm);
	pio_sm_exec(g_mic_pio, (uint)g_mic_sm, pio_encode_set(pio_x, 29));
	pio_sm_exec(g_mic_pio, (uint)g_mic_sm, pio_encode_jmp(g_mic_offset + 11));

	g_dc_l = 0;
	g_dc_r = 0;
	g_mic_peak = 0;

	/* Arm channel 1 (waiting for chain), then arm & trigger channel 0 */
	for(i = 0; i < 2; i++){
		channel_config_set_chain_to(&g_mic_dmacfg[i], (uint)g_mic_dma[i ^ 1]);
	}
	dma_channel_configure(
		(uint)g_mic_dma[1],
		&g_mic_dmacfg[1],
		g_mic_buf[1],
		&g_mic_pio->rxf[g_mic_sm],
		MIC_BUF_FRAMES * 2,
		false
	);
	dma_channel_configure(
		(uint)g_mic_dma[0],
		&g_mic_dmacfg[0],
		g_mic_buf[0],
		&g_mic_pio->rxf[g_mic_sm],
		MIC_BUF_FRAMES * 2,
		true
	);

	pio_sm_set_enabled(g_mic_pio, (uint)g_mic_sm, true);
	g_mic_running = 1;
}

void
i2s_mic_stop(void)
{
	int i;

	if(!g_mic_ok || !g_mic_running)
		return;

	pio_sm_set_enabled(g_mic_pio, (uint)g_mic_sm, false);

	/* Break ping-pong chain before aborting so channels cannot retrigger each other */
	for(i = 0; i < 2; i++){
		channel_config_set_chain_to(&g_mic_dmacfg[i], (uint)g_mic_dma[i]);
		dma_channel_set_config((uint)g_mic_dma[i], &g_mic_dmacfg[i], false);
	}
	dma_channel_abort((uint)g_mic_dma[0]);
	dma_channel_abort((uint)g_mic_dma[1]);
	pio_sm_clear_fifos(g_mic_pio, (uint)g_mic_sm);
	g_mic_running = 0;
}

void
i2s_mic_dma_rearm(int slot)
{
	/* Hardware 2048-byte ring + chained ping-pong auto-reloads write_addr & trans_count */
	(void)slot;
}

int
i2s_mic_dma_busy(int slot)
{
	if(!g_mic_ok || slot < 0 || slot > 1)
		return 0;
	return dma_channel_is_busy((uint)g_mic_dma[slot]) ? 1 : 0;
}

int
i2s_mic_peak(void)
{
	return (int)g_mic_peak;
}

static inline short
clamp16(int32_t v)
{
	if(v > 32767)
		return 32767;
	if(v < -32768)
		return -32768;
	return (short)v;
}

/*
 * Convert completed DMA buffer `slot` (MIC_BUF_FRAMES stereo 32-bit I2S words)
 * into 16-bit signed PCM samples in `out` (returns number of shorts written).
 *   chans:    1 = mono, 2 = stereo
 *   chanmode: 0 = auto (L+R), 1 = left, 2 = right
 *   gain:     multiplier (1..64; 16 = +24 dB from unity 24->16 shift)
 */
int
i2s_mic_extract(int slot, int chans, int chanmode, int gain, short *out, int maxshorts)
{
	const uint32_t *src;
	int i, nout = 0;
	int32_t peak = 0;

	if(!g_mic_ok || slot < 0 || slot > 1 || out == NULL)
		return 0;
	if(gain < 1) gain = 1;
	if(gain > 128) gain = 128;

	src = g_mic_buf[slot];
	for(i = 0; i < MIC_BUF_FRAMES; i++){
		int32_t l24 = ((int32_t)src[i * 2]) >> 8;
		int32_t r24 = ((int32_t)src[i * 2 + 1]) >> 8;
		int32_t dcl, dcr, dl, dr;

		/* Zero-deadband 1st-order DC blocker (~40 Hz high-pass @ 16 kHz) */
		dcl = (int32_t)(g_dc_l >> 6);
		dcr = (int32_t)(g_dc_r >> 6);
		g_dc_l += (int64_t)l24 - dcl;
		g_dc_r += (int64_t)r24 - dcr;
		dl = l24 - dcl;
		dr = r24 - dcr;

		if(chans == 2){
			if(nout + 2 > maxshorts)
				break;
			short sl = clamp16((dl * gain) >> 8);
			short sr = clamp16((dr * gain) >> 8);
			int32_t al = sl < 0 ? -sl : sl;
			int32_t ar = sr < 0 ? -sr : sr;
			if(al > peak) peak = al;
			if(ar > peak) peak = ar;
			out[nout++] = sl;
			out[nout++] = sr;
		}else{
			int32_t m24;
			short sm;
			int32_t am;

			if(nout + 1 > maxshorts)
				break;
			if(chanmode == 1)
				m24 = dl;
			else if(chanmode == 2)
				m24 = dr;
			else
				m24 = dl + dr;	/* auto: inactive slot is 0 via pull-down */

			sm = clamp16((m24 * gain) >> 8);
			am = sm < 0 ? -sm : sm;
			if(am > peak) peak = am;
			out[nout++] = sm;
		}
	}
	g_mic_peak = peak;
	return nout;
}

/*
 * 80x28 PIO0 + DMA VGA text console (640x480 @ 60Hz) for Pimoroni Pico VGA Demo Base.
 *
 * Pinout (Pico SDK boards/vgaboard.h):
 *   GP0..GP4   = Red [4:0]
 *   GP5        = SD_CLK (NEVER claimed by VGA PIO0!)
 *   GP6..GP10  = Green [4:0]
 *   GP11..GP15 = Blue [4:0]
 *   GP16       = HSYNC (active low)
 *   GP17       = VSYNC (active low)
 *
 * Architecture:
 *   - Uses PIO0 exclusively via pio_add_program() (32/32 instructions claimed
 *     so CYW43 Wi-Fi automatically claims PIO1 with zero overlap).
 *   - SM0 (HSYNC,  8 instrs): 25 MHz (clkdiv 5), 800 pixels/line (640+16+96+48).
 *   - SM1 (VSYNC, 14 instrs): 125 MHz, 525 lines/frame (480+11+2+32), firing
 *     PIO0 IRQ 2 (PIO0_IRQ_0) at line 480 (start of VBLANK) for 60 Hz frame lock.
 *   - SM2 (RGB,   10 instrs): 125 MHz, 5 cycles/pixel = 25 MHz, 1-bit pixel
 *     input (20 x 32-bit words = 80 bytes/scanline) driving all 15 VGA RGB
 *     pins (GP5 masked off via GPIO FUNCSEL and pindir mask 0xFFDF).
 *   - 80x28 text grid centered vertically inside 640x480 (16px top/bottom safe
 *     margin so bottom lines are never clipped by VGA monitor overscan).
 *   - Self-healing VSYNC frame-lock: PIO0_IRQ_0 resets DMA, SM2 FIFO, and line
 *     counter to 0 during every VBLANK so transient IRQ delays can never cause
 *     permanent vertical drift.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "pio.h"
#include "pio_instructions.h"
#include "dma.h"
#include "irq.h"
#include "clocks.h"
#include "hardware_regs/intctrl.h"
#include "font8x16.h"

#define VGA_PIO        pio0
#define VGA_COLS       80
#define VGA_ROWS       28
#define VGA_TOP_MARGIN 16u   /* 1 blank row top + 28 text rows + 1 blank row bottom = 480 */
#define VGA_HEIGHT     480u
#define VGA_LINE_U32   20u   /* 80 bytes = 640 pixels (1 bpp) */

#define VGA_PIN_HSYNC  16
#define VGA_PIN_VSYNC  17

/* All 15 RGB pins GP0..4, GP6..10, GP11..15 — bit 5 (GP5 = SD_CLK) excluded */
#define VGA_RGB_MASK   0xFFDFu

static uint8_t textbuf[VGA_ROWS][VGA_COLS];
static uint32_t linebuf[2][VGA_LINE_U32];

static volatile int cur_row = 0;
static volatile int cur_col = 0;
static volatile int g_vga_inited = 0;

/* ANSI CSI parser state */
static int esc_state = 0;
static int esc_p1 = 0, esc_p2 = 0, esc_has_p2 = 0;

/* DMA scanline ping-pong state (reset cleanly every VBLANK) */
static int g_dma_chan = -1;
static uint g_rgb_off = 22;
static volatile int g_ready_buf = 1;
static volatile uint32_t g_send_line = 1;
static volatile uint32_t g_render_line = 2;
static volatile uint32_t g_vga_frames = 0;

static void __attribute__((section(".time_critical.vga"), optimize("O2")))
render_scanline(uint32_t line, uint32_t *dst32)
{
	if(line < VGA_TOP_MARGIN || line >= (VGA_TOP_MARGIN + VGA_ROWS * 16u)){
		for(uint32_t i = 0; i < VGA_LINE_U32; i++)
			dst32[i] = 0u;
		return;
	}

	uint8_t *dst = (uint8_t *)dst32;
	uint32_t tline = line - VGA_TOP_MARGIN;
	uint32_t row = tline >> 4;
	uint32_t sub = tline & 15u;
	const uint8_t *trow = textbuf[row];
	int show_cur = ((int)row == cur_row && sub >= 12u);
	int ccol = cur_col;

	for(int col = 0; col < VGA_COLS; col++){
		uint8_t ch = trow[col];
		uint8_t bits;
		if(ch < 0x20 || ch > 0x7F)
			ch = ' ';
		bits = font8x16[ch - 0x20][sub];
		if(show_cur && col == ccol)
			bits ^= 0xFFu;
		dst[col] = bits;
	}
}

static void __attribute__((section(".time_critical.vga"), optimize("O2")))
vga_dma_irq_handler(void)
{
	uint32_t mask = 1u << (uint32_t)g_dma_chan;
	if((dma_hw->ints1 & mask) == 0)
		return;
	dma_hw->ints1 = mask;

	if(g_send_line >= VGA_HEIGHT)
		return;

	/* Kick the already-rendered buffer immediately so TX FIFO never underruns */
	int send_buf = g_ready_buf;
	dma_channel_set_read_addr(g_dma_chan, linebuf[send_buf], true);
	g_send_line++;

	int fill_buf = send_buf ^ 1;
	g_ready_buf = fill_buf;

	uint32_t line = g_render_line;
	if(line < VGA_HEIGHT){
		g_render_line = line + 1u;
		render_scanline(line, linebuf[fill_buf]);
	}
}

static void __attribute__((section(".time_critical.vga"), optimize("O2")))
vga_vsync_irq_handler(void)
{
	if((VGA_PIO->irq & (1u << 2)) == 0)
		return;
	VGA_PIO->irq = (1u << 2);
	g_vga_frames++;

	/* Self-healing VBLANK frame-lock: resync DMA + SM2 to line 0 every frame */
	dma_channel_set_irq1_enabled(g_dma_chan, false);
	if(dma_channel_is_busy(g_dma_chan))
		dma_channel_abort(g_dma_chan);
	dma_hw->ints1 = 1u << (uint32_t)g_dma_chan;

	pio_sm_set_enabled(VGA_PIO, 2, false);
	pio_sm_clear_fifos(VGA_PIO, 2);
	VGA_PIO->sm[2].shiftctrl &= ~PIO_SM0_SHIFTCTRL_AUTOPULL_BITS;
	pio_sm_exec(VGA_PIO, 2, pio_encode_mov(pio_pins, pio_null));
	pio_sm_exec(VGA_PIO, 2, pio_encode_out(pio_null, 32));
	VGA_PIO->sm[2].shiftctrl |= PIO_SM0_SHIFTCTRL_AUTOPULL_BITS;
	pio_sm_exec(VGA_PIO, 2, pio_encode_jmp(g_rgb_off));
	pio_sm_set_enabled(VGA_PIO, 2, true);

	render_scanline(0, linebuf[0]);
	render_scanline(1, linebuf[1]);
	g_ready_buf = 1;
	g_send_line = 1;
	g_render_line = 2;

	dma_channel_set_trans_count(g_dma_chan, VGA_LINE_U32, false);
	dma_channel_set_irq1_enabled(g_dma_chan, true);
	dma_channel_set_read_addr(g_dma_chan, linebuf[0], true);
}

static void
vga_clear(void)
{
	memset(textbuf, ' ', sizeof(textbuf));
	cur_row = 0;
	cur_col = 0;
}

static void
vga_scroll(void)
{
	memmove(textbuf[0], textbuf[1], (VGA_ROWS - 1) * VGA_COLS);
	memset(textbuf[VGA_ROWS - 1], ' ', VGA_COLS);
	cur_row = VGA_ROWS - 1;
}

static void
vga_newline(void)
{
	cur_col = 0;
	cur_row++;
	if(cur_row >= VGA_ROWS)
		vga_scroll();
}

static void
vga_putc_raw(uint8_t c)
{
	if(esc_state == 1){
		if(c == '['){
			esc_state = 2;
			esc_p1 = 0;
			esc_p2 = 0;
			esc_has_p2 = 0;
			return;
		}
		esc_state = 0;
	}else if(esc_state == 2){
		if(c >= '0' && c <= '9'){
			if(!esc_has_p2)
				esc_p1 = esc_p1 * 10 + (c - '0');
			else
				esc_p2 = esc_p2 * 10 + (c - '0');
			return;
		}
		if(c == ';'){
			esc_has_p2 = 1;
			return;
		}
		esc_state = 0;
		if(c == 'J' && esc_p1 == 2){
			vga_clear();
		}else if(c == 'H' || c == 'f'){
			int r = (esc_p1 > 0) ? (esc_p1 - 1) : 0;
			int col = (esc_p2 > 0) ? (esc_p2 - 1) : 0;
			if(r >= VGA_ROWS) r = VGA_ROWS - 1;
			if(col >= VGA_COLS) col = VGA_COLS - 1;
			cur_row = r;
			cur_col = col;
		}else if(c == 'K'){
			for(int i = cur_col; i < VGA_COLS; i++)
				textbuf[cur_row][i] = ' ';
		}
		return;
	}

	switch(c){
	case 0x1B:
		esc_state = 1;
		return;
	case '\r':
		cur_col = 0;
		return;
	case '\n':
		vga_newline();
		return;
	case '\b':
	case 0x7F:
		if(cur_col > 0){
			cur_col--;
			textbuf[cur_row][cur_col] = ' ';
		}
		return;
	case '\t':
		cur_col = (cur_col + 8) & ~7;
		if(cur_col >= VGA_COLS)
			vga_newline();
		return;
	case '\f':
		vga_clear();
		return;
	default:
		if(c < 0x20)
			return;
		if(cur_col >= VGA_COLS)
			vga_newline();
		textbuf[cur_row][cur_col++] = c;
		if(cur_col >= VGA_COLS)
			vga_newline();
		return;
	}
}

void
vga_puts(char *s, int n)
{
	if(!g_vga_inited || s == NULL || n <= 0)
		return;
	for(int i = 0; i < n; i++)
		vga_putc_raw((uint8_t)s[i]);
}

static void
pio_sm_preload_isr(PIO pio, uint sm, uint32_t val)
{
	pio_sm_put(pio, sm, val);
	pio_sm_exec(pio, sm, pio_encode_pull(false, false));
	pio_sm_exec(pio, sm, pio_encode_mov(pio_isr, pio_osr));
}

void
vga_init(void)
{
	if(g_vga_inited)
		return;

	vga_clear();

	/* Configure VGA RGB pins (skipping GP5 = SD_CLK!) + HSYNC/VSYNC for PIO0 */
	for(uint pin = 0; pin < 16; pin++){
		if(VGA_RGB_MASK & (1u << pin)){
			pio_gpio_init(VGA_PIO, pin);
			gpio_set_drive_strength(pin, GPIO_DRIVE_STRENGTH_4MA);
			gpio_set_slew_rate(pin, GPIO_SLEW_RATE_FAST);
		}
	}
	pio_gpio_init(VGA_PIO, VGA_PIN_HSYNC);
	pio_gpio_init(VGA_PIO, VGA_PIN_VSYNC);
	gpio_set_slew_rate(VGA_PIN_HSYNC, GPIO_SLEW_RATE_FAST);
	gpio_set_slew_rate(VGA_PIN_VSYNC, GPIO_SLEW_RATE_FAST);

	/* Claim SM0 (HSYNC), SM1 (VSYNC), SM2 (RGB) on PIO0 */
	pio_sm_claim(VGA_PIO, 0);
	pio_sm_claim(VGA_PIO, 1);
	pio_sm_claim(VGA_PIO, 2);

	/* ---------------- SM0: HSYNC (8 instructions @ 0..7) ---------------- */
	static uint16_t hsync_insns[8];
	static pio_program_t hsync_prog = { .instructions = hsync_insns, .length = 8, .origin = 0 };
	hsync_insns[0] = (uint16_t)pio_encode_irq_set(false, 1);                          /* start of line */
	hsync_insns[1] = (uint16_t)pio_encode_mov(pio_x, pio_isr);                        /* x = 653 */
	hsync_insns[2] = (uint16_t)pio_encode_jmp_x_dec(2);                               /* 654 cycles -> 656 total active+FP */
	hsync_insns[3] = (uint16_t)(pio_encode_set(pio_pins, 0) | pio_encode_delay(31));  /* 32 HSYNC low */
	hsync_insns[4] = (uint16_t)(pio_encode_nop()            | pio_encode_delay(31));  /* 32 HSYNC low */
	hsync_insns[5] = (uint16_t)(pio_encode_nop()            | pio_encode_delay(31));  /* 32 HSYNC low = 96 */
	hsync_insns[6] = (uint16_t)(pio_encode_set(pio_pins, 1) | pio_encode_delay(23));  /* 24 BP high */
	hsync_insns[7] = (uint16_t)(pio_encode_nop()            | pio_encode_delay(23));  /* 24 BP high = 48 */
	uint off0 = pio_add_program(VGA_PIO, &hsync_prog);

	pio_sm_config c0 = pio_get_default_sm_config();
	sm_config_set_set_pins(&c0, VGA_PIN_HSYNC, 1);
	sm_config_set_wrap(&c0, off0, off0 + 7);
	/* 125 MHz / 5 = 25.000 MHz pixel clock (integer divider, no float!) */
	uint32_t sys_hz = clock_get_hz(clk_sys);
	uint16_t div_int = (uint16_t)(sys_hz / 25000000u);
	uint8_t  div_frac = (uint8_t)(((sys_hz % 25000000u) * 256u) / 25000000u);
	if(div_int < 1)
		div_int = 1;
	sm_config_set_clkdiv_int_frac(&c0, div_int, div_frac);
	pio_sm_init(VGA_PIO, 0, off0, &c0);
	pio_sm_set_consecutive_pindirs(VGA_PIO, 0, VGA_PIN_HSYNC, 1, true);
	pio_sm_exec(VGA_PIO, 0, pio_encode_set(pio_pins, 1));
	pio_sm_preload_isr(VGA_PIO, 0, 653u);

	/* ---------------- SM1: VSYNC (14 instructions @ 8..21) -------------- */
	/* 480 active + 11 FP (irq 2 at line 480) + 2 VSYNC low + 32 BP = 525 lines */
	static uint16_t vsync_insns[14];
	static pio_program_t vsync_prog = { .instructions = vsync_insns, .length = 14, .origin = 8 };
	vsync_insns[0]  = (uint16_t)(pio_encode_mov(pio_x, pio_isr)           | pio_encode_sideset(1, 1));
	vsync_insns[1]  = (uint16_t)(pio_encode_wait_irq(true, false, 1)      | pio_encode_sideset(1, 1));
	vsync_insns[2]  = (uint16_t)(pio_encode_irq_set(false, 0)             | pio_encode_sideset(1, 1));
	vsync_insns[3]  = (uint16_t)(pio_encode_jmp_x_dec(1)                  | pio_encode_sideset(1, 1));
	vsync_insns[4]  = (uint16_t)(pio_encode_wait_irq(true, false, 1)      | pio_encode_sideset(1, 1)); /* line 480 (FP 0) */
	vsync_insns[5]  = (uint16_t)(pio_encode_irq_set(false, 2)             | pio_encode_sideset(1, 1)); /* VBLANK IRQ to CPU */
	vsync_insns[6]  = (uint16_t)(pio_encode_set(pio_x, 9)                 | pio_encode_sideset(1, 1)); /* FP 1..9 + wait line 490 */
	vsync_insns[7]  = (uint16_t)(pio_encode_wait_irq(true, false, 1)      | pio_encode_sideset(1, 1));
	vsync_insns[8]  = (uint16_t)(pio_encode_jmp_x_dec(7)                  | pio_encode_sideset(1, 1));
	vsync_insns[9]  = (uint16_t)(pio_encode_wait_irq(true, false, 1)      | pio_encode_sideset(1, 0)); /* VSYNC low line 490 */
	vsync_insns[10] = (uint16_t)(pio_encode_wait_irq(true, false, 1)      | pio_encode_sideset(1, 0)); /* VSYNC low line 491 */
	vsync_insns[11] = (uint16_t)(pio_encode_set(pio_x, 31)                | pio_encode_sideset(1, 1)); /* BP lines 492..524 */
	vsync_insns[12] = (uint16_t)(pio_encode_wait_irq(true, false, 1)      | pio_encode_sideset(1, 1));
	vsync_insns[13] = (uint16_t)(pio_encode_jmp_x_dec(12)                 | pio_encode_sideset(1, 1));
	uint off1 = pio_add_program(VGA_PIO, &vsync_prog);

	pio_sm_config c1 = pio_get_default_sm_config();
	sm_config_set_sideset(&c1, 1, false, false);
	sm_config_set_sideset_pins(&c1, VGA_PIN_VSYNC);
	sm_config_set_wrap(&c1, off1, off1 + 13);
	sm_config_set_clkdiv_int_frac(&c1, 1, 0);
	pio_sm_init(VGA_PIO, 1, off1, &c1);
	pio_sm_set_consecutive_pindirs(VGA_PIO, 1, VGA_PIN_VSYNC, 1, true);
	pio_sm_preload_isr(VGA_PIO, 1, 479u);

	/* ---------------- SM2: RGB (10 instructions @ 22..31) --------------- */
	/* Uses all 32 PIO0 instruction slots (8 + 14 + 10 = 32) so CYW43 uses PIO1. */
	static uint16_t rgb_insns[10];
	static pio_program_t rgb_prog = { .instructions = rgb_insns, .length = 10, .origin = 22 };
	rgb_insns[0] = (uint16_t)pio_encode_wait_irq(true, false, 0);                     /* wait for active line */
	rgb_insns[1] = (uint16_t)pio_encode_mov(pio_y, pio_isr);                          /* y = 639 */
	rgb_insns[2] = (uint16_t)pio_encode_out(pio_x, 1);                                /* 1 cyc: pull 1 bit */
	rgb_insns[3] = (uint16_t)pio_encode_jmp_not_x(7);                                 /* 1 cyc: branch if 0 */
	rgb_insns[4] = (uint16_t)pio_encode_mov_not(pio_pins, pio_null);                  /* 1 cyc: white */
	rgb_insns[5] = (uint16_t)(pio_encode_jmp_y_dec(2) | pio_encode_delay(1));         /* 2 cyc -> 5 total */
	rgb_insns[6] = (uint16_t)pio_encode_jmp(9);                                       /* pixel 639 white -> blank */
	rgb_insns[7] = (uint16_t)pio_encode_mov(pio_pins, pio_null);                      /* 1 cyc: black */
	rgb_insns[8] = (uint16_t)(pio_encode_jmp_y_dec(2) | pio_encode_delay(1));         /* 2 cyc -> 5 total */
	rgb_insns[9] = (uint16_t)pio_encode_mov(pio_pins, pio_null);                      /* blank after active */
	uint off2 = pio_add_program(VGA_PIO, &rgb_prog);
	g_rgb_off = off2;

	pio_sm_config c2 = pio_get_default_sm_config();
	sm_config_set_out_pins(&c2, 0, 16);
	/* Keep autopull OFF while preloading ISR, then empty OSR and enable autopull */
	sm_config_set_out_shift(&c2, false, false, 32);
	sm_config_set_fifo_join(&c2, PIO_FIFO_JOIN_TX);
	sm_config_set_wrap(&c2, off2, off2 + 9);
	sm_config_set_clkdiv_int_frac(&c2, 1, 0);
	pio_sm_init(VGA_PIO, 2, off2, &c2);
	/* Only enable pindirs on VGA RGB pins (mask 0xFFDF skips GP5 = SD_CLK!) */
	pio_sm_set_pindirs_with_mask(VGA_PIO, 2, VGA_RGB_MASK, VGA_RGB_MASK);
	pio_sm_exec(VGA_PIO, 2, pio_encode_mov(pio_pins, pio_null));
	pio_sm_preload_isr(VGA_PIO, 2, 639u);
	/* Flush OSR so shift count = 32, then enable autopull for DMA pixel words */
	pio_sm_exec(VGA_PIO, 2, pio_encode_out(pio_null, 32));
	VGA_PIO->sm[2].shiftctrl |= PIO_SM0_SHIFTCTRL_AUTOPULL_BITS;

	/* Pre-render lines 0 and 1 */
	render_scanline(0, linebuf[0]);
	render_scanline(1, linebuf[1]);
	g_ready_buf = 1;
	g_send_line = 1;
	g_render_line = 2;

	/* Configure DMA channel -> PIO0 SM2 TX FIFO with hardware byte-swap */
	g_dma_chan = dma_claim_unused_channel(true);
	dma_channel_config dcfg = dma_channel_get_default_config(g_dma_chan);
	channel_config_set_transfer_data_size(&dcfg, DMA_SIZE_32);
	channel_config_set_read_increment(&dcfg, true);
	channel_config_set_write_increment(&dcfg, false);
	channel_config_set_bswap(&dcfg, true);
	channel_config_set_dreq(&dcfg, pio_get_dreq(VGA_PIO, 2, true));

	dma_channel_configure(
		g_dma_chan,
		&dcfg,
		&VGA_PIO->txf[2],
		linebuf[0],
		VGA_LINE_U32,
		false
	);

	dma_channel_set_irq1_enabled(g_dma_chan, true);
	irq_set_exclusive_handler(DMA_IRQ_1, vga_dma_irq_handler);
	irq_set_enabled(DMA_IRQ_1, true);

	/* Enable PIO0_IRQ_0 on PIO IRQ flag 2 (VBLANK frame-lock) */
	pio_set_irq0_source_enabled(VGA_PIO, pis_interrupt2, true);
	irq_set_exclusive_handler(PIO0_IRQ_0, vga_vsync_irq_handler);
	irq_set_enabled(PIO0_IRQ_0, true);

	/* Start DMA (fills 8-word TX FIFO for line 0), then enable SM2, SM1, and SM0 */
	dma_channel_start(g_dma_chan);
	pio_sm_set_enabled(VGA_PIO, 2, true);
	pio_sm_set_enabled(VGA_PIO, 1, true);
	pio_sm_set_enabled(VGA_PIO, 0, true);

	g_vga_inited = 1;
}

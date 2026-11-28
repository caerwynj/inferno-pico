/*
 * RP2040 PIO0 SPI driver and extent allocator for the ClockworkPi PicoCalc
 * external 8 MB SPI PSRAM (ESP-PSRAM64H / APS6404L).
 *
 * PicoCalc v2.0 PSRAM pinout:
 *   GP20 = CS   (active low)
 *   GP21 = SCK  (PIO0 sideset)
 *   GP2  = SIO0 / MOSI (PIO0 out)
 *   GP3  = SIO1 / MISO (PIO0 in)
 *   GP4  = SIO2 (/WP, held HIGH in 1-bit SPI mode)
 *   GP5  = SIO3 (/HOLD, held HIGH in 1-bit SPI mode)
 *
 * CYW43439 Wi-Fi uses PIO1, SPI0 is microSD (GP16-19), SPI1 is LCD (GP10-15),
 * leaving PIO0 free for fast SPI access to the 8 MB PSRAM.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "pio.h"
#include "timer.h"
#include "sync.h"

#define PSRAM_VBASE	0x30000000UL
#define PSRAM_SIZE	(8UL * 1024 * 1024)

#define PSRAM_PIN_MOSI	2
#define PSRAM_PIN_MISO	3
#define PSRAM_PIN_SIO2	4
#define PSRAM_PIN_SIO3	5
#define PSRAM_PIN_CS	20
#define PSRAM_PIN_SCK	21

/* APS6404L / ESP-PSRAM64H SPI commands */
#define CMD_RESET_EN	0x66
#define CMD_RESET	0x99
#define CMD_READ_ID	0x9F
#define CMD_READ	0x03
#define CMD_FAST_READ	0x0B
#define CMD_WRITE	0x02

/*
 * Keep every CS-low transaction short to satisfy tCEM <= 8 us and never
 * cross a 1024-byte page boundary.
 * At clkdiv=2 (62.5 MHz PIO / 4 cycles per bit = 15.625 MHz SPI):
 *   1 byte = 512 ns; 4 cmd + 1 dummy + 16 data = 21 bytes = ~10.7 us (fine at room temp).
 * At clkdiv=1 (125 MHz PIO / 4 cycles per bit = 31.25 MHz SPI):
 *   1 byte = 256 ns; 4 cmd + 1 dummy + 24 data = 29 bytes = 7.42 us < 8 us.
 */
#define PSRAM_CLKDIV_INT	2
#define PSRAM_MAX_BURST		16
#define PSRAM_PAGE_SIZE		1024

extern int printf(const char *, ...);
extern int splhi(void);
extern void splx(int);

/*
 * 2-instruction PIO SPI Mode 0 (CPOL=0, CPHA=0) program:
 *   .side_set 1
 *   .wrap_target
 *     out pins, 1  side 0 [1]   ; 0x6101: drive MOSI, SCK low (2 PIO cycles)
 *     in  pins, 1  side 1 [1]   ; 0x5101: sample MISO, SCK high (2 PIO cycles)
 *   .wrap
 *
 * With autopull/autopush at 8 bits (shift left, MSB first), `out` stalls with
 * SCK=0 whenever TX FIFO is empty.
 */
static const uint16_t psram_spi_insns[] = {
	0x6101,
	0x5101,
};

static const pio_program_t psram_spi_program = {
	.instructions = psram_spi_insns,
	.length = 2,
	.origin = -1,
};

static pio_hw_t *g_pio = pio0;
static int g_sm = -1;
static int g_ok = 0;
static spin_lock_t *g_psram_lock = NULL;

static inline uint32_t
psram_lock(void)
{
	return spin_lock_blocking(g_psram_lock);
}

static inline void
psram_unlock(uint32_t irq)
{
	spin_unlock(g_psram_lock, irq);
}

static inline void
psram_cs_low(void)
{
	gpio_put(PSRAM_PIN_CS, 0);
}

static inline void
psram_cs_high(void)
{
	gpio_put(PSRAM_PIN_CS, 1);
}

/*
 * Full-duplex PIO0 SPI transfer.
 * Keeps up to 4 bytes in flight in the PIO FIFOs for zero-gap clocking.
 */
static void
pio_spi_xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
	pio_hw_t *pio = g_pio;
	uint sm = (uint)g_sm;
	size_t tx_rem = len;
	size_t rx_rem = len;

	while(tx_rem > 0 || rx_rem > 0){
		if(tx_rem > 0 && !pio_sm_is_tx_fifo_full(pio, sm)){
			uint8_t b = tx ? *tx++ : 0x00;
			pio->txf[sm] = (uint32_t)b << 24;
			tx_rem--;
		}
		if(rx_rem > 0 && !pio_sm_is_rx_fifo_empty(pio, sm)){
			uint8_t b = (uint8_t)pio->rxf[sm];
			if(rx)
				*rx++ = b;
			rx_rem--;
		}
	}
}

static void
psram_cmd1(uint8_t cmd)
{
	uint32_t s = psram_lock();
	psram_cs_low();
	pio_spi_xfer(&cmd, NULL, 1);
	psram_cs_high();
	psram_unlock(s);
}

static void
psram_read_id(uint8_t id[8])
{
	uint8_t hdr[4] = { CMD_READ_ID, 0, 0, 0 };
	uint32_t s = psram_lock();
	psram_cs_low();
	pio_spi_xfer(hdr, NULL, 4);
	pio_spi_xfer(NULL, id, 8);
	psram_cs_high();
	psram_unlock(s);
}

static inline uint32_t
psram_phys(unsigned long addr)
{
	if(addr >= PSRAM_VBASE)
		addr -= PSRAM_VBASE;
	return (uint32_t)(addr & (PSRAM_SIZE - 1));
}

void
psram_read(unsigned long addr, void *buf, unsigned long len)
{
	uint8_t *dst = (uint8_t*)buf;
	uint32_t off = psram_phys(addr);
	uint8_t hdr[5];

	if(!g_ok || len == 0)
		return;

	while(len > 0){
		uint32_t page_rem = PSRAM_PAGE_SIZE - (off & (PSRAM_PAGE_SIZE - 1));
		uint32_t chunk = (len < PSRAM_MAX_BURST) ? (uint32_t)len : PSRAM_MAX_BURST;
		uint32_t s;

		if(chunk > page_rem)
			chunk = page_rem;

		hdr[0] = CMD_FAST_READ;
		hdr[1] = (uint8_t)(off >> 16);
		hdr[2] = (uint8_t)(off >> 8);
		hdr[3] = (uint8_t)(off);
		hdr[4] = 0x00;	/* 8 dummy clocks */

		s = psram_lock();
		psram_cs_low();
		pio_spi_xfer(hdr, NULL, 5);
		pio_spi_xfer(NULL, dst, chunk);
		psram_cs_high();
		psram_unlock(s);

		off += chunk;
		dst += chunk;
		len -= chunk;
	}
}

void
psram_write(unsigned long addr, const void *buf, unsigned long len)
{
	const uint8_t *src = (const uint8_t*)buf;
	uint32_t off = psram_phys(addr);
	uint8_t hdr[4];

	if(!g_ok || len == 0)
		return;

	while(len > 0){
		uint32_t page_rem = PSRAM_PAGE_SIZE - (off & (PSRAM_PAGE_SIZE - 1));
		uint32_t chunk = (len < PSRAM_MAX_BURST) ? (uint32_t)len : PSRAM_MAX_BURST;
		uint32_t s;

		if(chunk > page_rem)
			chunk = page_rem;

		hdr[0] = CMD_WRITE;
		hdr[1] = (uint8_t)(off >> 16);
		hdr[2] = (uint8_t)(off >> 8);
		hdr[3] = (uint8_t)(off);

		s = psram_lock();
		psram_cs_low();
		pio_spi_xfer(hdr, NULL, 4);
		pio_spi_xfer(src, NULL, chunk);
		psram_cs_high();
		psram_unlock(s);

		off += chunk;
		src += chunk;
		len -= chunk;
	}
}

void
psram_memset(unsigned long addr, unsigned char val, unsigned long len)
{
	uint8_t buf[64];

	if(!g_ok || len == 0)
		return;
	memset(buf, val, sizeof(buf));
	while(len > 0){
		unsigned long chunk = (len < sizeof(buf)) ? len : sizeof(buf);
		psram_write(addr, buf, chunk);
		addr += chunk;
		len -= chunk;
	}
}

void
psram_memset32(unsigned long addr, unsigned long val, unsigned long nwords)
{
	uint32_t buf[16];
	int i;

	if(!g_ok || nwords == 0)
		return;
	for(i = 0; i < 16; i++)
		buf[i] = (uint32_t)val;
	while(nwords > 0){
		unsigned long chunk = (nwords < 16) ? nwords : 16;
		psram_write(addr, buf, chunk * 4);
		addr += chunk * 4;
		nwords -= chunk;
	}
}

void
psram_memmove(unsigned long dst, unsigned long src, unsigned long len)
{
	uint8_t buf[64];

	if(!g_ok || len == 0 || dst == src)
		return;

	if(dst < src || dst >= src + len){
		while(len > 0){
			unsigned long chunk = (len < sizeof(buf)) ? len : sizeof(buf);
			psram_read(src, buf, chunk);
			psram_write(dst, buf, chunk);
			src += chunk;
			dst += chunk;
			len -= chunk;
		}
	}else{
		src += len;
		dst += len;
		while(len > 0){
			unsigned long chunk = (len < sizeof(buf)) ? len : sizeof(buf);
			src -= chunk;
			dst -= chunk;
			psram_read(src, buf, chunk);
			psram_write(dst, buf, chunk);
			len -= chunk;
		}
	}
}

/*
 * Compact SRAM-resident extent allocator for the 8 MB PSRAM image pool.
 * Keeps all metadata in ~1.5 KB of internal SRAM so alloc/free never need
 * SPI traffic and never dereference PSRAM pointers.
 */
#define PSRAM_MAX_EXTENTS	128

typedef struct {
	uint32_t	off;
	uint32_t	size;
	uint8_t		used;
} PsramExtent;

static PsramExtent g_ext[PSRAM_MAX_EXTENTS];
static int g_next = 0;

static void
psram_alloc_init(void)
{
	g_ext[0].off = 0;
	g_ext[0].size = PSRAM_SIZE;
	g_ext[0].used = 0;
	g_next = 1;
}

void*
psram_alloc(unsigned long size)
{
	int i, best;
	uint32_t want, s;

	if(!g_ok)
		return NULL;
	if(size == 0)
		size = 8;
	want = (uint32_t)((size + 7UL) & ~7UL);

	s = psram_lock();
	best = -1;
	for(i = 0; i < g_next; i++){
		if(!g_ext[i].used && g_ext[i].size >= want){
			if(best < 0 || g_ext[i].size < g_ext[best].size)
				best = i;
		}
	}
	if(best < 0){
		psram_unlock(s);
		return NULL;
	}

	if(g_ext[best].size > want && g_next < PSRAM_MAX_EXTENTS){
		memmove(&g_ext[best + 2], &g_ext[best + 1],
			(size_t)(g_next - best - 1) * sizeof(PsramExtent));
		g_ext[best + 1].off = g_ext[best].off + want;
		g_ext[best + 1].size = g_ext[best].size - want;
		g_ext[best + 1].used = 0;
		g_ext[best].size = want;
		g_next++;
	}
	g_ext[best].used = 1;
	want = g_ext[best].off;
	psram_unlock(s);

	return (void*)(PSRAM_VBASE + want);
}

void
psram_free(void *ptr)
{
	uint32_t off, s;
	int i;

	if(!g_ok || ptr == NULL)
		return;
	if((unsigned long)ptr < PSRAM_VBASE || (unsigned long)ptr >= PSRAM_VBASE + PSRAM_SIZE)
		return;
	off = (uint32_t)((unsigned long)ptr - PSRAM_VBASE);

	s = psram_lock();
	for(i = 0; i < g_next; i++){
		if(g_ext[i].off == off && g_ext[i].used){
			g_ext[i].used = 0;
			/* Coalesce with next free extent */
			if(i + 1 < g_next && !g_ext[i + 1].used){
				g_ext[i].size += g_ext[i + 1].size;
				memmove(&g_ext[i + 1], &g_ext[i + 2],
					(size_t)(g_next - i - 2) * sizeof(PsramExtent));
				g_next--;
			}
			/* Coalesce with previous free extent */
			if(i > 0 && !g_ext[i - 1].used){
				g_ext[i - 1].size += g_ext[i].size;
				memmove(&g_ext[i], &g_ext[i + 1],
					(size_t)(g_next - i - 1) * sizeof(PsramExtent));
				g_next--;
			}
			break;
		}
	}
	psram_unlock(s);
}

unsigned long
psram_msize(void *ptr)
{
	uint32_t off, s;
	unsigned long sz = 0;
	int i;

	if(!g_ok || ptr == NULL)
		return 0;
	if((unsigned long)ptr < PSRAM_VBASE || (unsigned long)ptr >= PSRAM_VBASE + PSRAM_SIZE)
		return 0;
	off = (uint32_t)((unsigned long)ptr - PSRAM_VBASE);

	s = psram_lock();
	for(i = 0; i < g_next; i++){
		if(g_ext[i].off == off && g_ext[i].used){
			sz = g_ext[i].size;
			break;
		}
	}
	psram_unlock(s);
	return sz;
}

unsigned long
psram_maxfree(void)
{
	unsigned long maxsz = 0;
	uint32_t s;
	int i;

	if(!g_ok)
		return 0;
	s = psram_lock();
	for(i = 0; i < g_next; i++){
		if(!g_ext[i].used && g_ext[i].size > maxsz)
			maxsz = g_ext[i].size;
	}
	psram_unlock(s);
	return maxsz;
}

int
psram_ok(void)
{
	return g_ok;
}

static int
psram_selftest(void)
{
	static const uint32_t test_addrs[] = {
		0x000000,
		0x0003F0,	/* straddles 1 KB page boundary */
		0x3FFFF0,	/* straddles 4 MB midpoint */
		0x7FFFC0,	/* near top of 8 MB */
	};
	uint8_t wbuf[64], rbuf[64];
	int t, i;

	for(t = 0; t < (int)(sizeof(test_addrs)/sizeof(test_addrs[0])); t++){
		uint32_t a = test_addrs[t];
		for(i = 0; i < 64; i++)
			wbuf[i] = (uint8_t)((a ^ (uint32_t)(i * 37 + 0xA5)) & 0xFF);
		psram_write(a, wbuf, 64);
		memset(rbuf, 0, 64);
		psram_read(a, rbuf, 64);
		if(memcmp(wbuf, rbuf, 64) != 0){
			printf("psram: selftest FAILED at 0x%06lx (wrote %02x %02x, read %02x %02x)\n",
				(unsigned long)a, wbuf[0], wbuf[1], rbuf[0], rbuf[1]);
			return -1;
		}
	}
	return 0;
}

int
psram_init(void)
{
	uint offset;
	pio_sm_config cfg;
	uint8_t id[8];

	if(g_ok)
		return 0;

	g_psram_lock = spin_lock_init(PICO_SPINLOCK_ID_OS2);

	/* Hold SIO2 (/WP) and SIO3 (/HOLD) HIGH in 1-bit SPI mode */
	gpio_init(PSRAM_PIN_SIO2);
	gpio_set_dir(PSRAM_PIN_SIO2, GPIO_OUT);
	gpio_put(PSRAM_PIN_SIO2, 1);

	gpio_init(PSRAM_PIN_SIO3);
	gpio_set_dir(PSRAM_PIN_SIO3, GPIO_OUT);
	gpio_put(PSRAM_PIN_SIO3, 1);

	/* Chip select HIGH (deselected) */
	gpio_init(PSRAM_PIN_CS);
	gpio_set_dir(PSRAM_PIN_CS, GPIO_OUT);
	gpio_put(PSRAM_PIN_CS, 1);

	/* Claim PIO0 state machine */
	g_pio = pio0;
	g_sm = pio_claim_unused_sm(g_pio, false);
	if(g_sm < 0){
		printf("psram: no free PIO0 state machine\n");
		return -1;
	}
	if(!pio_can_add_program(g_pio, &psram_spi_program)){
		printf("psram: cannot add PIO0 program\n");
		return -1;
	}
	offset = pio_add_program(g_pio, &psram_spi_program);

	/* Configure PIO0 pins: MOSI=GP2, MISO=GP3, SCK=GP21 */
	pio_gpio_init(g_pio, PSRAM_PIN_MOSI);
	pio_gpio_init(g_pio, PSRAM_PIN_MISO);
	pio_gpio_init(g_pio, PSRAM_PIN_SCK);
	gpio_pull_up(PSRAM_PIN_MISO);

	pio_sm_set_consecutive_pindirs(g_pio, (uint)g_sm, PSRAM_PIN_MOSI, 1, true);
	pio_sm_set_consecutive_pindirs(g_pio, (uint)g_sm, PSRAM_PIN_MISO, 1, false);
	pio_sm_set_consecutive_pindirs(g_pio, (uint)g_sm, PSRAM_PIN_SCK, 1, true);

	/* Bypass input synchronizer on MISO for lower latency */
	hw_set_bits(&g_pio->input_sync_bypass, 1u << PSRAM_PIN_MISO);

	cfg = pio_get_default_sm_config();
	sm_config_set_wrap(&cfg, offset, offset + 1);
	sm_config_set_out_pins(&cfg, PSRAM_PIN_MOSI, 1);
	sm_config_set_in_pins(&cfg, PSRAM_PIN_MISO);
	sm_config_set_sideset(&cfg, 1, false, false);
	sm_config_set_sideset_pins(&cfg, PSRAM_PIN_SCK);
	sm_config_set_out_shift(&cfg, false, true, 8);
	sm_config_set_in_shift(&cfg, false, true, 8);
	sm_config_set_clkdiv_int_frac(&cfg, PSRAM_CLKDIV_INT, 0);

	pio_sm_init(g_pio, (uint)g_sm, offset, &cfg);
	pio_sm_set_enabled(g_pio, (uint)g_sm, true);

	/* Reset PSRAM (ESP-PSRAM64H / APS6404L) */
	busy_wait_us(200);
	psram_cmd1(CMD_RESET_EN);
	psram_cmd1(CMD_RESET);
	busy_wait_us(100);

	memset(id, 0, sizeof(id));
	psram_read_id(id);
	printf("psram: JEDEC ID %02x %02x %02x %02x %02x %02x %02x %02x\n",
		id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]);

	if(id[0] != 0x0D || id[1] != 0x5D){
		printf("psram: unexpected ID (expected 0d 5d), testing R/W anyway\n");
	}

	g_ok = 1;
	if(psram_selftest() < 0){
		g_ok = 0;
		return -1;
	}

	psram_alloc_init();
	printf("psram: 8 MB SPI PSRAM ready at vbase 0x%08lx (PIO0 @ %u kHz)\n",
		(unsigned long)PSRAM_VBASE,
		(unsigned)(125000u / (4u * PSRAM_CLKDIV_INT)));
	return 0;
}

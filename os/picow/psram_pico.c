/*
 * RP2040 hardware SPI1 driver and extent allocator for external 8 MB SPI PSRAM
 * (APS6404L / ESP-PSRAM64H / LY68L6400) on the breadboard Pico W.
 *
 * Breadboard PSRAM pinout (GP10-GP15):
 *   GP10 = CLK  (SPI1 SCK)
 *   GP11 = SI   (SPI1 TX / MOSI / SIO0)
 *   GP12 = SO   (SPI1 RX / MISO / SIO1)
 *   GP13 = CS   (active low GPIO)
 *   GP14 = SIO2 (/WP, held HIGH in 1-bit SPI mode)
 *   GP15 = SIO3 (/HOLD, held HIGH in 1-bit SPI mode)
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "pico.h"
#include "gpio.h"
#include "spi.h"
#include "timer.h"
#include "sync.h"

#define PSRAM_VBASE	0x30000000UL
#define PSRAM_SIZE	(8UL * 1024 * 1024)
#define PSRAM_POOL_OFF	0x000000UL
#define PSRAM_POOL_SIZE	(4UL * 1024 * 1024)
#define PSRAM_RAW_OFF	0x700000UL
#define PSRAM_RAW_SIZE	(1UL * 1024 * 1024)

#define PSRAM_SPI_PORT	spi1
#define PSRAM_PIN_SCK	10
#define PSRAM_PIN_MOSI	11	/* SI  / SIO0 */
#define PSRAM_PIN_MISO	12	/* SO  / SIO1 */
#define PSRAM_PIN_CS	13	/* /CE / CS   */
#define PSRAM_PIN_SIO2	14	/* SIO2 / /WP   */
#define PSRAM_PIN_SIO3	15	/* SIO3 / /HOLD */

/* APS6404L / ESP-PSRAM64H SPI commands */
#define CMD_RESET_EN	0x66
#define CMD_RESET	0x99
#define CMD_READ_ID	0x9F
#define CMD_READ	0x03
#define CMD_FAST_READ	0x0B
#define CMD_WRITE	0x02

#define PSRAM_INIT_BAUD	4000000u
#define PSRAM_RUN_BAUD	16000000u
#define PSRAM_FALLBACK_BAUD	8000000u
#define PSRAM_MAX_BURST	16
#define PSRAM_PAGE_SIZE	1024

extern int printf(const char *, ...);

static int g_ok = 0;
static uint32_t g_baud = 0;
static spin_lock_t *g_psram_lock = NULL;

/* Diagnostic state inspectable via SWD as well as UART console */
volatile uint8_t psram_diag_id[8];
volatile uint32_t psram_diag_baud = 0;
volatile int psram_diag_ok = 0;
volatile int psram_diag_err = 0;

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

static void
psram_cmd1(uint8_t cmd)
{
	uint32_t s = psram_lock();
	psram_cs_low();
	spi_write_blocking(PSRAM_SPI_PORT, &cmd, 1);
	psram_cs_high();
	psram_unlock(s);
}

static void
psram_read_id(uint8_t id[8])
{
	uint8_t hdr[4] = { CMD_READ_ID, 0, 0, 0 };
	uint32_t s = psram_lock();
	psram_cs_low();
	spi_write_blocking(PSRAM_SPI_PORT, hdr, 4);
	spi_read_blocking(PSRAM_SPI_PORT, 0x00, id, 8);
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
		spi_write_blocking(PSRAM_SPI_PORT, hdr, 5);
		spi_read_blocking(PSRAM_SPI_PORT, 0x00, dst, chunk);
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
		spi_write_blocking(PSRAM_SPI_PORT, hdr, 4);
		spi_write_blocking(PSRAM_SPI_PORT, src, chunk);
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
 * Compact SRAM-resident extent allocator for the 8 MB PSRAM region.
 */
#define PSRAM_MAX_EXTENTS	32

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
	g_ext[0].off = PSRAM_POOL_OFF;
	g_ext[0].size = PSRAM_POOL_SIZE;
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
			if(i + 1 < g_next && !g_ext[i + 1].used){
				g_ext[i].size += g_ext[i + 1].size;
				memmove(&g_ext[i + 1], &g_ext[i + 2],
					(size_t)(g_next - i - 2) * sizeof(PsramExtent));
				g_next--;
			}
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

unsigned long
psram_pool_used(void)
{
	unsigned long used = 0;
	uint32_t s;
	int i;

	if(!g_ok)
		return 0;
	s = psram_lock();
	for(i = 0; i < g_next; i++){
		if(g_ext[i].used)
			used += g_ext[i].size;
	}
	psram_unlock(s);
	return used;
}

unsigned long
psram_baud(void)
{
	return (unsigned long)g_baud;
}

void
psram_get_id(unsigned char id[8])
{
	int i;

	for(i = 0; i < 8; i++)
		id[i] = psram_diag_id[i];
}

int
psram_selftest_raw(void)
{
	uint32_t a = PSRAM_RAW_OFF + PSRAM_RAW_SIZE - 64;
	uint8_t save[64], wbuf[64], rbuf[64];
	int i;

	if(!g_ok)
		return -1;
	psram_read(a, save, 64);
	for(i = 0; i < 64; i++)
		wbuf[i] = (uint8_t)((i * 53 + 0x3C) & 0xFF);
	psram_write(a, wbuf, 64);
	memset(rbuf, 0, 64);
	psram_read(a, rbuf, 64);
	psram_write(a, save, 64);
	return memcmp(wbuf, rbuf, 64) == 0 ? 0 : -1;
}

static int
psram_selftest(void)
{
	static const uint32_t test_addrs[] = {
		0x000000,
		0x0003F0,	/* straddles 1 KB page boundary */
		0x1FFFF0,	/* straddles 2 MB boundary */
		0x3FFFF0,	/* straddles 4 MB midpoint */
		0x5FFFF0,	/* straddles 6 MB boundary */
		0x7FFFC0,	/* near top of 8 MB */
	};
	static const uint32_t alias_addrs[4] = {
		0x000000, 0x200000, 0x400000, 0x600000
	};
	static const uint32_t alias_tags[4] = {
		0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u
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
			psram_diag_err = -(t + 1);
			return -1;
		}
	}

	/* Verify full 8 MB unique addressing (no 2 MB / 4 MB wraparound) */
	for(t = 0; t < 4; t++)
		psram_write(alias_addrs[t], &alias_tags[t], 4);
	for(t = 0; t < 4; t++){
		uint32_t got = 0;
		psram_read(alias_addrs[t], &got, 4);
		if(got != alias_tags[t]){
			printf("psram: 8MB alias check FAILED at 0x%06lx (expected %08lx, got %08lx)\n",
				(unsigned long)alias_addrs[t],
				(unsigned long)alias_tags[t],
				(unsigned long)got);
			psram_diag_err = -(10 + t);
			return -1;
		}
	}
	return 0;
}

static void
psram_pullup_input(uint pin)
{
	gpio_init(pin);
	gpio_set_dir(pin, GPIO_IN);
	gpio_pull_up(pin);
}

int
psram_init(void)
{
	uint8_t id[8];
	int i;

	if(g_ok)
		return 0;

	g_psram_lock = spin_lock_init(PICO_SPINLOCK_ID_OS2);

	/* Keep SIO2 (/WP, GP14) and SIO3 (/HOLD, GP15) weakly pulled HIGH as inputs
	 * (safe in 1-bit SPI mode without driving against external rails). */
	psram_pullup_input(PSRAM_PIN_SIO2);
	psram_pullup_input(PSRAM_PIN_SIO3);

	/* Chip select HIGH (deselected) */
	gpio_init(PSRAM_PIN_CS);
	gpio_set_dir(PSRAM_PIN_CS, GPIO_OUT);
	psram_cs_high();

	/* Configure hardware SPI1: SCK=GP10, MOSI/SI=GP11, MISO/SO=GP12 */
	g_baud = spi_init(PSRAM_SPI_PORT, PSRAM_INIT_BAUD);
	spi_set_format(PSRAM_SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
	gpio_set_function(PSRAM_PIN_SCK, GPIO_FUNC_SPI);
	gpio_set_function(PSRAM_PIN_MOSI, GPIO_FUNC_SPI);
	gpio_set_function(PSRAM_PIN_MISO, GPIO_FUNC_SPI);
	gpio_pull_up(PSRAM_PIN_MISO);

	/* Reset PSRAM (APS6404L / ESP-PSRAM64H) at conservative 4 MHz */
	busy_wait_us(200);
	psram_cmd1(CMD_RESET_EN);
	psram_cmd1(CMD_RESET);
	busy_wait_us(100);

	memset(id, 0, sizeof(id));
	psram_read_id(id);
	for(i = 0; i < 8; i++)
		psram_diag_id[i] = id[i];
	printf("psram: JEDEC ID %02x %02x %02x %02x %02x %02x %02x %02x (SPI1 GP10-13 @ %lu kHz)\n",
		id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7],
		(unsigned long)(g_baud / 1000u));

	if(id[0] != 0x0D || id[1] != 0x5D)
		printf("psram: unexpected ID (expected 0d 5d), testing R/W anyway\n");

	/* Ramp SPI1 up for full 8 MB self-test, with breadboard speed fallback */
	g_ok = 1;
	g_baud = spi_set_baudrate(PSRAM_SPI_PORT, PSRAM_RUN_BAUD);
	if(psram_selftest() < 0){
		printf("psram: retrying selftest at %u kHz...\n", (unsigned)(PSRAM_FALLBACK_BAUD / 1000u));
		g_baud = spi_set_baudrate(PSRAM_SPI_PORT, PSRAM_FALLBACK_BAUD);
		psram_diag_err = 0;
		if(psram_selftest() < 0){
			printf("psram: retrying selftest at %u kHz...\n", (unsigned)(PSRAM_INIT_BAUD / 1000u));
			g_baud = spi_set_baudrate(PSRAM_SPI_PORT, PSRAM_INIT_BAUD);
			psram_diag_err = 0;
			if(psram_selftest() < 0){
				g_ok = 0;
				psram_diag_ok = 0;
				psram_diag_baud = g_baud;
				return -1;
			}
		}
	}

	psram_alloc_init();
	psram_diag_ok = 1;
	psram_diag_baud = g_baud;
	psram_diag_err = 0;
	printf("psram: 8 MB SPI PSRAM verified OK at vbase 0x%08lx (SPI1 @ %lu kHz)\n",
		(unsigned long)PSRAM_VBASE, (unsigned long)(g_baud / 1000u));
	return 0;
}

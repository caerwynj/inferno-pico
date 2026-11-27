#ifndef _PSRAM_H_
#define _PSRAM_H_

/*
 * External 8 MB SPI PSRAM (ESP-PSRAM64H / APS6404L) on ClockworkPi PicoCalc.
 *
 * RP2040 has no external memory-mapped bus or MMU, so PSRAM allocations are
 * tagged in an unused virtual address window [PSRAM_VBASE, PSRAM_VBASE+PSRAM_SIZE).
 * Callers must NEVER dereference a PSRAM pointer directly; use the psram_*
 * accessors or libmemdraw's PSRAM-aware paths.
 */

#define PSRAM_VBASE	0x30000000UL
#define PSRAM_SIZE	(8UL * 1024 * 1024)

#define IS_PSRAM(p)	(((ulong)(p) >= PSRAM_VBASE) && ((ulong)(p) < (PSRAM_VBASE + PSRAM_SIZE)))

int	psram_init(void);
int	psram_ok(void);
void	psram_read(ulong addr, void *buf, ulong len);
void	psram_write(ulong addr, const void *buf, ulong len);
void	psram_memset(ulong addr, uchar val, ulong len);
void	psram_memset32(ulong addr, ulong val, ulong nwords);
void	psram_memmove(ulong dst, ulong src, ulong len);

void*	psram_alloc(ulong size);
void	psram_free(void *ptr);
ulong	psram_msize(void *ptr);
ulong	psram_maxfree(void);

#endif

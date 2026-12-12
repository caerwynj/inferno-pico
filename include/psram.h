#ifndef _PSRAM_H_
#define _PSRAM_H_

/*
 * External 8 MB SPI PSRAM (APS6404L / ESP-PSRAM64H) on RP2040.
 *
 * RP2040 has no external memory-mapped bus or MMU, so dynamic kernel pool
 * allocations are tagged in an unused virtual address window
 * [PSRAM_VBASE, PSRAM_VBASE + PSRAM_POOL_SIZE). Callers must NEVER dereference
 * a PSRAM pointer directly; use psram_read() / psram_write() or PSRAM-aware
 * subsystem accessors.
 *
 * Multi-consumer 8 MB partition layout:
 *   0x000000 - 0x3FFFFF (4 MB): Dynamic kernel pool (imagmem / audio / buffers)
 *   0x400000 - 0x6FFFFF (3 MB): Writable hierarchical RAMFS (#R/ram -> /ram, /tmp)
 *   0x700000 - 0x7FFFFF (1 MB): Dedicated raw seekable device (#R/psram -> /dev/psram)
 */

#define PSRAM_VBASE		0x30000000UL
#define PSRAM_SIZE		(8UL * 1024 * 1024)

#define PSRAM_POOL_OFF		0x000000UL
#define PSRAM_POOL_SIZE		(4UL * 1024 * 1024)

#define PSRAM_RAMFS_OFF		0x400000UL
#define PSRAM_RAMFS_SIZE	(3UL * 1024 * 1024)

#define PSRAM_RAW_OFF		0x700000UL
#define PSRAM_RAW_SIZE		(1UL * 1024 * 1024)

#define IS_PSRAM(p)		(((ulong)(p) >= PSRAM_VBASE) && ((ulong)(p) < (PSRAM_VBASE + PSRAM_SIZE)))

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
ulong	psram_pool_used(void);

ulong	psram_baud(void);
void	psram_get_id(uchar id[8]);
int	psram_selftest_raw(void);

#endif

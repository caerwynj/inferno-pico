
#define KADDR(p)	((void *)p)
#define PADDR(p)	((ulong)p)

#define waserror()	(up->nerrlab++, setlabel(&up->errlab[up->nerrlab-1]))

void    (*screenputs)(char*, int);

#include "../port/portfns.h"

void	archinit(void);
void	coherence(void);
void	sev(void);
ulong	getipsr(void);
ulong getpc(void);
void poolsizeinit(void);
void setpanic(void);
void idlehands(void);
void clockcheck(void);
void links(void);
uint rom_version(void);
uint clock_sys_freq(void);
void clockinit(void);
uvlong getcpuid(void);
char* getconf(char*);
char* sdspipartconf(void);
#include "psram.h"

int	i2s_init(ulong);
int	i2s_ok(void);
ulong	i2s_rate(void);
int	i2s_set_rate(ulong);
void	i2s_write_pcm(const short*, int, int, int);
void	i2s_flush_silence(void);
void	i2s_tone(int, int, int);
void	i2s_melody(int);
void	screeninit(void);

void __wrap_panic(const char *, ...);
void __real_panic(const char *, ...);

int printf(const char *, ...);

#define kmapinval()

#define PTR2UINT(p)     ((uintptr)(p))
#define UINT2PTR(i)     ((void*)(i))


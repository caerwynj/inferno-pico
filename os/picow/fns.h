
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
void screeninit(void);
void screenconsinit(void);
int psram_init(void);
int picocalc_kbd_init(void);
void picocalc_kbd_poll(void);

void __wrap_panic(const char *, ...);
void __real_panic(const char *, ...);

int printf(const char *, ...);

#define kmapinval()

#define PTR2UINT(p)     ((uintptr)(p))
#define UINT2PTR(i)     ((void*)(i))


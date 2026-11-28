#include "u.h"
#include "../port/lib.h"
#include "dat.h"
#include "mem.h"
#include "fns.h"
#include "version.h"
#include "archpico.h"
#include <interp.h>

/*
 * Dis JIT compiler is unused on RP2040 (Cortex-M0+ is Thumb-1 only, cflag=0).
 * Stubbing compile/comvec avoids linking comp-arm.o (12 KB rcon in .bss)
 * and das-arm.o (1 KB opcodes in .data).
 */
void (*comvec)(void);

int
compile(Module *m, int size, Modlink *ml)
{
	USED(m);
	USED(size);
	USED(ml);
	return 0;
}


Mach machaddr[MAXMACH];
Conf conf;
Mach *machp[MAXMACH];

extern int main_pool_pcnt;
extern int heap_pool_pcnt;
extern int image_pool_pcnt;
extern char __StackLimit[];
extern char __StackTop[];
extern char __HeapLimit[];
extern char __bss_start__[];
extern char __bss_end__[];
extern char __data_end__[];

extern void serputs(char*, int);

int main() {
	char a[1];
	int n;
	
	for(n = 0; n < MAXMACH; n++)
		machp[n] = &machaddr[n];
	machinit();
	
	archinit();
	serwrite = serputs;
	screenputs = 0;
	printf("Hello, inferno!\n");
	
	conf.nmach = 1;

	printf("stack %x  pc  %x  main  %x\n", &n, getcallerpc(main), main);
	printf("sp %x  pc %x,   end %x\n", a,  getpc(), end); 
	printf("stacklimit %x, heaplimit %x, stacktop %x\n", __StackLimit, __HeapLimit, __StackTop);
	printf("bss_start %x, bss_end %x\n",__bss_start__, __bss_end__);
	printf("edata %x, end-edata %d\n", __data_end__, end-__data_end__);
	
	quotefmtinstall();
	confinit();
	xinit();
	
	
	printf("Conf: base0=%x, npage=%d, ialloc=%d, nproc=%d\n",
			conf.base0, conf.npage,
			conf.ialloc, conf.nproc);
	poolinit();
	psram_init();
	poolsizeinit();
	uartconsinit();
	timersinit();
	clockinit();
	printinit();
	screeninit();
	picocalc_kbd_init();
	usb_mouse_init();
	//trapinit();
	//swcursorinit();

	
	print("\nARM %ld MHz id %8.8lux firmware: rev %d\n"
		,curmach()->cpuhz/Mhz, getcpuid(), rom_version() );   
	printf("memory %lu\n", (SRAM_END - SRAM_BASE));
	print("Inferno OS %s Vita Nuova\n", VERSION);
	print("Ported to Raspberry Pi Pico (RP2040) by Caerwyn Jones\n\n");

	procinit();
	links();
	chandevreset();
	printq = nil;

	eve = strdup("inferno");

	userinit();
	schedinit();
	
	while (true) {
		print("Hello, world!\n");
		sleep_ms(1000);
	}
	return 0;
}


void
confinit(void)
{
	ulong base;
	/*
	 * Keep SCRATCH_X (0x20040000..0x20041000) for Core 1's scheduler stack
	 * and SCRATCH_Y (0x20041000..0x20042000) for Core 0's scheduler stack.
	 */
	conf.topofmem = (ulong)__StackLimit;

	base = PGROUND((ulong)end);
	conf.base0 = base;

	conf.npage1 = 0;
	conf.npage0 = (conf.topofmem - base)/BY2PG;
	conf.npage = conf.npage0 + conf.npage1;
	conf.ialloc = (((conf.npage*(main_pool_pcnt))/100)/2)*BY2PG;

	conf.nproc = 15 + ((conf.npage*BY2PG)/MB)*5;
	conf.nmach = 1;

	active.machs = 1;
	active.exiting = 0;

	printf("Conf: top=%x, npage0=%d, ialloc=%d, nproc=%d\n",
			conf.topofmem, conf.npage0,
			conf.ialloc, conf.nproc);
}

void
poolsizeinit(void)
{
	ulong nb;

	nb = conf.npage*BY2PG;
	poolsize(mainmem, (nb*main_pool_pcnt)/100, 0);
	poolsize(heapmem, (nb*heap_pool_pcnt)/100, 0);
	poolsize(imagmem, (nb*image_pool_pcnt)/100, 1);
}


char*
getconf(char *name)
{
	if(name != nil && strcmp(name, "sdM0part") == 0)
		return sdspipartconf();
	return nil;
}

int
pcmspecial(char *idstr, ISAConf *isa)
{
	USED(idstr);
	USED(isa);
	return -1;
}

static void
netinit(void)
{
	int fd, n;
	char buf[64];

	if(kbind("#l0", "/net", MREPL) < 0){
		print("netinit: bind #l0 /net failed: %r\n");
		return;
	}
	if(kbind("#I", "/net", MAFTER) < 0){
		print("netinit: bind #I /net failed: %r\n");
		return;
	}

	fd = kopen("/net/ipifc/clone", ORDWR);
	if(fd < 0){
		print("netinit: open /net/ipifc/clone failed: %r\n");
		return;
	}
	n = kread(fd, buf, sizeof(buf)-1);
	if(n > 0){
		buf[n] = '\0';
		if(kwrite(fd, "bind ether /net/ether0", 22) < 0)
			print("netinit: bind ether /net/ether0 failed: %r\n");
		else
			print("netinit: bound /net/ether0 to /net/ipifc/%s\n", buf);
	}
	kclose(fd);
}

static volatile int core1ready;

static void
core1entry(void)
{
	splhi();
	machinit();
	timersinit();
	clockinit();

	lock(&active.l);
	active.machs |= (1 << curmach()->machno);
	conf.nmach = 2;
	unlock(&active.l);

	coherence();
	core1ready = 1;
	sev();

	schedinit();
}

static void
startcore1(void)
{
	int i;

	core1ready = 0;
	coherence();
	multicore_launch_core1(core1entry);
	for(i = 0; i < 1000 && !core1ready; i++)
		delay(1);
	if(core1ready)
		print("smp: core 1 online (nmach=%lud, active=0x%x)\n", conf.nmach, active.machs);
	else
		print("smp: core 1 start timeout\n");
}

void
init0(void)
{
	Osenv *o;
	char buf[2*KNAMELEN];

	up->nerrlab = 0;

	print("Starting init0()\n");
	spllo();

	if(waserror())
		panic("init0 %r");

	/* These are o.k. because rootinit is null.
	 * Then early kproc's will have a root and dot. */

	o = up->env;
	o->pgrp->slash = namec("#/", Atodir, 0, 0);
	cnameclose(o->pgrp->slash->name);
	o->pgrp->slash->name = newcname("/");
	o->pgrp->dot = cclone(o->pgrp->slash);

	chandevinit();
	screenconsinit();

	if(!waserror()){
		ksetenv("cputype", "arm", 0);
		snprint(buf, sizeof(buf), "arm %s", conffile);
		ksetenv("terminal", buf, 0);
		poperror();
	}

	if(!waserror()){
		netinit();
		poperror();
	}

	startcore1();

	poperror();

	disinit("/osinit.dis");
}

void
userinit(void)
{
	Proc *p;
	Osenv *o;

	p = newproc();
	o = p->env;

	o->fgrp = newfgrp(nil);
	o->pgrp = newpgrp();
	o->egrp = newegrp();
	kstrdup(&o->user, eve);

	strcpy(p->text, "interp");

	p->fpstate = FPINIT;

	/*	Kernel Stack
		N.B. The -12 for the stack pointer is important.
		4 bytes for gotolabel's return PC */
	p->sched.pc = (ulong)init0;
	p->sched.sp = (ulong)p->kstack+KSTACK-8;

	ready(p);
}


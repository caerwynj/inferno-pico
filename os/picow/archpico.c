#include "u.h"
#include "ureg.h"
#include "archpico.h"
#include "../port/lib.h"
#include "dat.h"
#include "fns.h"
#include <stdatomic.h>
#include "mem.h"


static spin_lock_t *hw_lock;
static alarm_pool_t *alarm_pool;

extern void usb_cdc_init(void);
extern void usb_cdc_write(const char *s, int n);

void
archinit(void)
{
	/* initialization for libpico (skip stdio_init_all so GP0/GP1 stay VGA Red) */
	clocks_init();
	hw_lock = spin_lock_init(PICO_SPINLOCK_ID_OS1);
	usb_cdc_init();
}

void
archpicolink(void)
{

}

void
machinit(void)
{
	Mach *mp = curmach();
	mp->machno = cpuid();
	mp->proc = nil;
	mp->externup = nil;
	mp->ticks = 0;
	mp->cs = 0;
	mp->cpuhz = clock_sys_freq();
}


static void
linkproc(void)
{
	spllo();
	if (waserror())
		print("error() underflow: %r\n");
	else (*up->kpfun)(up->arg);
	pexit("end proc", 1);
}

void
kprocchild(Proc *p, void (*func)(void*), void *arg)
{
	p->sched.pc = (ulong)linkproc;
	p->sched.sp = (ulong)p->kstack+KSTACK-8;
	p->kpfun = func;
	p->arg = arg;
}

ulong 
_tas(ulong* lock)
{
	/* Disable IRQs while holding the hardware spinlock so an interrupt
	 * handler calling ilock() -> _tas() cannot deadlock on hw_lock.
	 */
	ulong l;
	uint32_t irq = spin_lock_blocking(hw_lock);
	__dmb();
	l = *lock;
	if(l == 0)
		*lock = 1;
	__dmb();
	spin_unlock(hw_lock, irq);
	return l;
}


int
splhi(void)
{
	ulong pc;
	
	pc = getcallerpc(0);
	curmach()->splpc = pc;
	return save_and_disable_interrupts();
}

void
splx(int status)
{
	ulong pc;
	pc = getcallerpc(0);
	curmach()->splpc = pc;
	restore_interrupts(status);
}

void
splxpc(int status)
{
	int old;
	old = save_and_disable_interrupts();
	restore_interrupts(status);
	//return old;
}

int
islo(void)
{
	ulong primask;
	__asm__ volatile ("mrs %0, primask" : "=r" (primask));
	return (primask & 1) == 0;
}

uvlong 
getcpuid(void)
{
	uvlong result = 0;
	int i;
	
	pico_unique_board_id_t id;
	pico_get_unique_board_id(&id);
	
	for (i = 0; i<8; i++)
		result |= id.id[i] << i;
		
	return result;
}


static Lock serlock;

void 
serputs(char *s, int n)
{
	int locked = 0;
	if(islo() && getipsr() == 0){
		lock(&serlock);
		locked = 1;
	}else if(canlock(&serlock)){
		locked = 1;
	}
	usb_cdc_write(s, n);
	if(locked)
		unlock(&serlock);
}

void
microdelay(int us)
{
	sleep_us(us);
}

void
delay(int ms)
{
	sleep_ms(ms);
}

static void
timersettick(uint alarm_num)
{
	int r;

	r = hardware_alarm_set_target(alarm_num, delayed_by_us(get_absolute_time(), 10000));
	if(r == 1){
		r = hardware_alarm_set_target(alarm_num, delayed_by_us(get_absolute_time(), 100000));
		if(r == 1)
			print("alarm %ud missed again\n", alarm_num);
	}
}

static void
clockintr(uint alarm_num)
{
	Ureg ureg;
	
	ureg.pc = getcallerpc(0);
	timersettick(alarm_num);
	timerintr(&ureg, 0);
}

void
clockinit(void)
{
	/* Core 0 uses hardware alarm 1; Core 1 uses hardware alarm 2 */
	uint alarm_num = (cpuid() == 0) ? 1 : 2;
	hardware_alarm_claim(alarm_num);
	hardware_alarm_set_callback(alarm_num, clockintr);
	timersettick(alarm_num);
}

void
timerset(uvlong next)
{
	USED(next);
}

uvlong
fastticks(uvlong *hz)
{

	if(hz)
		*hz =  clock_sys_freq(); 
	return time_us_64();
}

uint
clock_sys_freq()
{
	return 4000000;  /*clock_get_hz(clk_ref); */
}

void reboot(void){}

void 
halt(void )
{
	panic("halt");
}
void fpinit(void) {}
void clockcheck(void) {return; }

void 
segflush(void) { 
	__isb();
	return;
}

void
genrandom(char * buf, int n)
{

}

uint
rom_version(void)
{
	return rp2040_rom_version();
}

void
__wrap_panic(const char *fmt, ...)
{
	int n;
	va_list arg;
	char buf[PRINTSIZE];

	setpanic();
	strcpy(buf, "panic: ");
	va_start(arg, fmt);
	n = vseprint(buf+strlen(buf), buf+sizeof(buf)-1, fmt, arg) - buf;
	va_end(arg);
	buf[n] = '\n';
	//dumpstack();

	__real_panic(buf);
	
}

void
setpanic(void)
{
	spllo();
	consoleprint = 1;
}

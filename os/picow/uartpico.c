/*
 * Console UART stub + USB Host HID keyboard glue for Pimoroni Pico VGA Demo Base.
 *
 * GP0/GP1 are VGA Red0/Red1 (so UART0 is unused), and RP2040's native USB
 * controller runs in Host mode (usb_kbd_pico.c) for a USB keyboard.
 * This driver keeps devuart's console queue (kbdq) initialized and feeds
 * decoded USB keyboard characters into kbdputc(kbdq, ch).
 */

#include "u.h"
#include "../port/lib.h"
#include "../port/error.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"
#include "io.h"
#include "../port/uart.h"
#include "archpico.h"

extern void usbkbd_hw_init(void);
extern void usbkbd_task(void);
extern int  usbkbd_has_work(void);

extern PhysUart picophysuart;

static Rendez usbkbd_r;

static int
usbkbd_cond(void *arg)
{
	USED(arg);
	return usbkbd_has_work();
}

void
usbkbd_emit(int ch)
{
	if(kbdq != nil)
		kbdputc(kbdq, ch);
}

void
usbkbd_log(const char *msg)
{
	if(msg != nil)
		print("%s", msg);
}

void
usbkbd_sleep_ms(int ms)
{
	if(ms <= 0)
		return;
	tsleep(&up->sleep, return0, nil, ms);
}

void
usbkbd_wakeup(void)
{
	wakeup(&usbkbd_r);
}

void
usbkbd_wait_ms(int ms)
{
	if(ms <= 0)
		ms = 1;
	tsleep(&usbkbd_r, usbkbd_cond, nil, ms);
}

static void
usbkbd_kproc(void *arg)
{
	USED(arg);
	usbkbd_task();
}

void
usbkbd_start(void)
{
	usbkbd_hw_init();
	kproc("usbkbd", usbkbd_kproc, nil, 0);
}

static Uart picouart = {
	.regs	= (u32int*)0,
	.name	= "usbkbd",
	.freq	= 125000000,
	.phys	= &picophysuart,
};

static Uart*
pnp(void)
{
	Uart *u;

	u = &picouart;
	if(u->console == 0)
		kbdq = qopen(1024, 0, nil, nil);
	return u;
}

static void
enable(Uart *uart, int ie)
{
	USED(uart);
	USED(ie);
}

static void
disable(Uart *uart)
{
	USED(uart);
}

static void
kick(Uart *uart)
{
	USED(uart);
}

static void
dobreak(Uart *uart, int ms)
{
	USED(uart);
	USED(ms);
}

static int
baud(Uart *uart, int n)
{
	if(uart->freq == 0 || n <= 0)
		return -1;
	uart->baud = n;
	return 0;
}

static int
bits(Uart *uart, int n)
{
	uart->bits = n;
	return 0;
}

static int
stop(Uart *uart, int n)
{
	if(n != 1)
		return -1;
	uart->stop = n;
	return 0;
}

static int
parity(Uart *uart, int n)
{
	if(n != 'n')
		return -1;
	uart->parity = n;
	return 0;
}

static void
modemctl(Uart *uart, int on)
{
	USED(uart);
	USED(on);
}

static void
rts(Uart *uart, int on)
{
	USED(uart);
	USED(on);
}

static long
status(Uart *uart, void *buf, long n, long offset)
{
	char *p;

	p = malloc(READSTR);
	if(p == nil)
		error(Enomem);
	snprint(p, READSTR,
		"b%d\n"
		"dev(%d) type(%d) framing(%d) overruns(%d) "
		"berr(%d) serr(%d)\n",
		uart->baud,
		uart->dev,
		uart->type,
		uart->ferr,
		uart->oerr,
		uart->berr,
		uart->serr
	);
	n = readstr(offset, buf, n, p);
	free(p);
	return n;
}

static void
donothing(Uart *uart, int n)
{
	USED(uart);
	USED(n);
}

void
putc(Uart *uart, int c)
{
	USED(uart);
	USED(c);
}

int
getc(Uart *uart)
{
	USED(uart);
	return -1;
}

void
uartconsinit(void)
{
	Uart *u;

	u = &picouart;
	if(!u->enabled)
		(*u->phys->enable)(u, 0);
	uartctl(u, "b115200 l8 pn s1");

	consuart = u;
	u->console = 1;
}

PhysUart picophysuart = {
	.name		= "picouart",
	.pnp		= pnp,
	.enable		= enable,
	.disable	= disable,
	.kick		= kick,
	.dobreak	= dobreak,
	.baud		= baud,
	.bits		= bits,
	.stop		= stop,
	.parity		= parity,
	.modemctl	= modemctl,
	.rts		= rts,
	.dtr		= donothing,
	.status		= status,
	.fifo		= donothing,
	.getc		= getc,
	.putc		= putc,
};

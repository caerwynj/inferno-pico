/*
 * USB CDC ACM virtual UART driver for Inferno console on Pimoroni Pico VGA Demo Base.
 * Uses usb_cdc_pico.c (/dev/ttyACM0 on host) instead of UART0 (GP0/GP1 are VGA Red).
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

extern void usb_cdc_init(void);
extern void usb_cdc_set_rx_cb(void (*cb)(uchar));
extern void usb_cdc_putc(int c);
extern void usb_cdc_write(const char *s, int n);
extern int  usb_cdc_getc_nonblock(void);

extern PhysUart picophysuart;

static Uart picouart = {
	.regs	= (u32int*)0,
	.name	= "usbcdc",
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
usb_rx_callback(uchar c)
{
	if(c == '\r')
		c = '\n';
	else if(c == 0x7f)
		c = '\b';
	uartrecv(&picouart, c);
	usb_cdc_putc(c);
}

static void
enable(Uart *uart, int ie)
{
	USED(uart);
	USED(ie);
	usb_cdc_init();
	usb_cdc_set_rx_cb(usb_rx_callback);
}

static void
disable(Uart *uart)
{
	USED(uart);
	usb_cdc_set_rx_cb(nil);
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
	usb_cdc_putc(c);
}

int
getc(Uart *uart)
{
	int c;
	USED(uart);
	while((c = usb_cdc_getc_nonblock()) < 0)
		;
	return c;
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

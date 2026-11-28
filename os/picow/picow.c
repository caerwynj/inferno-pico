#include "u.h"
#include "../port/lib.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"
#include "io.h"
#include "../port/uart.h"
#include "../port/error.h"
#include "interp.h"

#include "picow.root.h"

ulong ndevs = 23;
extern Dev rootdevtab;
extern Dev consdevtab;
extern Dev envdevtab;
extern Dev mntdevtab;
extern Dev pipedevtab;
extern Dev progdevtab;
extern Dev srvdevtab;
extern Dev dupdevtab;
extern Dev uartdevtab;
extern Dev drawdevtab;
extern Dev pointerdevtab;
extern Dev ipdevtab;
extern Dev etherdevtab;
extern Dev sddevtab;
extern Dev gpiodevtab;
Dev* devtab[23]={
	&rootdevtab,
	&consdevtab,
	&envdevtab,
	&mntdevtab,
	&pipedevtab,
	&progdevtab,
	&srvdevtab,
	&dupdevtab,
	&uartdevtab,
	&drawdevtab,
	&pointerdevtab,
	&ipdevtab,
	&etherdevtab,
	&sddevtab,
	&gpiodevtab,
	nil,
};

extern void archpicolink(void);
extern void ethercyw43link(void);
extern void ethermediumlink(void);
extern void loopbackmediumlink(void);
void links(void){
	archpicolink();
	ethercyw43link();
	ethermediumlink();
	loopbackmediumlink();
}

extern void mathmodinit(void);
extern void sysmodinit(void);
extern void drawmodinit(void);
void modinit(void){
	mathmodinit();
	sysmodinit();
	drawmodinit();
}

#include "../port/sd.h"
extern SDifc sdspiifc;
SDifc* sdifc[] = {
	&sdspiifc,
	nil,
};

extern PhysUart picophysuart;
PhysUart* physuart[] = {
	&picophysuart,
	nil,
};

#include "../ip/ip.h"
extern void tcpinit(Fs*);
extern void udpinit(Fs*);
extern void ipifcinit(Fs*);
extern void icmpinit(Fs*);
extern void icmp6init(Fs*);
void (*ipprotoinit[])(Fs*) = {
	tcpinit,
	udpinit,
	ipifcinit,
	icmpinit,
	icmp6init,
	nil,
};

	ulong main_pool_pcnt = 88;
	ulong heap_pool_pcnt = 10;
	ulong image_pool_pcnt = 0;
	int cflag = 0;
	int consoleprint = 1;
	int redirectconsole = 1;
	char debug_keys = 1;
	int panicreset = 0;
char* conffile = "picow";
ulong kerndate = KERNDATE;

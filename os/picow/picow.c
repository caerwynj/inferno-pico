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

ulong ndevs = 18;
extern Dev rootdevtab;
extern Dev consdevtab;
extern Dev envdevtab;
extern Dev mntdevtab;
extern Dev pipedevtab;
extern Dev progdevtab;
extern Dev srvdevtab;
extern Dev dupdevtab;
extern Dev uartdevtab;
extern Dev gpiodevtab;
Dev* devtab[18]={
	&rootdevtab,
	&consdevtab,
	&envdevtab,
	&mntdevtab,
	&pipedevtab,
	&progdevtab,
	&srvdevtab,
	&dupdevtab,
	&uartdevtab,
	&gpiodevtab,
	nil,
};

extern void archpicolink(void);
void links(void){
	archpicolink();
}

extern void mathmodinit(void);
extern void sysmodinit(void);
void modinit(void){
	mathmodinit();
	sysmodinit();
}

extern PhysUart picophysuart;
PhysUart* physuart[] = {
	&picophysuart,
	nil,
};

	ulong main_pool_pcnt = 60;
	ulong heap_pool_pcnt = 32;
	ulong image_pool_pcnt = 0;
	int cflag = 0;
	int consoleprint = 1;
	int redirectconsole = 1;
	char debug_keys = 1;
	int panicreset = 0;
char* conffile = "picow";
ulong kerndate = KERNDATE;

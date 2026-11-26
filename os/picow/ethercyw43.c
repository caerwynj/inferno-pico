/*
 * CYW43439 Wi-Fi Ethernet driver for Raspberry Pi Pico W
 * Bridges pico-sdk cyw43-driver (via cyw43_pico.c) to Inferno #l0 (devether) / #I (devip).
 */

#include "u.h"
#include "../port/lib.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"
#include "io.h"
#include "../port/error.h"
#include "../port/netif.h"
#include "etherif.h"

#ifndef CYW43_DEFAULT_SSID
#define CYW43_DEFAULT_SSID	""
#endif
#ifndef CYW43_DEFAULT_PASS
#define CYW43_DEFAULT_PASS	""
#endif

/* Interface from cyw43_pico.c */
extern int picow_wifi_init(uchar mac_out[6]);
extern int picow_wifi_has_work(void);
extern void picow_wifi_poll(void);
extern int picow_wifi_send(const uchar *buf, int len);
extern int picow_wifi_join(const char *ssid, const char *pass);
extern int picow_wifi_leave(void);
extern void picow_wifi_led(int on);
extern void picow_wifi_set_trace(ulong flags);
extern void picow_wifi_multicast(uchar *addr, int add);
extern int picow_wifi_status(int *rssi_out, uchar bssid_out[6], ulong *irqs_out);
extern const char *picow_wifi_status_name(int st);

typedef struct CywCtlr CywCtlr;
struct CywCtlr {
	QLock	initlock;
	int	inited;
	int	joined;
	int	linkup;
	char	ssid[33];
	char	pass[65];
	ulong	rxpkts;
	ulong	txpkts;
	ulong	txerrs;
};

static CywCtlr cywctlr;
static Ether *cywether;

static QLock cyw43qlock;
static Proc *cyw43owner;
static int cyw43depth;

static Rendez cyw43r;
static volatile int cyw43_work_pending;

/*
 * Recursive mutex hooks called by cyw43_pico.c
 */
int
ethercyw43_lock(void)
{
	if(up == nil)
		return ++cyw43depth;
	if(cyw43owner == up)
		return ++cyw43depth;
	qlock(&cyw43qlock);
	cyw43owner = up;
	cyw43depth = 1;
	return cyw43depth;
}

int
ethercyw43_unlock(void)
{
	if(up == nil){
		if(cyw43depth > 0)
			cyw43depth--;
		return cyw43depth;
	}
	if(--cyw43depth == 0){
		cyw43owner = nil;
		qunlock(&cyw43qlock);
		return 0;
	}
	return cyw43depth;
}

void
ethercyw43_wakeup(void)
{
	cyw43_work_pending = 1;
	if(up != nil)
		wakeup(&cyw43r);
}

void
ethercyw43_panic(const char *msg)
{
	panic("%s", msg);
}

void
ethercyw43_link(int linkup)
{
	cywctlr.linkup = linkup;
	if(cywether != nil)
		cywether->link = linkup;
	if(linkup)
		print("cyw43: Wi-Fi link UP (ssid=%s)\n", cywctlr.ssid);
	else
		print("cyw43: Wi-Fi link DOWN\n");
}

void
ethercyw43_rx(const uchar *buf, int len)
{
	Ether *ether = cywether;
	Block *bp;

	if(ether == nil || len <= 0 || len > ETHERMAXTU)
		return;

	/* Use iallocb so OOM returns nil instead of longjmping out of driver */
	bp = iallocb(len);
	if(bp == nil){
		ether->buffs++;
		return;
	}
	memmove(bp->wp, buf, len);
	bp->wp += len;
	cywctlr.rxpkts++;
	etheriq(ether, bp, 1);
}

static int
cyw43haswork(void *arg)
{
	Ether *ether = arg;
	if(cyw43_work_pending || picow_wifi_has_work())
		return 1;
	if(ether != nil && ether->oq != nil && qlen(ether->oq) > 0)
		return 1;
	return 0;
}

static void
cyw43pollproc(void *arg)
{
	Ether *ether = arg;
	Block *bp;
	int ret;

	for(;;){
		if(!cyw43haswork(ether))
			tsleep(&cyw43r, cyw43haswork, ether, 10);

		cyw43_work_pending = 0;
		picow_wifi_poll();

		while(ether->oq != nil && (bp = qget(ether->oq)) != nil){
			if(cywctlr.linkup){
				ret = picow_wifi_send(bp->rp, BLEN(bp));
				if(ret != 0){
					ether->oerrs++;
					cywctlr.txerrs++;
				} else {
					cywctlr.txpkts++;
				}
			}
			freeb(bp);
		}
	}
}

static int
cyw43_join_wifi(const char *ssid, const char *pass)
{
	int ret;

	strncpy(cywctlr.ssid, (char*)ssid, sizeof(cywctlr.ssid)-1);
	cywctlr.ssid[sizeof(cywctlr.ssid)-1] = '\0';
	strncpy(cywctlr.pass, (char*)pass, sizeof(cywctlr.pass)-1);
	cywctlr.pass[sizeof(cywctlr.pass)-1] = '\0';

	print("cyw43: joining SSID \"%s\"...\n", cywctlr.ssid);
	ret = picow_wifi_join(cywctlr.ssid, cywctlr.pass);
	if(ret != 0){
		print("cyw43: wifi join failed: %d\n", ret);
		return ret;
	}
	cywctlr.joined = 1;
	return 0;
}

static void
multicast(void *arg, uchar *addr, int add)
{
	USED(arg);
	if(!cywctlr.inited)
		return;
	picow_wifi_multicast(addr, add);
}

static void
attach(Ether *ether)
{
	uchar mac[Eaddrlen];

	qlock(&cywctlr.initlock);
	if(cywctlr.inited){
		qunlock(&cywctlr.initlock);
		return;
	}

	print("cyw43: initializing Pico W Wi-Fi...\n");
	memset(mac, 0, sizeof(mac));
	if(picow_wifi_init(mac) != 0){
		print("cyw43: init failed (is this a Pico W?)\n");
		qunlock(&cywctlr.initlock);
		return;
	}

	memmove(ether->ea, mac, Eaddrlen);
	memmove(ether->addr, mac, Eaddrlen);
	print("cyw43: MAC %2.2ux:%2.2ux:%2.2ux:%2.2ux:%2.2ux:%2.2ux\n",
		ether->ea[0], ether->ea[1], ether->ea[2],
		ether->ea[3], ether->ea[4], ether->ea[5]);

	cywctlr.inited = 1;
	kproc("cyw43poll", cyw43pollproc, ether, 0);

	if(CYW43_DEFAULT_SSID[0] != '\0')
		cyw43_join_wifi(CYW43_DEFAULT_SSID, CYW43_DEFAULT_PASS);

	qunlock(&cywctlr.initlock);
}

static long
ifstat(Ether *ether, void *a, long n, ulong offset)
{
	char *buf;
	int st, rssi;
	uchar bssid[6];
	ulong irqs;

	USED(ether);
	if(n == 0)
		return 0;

	buf = malloc(READSTR);
	if(buf == nil)
		error(Enomem);
	if(waserror()){
		free(buf);
		nexterror();
	}

	rssi = 0;
	irqs = 0;
	memset(bssid, 0, sizeof(bssid));
	st = cywctlr.inited ? picow_wifi_status(&rssi, bssid, &irqs) : 0;

	snprint(buf, READSTR,
		"cyw43 inited: %d\n"
		"ssid: %s\n"
		"status: %s (%d)\n"
		"linkup: %d\n"
		"rssi: %d dBm\n"
		"bssid: %2.2ux:%2.2ux:%2.2ux:%2.2ux:%2.2ux:%2.2ux\n"
		"rxpkts: %lud txpkts: %lud txerrs: %lud irqs: %lud\n",
		cywctlr.inited,
		cywctlr.ssid,
		picow_wifi_status_name(st), st,
		cywctlr.linkup,
		rssi,
		bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5],
		cywctlr.rxpkts, cywctlr.txpkts, cywctlr.txerrs, irqs);

	n = readstr(offset, a, n, buf);
	free(buf);
	poperror();
	return n;
}

static long
ctl(Ether *ether, void *buf, long n)
{
	Cmdbuf *cb;

	cb = parsecmd(buf, n);
	if(waserror()){
		free(cb);
		nexterror();
	}

	if(cb->nf >= 2 && strcmp(cb->f[0], "join") == 0){
		const char *pass = (cb->nf >= 3) ? cb->f[2] : "";
		if(cyw43_join_wifi(cb->f[1], pass) != 0)
			error("wifi join failed");
	} else if(cb->nf >= 1 && strcmp(cb->f[0], "leave") == 0){
		picow_wifi_leave();
		cywctlr.joined = 0;
		cywctlr.linkup = 0;
		ether->link = 0;
	} else if(cb->nf >= 2 && strcmp(cb->f[0], "led") == 0){
		picow_wifi_led(atoi(cb->f[1]));
	} else if(cb->nf >= 2 && strcmp(cb->f[0], "trace") == 0){
		picow_wifi_set_trace(strtoul(cb->f[1], nil, 0));
	} else {
		error(Ebadctl);
	}

	free(cb);
	poperror();
	return n;
}

static void
transmit(Ether *ether)
{
	USED(ether);
	cyw43_work_pending = 1;
	if(up != nil)
		wakeup(&cyw43r);
}

static void
promiscuous(void *arg, int on)
{
	USED(arg);
	USED(on);
}

static int
reset(Ether *ether)
{
	cywether = ether;

	ether->attach = attach;
	ether->transmit = transmit;
	ether->ifstat = ifstat;
	ether->ctl = ctl;
	ether->promiscuous = promiscuous;
	ether->multicast = multicast;
	ether->arg = ether;
	ether->mbps = 54;
	ether->irq = -1;

	return 0;
}

void
ethercyw43link(void)
{
	addethercard("cyw43", reset);
}

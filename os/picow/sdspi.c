/*
 * Inferno devsd (#S) block driver for microSD over RP2040 SPI0
 * Pinout (PicoCalc): GP16=MISO, GP17=CS, GP18=SCK, GP19=MOSI
 */

#include "u.h"
#include "../port/lib.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"
#include "io.h"
#include "../port/error.h"
#include "../port/sd.h"

extern int sdspi_hw_init(void);
extern int sdspi_hw_card_init(u32int *sectors_out, int *sdhc_out, uchar cid_out[16], u32int *baud_out);
extern int sdspi_hw_read(u32int lba, uchar *buf, u32int count);
extern int sdspi_hw_write(u32int lba, const uchar *buf, u32int count);

typedef struct SdspiCtlr SdspiCtlr;
struct SdspiCtlr {
	QLock	lock;
	int	online;
	int	sdhc;
	u32int	sectors;
	u32int	baud;
	ulong	rblks;
	ulong	wblks;
	ulong	errs;
	char	partconf[48];
};

static SdspiCtlr sdspictlr;

SDifc sdspiifc;

static u32int
getle32(const uchar *p)
{
	return (u32int)p[0] | ((u32int)p[1] << 8) | ((u32int)p[2] << 16) | ((u32int)p[3] << 24);
}

static int
isdospart(uchar ptype)
{
	switch(ptype){
	case 0x01:	/* FAT12 */
	case 0x04:	/* FAT16 <32M */
	case 0x06:	/* FAT16 */
	case 0x0B:	/* FAT32 CHS */
	case 0x0C:	/* FAT32 LBA */
	case 0x0E:	/* FAT16 LBA */
		return 1;
	}
	return 0;
}

/*
 * Parse MBR sector 0 and format "dos <start> <end>/..." for devsd's getconf("sdM0part")
 */
static void
sdspi_scan_mbr(SdspiCtlr *c)
{
	uchar *mbr;
	int i, ndos = 0;
	char *p, *e;

	c->partconf[0] = '\0';
	mbr = malloc(512);
	if(mbr == nil)
		return;

	if(sdspi_hw_read(0, mbr, 1) < 0){
		free(mbr);
		return;
	}
	if(mbr[510] != 0x55 || mbr[511] != 0xAA){
		free(mbr);
		return;
	}

	/* Check if sector 0 is itself a FAT boot sector (superfloppy, no MBR) */
	if((mbr[0] == 0xEB || mbr[0] == 0xE9) &&
	   (memcmp(mbr + 54, "FAT", 3) == 0 || memcmp(mbr + 82, "FAT32", 5) == 0)){
		snprint(c->partconf, sizeof(c->partconf), "dos 0 %lud", (ulong)c->sectors);
		free(mbr);
		return;
	}

	p = c->partconf;
	e = c->partconf + sizeof(c->partconf);
	for(i = 0; i < 4; i++){
		const uchar *ent = mbr + 446 + i * 16;
		uchar ptype = ent[4];
		u32int start = getle32(ent + 8);
		u32int len = getle32(ent + 12);
		char pname[16];

		if(ptype == 0 || len == 0 || start >= c->sectors)
			continue;
		if(start + len > c->sectors)
			len = c->sectors - start;

		if(isdospart(ptype) && ndos == 0){
			strcpy(pname, "dos");
			ndos++;
		} else {
			snprint(pname, sizeof(pname), "p%d", i + 1);
		}
		if(p != c->partconf)
			p = seprint(p, e, "/");
		p = seprint(p, e, "%s %lud %lud", pname, (ulong)start, (ulong)(start + len));
	}
	free(mbr);
}

char*
sdspipartconf(void)
{
	static char copy[48];

	if(sdspictlr.partconf[0] == '\0')
		return nil;
	strncpy(copy, sdspictlr.partconf, sizeof(copy) - 1);
	copy[sizeof(copy) - 1] = '\0';
	return copy;
}

static SDev*
sdspipnp(void)
{
	SDev *sdev;

	sdev = malloc(sizeof(SDev));
	if(sdev == nil)
		return nil;
	sdev->ifc = &sdspiifc;
	sdev->ctlr = &sdspictlr;
	sdev->idno = 'M';
	sdev->name = "sdM";
	sdev->nunit = 1;
	return sdev;
}

static SDev*
sdspiid(SDev *sdev)
{
	SDev *p;

	for(p = sdev; p != nil; p = p->next){
		if(p->ifc == &sdspiifc){
			p->idno = 'M';
			p->name = "sdM";
		}
	}
	return sdev;
}

static int
sdspienable(SDev *sdev)
{
	USED(sdev);
	sdspi_hw_init();
	return 1;
}

static int
sdspidisable(SDev *sdev)
{
	USED(sdev);
	return 1;
}

static int
sdspiverify(SDunit *unit)
{
	memset(unit->inquiry, 0, sizeof(unit->inquiry));
	unit->inquiry[0] = 0x00;	/* Direct-access block device */
	unit->inquiry[1] = 0x80;	/* Removable media */
	memmove(unit->inquiry + 8, "PicoW   SD-SPI          1.0 ", 28);
	return 1;
}

static int
sdspionline(SDunit *unit)
{
	SdspiCtlr *c = unit->dev->ctlr;
	uchar cid[16];
	int r, i;
	char pnm[6];

	qlock(&c->lock);
	if(c->online && c->sectors != 0){
		unit->sectors = c->sectors;
		unit->secsize = 512;
		qunlock(&c->lock);
		return 1;
	}
	r = sdspi_hw_card_init(&c->sectors, &c->sdhc, cid, &c->baud);
	if(r < 0){
		c->online = 0;
		c->sectors = 0;
		c->partconf[0] = '\0';
		unit->sectors = 0;
		unit->secsize = 0;
		qunlock(&c->lock);
		print("sdspi: card init failed (%d)\n", r);
		return 0;
	}

	c->online = 1;
	unit->sectors = c->sectors;
	unit->secsize = 512;

	/* Copy printable 5-byte product name from CID bytes 3..7 */
	for(i = 0; i < 5; i++){
		uchar ch = cid[3 + i];
		pnm[i] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : ' ';
	}
	pnm[5] = '\0';
	snprint((char*)unit->inquiry + 8, 48, "PicoW   SD-SPI %.5s %s",
		pnm, c->sdhc ? "SDHC" : "SDSC");

	sdspi_scan_mbr(c);
	qunlock(&c->lock);

	print("sdspi: %s %.5s %lud sectors (%lud MB) @ %lud Hz",
		c->sdhc ? "SDHC/SDXC" : "SDSC",
		pnm,
		(ulong)c->sectors,
		(ulong)(c->sectors / 2048),
		(ulong)c->baud);
	if(c->partconf[0] != '\0')
		print(" [%s]", c->partconf);
	print("\n");
	return 1;
}

static int
sdspirio(SDreq *r)
{
	r->status = SDnostatus;
	return SDnostatus;
}

static long
sdspibio(SDunit *unit, int lun, int write, void *data, long nb, long bno)
{
	SdspiCtlr *c = unit->dev->ctlr;
	int r;

	USED(lun);
	if(nb <= 0)
		return 0;

	qlock(&c->lock);
	if(!c->online){
		qunlock(&c->lock);
		return -1;
	}
	if(write){
		r = sdspi_hw_write((u32int)bno, (const uchar*)data, (u32int)nb);
		if(r == 0)
			c->wblks += nb;
	} else {
		r = sdspi_hw_read((u32int)bno, (uchar*)data, (u32int)nb);
		if(r == 0)
			c->rblks += nb;
	}
	if(r < 0)
		c->errs++;
	qunlock(&c->lock);

	if(r < 0)
		return -1;
	return nb * 512;
}

static int
sdspirctl(SDunit *unit, char *p, int l)
{
	SdspiCtlr *c = unit->dev->ctlr;

	return snprint(p, l,
		"geometry %lud %lud\n"
		"sdspi %s baud %lud rblks %lud wblks %lud errs %lud\n",
		unit->sectors, unit->secsize,
		c->sdhc ? "SDHC" : "SDSC",
		(ulong)c->baud, c->rblks, c->wblks, c->errs);
}

static char*
sdspistat(SDev *sdev, char *p, char *e)
{
	SdspiCtlr *c = sdev->ctlr;

	return seprint(p, e, "%s: %s %s %lud sectors baud %lud rblks %lud wblks %lud errs %lud\n",
		sdev->name,
		c->online ? "online" : "offline",
		c->sdhc ? "SDHC" : "SDSC",
		(ulong)c->sectors, (ulong)c->baud,
		c->rblks, c->wblks, c->errs);
}

SDifc sdspiifc = {
	"sdspi",

	sdspipnp,
	nil,		/* legacy */
	sdspiid,
	sdspienable,
	sdspidisable,

	sdspiverify,
	sdspionline,
	sdspirio,
	sdspirctl,
	nil,		/* wctl */

	sdspibio,
	nil,		/* probe */
	nil,		/* clear */
	sdspistat,
};

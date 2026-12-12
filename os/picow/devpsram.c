/*
 * #R - External 8 MB SPI PSRAM device & 3 MB writable hierarchical RAMFS.
 *
 * Partition layout (defined in include/psram.h):
 *   0x000000 - 0x3FFFFF (4 MB): Dynamic kernel pool (psram_alloc: imagmem / audio)
 *   0x400000 - 0x6FFFFF (3 MB): #R/ram writable hierarchical RAMFS (384 x 8 KB)
 *   0x700000 - 0x7FFFFF (1 MB): #R/psram raw seekable byte device
 *
 * Exposed files:
 *   #R/psramctl   status & control (clear, selftest)
 *   #R/psram      1 MB raw seekable PSRAM partition
 *   #R/ram/...    3 MB writable hierarchical RAM filesystem (bound at /ram, /tmp)
 */

#include "u.h"
#include "../port/lib.h"
#include "../port/error.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"

enum {
	Qroot = 0,
	Qctl,
	Qraw,
	QramBase = 16,

	MAXRAMENT = 48,		/* entry 0 = #R/ram root dir; 1..47 = files/dirs */
	RAMNAMELEN = 24,

	RAMBLKSZ = 8192,
	RAMNBLKS = PSRAM_RAMFS_SIZE / RAMBLKSZ,	/* 384 blocks = 3 MiB */
	BLK_FREE = 0xFFFF,
	BLK_EOF  = 0xFFFE,
};

enum {
	CMclear,
	CMselftest,
};

static Cmdtab psramcmd[] = {
	{CMclear,	"clear",	1},
	{CMselftest,	"selftest",	1},
};

typedef struct RamEnt RamEnt;
struct RamEnt {
	uchar	inuse;
	uchar	parent;
	ushort	headblk;
	ulong	mode;
	ulong	vers;
	ulong	len;
	char	name[RAMNAMELEN];
};

static QLock ramlk;
static int raminited;
static RamEnt raments[MAXRAMENT];
static ushort ramfat[RAMNBLKS];
static ulong ramusedblks;
static ulong ramnfiles;

static ulong
blkoff(ushort b)
{
	return PSRAM_RAMFS_OFF + (ulong)b * RAMBLKSZ;
}

static void
ramfsreset_locked(void)
{
	int i;

	memset(raments, 0, sizeof(raments));
	for(i = 0; i < RAMNBLKS; i++)
		ramfat[i] = BLK_FREE;
	ramusedblks = 0;
	ramnfiles = 0;

	/* Entry 0 is the permanent root directory #R/ram */
	raments[0].inuse = 1;
	raments[0].parent = 0;
	raments[0].headblk = BLK_EOF;
	raments[0].mode = DMDIR | 0777;
	raments[0].vers = 1;
	raments[0].len = 0;
	kstrcpy(raments[0].name, "ram", sizeof(raments[0].name));
	raminited = 1;
}

static void
ramfsensure(void)
{
	if(!raminited){
		qlock(&ramlk);
		if(!raminited)
			ramfsreset_locked();
		qunlock(&ramlk);
	}
}

static ushort
ramallocblk(void)
{
	int i;

	for(i = 0; i < RAMNBLKS; i++){
		if(ramfat[i] == BLK_FREE){
			ramfat[i] = BLK_EOF;
			ramusedblks++;
			return (ushort)i;
		}
	}
	return BLK_FREE;
}

static void
ramfreechain(RamEnt *e)
{
	ushort b, next;

	b = e->headblk;
	e->headblk = BLK_EOF;
	while(b < RAMNBLKS){
		next = ramfat[b];
		ramfat[b] = BLK_FREE;
		if(ramusedblks > 0)
			ramusedblks--;
		b = next;
	}
}

static void
ramtrunc_locked(RamEnt *e, ulong newlen)
{
	ulong needblks, i;
	ushort b, prev, next;

	if(newlen == 0){
		ramfreechain(e);
		e->len = 0;
		e->vers++;
		return;
	}
	if(newlen < e->len){
		needblks = (newlen + RAMBLKSZ - 1) / RAMBLKSZ;
		b = e->headblk;
		prev = BLK_EOF;
		for(i = 0; i < needblks && b < RAMNBLKS; i++){
			prev = b;
			b = ramfat[b];
		}
		if(prev < RAMNBLKS)
			ramfat[prev] = BLK_EOF;
		else
			e->headblk = BLK_EOF;
		while(b < RAMNBLKS){
			next = ramfat[b];
			ramfat[b] = BLK_FREE;
			if(ramusedblks > 0)
				ramusedblks--;
			b = next;
		}
		e->len = newlen;
		e->vers++;
		return;
	}
	if(newlen > e->len){
		/* Extend with zero-filled blocks */
		ulong curblks = (e->len + RAMBLKSZ - 1) / RAMBLKSZ;
		needblks = (newlen + RAMBLKSZ - 1) / RAMBLKSZ;
		if(e->len > 0 && (e->len & (RAMBLKSZ - 1)) != 0){
			/* Zero remainder of last existing block */
			b = e->headblk;
			for(i = 1; i < curblks && b < RAMNBLKS; i++)
				b = ramfat[b];
			if(b < RAMNBLKS){
				ulong boff = e->len & (RAMBLKSZ - 1);
				ulong zlen = RAMBLKSZ - boff;
				if(e->len + zlen > newlen)
					zlen = newlen - e->len;
				psram_memset(blkoff(b) + boff, 0, zlen);
			}
		}
		prev = BLK_EOF;
		b = e->headblk;
		while(b < RAMNBLKS){
			prev = b;
			b = ramfat[b];
		}
		while(curblks < needblks){
			ushort nb = ramallocblk();
			if(nb == BLK_FREE)
				error("psram ramfs full");
			psram_memset(blkoff(nb), 0, RAMBLKSZ);
			if(prev == BLK_EOF)
				e->headblk = nb;
			else
				ramfat[prev] = nb;
			prev = nb;
			curblks++;
		}
		e->len = newlen;
		e->vers++;
	}
}

static Qid
ramqid(int idx)
{
	Qid q;
	RamEnt *e = &raments[idx];

	q.path = QramBase + idx;
	q.vers = e->vers;
	q.type = (e->mode & DMDIR) ? QTDIR : QTFILE;
	return q;
}

static void
filldir(Chan *c, int idx, Dir *dp)
{
	RamEnt *e = &raments[idx];

	kstrcpy(up->genbuf, e->name, sizeof(up->genbuf));
	devdir(c, ramqid(idx), up->genbuf, e->len, eve, e->mode, dp);
}

static int
psramgen(Chan *c, char *name, Dirtab *tab, int ntab, int s, Dir *dp)
{
	int pidx, i;
	Qid q;

	USED(tab);
	USED(ntab);

	ramfsensure();

	if(c->qid.path == Qroot){
		if(s == DEVDOTDOT){
			q = (Qid){Qroot, 0, QTDIR};
			devdir(c, q, "#R", 0, eve, DMDIR|0555, dp);
			return 1;
		}
		if(name != nil){
			if(strcmp(name, "psramctl") == 0){
				q = (Qid){Qctl, 0, QTFILE};
				devdir(c, q, "psramctl", 0, eve, 0666, dp);
				return 1;
			}
			if(strcmp(name, "psram") == 0){
				q = (Qid){Qraw, 0, QTFILE};
				devdir(c, q, "psram", psram_ok() ? PSRAM_RAW_SIZE : 0, eve, 0666, dp);
				return 1;
			}
			if(strcmp(name, "ram") == 0){
				qlock(&ramlk);
				filldir(c, 0, dp);
				qunlock(&ramlk);
				return 1;
			}
			return -1;
		}
		switch(s){
		case 0:
			q = (Qid){Qctl, 0, QTFILE};
			devdir(c, q, "psramctl", 0, eve, 0666, dp);
			return 1;
		case 1:
			q = (Qid){Qraw, 0, QTFILE};
			devdir(c, q, "psram", psram_ok() ? PSRAM_RAW_SIZE : 0, eve, 0666, dp);
			return 1;
		case 2:
			qlock(&ramlk);
			filldir(c, 0, dp);
			qunlock(&ramlk);
			return 1;
		default:
			return -1;
		}
	}

	if(c->qid.path < QramBase || c->qid.path >= QramBase + MAXRAMENT)
		return -1;

	pidx = (int)(c->qid.path - QramBase);
	qlock(&ramlk);
	if(!raments[pidx].inuse || !(raments[pidx].mode & DMDIR)){
		qunlock(&ramlk);
		return -1;
	}

	if(s == DEVDOTDOT){
		if(pidx == 0){
			qunlock(&ramlk);
			q = (Qid){Qroot, 0, QTDIR};
			devdir(c, q, "#R", 0, eve, DMDIR|0555, dp);
			return 1;
		}
		filldir(c, raments[pidx].parent, dp);
		qunlock(&ramlk);
		return 1;
	}

	if(name != nil){
		for(i = 1; i < MAXRAMENT; i++){
			if(raments[i].inuse && raments[i].parent == pidx &&
			   strcmp(raments[i].name, name) == 0){
				filldir(c, i, dp);
				qunlock(&ramlk);
				return 1;
			}
		}
		qunlock(&ramlk);
		return -1;
	}

	for(i = 1; i < MAXRAMENT; i++){
		if(raments[i].inuse && raments[i].parent == pidx){
			if(s-- == 0){
				filldir(c, i, dp);
				qunlock(&ramlk);
				return 1;
			}
		}
	}
	qunlock(&ramlk);
	return -1;
}

static void
psramdevinit(void)
{
	ramfsensure();
}

static Chan*
psramattach(char *spec)
{
	ramfsensure();
	return devattach('R', spec);
}

static Walkqid*
psramwalk(Chan *c, Chan *nc, char **name, int nname)
{
	return devwalk(c, nc, name, nname, nil, 0, psramgen);
}

static int
psramstat(Chan *c, uchar *db, int n)
{
	Dir dir;
	Qid q;
	int idx;

	ramfsensure();
	switch((ulong)c->qid.path){
	case Qroot:
		q = (Qid){Qroot, 0, QTDIR};
		devdir(c, q, "#R", 0, eve, DMDIR|0555, &dir);
		break;
	case Qctl:
		q = (Qid){Qctl, 0, QTFILE};
		devdir(c, q, "psramctl", 0, eve, 0666, &dir);
		break;
	case Qraw:
		q = (Qid){Qraw, 0, QTFILE};
		devdir(c, q, "psram", psram_ok() ? PSRAM_RAW_SIZE : 0, eve, 0666, &dir);
		break;
	default:
		if(c->qid.path < QramBase || c->qid.path >= QramBase + MAXRAMENT)
			error(Enonexist);
		idx = (int)(c->qid.path - QramBase);
		qlock(&ramlk);
		if(!raments[idx].inuse){
			qunlock(&ramlk);
			error(Enonexist);
		}
		filldir(c, idx, &dir);
		qunlock(&ramlk);
		break;
	}
	if(c->flag & CMSG)
		dir.mode |= DMMOUNT;
	n = convD2M(&dir, db, n);
	if(n == 0)
		error(Ebadarg);
	return n;
}

static Chan*
psramopen(Chan *c, int omode)
{
	int idx;

	ramfsensure();
	if(c->qid.type & QTDIR){
		if(openmode(omode) != OREAD)
			error(Eperm);
		c->mode = OREAD;
		c->flag |= COPEN;
		c->offset = 0;
		return c;
	}

	if(c->qid.path == Qctl || c->qid.path == Qraw){
		if(c->qid.path == Qraw && !psram_ok())
			error(Enodev);
		c->mode = openmode(omode);
		c->flag |= COPEN;
		c->offset = 0;
		return c;
	}

	if(c->qid.path < QramBase || c->qid.path >= QramBase + MAXRAMENT)
		error(Enonexist);
	if(!psram_ok())
		error(Enodev);

	idx = (int)(c->qid.path - QramBase);
	qlock(&ramlk);
	if(waserror()){
		qunlock(&ramlk);
		nexterror();
	}
	if(!raments[idx].inuse)
		error(Enonexist);
	if((omode & OTRUNC) && !(raments[idx].mode & DMDIR))
		ramtrunc_locked(&raments[idx], 0);
	poperror();
	qunlock(&ramlk);

	c->mode = openmode(omode);
	c->flag |= COPEN;
	c->offset = 0;
	return c;
}

static void
psramcreate(Chan *c, char *name, int omode, ulong perm)
{
	int pidx, i, slot;
	RamEnt *e;

	ramfsensure();
	if(!psram_ok())
		error(Enodev);
	if(c->qid.path < QramBase || c->qid.path >= QramBase + MAXRAMENT)
		error(Eperm);
	if(!(c->qid.type & QTDIR))
		error(Eperm);
	if(name == nil || name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		error(Ebadarg);
	if(strlen(name) >= RAMNAMELEN)
		error("filename too long");

	pidx = (int)(c->qid.path - QramBase);
	qlock(&ramlk);
	if(waserror()){
		qunlock(&ramlk);
		nexterror();
	}
	if(!raments[pidx].inuse || !(raments[pidx].mode & DMDIR))
		error(Eperm);

	slot = -1;
	for(i = 1; i < MAXRAMENT; i++){
		if(raments[i].inuse){
			if(raments[i].parent == pidx && strcmp(raments[i].name, name) == 0)
				error(Eexist);
		}else if(slot < 0){
			slot = i;
		}
	}
	if(slot < 0)
		error("psram ramfs inode table full");

	e = &raments[slot];
	memset(e, 0, sizeof(*e));
	e->inuse = 1;
	e->parent = (uchar)pidx;
	e->headblk = BLK_EOF;
	if(perm & DMDIR)
		e->mode = DMDIR | (perm & 0777);
	else
		e->mode = perm & 0777;
	e->vers = 1;
	e->len = 0;
	kstrcpy(e->name, name, sizeof(e->name));
	ramnfiles++;
	raments[pidx].vers++;

	c->qid = ramqid(slot);
	c->mode = openmode(omode);
	c->flag |= COPEN;
	c->offset = 0;

	poperror();
	qunlock(&ramlk);
}

static void
psramremove(Chan *c)
{
	int idx, i, pidx;
	RamEnt *e;

	ramfsensure();
	if(c->qid.path <= QramBase || c->qid.path >= QramBase + MAXRAMENT)
		error(Eperm);

	idx = (int)(c->qid.path - QramBase);
	qlock(&ramlk);
	if(waserror()){
		qunlock(&ramlk);
		nexterror();
	}
	e = &raments[idx];
	if(!e->inuse)
		error(Enonexist);
	if(e->mode & DMDIR){
		for(i = 1; i < MAXRAMENT; i++){
			if(raments[i].inuse && raments[i].parent == idx)
				error("directory not empty");
		}
	}
	ramfreechain(e);
	pidx = e->parent;
	e->inuse = 0;
	e->name[0] = '\0';
	e->len = 0;
	if(ramnfiles > 0)
		ramnfiles--;
	raments[pidx].vers++;

	poperror();
	qunlock(&ramlk);
}

static void
psramclose(Chan *c)
{
	if((c->flag & COPEN) && (c->flag & CRCLOSE)){
		if(!waserror()){
			psramremove(c);
			poperror();
		}
	}
}

static long
psramread(Chan *c, void *buf, long n, vlong offset)
{
	uchar *dst = buf;
	uchar id[8];
	char ctlbuf[256];
	long tot, chunk;
	int idx;
	RamEnt *e;
	ulong off, blkidx, boff, i;
	ushort b;

	if(n <= 0)
		return 0;
	if(offset < 0)
		error(Ebadarg);

	if(c->qid.type & QTDIR)
		return devdirread(c, buf, n, nil, 0, psramgen);

	if(c->qid.path == Qctl){
		ulong pused, rused;
		psram_get_id(id);
		pused = psram_pool_used();
		qlock(&ramlk);
		rused = ramusedblks * RAMBLKSZ;
		snprint(ctlbuf, sizeof(ctlbuf),
			"ok %d\n"
			"id %02x%02x%02x%02x%02x%02x%02x%02x\n"
			"baud %lud\n"
			"total %lud\n"
			"pool %lud used %lud free %lud\n"
			"ramfs %lud used %lud free %lud files %lud maxfiles %d\n"
			"raw %lud\n",
			psram_ok(),
			id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7],
			psram_baud(),
			(ulong)PSRAM_SIZE,
			(ulong)PSRAM_POOL_SIZE, pused, (ulong)(PSRAM_POOL_SIZE - pused),
			(ulong)PSRAM_RAMFS_SIZE, rused, (ulong)(PSRAM_RAMFS_SIZE - rused),
			ramnfiles, MAXRAMENT - 1,
			(ulong)PSRAM_RAW_SIZE);
		qunlock(&ramlk);
		return readstr((ulong)offset, buf, n, ctlbuf);
	}

	if(c->qid.path == Qraw){
		if(!psram_ok())
			error(Enodev);
		if(offset >= PSRAM_RAW_SIZE)
			return 0;
		if(offset + n > PSRAM_RAW_SIZE)
			n = (long)(PSRAM_RAW_SIZE - offset);
		psram_read(PSRAM_RAW_OFF + (ulong)offset, dst, (ulong)n);
		return n;
	}

	if(c->qid.path <= QramBase || c->qid.path >= QramBase + MAXRAMENT)
		error(Enonexist);
	if(!psram_ok())
		error(Enodev);

	idx = (int)(c->qid.path - QramBase);
	qlock(&ramlk);
	if(waserror()){
		qunlock(&ramlk);
		nexterror();
	}
	e = &raments[idx];
	if(!e->inuse)
		error(Enonexist);
	if((ulong)offset >= e->len){
		poperror();
		qunlock(&ramlk);
		return 0;
	}
	if((ulong)offset + (ulong)n > e->len)
		n = (long)(e->len - (ulong)offset);

	off = (ulong)offset;
	blkidx = off / RAMBLKSZ;
	boff = off % RAMBLKSZ;
	b = e->headblk;
	for(i = 0; i < blkidx && b < RAMNBLKS; i++)
		b = ramfat[b];

	tot = 0;
	while(tot < n && b < RAMNBLKS){
		chunk = RAMBLKSZ - boff;
		if(chunk > n - tot)
			chunk = n - tot;
		psram_read(blkoff(b) + boff, dst + tot, (ulong)chunk);
		tot += chunk;
		boff = 0;
		b = ramfat[b];
	}

	poperror();
	qunlock(&ramlk);
	return tot;
}

static long
psramwrite(Chan *c, void *buf, long n, vlong offset)
{
	uchar *src = buf;
	Cmdbuf *cb;
	Cmdtab *ct;
	int idx;
	RamEnt *e;
	ulong off, endoff, blkidx, boff, i;
	long tot, chunk;
	ushort b;

	if(n < 0 || offset < 0)
		error(Ebadarg);
	if(c->qid.type & QTDIR)
		error(Eperm);

	if(c->qid.path == Qctl){
		cb = parsecmd(buf, n);
		if(waserror()){
			free(cb);
			nexterror();
		}
		ct = lookupcmd(cb, psramcmd, nelem(psramcmd));
		switch(ct->index){
		case CMclear:
			qlock(&ramlk);
			ramfsreset_locked();
			qunlock(&ramlk);
			break;
		case CMselftest:
			if(psram_selftest_raw() < 0)
				error("psram selftest failed");
			break;
		}
		poperror();
		free(cb);
		return n;
	}

	if(c->qid.path == Qraw){
		if(!psram_ok())
			error(Enodev);
		if(offset >= PSRAM_RAW_SIZE)
			error("write past end of raw psram");
		if(offset + n > PSRAM_RAW_SIZE)
			n = (long)(PSRAM_RAW_SIZE - offset);
		if(n > 0)
			psram_write(PSRAM_RAW_OFF + (ulong)offset, src, (ulong)n);
		return n;
	}

	if(c->qid.path <= QramBase || c->qid.path >= QramBase + MAXRAMENT)
		error(Enonexist);
	if(!psram_ok())
		error(Enodev);
	if(n == 0)
		return 0;

	idx = (int)(c->qid.path - QramBase);
	qlock(&ramlk);
	if(waserror()){
		qunlock(&ramlk);
		nexterror();
	}
	e = &raments[idx];
	if(!e->inuse)
		error(Enonexist);

	off = (ulong)offset;
	endoff = off + (ulong)n;
	if(endoff > PSRAM_RAMFS_SIZE)
		error("psram ramfs full");

	/* Ensure file is extended (with zero-filled gaps if writing past EOF) */
	if(endoff > e->len)
		ramtrunc_locked(e, endoff);

	blkidx = off / RAMBLKSZ;
	boff = off % RAMBLKSZ;
	b = e->headblk;
	for(i = 0; i < blkidx && b < RAMNBLKS; i++)
		b = ramfat[b];

	tot = 0;
	while(tot < n && b < RAMNBLKS){
		chunk = RAMBLKSZ - boff;
		if(chunk > n - tot)
			chunk = n - tot;
		psram_write(blkoff(b) + boff, src + tot, (ulong)chunk);
		tot += chunk;
		boff = 0;
		b = ramfat[b];
	}
	e->vers++;

	poperror();
	qunlock(&ramlk);
	return tot;
}

static int
psramwstat(Chan *c, uchar *dp, int n)
{
	Dir *d;
	RamEnt *e;
	int idx, i;

	if(c->qid.path <= QramBase || c->qid.path >= QramBase + MAXRAMENT)
		error(Eperm);

	idx = (int)(c->qid.path - QramBase);
	d = smalloc(sizeof(*d) + n);
	if(waserror()){
		free(d);
		nexterror();
	}
	n = convM2D(dp, n, d, (char*)&d[1]);
	if(n == 0)
		error(Eshortstat);

	qlock(&ramlk);
	if(waserror()){
		qunlock(&ramlk);
		nexterror();
	}
	e = &raments[idx];
	if(!e->inuse)
		error(Enonexist);

	if(!emptystr(d->name)){
		validwstatname(d->name);
		if(strlen(d->name) >= RAMNAMELEN)
			error("filename too long");
		for(i = 1; i < MAXRAMENT; i++){
			if(i != idx && raments[i].inuse && raments[i].parent == e->parent &&
			   strcmp(raments[i].name, d->name) == 0)
				error(Eexist);
		}
		kstrcpy(e->name, d->name, sizeof(e->name));
		e->vers++;
	}
	if(d->mode != ~0UL){
		e->mode = (e->mode & DMDIR) | (d->mode & 0777);
		e->vers++;
	}
	if(d->length != (vlong)-1 && !(e->mode & DMDIR)){
		if(d->length < 0 || d->length > PSRAM_RAMFS_SIZE)
			error(Ebadarg);
		ramtrunc_locked(e, (ulong)d->length);
	}
	poperror();
	qunlock(&ramlk);

	poperror();
	free(d);
	return n;
}

Dev psramdevtab = {
	'R',
	"psram",

	devreset,
	psramdevinit,
	devshutdown,
	psramattach,
	psramwalk,
	psramstat,
	psramopen,
	psramcreate,
	psramclose,
	psramread,
	devbread,
	psramwrite,
	devbwrite,
	psramremove,
	psramwstat,
};

/*
 * #A - RP2040 MAX98357A I2S Audio device (/dev/audio, /dev/audioctl)
 *
 * Streams 16-bit signed little-endian PCM (mono or stereo) to PIO0 + DMA I2S
 * on GP26 (DIN), GP27 (BCLK), GP28 (LRC). Uses a 64 KB ring buffer allocated
 * from the 4 MB PSRAM kernel pool (zero SRAM buffer cost, ~1.5 s jitter buffer
 * at 22050 Hz mono) + background audioplay kproc for glitch-free Wi-Fi/9P audio.
 */

#include "u.h"
#include "../port/lib.h"
#include "../port/error.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"

enum {
	Qdir = 0,
	Qaudio,
	Qctl,

	AUDBUFSZ = 1048576,	/* 1 MB PSRAM jitter ring buffer (~23.8s @ 22kHz / ~32.7s @ 16kHz mono) */
	AUDPREFILL = 16384,	/* ~370 ms prefill @ 22kHz mono before starting playback */
};

static Dirtab audiodir[] = {
	".",		{Qdir, 0, QTDIR},	0,	0555,
	"audio",	{Qaudio},		0,	0666,
	"audioctl",	{Qctl},			0,	0666,
};

enum {
	CMrate,
	CMchans,
	CMvol,
	CMbeep,
	CMmelody,
	CMplayraw,
};

static Cmdtab audiocmd[] = {
	{CMrate,	"rate",		2},
	{CMchans,	"chans",	2},
	{CMvol,		"vol",		2},
	{CMbeep,	"beep",		0},	/* beep [freq_hz [ms]] */
	{CMmelody,	"melody",	1},
	{CMplayraw,	"playraw",	3},	/* playraw <offset> <nbytes> */
};

static struct {
	QLock	ctllk;		/* serializes audioctl and hardware config */
	QLock	ringlk;		/* protects PSRAM ring pointers & state */
	Rendez	rrend;		/* audioplay kproc waits for data */
	Rendez	wrend;		/* audiowrite / audioclose waits for space/drain */
	ulong	rbase;		/* PSRAM virtual base of 64 KB ring (0 if none) */
	ulong	rpos;		/* monotonic bytes consumed */
	ulong	wpos;		/* monotonic bytes produced */
	int	started;	/* 1 once prefill threshold reached */
	int	draining;	/* 1 when writer closed, drain remainder */
	int	kproc_on;	/* 1 once audioplay kproc spawned */
	int	chans;		/* 1 = mono, 2 = stereo */
	int	vol;		/* 0..100 */
	uchar	rem[4];		/* partial frame bytes across writes */
	int	nrem;
} aud = {
	.chans = 1,
	.vol = 40,
};

static void
play_pcm_bytes(const uchar *src, long n, int chans, int vol)
{
	int fbytes = chans * 2;
	short tmp[128];

	if(n <= 0)
		return;

	if(aud.nrem > 0){
		while(aud.nrem < fbytes && n > 0){
			aud.rem[aud.nrem++] = *src++;
			n--;
		}
		if(aud.nrem == fbytes){
			short f[2];
			f[0] = (short)((ushort)aud.rem[0] | ((ushort)aud.rem[1] << 8));
			if(chans == 2)
				f[1] = (short)((ushort)aud.rem[2] | ((ushort)aud.rem[3] << 8));
			i2s_write_pcm(f, 1, chans, vol);
			aud.nrem = 0;
		}
	}

	while(n >= fbytes){
		int maxf = (int)(sizeof(tmp) / (sizeof(short) * chans));
		int nf = (int)(n / fbytes);
		int i;

		if(nf > maxf)
			nf = maxf;
		for(i = 0; i < nf * chans; i++){
			tmp[i] = (short)((ushort)src[0] | ((ushort)src[1] << 8));
			src += 2;
		}
		i2s_write_pcm(tmp, nf, chans, vol);
		n -= (long)nf * fbytes;
	}

	while(n > 0){
		aud.rem[aud.nrem++] = *src++;
		n--;
	}
}

static int
has_audio_data(void *a)
{
	ulong avail;

	USED(a);
	avail = aud.wpos - aud.rpos;
	if(avail == 0)
		return 0;
	if(aud.started || aud.draining || avail >= AUDPREFILL)
		return 1;
	return 0;
}

static int
has_ring_space(void *a)
{
	USED(a);
	return (aud.wpos - aud.rpos) < AUDBUFSZ;
}

static int
ring_drained(void *a)
{
	USED(a);
	return aud.wpos == aud.rpos;
}

static void
audioplayproc(void *a)
{
	uchar buf[512];
	ulong avail, chunk, off, n1;
	int chans, vol;

	USED(a);
	for(;;){
		sleep(&aud.rrend, has_audio_data, nil);

		qlock(&aud.ringlk);
		avail = aud.wpos - aud.rpos;
		if(avail == 0){
			aud.started = 0;
			qunlock(&aud.ringlk);
			wakeup(&aud.wrend);
			continue;
		}
		aud.started = 1;
		chunk = (avail < sizeof(buf)) ? avail : sizeof(buf);
		off = aud.rpos & (AUDBUFSZ - 1);
		n1 = AUDBUFSZ - off;
		if(n1 >= chunk){
			psram_read(aud.rbase + off, buf, chunk);
		}else{
			psram_read(aud.rbase + off, buf, n1);
			psram_read(aud.rbase, buf + n1, chunk - n1);
		}
		aud.rpos += chunk;
		avail = aud.wpos - aud.rpos;
		chans = aud.chans;
		vol = aud.vol;
		qunlock(&aud.ringlk);
		wakeup(&aud.wrend);

		qlock(&aud.ctllk);
		play_pcm_bytes(buf, (long)chunk, chans, vol);
		if(avail == 0){
			aud.nrem = 0;
			i2s_flush_silence();
			qlock(&aud.ringlk);
			if(aud.wpos == aud.rpos)
				aud.started = 0;
			qunlock(&aud.ringlk);
			wakeup(&aud.wrend);
		}
		qunlock(&aud.ctllk);
	}
}

static void
ensure_ring_kproc(void)
{
	qlock(&aud.ringlk);
	if(aud.rbase == 0 && psram_ok())
		aud.rbase = (ulong)psram_alloc(AUDBUFSZ);
	if(aud.rbase != 0 && !aud.kproc_on){
		aud.kproc_on = 1;
		kproc("audioplay", audioplayproc, nil, 0);
	}
	qunlock(&aud.ringlk);
}

static void
audioinit(void)
{
	/* Hardware init runs in main.c via i2s_init(22050) */
}

static Chan*
audioattach(char *spec)
{
	return devattach('A', spec);
}

static Walkqid*
audiowalk(Chan *c, Chan *nc, char **name, int nname)
{
	return devwalk(c, nc, name, nname, audiodir, nelem(audiodir), devgen);
}

static int
audiostat(Chan *c, uchar *dp, int n)
{
	return devstat(c, dp, n, audiodir, nelem(audiodir), devgen);
}

static Chan*
audioopen(Chan *c, int omode)
{
	if(c->qid.path == Qaudio){
		if(!i2s_ok())
			error(Enodev);
		ensure_ring_kproc();
		qlock(&aud.ringlk);
		aud.draining = 0;
		qunlock(&aud.ringlk);
	}
	return devopen(c, omode, audiodir, nelem(audiodir), devgen);
}

static void
audioclose(Chan *c)
{
	if((c->flag & COPEN) && c->qid.path == Qaudio){
		if(aud.rbase != 0){
			qlock(&aud.ringlk);
			aud.draining = 1;
			qunlock(&aud.ringlk);
			wakeup(&aud.rrend);
			if(!waserror()){
				sleep(&aud.wrend, ring_drained, nil);
				poperror();
			}
			qlock(&aud.ringlk);
			aud.draining = 0;
			qunlock(&aud.ringlk);
		}else{
			qlock(&aud.ctllk);
			aud.nrem = 0;
			i2s_flush_silence();
			qunlock(&aud.ctllk);
		}
	}
}

static long
audioread(Chan *c, void *buf, long n, vlong offset)
{
	char sbuf[224];
	ulong queued;

	if(c->qid.path == Qdir)
		return devdirread(c, buf, n, audiodir, nelem(audiodir), devgen);
	if(c->qid.path == Qctl){
		qlock(&aud.ringlk);
		queued = aud.wpos - aud.rpos;
		qunlock(&aud.ringlk);
		qlock(&aud.ctllk);
		snprint(sbuf, sizeof(sbuf),
			"ok %d\n"
			"pins din=26 bclk=27 lrc=28\n"
			"rate %lud\n"
			"chans %d\n"
			"bits 16\n"
			"enc pcm\n"
			"vol %d\n"
			"psram_ring %d queued %lud\n",
			i2s_ok(),
			i2s_rate(),
			aud.chans,
			aud.vol,
			aud.rbase != 0 ? AUDBUFSZ : 0,
			queued);
		qunlock(&aud.ctllk);
		return readstr((ulong)offset, buf, n, sbuf);
	}
	error(Eperm);
	return 0;
}

static void
play_raw_psram_locked(ulong off, ulong len)
{
	uchar buf[256];

	if(!psram_ok())
		error(Enodev);
	if(off >= PSRAM_RAW_SIZE)
		error(Ebadarg);
	if(off + len > PSRAM_RAW_SIZE)
		len = PSRAM_RAW_SIZE - off;

	aud.nrem = 0;
	while(len > 0){
		ulong chunk = (len < sizeof(buf)) ? len : sizeof(buf);
		psram_read(PSRAM_RAW_OFF + off, buf, chunk);
		play_pcm_bytes(buf, (long)chunk, aud.chans, aud.vol);
		off += chunk;
		len -= chunk;
	}
	aud.nrem = 0;
	i2s_flush_silence();
}

static long
audiowrite(Chan *c, void *buf, long n, vlong offset)
{
	Cmdbuf *cb;
	Cmdtab *ct;
	uchar *src = buf;
	long rem = n;

	USED(offset);
	if(c->qid.type & QTDIR)
		error(Eperm);
	if(!i2s_ok())
		error(Enodev);

	if(c->qid.path == Qaudio){
		if(aud.rbase != 0){
			while(rem > 0){
				ulong space, chunk, off, n1;

				sleep(&aud.wrend, has_ring_space, nil);
				qlock(&aud.ringlk);
				space = AUDBUFSZ - (aud.wpos - aud.rpos);
				if(space == 0){
					qunlock(&aud.ringlk);
					continue;
				}
				chunk = ((ulong)rem < space) ? (ulong)rem : space;
				if(chunk > 2048)
					chunk = 2048;
				off = aud.wpos & (AUDBUFSZ - 1);
				n1 = AUDBUFSZ - off;
				if(n1 >= chunk){
					psram_write(aud.rbase + off, src, chunk);
				}else{
					psram_write(aud.rbase + off, src, n1);
					psram_write(aud.rbase, src + n1, chunk - n1);
				}
				aud.wpos += chunk;
				qunlock(&aud.ringlk);
				wakeup(&aud.rrend);
				src += chunk;
				rem -= (long)chunk;
			}
			return n;
		}

		qlock(&aud.ctllk);
		if(waserror()){
			qunlock(&aud.ctllk);
			nexterror();
		}
		play_pcm_bytes(buf, n, aud.chans, aud.vol);
		poperror();
		qunlock(&aud.ctllk);
		return n;
	}

	if(c->qid.path == Qctl){
		cb = parsecmd(buf, n);
		if(waserror()){
			free(cb);
			nexterror();
		}
		ct = lookupcmd(cb, audiocmd, nelem(audiocmd));
		qlock(&aud.ctllk);
		if(waserror()){
			qunlock(&aud.ctllk);
			nexterror();
		}
		switch(ct->index){
		case CMrate:
			if(i2s_set_rate((ulong)strtoul(cb->f[1], nil, 0)) < 0)
				error(Ebadarg);
			break;
		case CMchans: {
			int ch = atoi(cb->f[1]);
			if(ch != 1 && ch != 2)
				error(Ebadarg);
			aud.chans = ch;
			aud.nrem = 0;
			break;
		}
		case CMvol: {
			int v = atoi(cb->f[1]);
			if(v < 0 || v > 100)
				error(Ebadarg);
			aud.vol = v;
			break;
		}
		case CMbeep: {
			int freq = (cb->nf >= 2) ? atoi(cb->f[1]) : 440;
			int ms = (cb->nf >= 3) ? atoi(cb->f[2]) : 250;
			if(freq < 40 || freq > 12000 || ms < 10 || ms > 5000)
				error(Ebadarg);
			i2s_tone(freq, ms, aud.vol);
			break;
		}
		case CMmelody:
			i2s_melody(aud.vol);
			break;
		case CMplayraw: {
			ulong off = strtoul(cb->f[1], nil, 0);
			ulong len = strtoul(cb->f[2], nil, 0);
			play_raw_psram_locked(off, len);
			break;
		}
		}
		poperror();
		qunlock(&aud.ctllk);
		poperror();
		free(cb);
		return n;
	}

	error(Eperm);
	return 0;
}

Dev audiodevtab = {
	'A',
	"audio",

	devreset,
	audioinit,
	devshutdown,
	audioattach,
	audiowalk,
	audiostat,
	audioopen,
	devcreate,
	audioclose,
	audioread,
	devbread,
	audiowrite,
	devbwrite,
	devremove,
	devwstat,
};

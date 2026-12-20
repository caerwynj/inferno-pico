/*
 * #A - RP2040 Full-Duplex I2S Audio device (/dev/audio, /dev/audioctl)
 *
 * Output (Speaker): MAX98357A on GP26 (DIN), GP27 (BCLK), GP28 (LRC)
 *   - PIO0 SM0 + DMA, 1 MB PSRAM TX jitter ring buffer + audioplay kproc
 * Input (Microphone): INMP441 MEMS mic on GP2 (SCK), GP3 (WS), GP4 (SD)
 *   - PIO0 SM1 + 2 chained ping-pong DMAs, 512 KB PSRAM RX ring + audiorec kproc
 *
 * Both streams carry 16-bit signed little-endian PCM (mono or stereo).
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

	AUDBUFSZ = 1048576,	/* 1 MB PSRAM TX ring (~23.8s @ 22kHz mono) */
	AUDPREFILL = 32768,	/* ~740 ms prefill @ 22kHz mono before playback */
	MICBUFSZ = 524288,	/* 512 KB PSRAM RX ring (~16.4s @ 16kHz mono) */
};

static Dirtab audiodir[] = {
	".",		{Qdir, 0, QTDIR},	0,	0555,
	"audio",	{Qaudio},		0,	0666,
	"audioctl",	{Qctl},			0,	0666,
};

enum {
	CMrate,
	CMinrate,
	CMchans,
	CMinchans,
	CMvol,
	CMmicgain,
	CMmicchan,
	CMbeep,
	CMmelody,
	CMplayraw,
};

static Cmdtab audiocmd[] = {
	{CMrate,	"rate",		2},
	{CMinrate,	"inrate",	2},
	{CMchans,	"chans",	2},
	{CMinchans,	"inchans",	2},
	{CMvol,		"vol",		2},
	{CMmicgain,	"micgain",	2},
	{CMmicchan,	"micchan",	2},
	{CMbeep,	"beep",		0},	/* beep [freq_hz [ms]] */
	{CMmelody,	"melody",	1},
	{CMplayraw,	"playraw",	3},	/* playraw <offset> <nbytes> */
};

static struct {
	/* Speaker TX state */
	QLock	ctllk;		/* serializes audioctl and TX hardware config */
	QLock	ringlk;		/* protects TX PSRAM ring pointers & state */
	Rendez	rrend;		/* audioplay kproc waits for TX data */
	Rendez	wrend;		/* audiowrite / audioclose waits for space/drain */
	ulong	rbase;		/* PSRAM virtual base of 1 MB TX ring */
	ulong	rpos;		/* monotonic TX bytes consumed */
	ulong	wpos;		/* monotonic TX bytes produced */
	int	started;	/* 1 once prefill threshold reached */
	int	draining;	/* 1 when writer closed, drain remainder */
	int	kproc_on;	/* 1 once audioplay kproc spawned */
	int	tx_writers;	/* active open writers */
	int	chans;		/* TX channels: 1 = mono, 2 = stereo */
	int	vol;		/* TX volume: 0..100 */
	uchar	rem[4];		/* partial TX frame bytes across writes */
	int	nrem;

	/* Microphone RX state */
	QLock	rxringlk;	/* protects RX PSRAM ring pointers & state */
	Rendez	rxstartrend;	/* audiorec kproc waits for readers */
	Rendez	rxrend;		/* audioread waits for RX data */
	Rendez	mictick;	/* audiorec waits for DMA ping-pong slot */
	ulong	rxbase;		/* PSRAM virtual base of 512 KB RX ring */
	ulong	rx_rpos;	/* monotonic RX bytes consumed */
	ulong	rx_wpos;	/* monotonic RX bytes produced */
	ulong	rx_overruns;	/* dropped buffers or ring wrap overruns */
	int	rx_readers;	/* active open readers */
	int	rx_active;	/* 1 while mic capture should run */
	int	rx_kproc_on;	/* 1 once audiorec kproc spawned */
	int	inchans;	/* RX channels: 1 = mono, 2 = stereo */
	int	micgain;	/* RX gain multiplier: 1..64 */
	int	micchan;	/* 0 = auto (L+R), 1 = left, 2 = right */
} aud = {
	.chans = 1,
	.vol = 60,
	.inchans = 1,
	.micgain = 32,
	.micchan = 0,
};

/* --- TX (Speaker) helpers --- */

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
ensure_tx_kproc(void)
{
	int spawn = 0;

	qlock(&aud.ringlk);
	if(aud.rbase == 0 && psram_ok())
		aud.rbase = (ulong)psram_alloc(AUDBUFSZ);
	if(aud.rbase != 0 && !aud.kproc_on){
		aud.kproc_on = 1;
		spawn = 1;
	}
	qunlock(&aud.ringlk);

	if(spawn){
		if(waserror()){
			qlock(&aud.ringlk);
			aud.kproc_on = 0;
			qunlock(&aud.ringlk);
			nexterror();
		}
		kproc("audioplay", audioplayproc, nil, 0);
		poperror();
	}
}

/* --- RX (Microphone) helpers --- */

static int
rx_is_active(void *a)
{
	USED(a);
	return aud.rx_active != 0;
}

static int
has_rx_data(void *a)
{
	USED(a);
	return !aud.rx_active || (aud.rx_wpos - aud.rx_rpos) > 0;
}

static int
mic_slot_ready(void *a)
{
	int slot = *(int*)a;
	return !aud.rx_active || !i2s_mic_dma_busy(slot);
}

static short mic_pcm_scratch[256];

static void
audiorecproc(void *a)
{
	int slot, warmup;
	int inchans, micchan, micgain;
	int nshorts;
	ulong nbytes, avail, off, n1;

	USED(a);
	for(;;){
		sleep(&aud.rxstartrend, rx_is_active, nil);

		i2s_mic_start();
		slot = 0;
		warmup = 32;	/* discard ~256 ms INMP441 wake-up settling */

		while(aud.rx_active){
			while(aud.rx_active && i2s_mic_dma_busy(slot))
				tsleep(&aud.mictick, mic_slot_ready, &slot, 5);
			if(!aud.rx_active)
				break;

			/* Check if the peer ping-pong channel also finished (overrun) */
			if(!i2s_mic_dma_busy(slot ^ 1)){
				qlock(&aud.rxringlk);
				aud.rx_overruns++;
				qunlock(&aud.rxringlk);
				i2s_mic_stop();
				i2s_mic_start();
				slot = 0;
				continue;
			}

			inchans = aud.inchans;
			micchan = aud.micchan;
			micgain = aud.micgain;
			nshorts = i2s_mic_extract(slot, inchans, micchan, micgain,
				mic_pcm_scratch, nelem(mic_pcm_scratch));

			/* Re-arm this DMA channel so the active peer chains back cleanly */
			i2s_mic_dma_rearm(slot);
			slot ^= 1;

			if(warmup > 0){
				warmup--;
				continue;
			}
			if(nshorts <= 0)
				continue;

			nbytes = (ulong)nshorts * 2;
			qlock(&aud.rxringlk);
			if(aud.rxbase != 0){
				avail = aud.rx_wpos - aud.rx_rpos;
				if(avail + nbytes > MICBUFSZ){
					/* Drop oldest data to keep live capture rolling */
					aud.rx_rpos = aud.rx_wpos + nbytes - MICBUFSZ;
					aud.rx_overruns++;
				}
				off = aud.rx_wpos & (MICBUFSZ - 1);
				n1 = MICBUFSZ - off;
				if(n1 >= nbytes){
					psram_write(aud.rxbase + off, mic_pcm_scratch, nbytes);
				}else{
					psram_write(aud.rxbase + off, mic_pcm_scratch, n1);
					psram_write(aud.rxbase, (uchar*)mic_pcm_scratch + n1, nbytes - n1);
				}
				aud.rx_wpos += nbytes;
			}
			qunlock(&aud.rxringlk);
			wakeup(&aud.rxrend);
		}

		i2s_mic_stop();
		wakeup(&aud.rxrend);
	}
}

static void
ensure_rx_kproc(void)
{
	int spawn = 0;

	qlock(&aud.rxringlk);
	if(aud.rxbase == 0 && psram_ok())
		aud.rxbase = (ulong)psram_alloc(MICBUFSZ);
	if(aud.rxbase != 0 && !aud.rx_kproc_on){
		aud.rx_kproc_on = 1;
		spawn = 1;
	}
	qunlock(&aud.rxringlk);

	if(spawn){
		if(waserror()){
			qlock(&aud.rxringlk);
			aud.rx_kproc_on = 0;
			qunlock(&aud.rxringlk);
			nexterror();
		}
		kproc("audiorec", audiorecproc, nil, 0);
		poperror();
	}
}

/* --- Inferno Dev interface --- */

static void
audioinit(void)
{
	/* Hardware init runs in main.c via i2s_init(22050) and i2s_mic_init(16000) */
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
	int m = omode & 3;
	int wantread = (m == OREAD || m == ORDWR);
	int wantwrite = (m == OWRITE || m == ORDWR);

	if(c->qid.path == Qaudio){
		if(wantwrite){
			if(!i2s_ok())
				error(Enodev);
			ensure_tx_kproc();
			qlock(&aud.ringlk);
			aud.tx_writers++;
			aud.draining = 0;
			qunlock(&aud.ringlk);
		}
		if(wantread){
			if(!i2s_mic_ok() || !psram_ok())
				error(Enodev);
			ensure_rx_kproc();
			if(aud.rxbase == 0)
				error(Enomem);
			qlock(&aud.rxringlk);
			if(aud.rx_readers == 0){
				aud.rx_rpos = 0;
				aud.rx_wpos = 0;
				aud.rx_active = 1;
			}
			aud.rx_readers++;
			qunlock(&aud.rxringlk);
			wakeup(&aud.rxstartrend);
		}
	}
	return devopen(c, omode, audiodir, nelem(audiodir), devgen);
}

static void
audioclose(Chan *c)
{
	int m, wasread, waswrite;

	if((c->flag & COPEN) == 0 || c->qid.path != Qaudio)
		return;

	m = c->mode & 3;
	wasread = (m == OREAD || m == ORDWR);
	waswrite = (m == OWRITE || m == ORDWR);

	if(waswrite){
		if(aud.rbase != 0){
			int lastw = 0;
			qlock(&aud.ringlk);
			if(aud.tx_writers > 0)
				aud.tx_writers--;
			if(aud.tx_writers == 0){
				aud.draining = 1;
				lastw = 1;
			}
			qunlock(&aud.ringlk);
			if(lastw){
				wakeup(&aud.rrend);
				if(!waserror()){
					sleep(&aud.wrend, ring_drained, nil);
					poperror();
				}
				qlock(&aud.ringlk);
				aud.draining = 0;
				qunlock(&aud.ringlk);
			}
		}else{
			qlock(&aud.ctllk);
			aud.nrem = 0;
			i2s_flush_silence();
			qunlock(&aud.ctllk);
		}
	}

	if(wasread){
		qlock(&aud.rxringlk);
		if(aud.rx_readers > 0)
			aud.rx_readers--;
		if(aud.rx_readers == 0)
			aud.rx_active = 0;
		qunlock(&aud.rxringlk);
		wakeup(&aud.mictick);
		wakeup(&aud.rxrend);
	}
}

static const char*
micchanstr(int m)
{
	if(m == 1) return "left";
	if(m == 2) return "right";
	return "auto";
}

static long
audioread(Chan *c, void *buf, long n, vlong offset)
{
	char sbuf[320];
	ulong txq, rxq, rxov;

	if(c->qid.path == Qdir)
		return devdirread(c, buf, n, audiodir, nelem(audiodir), devgen);

	if(c->qid.path == Qctl){
		qlock(&aud.ringlk);
		txq = aud.wpos - aud.rpos;
		qunlock(&aud.ringlk);
		qlock(&aud.rxringlk);
		rxq = aud.rx_wpos - aud.rx_rpos;
		rxov = aud.rx_overruns;
		qunlock(&aud.rxringlk);
		qlock(&aud.ctllk);
		snprint(sbuf, sizeof(sbuf),
			"ok %d\n"
			"out pins din=26 bclk=27 lrc=28 rate %lud chans %d bits 16 enc pcm vol %d ring %d queued %lud\n"
			"in ok %d pins sck=2 ws=3 sd=4 rate %lud chans %d bits 16 enc pcm gain %d chan %s peak %d ring %d queued %lud overruns %lud\n",
			i2s_ok(),
			i2s_rate(),
			aud.chans,
			aud.vol,
			aud.rbase != 0 ? AUDBUFSZ : 0,
			txq,
			i2s_mic_ok(),
			i2s_mic_rate(),
			aud.inchans,
			aud.micgain,
			micchanstr(aud.micchan),
			i2s_mic_peak(),
			aud.rxbase != 0 ? MICBUFSZ : 0,
			rxq,
			rxov);
		qunlock(&aud.ctllk);
		return readstr((ulong)offset, buf, n, sbuf);
	}

	if(c->qid.path == Qaudio){
		ulong avail, chunk, off, n1;

		if(!i2s_mic_ok() || aud.rxbase == 0)
			error(Enodev);
		if(n <= 0)
			return 0;

		for(;;){
			sleep(&aud.rxrend, has_rx_data, nil);
			qlock(&aud.rxringlk);
			avail = aud.rx_wpos - aud.rx_rpos;
			if(avail > 0){
				chunk = ((ulong)n < avail) ? (ulong)n : avail;
				/* Keep reads aligned to 2-byte (or 4-byte stereo) frame boundaries */
				if(aud.inchans == 2)
					chunk &= ~3UL;
				else
					chunk &= ~1UL;
				if(chunk == 0){
					qunlock(&aud.rxringlk);
					continue;
				}
				off = aud.rx_rpos & (MICBUFSZ - 1);
				n1 = MICBUFSZ - off;
				if(n1 >= chunk){
					psram_read(aud.rxbase + off, buf, chunk);
				}else{
					psram_read(aud.rxbase + off, buf, n1);
					psram_read(aud.rxbase, (uchar*)buf + n1, chunk - n1);
				}
				aud.rx_rpos += chunk;
				qunlock(&aud.rxringlk);
				return (long)chunk;
			}
			if(!aud.rx_active){
				qunlock(&aud.rxringlk);
				return 0;
			}
			qunlock(&aud.rxringlk);
		}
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
	if(!i2s_ok() && c->qid.path == Qaudio)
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
		case CMinrate:
			if(i2s_mic_set_rate((ulong)strtoul(cb->f[1], nil, 0)) < 0)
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
		case CMinchans: {
			int ch = atoi(cb->f[1]);
			if(ch != 1 && ch != 2)
				error(Ebadarg);
			aud.inchans = ch;
			break;
		}
		case CMvol: {
			int v = atoi(cb->f[1]);
			if(v < 0 || v > 100)
				error(Ebadarg);
			aud.vol = v;
			break;
		}
		case CMmicgain: {
			int g = atoi(cb->f[1]);
			if(g < 1 || g > 128)
				error(Ebadarg);
			aud.micgain = g;
			break;
		}
		case CMmicchan:
			if(strcmp(cb->f[1], "auto") == 0)
				aud.micchan = 0;
			else if(strcmp(cb->f[1], "left") == 0)
				aud.micchan = 1;
			else if(strcmp(cb->f[1], "right") == 0)
				aud.micchan = 2;
			else
				error(Ebadarg);
			break;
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

/*
 * Inferno screen, framebuffer, and console driver for ClockworkPi PicoCalc
 * (320x320 RGB16 in 8 MB external SPI PSRAM, flushed over hardware SPI1).
 *
 * Mirrors kernel print(), /dev/cons (shell), and typed character echo to the
 * PicoCalc LCD via screenputs:
 *   - Synchronously during early boot (before scheduler starts)
 *   - Via a ring buffer + screencons kproc once init0() runs, so UART0 IRQ
 *     echo() never performs SPI/PSRAM I/O and writes batch into one SPI flush.
 *   - Automatically yields the screen whenever a /dev/draw client is active.
 */

#include "u.h"
#include "../port/lib.h"
#include "mem.h"
#include "dat.h"
#include "fns.h"

#define Image	IMAGE
#include <draw.h>
#include <memdraw.h>
#include <cursor.h>
#include <psram.h>

#include "screen.h"

enum {
	Wid	= 320,
	Ht	= 320,
	Depth	= 16,
	Tabstop	= 4,
	Scroll	= 6,
	Conbufsz = 512,
};

Cursor arrow = {
	{ -1, -1 },
	{ 0xFF, 0xFF, 0x80, 0x01, 0x80, 0x02, 0x80, 0x0C,
	  0x80, 0x10, 0x80, 0x10, 0x80, 0x08, 0x80, 0x04,
	  0x80, 0x02, 0x80, 0x01, 0x80, 0x02, 0x8C, 0x04,
	  0x92, 0x08, 0x91, 0x10, 0xA0, 0xA0, 0xC0, 0x40,
	},
	{ 0x00, 0x00, 0x7F, 0xFE, 0x7F, 0xFC, 0x7F, 0xF0,
	  0x7F, 0xE0, 0x7F, 0xE0, 0x7F, 0xF0, 0x7F, 0xF8,
	  0x7F, 0xFC, 0x7F, 0xFE, 0x7F, 0xFC, 0x73, 0xF8,
	  0x61, 0xF0, 0x60, 0xE0, 0x40, 0x40, 0x00, 0x00,
	},
};

Memimage *gscreen;
Cursorinfo cursor;

static Memdata xgdata;
static Memimage xgscreen = {
	{ 0, 0, Wid, Ht },	/* r */
	{ 0, 0, Wid, Ht },	/* clipr */
	Depth,			/* depth */
	3,			/* nchan */
	RGB16,			/* chan */
	nil,			/* cmap */
	&xgdata,		/* data */
	0,			/* zero */
	0,			/* width in ulongs */
	nil,			/* layer */
	0,			/* flags */
};

static QLock flushlock;

/*
 * Static 1x1 SRAM solid color swatches (RGB565 little-endian) so console
 * drawing requires zero PSRAM reads for colors.
 */
static ushort c_bg_pix   = 0x0084;	/* #001020 dark navy */
static ushort c_fg_pix   = 0xE79F;	/* #E0F0FF crisp white-blue */
static ushort c_hdr_pix  = 0x118C;	/* #103060 header bar blue */
static ushort c_cur_pix  = 0x07FF;	/* #00FFFF cyan accent/cursor */

static Memdata md_bg  = { nil, (uchar*)&c_bg_pix,  1, nil, 0 };
static Memdata md_fg  = { nil, (uchar*)&c_fg_pix,  1, nil, 0 };
static Memdata md_hdr = { nil, (uchar*)&c_hdr_pix, 1, nil, 0 };
static Memdata md_cur = { nil, (uchar*)&c_cur_pix, 1, nil, 0 };

static Memimage *conbg;
static Memimage *confg;
static Memimage *conhdr;
static Memimage *concur;
static Memsubfont *memdefont;

static Rectangle conwin;
static Point curpos;
static int fonth;
static int spacew;
static int xstack[80];
static int xsp;
static int cursor_drawn;

/* Asynchronous console ring buffer for IRQ-safe screenputs */
static char conbuf[Conbufsz];
static uint conr, conw;
static Lock conlock;
static Rendez conrend;
static int conkproc_started;

static Memimage*
mkswatch(Memdata *md)
{
	Memimage *im;

	im = allocmemimaged(Rect(0, 0, 1, 1), RGB16, md);
	if(im != nil){
		im->flags |= Frepl;
		im->clipr = gscreen->r;
	}
	return im;
}

static void
dirtyadd(Rectangle *dirty, Rectangle r)
{
	if(Dx(r) <= 0 || Dy(r) <= 0)
		return;
	if(Dx(*dirty) <= 0 || Dy(*dirty) <= 0){
		*dirty = r;
		return;
	}
	if(r.min.x < dirty->min.x) dirty->min.x = r.min.x;
	if(r.min.y < dirty->min.y) dirty->min.y = r.min.y;
	if(r.max.x > dirty->max.x) dirty->max.x = r.max.x;
	if(r.max.y > dirty->max.y) dirty->max.y = r.max.y;
}

static void
conerasecursor(Rectangle *dirty)
{
	Rectangle r;

	if(!cursor_drawn)
		return;
	r = Rect(curpos.x, curpos.y + fonth - 2, curpos.x + spacew, curpos.y + fonth);
	if(rectclip(&r, conwin)){
		memimagedraw(gscreen, r, conbg, ZP, nil, ZP, S);
		dirtyadd(dirty, r);
	}
	cursor_drawn = 0;
}

static void
condrawcursor(Rectangle *dirty)
{
	Rectangle r;

	r = Rect(curpos.x, curpos.y + fonth - 2, curpos.x + spacew, curpos.y + fonth);
	if(rectclip(&r, conwin)){
		memimagedraw(gscreen, r, concur, ZP, nil, ZP, S);
		dirtyadd(dirty, r);
		cursor_drawn = 1;
	}
}

static void
conscroll(Rectangle *dirty)
{
	uchar rowbuf[160];
	int o, y, stride, rowbytes, off, chunk;
	ulong base, src, dst;
	Rectangle clrr;

	o = Scroll * fonth;
	if(o >= Dy(conwin))
		o = fonth;

	stride = gscreen->width * sizeof(ulong);
	rowbytes = Dx(conwin) * 2;
	base = (ulong)gscreen->data->bdata + (ulong)conwin.min.x * 2UL;

	for(y = conwin.min.y; y < conwin.max.y - o; y++){
		src = base + (ulong)(y + o) * (ulong)stride;
		dst = base + (ulong)y * (ulong)stride;
		for(off = 0; off < rowbytes; off += chunk){
			chunk = rowbytes - off;
			if(chunk > (int)sizeof(rowbuf))
				chunk = sizeof(rowbuf);
			psram_read(src + off, rowbuf, (ulong)chunk);
			psram_write(dst + off, rowbuf, (ulong)chunk);
		}
	}

	clrr = Rect(conwin.min.x, conwin.max.y - o, conwin.max.x, conwin.max.y);
	memimagedraw(gscreen, clrr, conbg, ZP, nil, ZP, S);
	curpos.y -= o;
	if(curpos.y < conwin.min.y)
		curpos.y = conwin.min.y;
	dirtyadd(dirty, conwin);
}

static void
conputc(char *buf, Rectangle *dirty)
{
	int w, pos;
	Point p;
	Rectangle r;

	switch(buf[0]){
	case '\n':
		curpos.y += fonth;
		if(curpos.y + fonth > conwin.max.y)
			conscroll(dirty);
		xsp = 0;
		curpos.x = conwin.min.x;
		break;
	case '\r':
		xsp = 0;
		curpos.x = conwin.min.x;
		break;
	case '\t':
		if(curpos.x >= conwin.max.x - Tabstop * spacew){
			conputc("\n", dirty);
		}
		pos = (curpos.x - conwin.min.x) / spacew;
		pos = Tabstop - (pos % Tabstop);
		if(xsp < nelem(xstack))
			xstack[xsp++] = curpos.x;
		r = Rect(curpos.x, curpos.y, curpos.x + pos * spacew, curpos.y + fonth);
		if(r.max.x > conwin.max.x)
			r.max.x = conwin.max.x;
		memimagedraw(gscreen, r, conbg, ZP, nil, ZP, S);
		dirtyadd(dirty, r);
		curpos.x = r.max.x;
		break;
	case '\b':
		if(xsp <= 0)
			break;
		xsp--;
		r = Rect(xstack[xsp], curpos.y, curpos.x, curpos.y + fonth);
		memimagedraw(gscreen, r, conbg, ZP, nil, ZP, S);
		dirtyadd(dirty, r);
		curpos.x = xstack[xsp];
		break;
	case '\0':
		break;
	default:
		p = memsubfontwidth(memdefont, buf);
		w = p.x;
		if(w <= 0)
			break;
		if(curpos.x + w > conwin.max.x){
			conputc("\n", dirty);
		}
		if(xsp < nelem(xstack))
			xstack[xsp++] = curpos.x;
		r = Rect(curpos.x, curpos.y, curpos.x + w, curpos.y + fonth);
		memimagedraw(gscreen, r, conbg, ZP, nil, ZP, S);
		memimagestring(gscreen, curpos, confg, ZP, memdefont, buf);
		dirtyadd(dirty, r);
		curpos.x += w;
		break;
	}
}

static void
conrender(char *s, int n)
{
	Rectangle dirty;
	Rune r;
	char buf[UTFmax + 1];
	int i;

	if(gscreen == nil || memdefont == nil || n <= 0)
		return;
	if(drawactiveclients() > 0)
		return;

	dirty = Rect(0, 0, 0, 0);
	conerasecursor(&dirty);

	while(n > 0){
		i = chartorune(&r, s);
		if(i <= 0){
			s++;
			n--;
			continue;
		}
		if(i > n)
			i = n;
		memmove(buf, s, i);
		buf[i] = 0;
		s += i;
		n -= i;
		conputc(buf, &dirty);
	}

	condrawcursor(&dirty);
	if(Dx(dirty) > 0 && Dy(dirty) > 0)
		flushmemscreen(dirty);
}

static int
conhasdata(void *arg)
{
	USED(arg);
	return conr != conw;
}

static inline int
in_irq(void)
{
	ulong ipsr;
	__asm__ volatile ("mrs %0, ipsr" : "=r" (ipsr));
	return (ipsr & 0x3FUL) != 0;
}

static void
screenconsproc(void *arg)
{
	char tmp[128];
	int n;

	USED(arg);
	for(;;){
		tsleep(&conrend, conhasdata, nil, 10);
		picocalc_kbd_poll();
		usb_mouse_poll();
		for(;;){
			n = 0;
			ilock(&conlock);
			while(n < (int)sizeof(tmp) && conr != conw){
				tmp[n++] = conbuf[conr % Conbufsz];
				conr++;
			}
			iunlock(&conlock);
			if(n == 0)
				break;
			conrender(tmp, n);
		}
	}
}

static void
picocalc_screenputs(char *s, int n)
{
	int i;

	if(gscreen == nil || memdefont == nil || n <= 0)
		return;

	if(!conkproc_started){
		if(islo() && !in_irq())
			conrender(s, n);
		return;
	}

	ilock(&conlock);
	for(i = 0; i < n; i++){
		if(conw - conr >= Conbufsz)
			conr++;		/* drop oldest byte if overrun */
		conbuf[conw % Conbufsz] = s[i];
		conw++;
	}
	iunlock(&conlock);
	if(!in_irq())
		wakeup(&conrend);
}

static void
screenwin(void)
{
	Rectangle hr;

	conbg  = mkswatch(&md_bg);
	confg  = mkswatch(&md_fg);
	conhdr = mkswatch(&md_hdr);
	concur = mkswatch(&md_cur);
	if(conbg == nil || confg == nil || conhdr == nil || concur == nil)
		return;

	memdefont = getmemdefont();
	if(memdefont == nil){
		print("screen: getmemdefont failed\n");
		return;
	}

	fonth = memdefont->height;
	spacew = memdefont->info[' '].width;
	if(spacew <= 0)
		spacew = 7;

	/* Background and compact header bar */
	memimagedraw(gscreen, gscreen->r, conbg, ZP, nil, ZP, S);
	hr = Rect(0, 0, Wid, fonth + 6);
	memimagedraw(gscreen, hr, conhdr, ZP, nil, ZP, S);
	memimagedraw(gscreen, Rect(0, hr.max.y, Wid, hr.max.y + 1), concur, ZP, nil, ZP, S);
	memimagestring(gscreen, Pt(6, 3), confg, ZP, memdefont, "Inferno OS - PicoCalc");

	conwin = Rect(4, hr.max.y + 4, Wid - 4, Ht - 4);
	conwin.max.y = conwin.min.y + ((Dy(conwin) / fonth) * fonth);
	curpos = conwin.min;
	xsp = 0;
	cursor_drawn = 0;

	flushmemscreen(gscreen->r);
}

void
screenconsinit(void)
{
	if(gscreen == nil || memdefont == nil || conkproc_started)
		return;
	conkproc_started = 1;
	kproc("screencons", screenconsproc, nil, 0);
}

void
screeninit(void)
{
	ulong fbbytes;
	uchar *fb;

	if(!psram_ok()){
		print("screeninit: PSRAM unavailable, skipping framebuffer\n");
		return;
	}

	lcd_pico_init();

	xgscreen.r = Rect(0, 0, Wid, Ht);
	xgscreen.clipr = xgscreen.r;
	memsetchan(&xgscreen, RGB16);
	xgscreen.width = wordsperline(xgscreen.r, xgscreen.depth);
	fbbytes = xgscreen.width * sizeof(ulong) * Ht;

	fb = poolalloc(imagmem, fbbytes);
	if(fb == nil){
		print("screeninit: failed to allocate %lud byte framebuffer in PSRAM\n", fbbytes);
		return;
	}

	xgdata.base = (ulong*)fb;
	xgdata.bdata = fb;
	xgdata.ref = 1;
	xgdata.allocd = 0;

	gscreen = &xgscreen;
	conf.monitor = 1;

	memimageinit();
	cursor.Cursor = arrow;
	lcd_pico_set_cursor_shape(arrow.offset.x, arrow.offset.y, arrow.clr, arrow.set);
	lcd_pico_set_cursor_pos(Wid / 2, Ht / 2, 0, 0);
	screenwin();
	if(memdefont != nil)
		screenputs = picocalc_screenputs;

	print("screen: %dx%dx%d RGB16 framebuffer in PSRAM at %p (%lud bytes)\n",
		Wid, Ht, Depth, fb, fbbytes);
}

void
flushmemscreen(Rectangle r)
{
	int stride;

	if(gscreen == nil || gscreen->data == nil || gscreen->data->bdata == nil)
		return;
	if(!rectclip(&r, gscreen->r))
		return;
	if(Dx(r) <= 0 || Dy(r) <= 0)
		return;

	stride = gscreen->width * sizeof(ulong);
	if(up != nil)
		qlock(&flushlock);
	lcd_pico_flush_rgb565(r.min.x, r.min.y, r.max.x, r.max.y,
		(ulong)gscreen->data->bdata, stride,
		IS_PSRAM(gscreen->data->bdata));
	if(up != nil)
		qunlock(&flushlock);
}

uchar*
attachscreen(Rectangle *r, ulong *chan, int *d, int *width, int *softscreen)
{
	if(gscreen == nil)
		return nil;

	*r = gscreen->r;
	*d = gscreen->depth;
	*chan = gscreen->chan;
	*width = gscreen->width;
	*softscreen = 1;

	return gscreen->data->bdata;
}

void
getcolor(ulong p, ulong *pr, ulong *pg, ulong *pb)
{
	USED(p); USED(pr); USED(pg); USED(pb);
}

int
setcolor(ulong p, ulong r, ulong g, ulong b)
{
	USED(p); USED(r); USED(g); USED(b);
	return 0;
}

void
blankscreen(int blank)
{
	if(up != nil)
		qlock(&flushlock);
	lcd_pico_blank(blank);
	if(up != nil)
		qunlock(&flushlock);
}

static int curs_vis = 0;
static int curs_x = Wid / 2;
static int curs_y = Ht / 2;
static int curs_mode = 0;
static Rectangle curs_prevr;

static Rectangle
cursrect(int x, int y)
{
	return Rect(x + cursor.offset.x, y + cursor.offset.y,
		x + cursor.offset.x + CURSWID, y + cursor.offset.y + CURSHGT);
}

static void
cursflush(Rectangle oldr, int hadold, Rectangle newr, int hasnew)
{
	if(gscreen == nil)
		return;
	if(hadold && hasnew){
		if(rectXrect(oldr, newr)){
			combinerect(&oldr, newr);
			flushmemscreen(oldr);
		}else{
			flushmemscreen(oldr);
			flushmemscreen(newr);
		}
	}else if(hadold){
		flushmemscreen(oldr);
	}else if(hasnew){
		flushmemscreen(newr);
	}
}

void
cursorenable(void)
{
	int had;
	Rectangle oldr, newr;

	had = curs_vis;
	oldr = curs_prevr;
	curs_vis = 1;
	newr = cursrect(curs_x, curs_y);
	curs_prevr = newr;
	lcd_pico_set_cursor_pos(curs_x, curs_y, 1, curs_mode);
	cursflush(oldr, had, newr, 1);
}

void
cursordisable(void)
{
	int had;
	Rectangle oldr;

	had = curs_vis;
	oldr = curs_prevr;
	curs_vis = 0;
	lcd_pico_set_cursor_pos(curs_x, curs_y, 0, curs_mode);
	cursflush(oldr, had, Rect(0, 0, 0, 0), 0);
}

void
cursormove(int x, int y)
{
	Rectangle oldr, newr;

	if(x < 0) x = 0;
	if(x >= Wid) x = Wid - 1;
	if(y < 0) y = 0;
	if(y >= Ht) y = Ht - 1;
	oldr = curs_prevr;
	curs_x = x;
	curs_y = y;
	newr = cursrect(curs_x, curs_y);
	curs_prevr = newr;
	lcd_pico_set_cursor_pos(curs_x, curs_y, curs_vis, curs_mode);
	if(curs_vis)
		cursflush(oldr, 1, newr, 1);
}

void
cursormode(int on)
{
	Rectangle r;

	curs_mode = on ? 1 : 0;
	if(curs_mode && !curs_vis){
		cursorenable();
		return;
	}
	r = cursrect(curs_x, curs_y);
	curs_prevr = r;
	lcd_pico_set_cursor_pos(curs_x, curs_y, curs_vis, curs_mode);
	if(curs_vis)
		flushmemscreen(r);
}

int
cursoron(int dolock)
{
	USED(dolock);
	cursorenable();
	return 0;
}

void
cursoroff(int dolock)
{
	USED(dolock);
	cursordisable();
}

void
setcursor(Cursor *curs)
{
	Rectangle oldr, newr;

	if(curs == nil)
		curs = &arrow;
	oldr = curs_prevr;
	cursor.Cursor = *curs;
	lcd_pico_set_cursor_shape(cursor.offset.x, cursor.offset.y, cursor.clr, cursor.set);
	newr = cursrect(curs_x, curs_y);
	curs_prevr = newr;
	if(curs_vis)
		cursflush(oldr, 1, newr, 1);
}

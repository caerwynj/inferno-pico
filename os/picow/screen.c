/*
 * Inferno screen & framebuffer driver for ClockworkPi PicoCalc (320x320 RGB16)
 *
 * The 320x320x16 (204,800-byte) framebuffer lives in the external 8 MB SPI
 * PSRAM via imagmem. devdraw/libmemdraw render into PSRAM through hwdraw()
 * staging and flush dirty rectangles over hardware SPI1 to the ST7365P LCD.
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

	/* Clear framebuffer to dark navy (#001020) and flush to LCD */
	memfillcolor(gscreen, 0x001020FF);
	flushmemscreen(gscreen->r);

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
	lcd_pico_blank(blank);
}

int
cursoron(int dolock)
{
	USED(dolock);
	return 0;
}

void
cursoroff(int dolock)
{
	USED(dolock);
}

void
setcursor(Cursor *curs)
{
	USED(curs);
}

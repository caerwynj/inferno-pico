/*
 * Inferno screen, framebuffer, and console driver for HouseBoy (Pico-GB)
 * using an ILI9225 176x220 SPI0 LCD with an internal SRAM CMAP8 framebuffer
 * (38,720 bytes, zero external PSRAM required).
 *
 * Mirrors kernel print(), /dev/cons (shell), and typed character echo to the
 * ILI9225 LCD via screenputs using a zero-RAM Flash-resident 8x16 font:
 *   - Synchronously during early boot (before scheduler starts)
 *   - Via a ring buffer + screencons kproc once init0() runs, so USB/button
 *     IRQs never block on SPI and bursts batch into one LCD flush.
 *   - Automatically yields the LCD whenever a /dev/draw client is active
 *     (local drawtest or remote rcpu GUI client).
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

#include "screen.h"
#include "font8x16.h"

enum {
	Wid	= 176,
	Ht	= 220,
	Depth	= 8,
	FontW	= 8,
	FontH	= 16,
	HdrH	= 18,
	Cols	= Wid / FontW,			/* 22 columns */
	Rows	= (Ht - HdrH - 2) / FontH,	/* 12 rows */
	Tabstop	= 4,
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

/* 38,720-byte CMAP8 framebuffer directly in RP2040 SRAM (44 ulongs/row) */
static uchar gscreen_fb[Wid * Ht] __attribute__((aligned(4)));
static ushort cmap8_rgb565_be[256];

static Memdata xgdata = {
	nil,
	gscreen_fb,
	1,
	nil,
	0,
};

static Memimage xgscreen = {
	{ 0, 0, Wid, Ht },	/* r */
	{ 0, 0, Wid, Ht },	/* clipr */
	Depth,			/* depth */
	1,			/* nchan */
	CMAP8,			/* chan */
	nil,			/* cmap */
	&xgdata,		/* data */
	0,			/* zero */
	Wid / 4,		/* width in ulongs */
	nil,			/* layer */
	0,			/* flags */
};

static QLock flushlock;

/* CMAP8 console palette indices (populated via rgb2cmap in screeninit) */
static uchar c_bg  = 0x00;
static uchar c_fg  = 0xFF;
static uchar c_hdr = 0x12;
static uchar c_cur = 0x33;

static int con_row;
static int con_col;
static int cursor_drawn;

static void
fb_fillrect(int x0, int y0, int x1, int y1, uchar pix)
{
	int y;

	if(x0 < 0) x0 = 0;
	if(y0 < 0) y0 = 0;
	if(x1 > Wid) x1 = Wid;
	if(y1 > Ht) y1 = Ht;
	if(x0 >= x1 || y0 >= y1)
		return;
	for(y = y0; y < y1; y++)
		memset(gscreen_fb + y * Wid + x0, pix, x1 - x0);
}

static void
fb_drawchar(int x, int y, uchar ch, uchar fg, uchar bg)
{
	int row, col;
	const uchar *glyph;

	if(ch < 0x20 || ch > 0x7F)
		ch = ' ';
	glyph = font8x16[ch - 0x20];
	for(row = 0; row < FontH; row++){
		int py = y + row;
		uchar bits;
		uchar *dst;
		if(py < 0 || py >= Ht)
			continue;
		bits = glyph[row];
		dst = gscreen_fb + py * Wid + x;
		for(col = 0; col < FontW; col++){
			if(x + col >= 0 && x + col < Wid)
				dst[col] = (bits & (0x80 >> col)) ? fg : bg;
		}
	}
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
	int x, y;

	if(!cursor_drawn)
		return;
	x = con_col * FontW;
	y = HdrH + 2 + con_row * FontH;
	fb_fillrect(x, y + FontH - 2, x + FontW, y + FontH, c_bg);
	dirtyadd(dirty, Rect(x, y + FontH - 2, x + FontW, y + FontH));
	cursor_drawn = 0;
}

static void
condrawcursor(Rectangle *dirty)
{
	int x, y;

	x = con_col * FontW;
	y = HdrH + 2 + con_row * FontH;
	if(x + FontW > Wid || y + FontH > Ht)
		return;
	fb_fillrect(x, y + FontH - 2, x + FontW, y + FontH, c_cur);
	dirtyadd(dirty, Rect(x, y + FontH - 2, x + FontW, y + FontH));
	cursor_drawn = 1;
}

static void
conscroll(Rectangle *dirty)
{
	int top = HdrH + 2;
	int bot = top + Rows * FontH;
	int shift = 2 * FontH;

	memmove(gscreen_fb + top * Wid,
		gscreen_fb + (top + shift) * Wid,
		(bot - top - shift) * Wid);
	fb_fillrect(0, bot - shift, Wid, bot, c_bg);
	con_row -= 2;
	if(con_row < 0)
		con_row = 0;
	dirtyadd(dirty, Rect(0, top, Wid, bot));
}

static void
conputc(uchar c, Rectangle *dirty)
{
	int x, y, n;

	switch(c){
	case '\n':
		con_col = 0;
		con_row++;
		if(con_row >= Rows)
			conscroll(dirty);
		break;
	case '\r':
		con_col = 0;
		break;
	case '\t':
		n = Tabstop - (con_col % Tabstop);
		while(n-- > 0)
			conputc(' ', dirty);
		break;
	case '\b':
		if(con_col > 0){
			con_col--;
			x = con_col * FontW;
			y = HdrH + 2 + con_row * FontH;
			fb_fillrect(x, y, x + FontW, y + FontH, c_bg);
			dirtyadd(dirty, Rect(x, y, x + FontW, y + FontH));
		}
		break;
	default:
		if(c < 0x20 || c >= 0x7F)
			break;
		if(con_col >= Cols){
			con_col = 0;
			con_row++;
			if(con_row >= Rows)
				conscroll(dirty);
		}
		x = con_col * FontW;
		y = HdrH + 2 + con_row * FontH;
		fb_drawchar(x, y, c, c_fg, c_bg);
		dirtyadd(dirty, Rect(x, y, x + FontW, y + FontH));
		con_col++;
		break;
	}
}

static void
houseboy_screenputs(char *s, int n)
{
	Rectangle dirty;
	int i;

	if(gscreen == nil || n <= 0)
		return;
	if(drawactiveclients() > 0)
		return;
	/* Non-blocking lock so IRQ-context prints never sleep or deadlock */
	if(up != nil){
		if(!canqlock(&flushlock))
			return;
	}

	dirty = Rect(0, 0, 0, 0);
	conerasecursor(&dirty);
	for(i = 0; i < n; i++)
		conputc((uchar)s[i], &dirty);
	condrawcursor(&dirty);
	if(Dx(dirty) > 0 && Dy(dirty) > 0 && rectclip(&dirty, gscreen->r))
		ili9225_flush_cmap8(dirty.min.x, dirty.min.y, dirty.max.x, dirty.max.y,
			gscreen_fb, Wid, cmap8_rgb565_be);

	if(up != nil)
		qunlock(&flushlock);
}

void
screenconsinit(void)
{
	/* Direct non-blocking console rendering; no separate kproc stack needed */
}

static void
init_cmap8_lut(void)
{
	int i;

	for(i = 0; i < 256; i++){
		ulong rgb = cmap2rgb(i);
		uint r = (rgb >> 16) & 0xFF;
		uint g = (rgb >> 8) & 0xFF;
		uint b = rgb & 0xFF;
		ushort pix = (ushort)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
		cmap8_rgb565_be[i] = (ushort)((pix >> 8) | (pix << 8));
	}
}

void
screeninit(void)
{
	const char *title = "Inferno HouseBoy";
	int i;

	if(gscreen != nil)
		return;

	memimageinit();
	init_cmap8_lut();

	if(ili9225_init() < 0){
		print("screen: ili9225 init failed\n");
		return;
	}

	xgscreen.cmap = memdefcmap;
	gscreen = &xgscreen;

	c_bg  = (uchar)rgb2cmap(0x08, 0x10, 0x18);
	c_fg  = (uchar)rgb2cmap(0xE8, 0xF8, 0xE8);
	c_hdr = (uchar)rgb2cmap(0x10, 0x38, 0x58);
	c_cur = (uchar)rgb2cmap(0x00, 0xFF, 0xCC);

	fb_fillrect(0, 0, Wid, Ht, c_bg);
	fb_fillrect(0, 0, Wid, HdrH, c_hdr);
	for(i = 0; title[i] != '\0' && (4 + i * FontW + FontW) <= Wid; i++)
		fb_drawchar(4 + i * FontW, 1, (uchar)title[i], c_fg, c_hdr);

	con_row = 0;
	con_col = 0;
	cursor_drawn = 0;

	cursor.Cursor = arrow;
	ili9225_set_cursor_shape(cursor.offset.x, cursor.offset.y, cursor.clr, cursor.set);
	ili9225_set_cursor_pos(Wid / 2, Ht / 2, 0);

	flushmemscreen(gscreen->r);
	screenputs = houseboy_screenputs;
}

void
flushmemscreen(Rectangle r)
{
	if(gscreen == nil)
		return;
	if(!rectclip(&r, gscreen->r))
		return;
	if(Dx(r) <= 0 || Dy(r) <= 0)
		return;

	if(up != nil)
		qlock(&flushlock);
	ili9225_flush_cmap8(r.min.x, r.min.y, r.max.x, r.max.y,
		gscreen_fb, Wid, cmap8_rgb565_be);
	if(up != nil)
		qunlock(&flushlock);
}

uchar*
attachscreen(Rectangle *r, ulong *chan, int *d, int *width, int *softscreen)
{
	if(gscreen == nil)
		screeninit();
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
	ulong rgb = cmap2rgb(p & 0xFF);
	*pr = ((rgb >> 16) & 0xFF) * 0x01010101UL;
	*pg = ((rgb >> 8) & 0xFF) * 0x01010101UL;
	*pb = (rgb & 0xFF) * 0x01010101UL;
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
	ili9225_blank(blank);
	if(up != nil)
		qunlock(&flushlock);
}

static int curs_vis = 0;
static int curs_x = Wid / 2;
static int curs_y = Ht / 2;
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
	ili9225_set_cursor_pos(curs_x, curs_y, 1);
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
	ili9225_set_cursor_pos(curs_x, curs_y, 0);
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
	ili9225_set_cursor_pos(curs_x, curs_y, curs_vis);
	if(curs_vis)
		cursflush(oldr, 1, newr, 1);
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
	ili9225_set_cursor_shape(cursor.offset.x, cursor.offset.y, cursor.clr, cursor.set);
	newr = cursrect(curs_x, curs_y);
	curs_prevr = newr;
	if(curs_vis)
		cursflush(oldr, 1, newr, 1);
}

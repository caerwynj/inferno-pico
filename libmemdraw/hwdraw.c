#include "lib9.h"
#include "draw.h"
#include "memdraw.h"
#ifdef PICO_ON_DEVICE
#include "psram.h"

/*
 * Band-staged PSRAM software renderer for RP2040.
 *
 * When any of dst, src, or mask resides in external SPI PSRAM (0x30000000+),
 * CPU load/store instructions cannot dereference those pointers directly.
 * hwdraw() intercepts such calls and either:
 *   1. Fast-paths solid opaque fills directly to PSRAM (zero PSRAM reads), or
 *   2. Stages tiles of dst/src/mask into compact SRAM scratch buffers,
 *      invokes memimagedraw() on the SRAM wrappers (which runs full Inferno
 *      compositing, alpha, fonts, and channel conversions), and writes the
 *      rendered dst tile back to PSRAM.
 */

#define STAGE_BUFSZ	680

static uchar stage_dst[STAGE_BUFSZ];
static uchar stage_src[STAGE_BUFSZ];
static uchar stage_msk[STAGE_BUFSZ];
static Memimage stage_tdst, stage_tsrc, stage_tmsk;
static Memdata stage_dmd, stage_smd, stage_mmd;

static void
init_sram_img(Memimage *dst, Memdata *md, uchar *buf, Memimage *orig, Rectangle r, int keeprepl)
{
	*dst = *orig;
	md->base = nil;
	md->bdata = buf;
	md->ref = 1;
	md->imref = nil;
	md->allocd = 0;

	dst->data = md;
	dst->layer = nil;
	if(!keeprepl)
		dst->flags &= ~Frepl;
	dst->r = r;
	dst->clipr = r;
	dst->width = wordsperline(r, dst->depth);
	dst->zero = sizeof(ulong) * dst->width * r.min.y;
	if(r.min.x >= 0)
		dst->zero += (r.min.x * dst->depth) / 8;
	else
		dst->zero -= (-r.min.x * dst->depth + 7) / 8;
	dst->zero = -dst->zero;
}

static void
align_x_span(int depth, int x0, int x1, int *bx0, int *bx1)
{
	int np;

	if(depth >= 8){
		*bx0 = x0;
		*bx1 = x1;
		return;
	}
	np = 8 / depth;
	if(x0 >= 0)
		*bx0 = x0 & ~(np - 1);
	else
		*bx0 = -(((-x0) + np - 1) & ~(np - 1));
	if(x1 >= 0)
		*bx1 = (x1 + np - 1) & ~(np - 1);
	else
		*bx1 = -((-x1) & ~(np - 1));
}

static void
read_psram_rect(Memimage *orig, Memimage *tmp, Rectangle tr)
{
	int y, rowbytes;
	uchar *dstp;

	rowbytes = ((Dx(tr) * orig->depth) + 7) / 8;
	if((orig->flags & Frepl) == 0){
		for(y = tr.min.y; y < tr.max.y; y++){
			dstp = byteaddr(tmp, Pt(tr.min.x, y));
			psram_read((ulong)byteaddr(orig, Pt(tr.min.x, y)), dstp, rowbytes);
		}
		return;
	}

	/* Multi-pixel replicated PSRAM source/mask: tile pixels into tmp */
	if(orig->depth >= 8){
		int bpp = orig->depth / 8;
		int origw = Dx(orig->r);
		for(y = tr.min.y; y < tr.max.y; y++){
			int ry = drawreplxy(orig->r.min.y, orig->r.max.y, y);
			int x = tr.min.x;
			dstp = byteaddr(tmp, Pt(x, y));
			while(x < tr.max.x){
				int rx = drawreplxy(orig->r.min.x, orig->r.max.x, x);
				int avail = orig->r.max.x - rx;
				int need = tr.max.x - x;
				int n = need < avail ? need : avail;
				if(n <= 0)
					n = origw;
				psram_read((ulong)byteaddr(orig, Pt(rx, ry)), dstp, n * bpp);
				dstp += n * bpp;
				x += n;
			}
		}
	}else{
		/* Sub-byte replicated pattern (1/2/4 bpp): pixel-by-pixel extract */
		int bpp = orig->depth;
		int np = 8 / bpp;
		int pmask = (1 << bpp) - 1;
		for(y = tr.min.y; y < tr.max.y; y++){
			int ry = drawreplxy(orig->r.min.y, orig->r.max.y, y);
			int x;
			dstp = byteaddr(tmp, Pt(tr.min.x, y));
			memset(dstp, 0, rowbytes);
			for(x = tr.min.x; x < tr.max.x; x++){
				int rx = drawreplxy(orig->r.min.x, orig->r.max.x, x);
				uchar sb;
				int soff, doff, val;
				psram_read((ulong)byteaddr(orig, Pt(rx, ry)), &sb, 1);
				soff = (rx >= 0 ? rx % np : (np - ((-rx) % np)) % np);
				val = (sb >> (bpp * (np - 1 - soff))) & pmask;
				doff = (x >= 0 ? x % np : (np - ((-x) % np)) % np);
				dstp[(x - tr.min.x) / np] |= (uchar)(val << (bpp * (np - 1 - doff)));
			}
		}
	}
}

static void
write_psram_rect(Memimage *dst, Memimage *tmp, Rectangle tr)
{
	int y, rowbytes;
	uchar *srcp;

	rowbytes = ((Dx(tr) * dst->depth) + 7) / 8;
	for(y = tr.min.y; y < tr.max.y; y++){
		srcp = byteaddr(tmp, Pt(tr.min.x, y));
		psram_write((ulong)byteaddr(dst, Pt(tr.min.x, y)), srcp, rowbytes);
	}
}

static int
hwdraw_solid_fill(Memdrawparam *par)
{
	Memimage *dst = par->dst;
	Rectangle r = par->r;
	int bpp, w, y, x, chunk, n;
	ulong v = par->sdval;

	if(dst->depth != 8 && dst->depth != 16 && dst->depth != 32)
		return 0;

	bpp = dst->depth / 8;
	w = Dx(r);
	chunk = STAGE_BUFSZ / bpp;
	if(chunk > w)
		chunk = w;

	if(bpp == 1){
		memset(stage_dst, (uchar)v, chunk);
	}else if(bpp == 2){
		uchar b0 = (uchar)v, b1 = (uchar)(v >> 8);
		for(x = 0; x < chunk; x++){
			stage_dst[x*2 + 0] = b0;
			stage_dst[x*2 + 1] = b1;
		}
	}else{
		uchar b0 = (uchar)v, b1 = (uchar)(v >> 8);
		uchar b2 = (uchar)(v >> 16), b3 = (uchar)(v >> 24);
		for(x = 0; x < chunk; x++){
			stage_dst[x*4 + 0] = b0;
			stage_dst[x*4 + 1] = b1;
			stage_dst[x*4 + 2] = b2;
			stage_dst[x*4 + 3] = b3;
		}
	}

	for(y = r.min.y; y < r.max.y; y++){
		ulong addr = (ulong)byteaddr(dst, Pt(r.min.x, y));
		int rem = w;
		while(rem > 0){
			n = rem < chunk ? rem : chunk;
			psram_write(addr, stage_dst, n * bpp);
			addr += n * bpp;
			rem -= n;
		}
	}
	return 1;
}

static int
max_tile_w(Memimage *img, int maxbytes)
{
	int maxbits = maxbytes * 8;
	/* leave 1 word slack for wordsperline alignment */
	if(maxbits > 64)
		maxbits -= 64;
	return maxbits / img->depth;
}

int
hwdraw(Memdrawparam *par)
{
	Memimage *dst = par->dst;
	Memimage *src = par->src;
	Memimage *mask = par->mask;
	int dst_ps, src_ps, msk_ps;
	int max_w, tile_w, tile_h;
	int need_read_dst;
	int ydir, y;
	uchar s_pix[4], m_pix[4];
	int src_simple, msk_simple;

	dst_ps = IS_PSRAM(dst->data->bdata);
	src_ps = IS_PSRAM(src->data->bdata);
	msk_ps = IS_PSRAM(mask->data->bdata);

	if(!dst_ps && !src_ps && !msk_ps)
		return 0;

	/* Fast path: opaque solid fill into PSRAM dst */
	if(dst_ps && (par->state & Simplesrc) && (par->state & Fullmask)){
		if(par->op == S || (par->op == SoverD && (par->srgba & 0xFF) == 0xFF)){
			if(hwdraw_solid_fill(par))
				return 1;
		}
	}

	/* Pre-stage 1x1 replicated PSRAM src/mask once into 4-byte stack buffers */
	src_simple = (src_ps && (par->state & Simplesrc));
	msk_simple = (msk_ps && (par->state & Simplemask));

	if(src_simple){
		psram_read((ulong)byteaddr(src, src->r.min), s_pix, (src->depth + 7) / 8);
		init_sram_img(&stage_tsrc, &stage_smd, s_pix, src, src->r, 1);
		stage_tsrc.clipr = src->clipr;
	}
	if(msk_simple){
		psram_read((ulong)byteaddr(mask, mask->r.min), m_pix, (mask->depth + 7) / 8);
		init_sram_img(&stage_tmsk, &stage_mmd, m_pix, mask, mask->r, 1);
		stage_tmsk.clipr = mask->clipr;
	}

	/* Choose tile width so every PSRAM image's scanline fits in STAGE_BUFSZ */
	max_w = Dx(par->r);
	if(dst_ps){
		int mw = max_tile_w(dst, STAGE_BUFSZ);
		if(mw < max_w) max_w = mw;
	}
	if(src_ps && !src_simple){
		int mw = max_tile_w(src, STAGE_BUFSZ);
		if(mw < max_w) max_w = mw;
	}
	if(msk_ps && !msk_simple){
		int mw = max_tile_w(mask, STAGE_BUFSZ);
		if(mw < max_w) max_w = mw;
	}
	if(max_w < 8)
		max_w = 8;
	tile_w = max_w;

	/* Choose tile height maximizing rows per band within STAGE_BUFSZ */
	tile_h = Dy(par->r);
	if(dst_ps){
		int rb = wordsperline(Rect(0, 0, tile_w + 8, 1), dst->depth) * sizeof(ulong);
		int mh = STAGE_BUFSZ / rb;
		if(mh < tile_h) tile_h = mh;
	}
	if(src_ps && !src_simple){
		int rb = wordsperline(Rect(0, 0, tile_w + 8, 1), src->depth) * sizeof(ulong);
		int mh = STAGE_BUFSZ / rb;
		if(mh < tile_h) tile_h = mh;
	}
	if(msk_ps && !msk_simple){
		int rb = wordsperline(Rect(0, 0, tile_w + 8, 1), mask->depth) * sizeof(ulong);
		int mh = STAGE_BUFSZ / rb;
		if(mh < tile_h) tile_h = mh;
	}
	if(tile_h < 1)
		tile_h = 1;

	/* Can we skip pre-reading dst from PSRAM? */
	need_read_dst = 1;
	if(dst->depth >= 8 && (par->state & Fullmask)){
		if(par->op == S)
			need_read_dst = 0;
		else if(par->op == SoverD && !(src->flags & Falpha) &&
			(!(par->state & Simplesrc) || (par->srgba & 0xFF) == 0xFF))
			need_read_dst = 0;
	}

	/* Handle vertical self-overlap (scrolling down) by iterating bottom-up */
	ydir = (src->data == dst->data && par->r.min.y > par->sr.min.y) ? -1 : 1;

	y = (ydir > 0) ? par->r.min.y : par->r.max.y;
	while((ydir > 0 && y < par->r.max.y) || (ydir < 0 && y > par->r.min.y)){
		int y0, y1, x0;
		int xdir;

		if(ydir > 0){
			y0 = y;
			y1 = y + tile_h;
			if(y1 > par->r.max.y) y1 = par->r.max.y;
			y = y1;
		}else{
			y1 = y;
			y0 = y - tile_h;
			if(y0 < par->r.min.y) y0 = par->r.min.y;
			y = y0;
		}

		/* Handle horizontal self-overlap on same row */
		xdir = (src->data == dst->data && par->r.min.y == par->sr.min.y &&
			par->r.min.x > par->sr.min.x) ? -1 : 1;

		x0 = (xdir > 0) ? par->r.min.x : par->r.max.x;
		while((xdir > 0 && x0 < par->r.max.x) || (xdir < 0 && x0 > par->r.min.x)){
			Rectangle dr, dtr, str, mtr;
			Point sp, mp;
			Memimage *pdst, *psrc, *pmsk;
			int bx0, bx1, tx0, tx1;

			if(xdir > 0){
				tx0 = x0;
				tx1 = x0 + tile_w;
				if(tx1 > par->r.max.x) tx1 = par->r.max.x;
				x0 = tx1;
			}else{
				tx1 = x0;
				tx0 = x0 - tile_w;
				if(tx0 < par->r.min.x) tx0 = par->r.min.x;
				x0 = tx0;
			}

			dr = Rect(tx0, y0, tx1, y1);
			sp = Pt(par->sr.min.x + (tx0 - par->r.min.x),
				par->sr.min.y + (y0 - par->r.min.y));
			mp = Pt(par->mr.min.x + (tx0 - par->r.min.x),
				par->mr.min.y + (y0 - par->r.min.y));

			/* Stage dst */
			if(dst_ps){
				align_x_span(dst->depth, dr.min.x, dr.max.x, &bx0, &bx1);
				dtr = Rect(bx0, dr.min.y, bx1, dr.max.y);
				init_sram_img(&stage_tdst, &stage_dmd, stage_dst, dst, dtr, 0);
				if(need_read_dst)
					read_psram_rect(dst, &stage_tdst, dtr);
				pdst = &stage_tdst;
			}else{
				pdst = dst;
			}

			/* Stage src */
			if(src_ps){
				if(src_simple){
					psrc = &stage_tsrc;
				}else{
					align_x_span(src->depth, sp.x, sp.x + Dx(dr), &bx0, &bx1);
					str = Rect(bx0, sp.y, bx1, sp.y + Dy(dr));
					init_sram_img(&stage_tsrc, &stage_smd, stage_src, src, str, 0);
					read_psram_rect(src, &stage_tsrc, str);
					psrc = &stage_tsrc;
				}
			}else{
				psrc = src;
			}

			/* Stage mask */
			if(msk_ps){
				if(msk_simple){
					pmsk = &stage_tmsk;
				}else{
					align_x_span(mask->depth, mp.x, mp.x + Dx(dr), &bx0, &bx1);
					mtr = Rect(bx0, mp.y, bx1, mp.y + Dy(dr));
					init_sram_img(&stage_tmsk, &stage_mmd, stage_msk, mask, mtr, 0);
					read_psram_rect(mask, &stage_tmsk, mtr);
					pmsk = &stage_tmsk;
				}
			}else{
				pmsk = mask;
			}

			/* Render tile in SRAM using full Inferno memimagedraw */
			memimagedraw(pdst, dr, psrc, sp, pmsk, mp, par->op);

			/* Flush rendered dst tile back to PSRAM */
			if(dst_ps)
				write_psram_rect(dst, &stage_tdst, dtr);
		}
	}
	return 1;
}
#else
int
hwdraw(Memdrawparam *p)
{
	USED(p);
	return 0;	/* could not satisfy request */
}
#endif

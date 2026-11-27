#include "lib9.h"
#include "draw.h"
#include "memdraw.h"
#ifdef PICO_ON_DEVICE
#include "psram.h"
#endif

int
cloadmemimage(Memimage *i, Rectangle r, uchar *data, int ndata)
{
	int y, bpl, c, cnt, offs;
	uchar mem[NMEM], *memp, *omemp, *emem, *linep, *elinep, *u, *eu;
#ifdef PICO_ON_DEVICE
	int isps;
	uchar *rowbuf = nil;
#endif

	if(!rectinrect(r, i->r))
		return -1;
	bpl = bytesperline(r, i->depth);
	u = data;
	eu = data+ndata;
	memp = mem;
	emem = mem+NMEM;
	y = r.min.y;
#ifdef PICO_ON_DEVICE
	isps = IS_PSRAM(i->data->bdata);
	if(isps){
		rowbuf = malloc(bpl);
		if(rowbuf == nil)
			return -1;
		linep = rowbuf;
	}else
#endif
		linep = byteaddr(i, Pt(r.min.x, y));
	elinep = linep+bpl;
	for(;;){
		if(linep == elinep){
#ifdef PICO_ON_DEVICE
			if(isps)
				psram_write((ulong)byteaddr(i, Pt(r.min.x, y)), rowbuf, bpl);
#endif
			if(++y == r.max.y)
				break;
#ifdef PICO_ON_DEVICE
			if(isps)
				linep = rowbuf;
			else
#endif
				linep = byteaddr(i, Pt(r.min.x, y));
			elinep = linep+bpl;
		}
		if(u == eu){	/* buffer too small */
#ifdef PICO_ON_DEVICE
			if(rowbuf) free(rowbuf);
#endif
			return -1;
		}
		c = *u++;
		if(c >= 128){
			for(cnt=c-128+1; cnt!=0 ;--cnt){
				if(u == eu){		/* buffer too small */
#ifdef PICO_ON_DEVICE
					if(rowbuf) free(rowbuf);
#endif
					return -1;
				}
				if(linep == elinep){	/* phase error */
#ifdef PICO_ON_DEVICE
					if(rowbuf) free(rowbuf);
#endif
					return -1;
				}
				*linep++ = *u;
				*memp++ = *u++;
				if(memp == emem)
					memp = mem;
			}
		}
		else{
			if(u == eu){	/* short buffer */
#ifdef PICO_ON_DEVICE
				if(rowbuf) free(rowbuf);
#endif
				return -1;
			}
			offs = *u++ + ((c&3)<<8)+1;
			if(memp-mem < offs)
				omemp = memp+(NMEM-offs);
			else
				omemp = memp-offs;
			for(cnt=(c>>2)+NMATCH; cnt!=0; --cnt){
				if(linep == elinep){	/* phase error */
#ifdef PICO_ON_DEVICE
					if(rowbuf) free(rowbuf);
#endif
					return -1;
				}
				*linep++ = *omemp;
				*memp++ = *omemp++;
				if(omemp == emem)
					omemp = mem;
				if(memp == emem)
					memp = mem;
			}
		}
	}
#ifdef PICO_ON_DEVICE
	if(rowbuf) free(rowbuf);
#endif
	return u-data;
}

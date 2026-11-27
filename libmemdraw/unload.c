#include "lib9.h"
#include "draw.h"
#include "memdraw.h"
#ifdef PICO_ON_DEVICE
#include "psram.h"
#endif

int
unloadmemimage(Memimage *i, Rectangle r, uchar *data, int ndata)
{
	int y, l;
	uchar *q;

	if(!rectinrect(r, i->r))
		return -1;
	l = bytesperline(r, i->depth);
	if(ndata < l*Dy(r))
		return -1;
	ndata = l*Dy(r);
	q = byteaddr(i, r.min);
#ifdef PICO_ON_DEVICE
	if(IS_PSRAM(i->data->bdata)){
		for(y=r.min.y; y<r.max.y; y++){
			psram_read((ulong)q, data, l);
			q += i->width*sizeof(ulong);
			data += l;
		}
		return ndata;
	}
#endif
	for(y=r.min.y; y<r.max.y; y++){
		memmove(data, q, l);
		q += i->width*sizeof(ulong);
		data += l;
	}
	return ndata;
}

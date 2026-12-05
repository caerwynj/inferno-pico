implement Drawtest;

include "sys.m";
	sys: Sys;
include "draw.m";
	draw: Draw;
	Display, Image, Font, Point, Rect, Chans: import draw;

Drawtest: module
{
	init: fn(ctxt: ref Draw->Context, args: list of string);
};

init(nil: ref Draw->Context, nil: list of string)
{
	sys = load Sys Sys->PATH;
	draw = load Draw Draw->PATH;
	if(draw == nil){
		sys->print("drawtest: cannot load %s: %r\n", Draw->PATH);
		return;
	}

	disp := Display.allocate(nil);
	if(disp == nil){
		sys->print("drawtest: Display.allocate failed: %r\n");
		return;
	}

	scr := disp.image;
	r := scr.r;
	sys->print("drawtest: display %dx%d depth=%d chans=%s\n",
		r.dx(), r.dy(), scr.depth, scr.chans.text());

	bg := disp.color(int 16r081830FF);
	hdrbg := disp.color(int 16r1A3B6EFF);
	white := disp.white;
	black := disp.black;
	red := disp.color(Draw->Red);
	green := disp.color(Draw->Green);
	blue := disp.color(Draw->Blue);
	cyan := disp.color(Draw->Cyan);
	magenta := disp.color(Draw->Magenta);
	yellow := disp.color(Draw->Yellow);
	orange := disp.color(int 16rFF8800FF);

	# Clear screen and draw outer frame
	scr.draw(r, bg, nil, (0, 0));
	scr.border(r.inset(4), 2, cyan, (0, 0));

	# Header bar
	hr := Rect((10, 10), (r.max.x - 10, 56));
	scr.draw(hr, hdrbg, nil, (0, 0));
	scr.border(hr, 1, white, (0, 0));

	font := Font.open(disp, "*default*");
	if(font != nil){
		scr.text((20, 18), white, (0, 0), font, "Inferno OS on PicoCalc");
		scr.text((20, 36), yellow, (0, 0), font, "8 MB SPI PSRAM + /dev/draw");
	}else{
		sys->print("drawtest: warning: Font.open(*default*) failed: %r\n");
	}

	# Allocate an offscreen image in PSRAM imagmem, render into it, then blit
	off := disp.newimage(Rect((0, 0), (140, 100)), scr.chans, 0, int 16r102010FF);
	if(off != nil){
		off.border(off.r, 2, green, (0, 0));
		off.fillellipse((70, 50), 50, 32, orange, (0, 0));
		off.ellipse((70, 50), 50, 32, 1, white, (0, 0));
		off.line((12, 12), (128, 88), Draw->Enddisc, Draw->Enddisc, 1, cyan, (0, 0));
		off.line((128, 12), (12, 88), Draw->Enddisc, Draw->Enddisc, 1, magenta, (0, 0));
		if(font != nil)
			off.text((24, 42), black, (0, 0), font, "PSRAM IMG");
		scr.draw(Rect((16, 72), (156, 172)), off, nil, (0, 0));
	}else{
		sys->print("drawtest: offscreen newimage failed: %r\n");
	}

	# Geometric shapes on right side directly on framebuffer
	cx := 236;
	cy := 122;
	scr.fillellipse((cx, cy), 56, 56, blue, (0, 0));
	scr.fillellipse((cx, cy), 40, 40, red, (0, 0));
	scr.fillellipse((cx, cy), 24, 24, yellow, (0, 0));
	scr.ellipse((cx, cy), 56, 56, 1, white, (0, 0));

	# Color swatch bar
	colors := array[] of { red, orange, yellow, green, cyan, blue, magenta, white };
	sw := (r.dx() - 32) / len colors;
	for(i := 0; i < len colors; i++){
		x0 := 16 + i * sw;
		sr := Rect((x0, 192), (x0 + sw - 4, 244));
		scr.draw(sr, colors[i], nil, (0, 0));
		scr.border(sr, 1, white, (0, 0));
	}

	# Footer info
	if(font != nil){
		scr.text((16, 260), white, (0, 0), font, "Limbo Draw module -> #i");
		scr.text((16, 282), cyan, (0, 0), font, "Framebuffer: 320x320 RGB16");
	}

	scr.flush(Draw->Flushnow);

	# Read back a red swatch pixel to verify PSRAM framebuffer integrity
	pix := array[2] of byte;
	n := scr.readpixels(Rect((20, 200), (21, 201)), pix);
	if(n == 2){
		rgb565 := int pix[0] | (int pix[1] << 8);
		sys->print("drawtest: done! red swatch readback = 0x%04x (expected 0xf800)\n", rgb565);
	}else{
		sys->print("drawtest: done! (readpixels=%d)\n", n);
	}
}

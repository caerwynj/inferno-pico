implement Fat;

include "sys.m";
	sys: Sys;
include "draw.m";

Fat: module
{
	init: fn(nil: ref Draw->Context, argv: list of string);
};

Fs: adt
{
	fd:		ref Sys->FD;
	fatbits:	int;		# 12, 16, or 32
	bps:		int;		# bytes per sector (usually 512)
	spc:		int;		# sectors per cluster
	resrv:		int;		# reserved sectors
	nfats:		int;
	fatsize:	int;		# sectors per FAT
	rootents:	int;		# FAT12/16 root dir entries
	rootsec:	int;		# FAT12/16 root dir start sector
	rootsecs:	int;		# FAT12/16 root dir sector count
	rootclus:	int;		# FAT32 root cluster
	datasec:	int;		# first sector of cluster 2
	totsec:		int;
	oem:		string;
	label:		string;
};

Dirent: adt
{
	name:	string;
	short:	string;
	attr:	int;
	clus:	int;
	size:	int;
};

ATTR_RO:	con 16r01;
ATTR_HIDDEN:	con 16r02;
ATTR_SYS:	con 16r04;
ATTR_VOL:	con 16r08;
ATTR_DIR:	con 16r10;
ATTR_LFN:	con 16r0F;

usage()
{
	sys->fprint(sys->fildes(2), "Usage: fat {info|ls|cat} device [path]\n");
	raise "fail:usage";
}

init(nil: ref Draw->Context, argv: list of string)
{
	sys = load Sys Sys->PATH;
	if(argv != nil)
		argv = tl argv;
	if(len argv < 2)
		usage();

	cmd := hd argv;
	dev := hd tl argv;
	path := "";
	if(len argv >= 3)
		path = hd tl tl argv;

	fd := sys->open(dev, Sys->OREAD);
	if(fd == nil){
		sys->fprint(sys->fildes(2), "fat: open %s: %r\n", dev);
		raise "fail:open";
	}

	fs := openfs(fd);
	if(fs == nil){
		sys->fprint(sys->fildes(2), "fat: %s: not a valid FAT filesystem\n", dev);
		raise "fail:badfs";
	}

	case cmd {
	"info" =>
		sys->print("FAT%d oem=%q label=%q bps=%d spc=%d resrv=%d nfats=%d fatsize=%d datasec=%d totsec=%d\n",
			fs.fatbits, fs.oem, fs.label, fs.bps, fs.spc, fs.resrv,
			fs.nfats, fs.fatsize, fs.datasec, fs.totsec);
	"ls" =>
		dols(fs, path);
	"cat" =>
		if(path == "")
			usage();
		docat(fs, path);
	* =>
		usage();
	}
}

get16(b: array of byte, o: int): int
{
	return int b[o] | (int b[o+1] << 8);
}

get32(b: array of byte, o: int): int
{
	return int b[o] | (int b[o+1] << 8) | (int b[o+2] << 16) | (int b[o+3] << 24);
}

rtrim(b: array of byte, o, n: int): string
{
	while(n > 0 && (b[o+n-1] == byte ' ' || b[o+n-1] == byte 0))
		n--;
	if(n <= 0)
		return "";
	return string b[o:o+n];
}

openfs(fd: ref Sys->FD): ref Fs
{
	b := array[512] of byte;
	if(sys->pread(fd, b, 512, big 0) != 512)
		return nil;
	if(int b[510] != 16r55 || int b[511] != 16rAA)
		return nil;

	bps := get16(b, 11);
	spc := int b[13];
	resrv := get16(b, 14);
	nfats := int b[16];
	rootents := get16(b, 17);
	tot16 := get16(b, 19);
	fat16 := get16(b, 22);
	tot32 := get32(b, 32);

	if(bps != 512 || spc == 0 || resrv == 0 || nfats == 0)
		return nil;

	fs := ref Fs;
	fs.fd = fd;
	fs.bps = bps;
	fs.spc = spc;
	fs.resrv = resrv;
	fs.nfats = nfats;
	fs.rootents = rootents;
	fs.totsec = tot16;
	if(fs.totsec == 0)
		fs.totsec = tot32;
	fs.oem = rtrim(b, 3, 8);

	if(fat16 != 0){
		fs.fatsize = fat16;
		fs.rootsec = resrv + nfats * fs.fatsize;
		fs.rootsecs = (rootents * 32 + bps - 1) / bps;
		fs.datasec = fs.rootsec + fs.rootsecs;
		fs.label = rtrim(b, 43, 11);
		nclus := (fs.totsec - fs.datasec) / spc;
		if(nclus < 4085)
			fs.fatbits = 12;
		else
			fs.fatbits = 16;
	} else {
		fs.fatbits = 32;
		fs.fatsize = get32(b, 36);
		fs.rootclus = get32(b, 44);
		fs.rootsec = 0;
		fs.rootsecs = 0;
		fs.datasec = resrv + nfats * fs.fatsize;
		fs.label = rtrim(b, 71, 11);
	}
	return fs;
}

nextclus(fs: ref Fs, clus: int): int
{
	b := array[512] of byte;
	if(fs.fatbits == 32){
		off := clus * 4;
		sec := fs.resrv + off / 512;
		if(sys->pread(fs.fd, b, 512, big sec * big 512) != 512)
			return -1;
		v := get32(b, off % 512) & 16r0FFFFFFF;
		if(v >= 16r0FFFFFF8 || v < 2)
			return -1;
		return v;
	} else if(fs.fatbits == 16){
		off := clus * 2;
		sec := fs.resrv + off / 512;
		if(sys->pread(fs.fd, b, 512, big sec * big 512) != 512)
			return -1;
		v := get16(b, off % 512);
		if(v >= 16rFFF8 || v < 2)
			return -1;
		return v;
	} else {
		off := clus + clus / 2;
		sec := fs.resrv + off / 512;
		b2 := array[1024] of byte;
		if(sys->pread(fs.fd, b2, 1024, big sec * big 512) < 512)
			return -1;
		v := get16(b2, off % 512);
		if(clus & 1)
			v >>= 4;
		else
			v &= 16rFFF;
		if(v >= 16rFF8 || v < 2)
			return -1;
		return v;
	}
}

lfnpart(b: array of byte, o: int): string
{
	s := "";
	offs := array[] of {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
	for(i := 0; i < len offs; i++){
		c := get16(b, o + offs[i]);
		if(c == 0 || c == 16rFFFF)
			break;
		s[len s] = c;
	}
	return s;
}

shortname(b: array of byte, o: int): string
{
	name := rtrim(b, o, 8);
	ext := rtrim(b, o + 8, 3);
	if(ext != "")
		return name + "." + ext;
	return name;
}

parsedirsec(b: array of byte, nbytes: int, lfn: string, ents: list of ref Dirent): (int, string, list of ref Dirent)
{
	for(o := 0; o + 32 <= nbytes; o += 32){
		c0 := int b[o];
		if(c0 == 0)
			return (1, "", ents);
		if(c0 == 16rE5){
			lfn = "";
			continue;
		}
		attr := int b[o + 11];
		if(attr == ATTR_LFN){
			lfn = lfnpart(b, o) + lfn;
			continue;
		}
		if(attr & ATTR_VOL){
			lfn = "";
			continue;
		}
		sn := shortname(b, o);
		nm := lfn;
		if(nm == "")
			nm = sn;
		lfn = "";
		clus := (get16(b, o + 20) << 16) | get16(b, o + 26);
		size := get32(b, o + 28);
		ents = ref Dirent(nm, sn, attr, clus, size) :: ents;
	}
	return (0, lfn, ents);
}

readdir(fs: ref Fs, clus: int): list of ref Dirent
{
	b := array[512] of byte;
	lfn := "";
	ents: list of ref Dirent;
	done := 0;

	if(clus == 0 && fs.fatbits != 32){
		for(s := 0; s < fs.rootsecs && !done; s++){
			if(sys->pread(fs.fd, b, 512, big (fs.rootsec + s) * big 512) != 512)
				break;
			(done, lfn, ents) = parsedirsec(b, 512, lfn, ents);
		}
	} else {
		if(clus == 0)
			clus = fs.rootclus;
		while(clus >= 2 && !done){
			base := fs.datasec + (clus - 2) * fs.spc;
			for(s := 0; s < fs.spc && !done; s++){
				if(sys->pread(fs.fd, b, 512, big (base + s) * big 512) != 512){
					done = 1;
					break;
				}
				(done, lfn, ents) = parsedirsec(b, 512, lfn, ents);
			}
			if(!done)
				clus = nextclus(fs, clus);
		}
	}

	# Reverse to preserve directory order
	rev: list of ref Dirent;
	for(; ents != nil; ents = tl ents)
		rev = hd ents :: rev;
	return rev;
}

eqci(a, b: string): int
{
	if(len a != len b)
		return 0;
	for(i := 0; i < len a; i++){
		ca := a[i];
		cb := b[i];
		if(ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
		if(cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
		if(ca != cb)
			return 0;
	}
	return 1;
}

walk(fs: ref Fs, path: string): ref Dirent
{
	(nil, elems) := sys->tokenize(path, "/");
	if(elems == nil)
		return ref Dirent("/", "/", ATTR_DIR, 0, 0);

	clus := 0;
	cur: ref Dirent;
	for(; elems != nil; elems = tl elems){
		want := hd elems;
		found: ref Dirent;
		for(ents := readdir(fs, clus); ents != nil; ents = tl ents){
			e := hd ents;
			if(eqci(e.name, want) || eqci(e.short, want)){
				found = e;
				break;
			}
		}
		if(found == nil)
			return nil;
		cur = found;
		if(tl elems != nil){
			if((cur.attr & ATTR_DIR) == 0)
				return nil;
			clus = cur.clus;
		}
	}
	return cur;
}

dols(fs: ref Fs, path: string)
{
	d := walk(fs, path);
	if(d == nil){
		sys->fprint(sys->fildes(2), "fat: %s: not found\n", path);
		raise "fail:notfound";
	}
	if((d.attr & ATTR_DIR) == 0){
		sys->print("%10d %s\n", d.size, d.name);
		return;
	}
	for(ents := readdir(fs, d.clus); ents != nil; ents = tl ents){
		e := hd ents;
		if(e.attr & ATTR_DIR)
			sys->print("     <DIR> %s\n", e.name);
		else
			sys->print("%10d %s\n", e.size, e.name);
	}
}

docat(fs: ref Fs, path: string)
{
	d := walk(fs, path);
	if(d == nil){
		sys->fprint(sys->fildes(2), "fat: %s: not found\n", path);
		raise "fail:notfound";
	}
	if(d.attr & ATTR_DIR){
		sys->fprint(sys->fildes(2), "fat: %s: is a directory\n", path);
		raise "fail:isdir";
	}
	out := sys->fildes(1);
	b := array[512] of byte;
	rem := d.size;
	clus := d.clus;
	while(rem > 0 && clus >= 2){
		base := fs.datasec + (clus - 2) * fs.spc;
		for(s := 0; s < fs.spc && rem > 0; s++){
			if(sys->pread(fs.fd, b, 512, big (base + s) * big 512) != 512){
				sys->fprint(sys->fildes(2), "fat: read error\n");
				raise "fail:io";
			}
			n := 512;
			if(n > rem)
				n = rem;
			sys->write(out, b, n);
			rem -= n;
		}
		if(rem > 0)
			clus = nextclus(fs, clus);
	}
}

implement Regaudio;

# Export /dev (including #A speaker + INMP441 mic) over Styx/9P on TCP
# and register the service with an Inferno ndb/registry server.
#
# Usage: regaudio [-d dir] [-p port] [-r regaddr]

include "sys.m";
	sys: Sys;
include "draw.m";

Regaudio: module
{
	init: fn(ctxt: ref Draw->Context, argv: list of string);
};

usage()
{
	sys->fprint(sys->fildes(2), "Usage: regaudio [-d dir] [-p port] [-r regaddr]\n");
	raise "fail:usage";
}

init(nil: ref Draw->Context, argv: list of string)
{
	sys = load Sys Sys->PATH;
	if(argv != nil)
		argv = tl argv;

	dir := "/dev";
	port := readenv("/env/audioport");
	if(port == nil)
		port = "6666";
	regaddr := readenv("/env/registry");
	if(regaddr == nil)
		regaddr = readenv("/env/rcpu");

	while(argv != nil && len hd argv > 1 && (hd argv)[0] == '-'){
		opt := hd argv;
		argv = tl argv;
		case opt {
		"-d" =>
			if(argv == nil)
				usage();
			dir = hd argv;
			argv = tl argv;
		"-p" =>
			if(argv == nil)
				usage();
			port = hd argv;
			argv = tl argv;
		"-r" =>
			if(argv == nil)
				usage();
			regaddr = hd argv;
			argv = tl argv;
		* =>
			usage();
		}
	}

	myip := localip();
	if(myip == nil){
		sys->fprint(sys->fildes(2), "regaudio: no local IP address\n");
		raise "fail:noip";
	}
	sname := readfile("/dev/sysname");
	if(sname == nil)
		sname = "ipico";

	(cfd, adir) := tcpannounce(port);
	if(cfd == nil){
		sys->fprint(sys->fildes(2), "regaudio: announce tcp!*!%s failed: %r\n", port);
		raise "fail:announce";
	}

	svcname := "tcp!" + myip + "!" + port;
	sys->print("regaudio: exporting %s on %s\n", dir, svcname);
	spawn acceptloop(cfd, adir, dir);

	if(regaddr != nil && regaddr != "")
		spawn regloop(regaddr, svcname, sname);
	else
		sys->print("regaudio: no registry address configured (export only)\n");
}

acceptloop(cfd: ref Sys->FD, adir, dir: string)
{
	sys->pctl(Sys->FORKFD, cfd.fd :: 2 :: nil);
	for(;;){
		lfd := sys->open(adir + "/listen", Sys->ORDWR);
		if(lfd == nil){
			sys->fprint(sys->fildes(2), "regaudio: open %s/listen: %r\n", adir);
			return;
		}
		cno := readnum(lfd);
		if(cno == nil)
			continue;
		cdir := "/net/tcp/" + cno;
		sys->fprint(lfd, "accept %s", cno);
		dfd := sys->open(cdir + "/data", Sys->ORDWR);
		if(dfd == nil){
			lfd = nil;
			continue;
		}
		sys->fprint(lfd, "keepalive");
		if(sys->export(dfd, dir, Sys->EXPASYNC) < 0)
			sys->fprint(sys->fildes(2), "regaudio: export %s: %r\n", dir);
		dfd = nil;
		lfd = nil;
	}
}

regloop(regaddr, svcname, sname: string)
{
	sys->pctl(Sys->FORKNS | Sys->FORKFD, 1 :: 2 :: nil);
	(rhost, rport) := splitaddr(regaddr, "6675");
	target := "tcp!" + rhost + "!" + rport;
	record := sys->sprint(
		"%s resource audio proto styx auth none sysname %s speaker max98357a mic inmp441",
		svcname, sname);

	for(;;){
		(cfd, dfd) := tcpdial(rhost, rport);
		if(dfd == nil){
			sys->sleep(5000);
			continue;
		}
		sys->fprint(cfd, "keepalive");
		if(sys->mount(dfd, nil, "/mnt/registry", Sys->MREPL, "") < 0){
			sys->print("regaudio: mount %s failed: %r\n", target);
			dfd = nil;
			cfd = nil;
			sys->sleep(5000);
			continue;
		}
		dfd = nil;
		cfd = nil;

		regfd := registeronce(svcname, record);
		if(regfd == nil){
			sys->unmount(nil, "/mnt/registry");
			sys->sleep(5000);
			continue;
		}

		sys->print("regaudio: registered %s at %s\n", svcname, target);

		# Keep regfd open; periodically verify entry still exists in registry
		for(;;){
			sys->sleep(15000);
			(ok, nil) := sys->stat("/mnt/registry/" + svcname);
			if(ok < 0){
				sys->print("regaudio: registry lost, reconnecting...\n");
				break;
			}
		}
		regfd = nil;
		sys->unmount(nil, "/mnt/registry");
		sys->sleep(3000);
	}
}

registeronce(svcname, record: string): ref Sys->FD
{
	regfd := sys->open("/mnt/registry/new", Sys->ORDWR);
	if(regfd == nil){
		sys->print("regaudio: open /mnt/registry/new: %r\n");
		return nil;
	}
	b := array of byte record;
	if(sys->write(regfd, b, len b) >= 0)
		return regfd;

	# Stale entry left by a hard reset? Remove and retry once.
	regfd = nil;
	sys->remove("/mnt/registry/" + svcname);
	regfd = sys->open("/mnt/registry/new", Sys->ORDWR);
	if(regfd == nil)
		return nil;
	if(sys->write(regfd, b, len b) < 0){
		sys->print("regaudio: register %s failed: %r\n", svcname);
		return nil;
	}
	return regfd;
}

tcpannounce(port: string): (ref Sys->FD, string)
{
	cfd := sys->open("/net/tcp/clone", Sys->ORDWR);
	if(cfd == nil)
		return (nil, nil);
	cno := readnum(cfd);
	if(cno == nil)
		return (nil, nil);
	if(sys->fprint(cfd, "announce *!%s", port) < 0)
		return (nil, nil);
	return (cfd, "/net/tcp/" + cno);
}

tcpdial(host, port: string): (ref Sys->FD, ref Sys->FD)
{
	cfd := sys->open("/net/tcp/clone", Sys->ORDWR);
	if(cfd == nil)
		return (nil, nil);
	cno := readnum(cfd);
	if(cno == nil)
		return (nil, nil);
	if(sys->fprint(cfd, "connect %s!%s", host, port) < 0)
		return (nil, nil);
	dfd := sys->open("/net/tcp/" + cno + "/data", Sys->ORDWR);
	if(dfd == nil)
		return (nil, nil);
	return (cfd, dfd);
}

splitaddr(addr, defport: string): (string, string)
{
	(n, flds) := sys->tokenize(addr, "!");
	if(n >= 3)
		return (hd tl flds, hd tl tl flds);
	if(n == 2)
		return (hd flds, hd tl flds);
	return (addr, defport);
}

localip(): string
{
	# 1. Try /net/bootp ("ipaddr x.x.x.x")
	s := readfile("/net/bootp");
	if(s != nil){
		(nil, lines) := sys->tokenize(s, "\r\n");
		for(; lines != nil; lines = tl lines){
			(n, flds) := sys->tokenize(hd lines, " \t");
			if(n >= 2 && hd flds == "ipaddr")
				return hd tl flds;
		}
	}
	# 2. Fallback to /net/ipifc/0/status (static IP)
	s = readfile("/net/ipifc/0/status");
	if(s != nil){
		(nil, lines) := sys->tokenize(s, "\r\n");
		if(lines != nil)
			lines = tl lines;	# skip device header line
		for(; lines != nil; lines = tl lines){
			(n, flds) := sys->tokenize(hd lines, " \t");
			if(n >= 1){
				ip := hd flds;
				if(ip != "127.0.0.1" && ip != "::1" && indexc(ip, '.') > 0)
					return ip;
			}
		}
	}
	return nil;
}

readnum(fd: ref Sys->FD): string
{
	buf := array[32] of byte;
	n := sys->read(fd, buf, len buf);
	if(n <= 0)
		return nil;
	return string int string buf[0:n];
}

readfile(path: string): string
{
	fd := sys->open(path, Sys->OREAD);
	if(fd == nil)
		return nil;
	buf := array[512] of byte;
	n := sys->read(fd, buf, len buf);
	if(n <= 0)
		return nil;
	return trim(string buf[0:n]);
}

readenv(path: string): string
{
	return readfile(path);
}

indexc(s: string, c: int): int
{
	for(i := 0; i < len s; i++)
		if(s[i] == c)
			return i;
	return -1;
}

trim(s: string): string
{
	i := 0;
	while(i < len s && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
		i++;
	j := len s;
	while(j > i && (s[j-1] == ' ' || s[j-1] == '\t' || s[j-1] == '\r' || s[j-1] == '\n'))
		j--;
	return s[i:j];
}

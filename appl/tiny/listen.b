implement Listen;

include "sys.m";
	sys: Sys;
include "draw.m";

Listen: module
{
	init: fn(ctxt: ref Draw->Context, argv: list of string);
};

Command: module
{
	init: fn(ctxt: ref Draw->Context, argv: list of string);
};

verbose := 0;

usage()
{
	sys->fprint(sys->fildes(2), "Usage: listen [-Avst] addr command [arg...]\n");
	raise "fail:usage";
}

init(ctxt: ref Draw->Context, argv: list of string)
{
	sys = load Sys Sys->PATH;
	if(argv != nil)
		argv = tl argv;

	synchronous := 0;
	for(; argv != nil && len hd argv > 1 && (hd argv)[0] == '-'; argv = tl argv){
		opt := hd argv;
		for(i := 1; i < len opt; i++){
			case opt[i] {
			'A' or 't' =>
				;
			'v' =>
				verbose = 1;
			's' =>
				synchronous = 1;
			* =>
				usage();
			}
		}
	}

	if(len argv < 2)
		usage();

	addr := hd argv;
	cmd := tl argv;

	cmdpath := resolve(hd cmd);
	if((load Command cmdpath) == nil){
		sys->fprint(sys->fildes(2), "listen: cannot load %s: %r\n", cmdpath);
		raise "fail:bad command";
	}

	(netdir, proto, rem) := parseaddr(addr);
	if(proto == nil || rem == nil){
		sys->fprint(sys->fildes(2), "listen: bad address: %s\n", addr);
		raise "fail:bad address";
	}

	(cfd, adir) := announce(netdir, proto, rem);
	if(cfd == nil){
		sys->fprint(sys->fildes(2), "listen: announce %s: %r\n", addr);
		raise "fail:announce";
	}
	if(verbose)
		sys->fprint(sys->fildes(2), "listen: announced %s on %s\n", addr, adir);

	pdir := netdir + "/" + proto;
	if(synchronous)
		listener(ctxt, cfd, adir, pdir, cmdpath, cmd);
	else
		spawn listener(ctxt, cfd, adir, pdir, cmdpath, cmd);
}

listener(ctxt: ref Draw->Context, cfd: ref Sys->FD, adir, pdir, cmdpath: string, cmd: list of string)
{
	sys->pctl(Sys->FORKFD, cfd.fd :: 2 :: nil);
	for(;;){
		lfd := sys->open(adir + "/listen", Sys->ORDWR);
		if(lfd == nil){
			sys->fprint(sys->fildes(2), "listen: %s/listen: %r\n", adir);
			return;
		}
		cno := readchan(lfd);
		if(cno == nil){
			sys->fprint(sys->fildes(2), "listen: read %s/listen: %r\n", adir);
			continue;
		}
		cdir := pdir + "/" + cno;
		if(verbose)
			sys->fprint(sys->fildes(2), "listen: connection on %s\n", cdir);
		sys->fprint(lfd, "accept %s", cno);
		dfd := sys->open(cdir + "/data", Sys->ORDWR);
		if(dfd == nil){
			sys->fprint(sys->fildes(2), "listen: open %s/data: %r\n", cdir);
			continue;
		}
		sys->fprint(lfd, "keepalive");
		sync := chan of int;
		spawn serve(ctxt, dfd, cmdpath, cmd, sync);
		<-sync;
		dfd = nil;
		lfd = nil;
	}
}

serve(ctxt: ref Draw->Context, dfd: ref Sys->FD, cmdpath: string, cmd: list of string, sync: chan of int)
{
	sys->pctl(Sys->FORKFD, dfd.fd :: 2 :: nil);
	sys->dup(dfd.fd, 0);
	sys->dup(dfd.fd, 1);
	dfd = nil;
	sync <-= 1;

	mod := load Command cmdpath;
	if(mod == nil){
		sys->fprint(sys->fildes(2), "listen: cannot load %s: %r\n", cmdpath);
		return;
	}
	mod->init(ctxt, cmd);
}

announce(netdir, proto, rem: string): (ref Sys->FD, string)
{
	pdir := netdir + "/" + proto;
	cfd := sys->open(pdir + "/clone", Sys->ORDWR);
	if(cfd == nil)
		return (nil, nil);
	cno := readchan(cfd);
	if(cno == nil)
		return (nil, nil);
	if(sys->fprint(cfd, "announce %s", rem) < 0)
		return (nil, nil);
	return (cfd, pdir + "/" + cno);
}

readchan(fd: ref Sys->FD): string
{
	buf := array[64] of byte;
	n := sys->read(fd, buf, len buf);
	if(n <= 0)
		return nil;
	return string int string buf[0:n];
}

resolve(cmd: string): string
{
	if(cmd == nil)
		return nil;
	if(cmd[0] == '/' || (len cmd >= 2 && cmd[0:2] == "./"))
		return cmd;
	if(len cmd >= 4 && cmd[len cmd - 4:] == ".dis")
		return "/dis/" + cmd;
	return "/dis/" + cmd + ".dis";
}

# Parse [[/netdir/]proto!]host!port, mapping well-known service "styx" -> "6666"
parseaddr(addr: string): (string, string, string)
{
	netdir := "/net";
	p := indexc(addr, '!');
	if(p < 0)
		return (nil, nil, nil);
	head := addr[0:p];
	rem := addr[p+1:];
	proto := head;
	if(len head > 0 && (head[0] == '/' || head[0] == '#')){
		s := rindexc(head, '/');
		if(s <= 0)
			return (nil, nil, nil);
		netdir = head[0:s];
		proto = head[s+1:];
	}
	# Map service name "styx" -> "6666" when /net/cs is not running
	q := indexc(rem, '!');
	if(q >= 0 && rem[q+1:] == "styx")
		rem = rem[0:q+1] + "6666";
	return (netdir, proto, rem);
}

indexc(s: string, c: int): int
{
	for(i := 0; i < len s; i++)
		if(s[i] == c)
			return i;
	return -1;
}

rindexc(s: string, c: int): int
{
	for(i := len s - 1; i >= 0; i--)
		if(s[i] == c)
			return i;
	return -1;
}

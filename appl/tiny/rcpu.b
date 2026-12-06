implement Rcpu;

include "sys.m";
	sys: Sys;
include "draw.m";
include "sh.m";

Rcpu: module
{
	init: fn(ctxt: ref Draw->Context, argv: list of string);
};

usage()
{
	sys->fprint(sys->fildes(2), "Usage: rcpu [-d dir] [-p port] host\n");
	raise "fail:usage";
}

init(nil: ref Draw->Context, argv: list of string)
{
	sys = load Sys Sys->PATH;
	if(argv != nil)
		argv = tl argv;

	dir := "/dev";
	port := "17010";
	fallbacksh := 0;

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
		"-s" =>
			fallbacksh = 1;
		* =>
			usage();
		}
	}

	if(argv == nil){
		envh := readenv("/env/rcpu");
		if(envh == nil)
			usage();
		argv = envh :: nil;
		envp := readenv("/env/rcpuport");
		if(envp != nil)
			port = envp;
	}

	target := hd argv;
	# Accept either "host", "host!port", or "tcp!host!port"
	(n, flds) := sys->tokenize(target, "!");
	host := target;
	if(n == 2){
		host = hd flds;
		port = hd tl flds;
	}else if(n >= 3){
		host = hd tl flds;
		port = hd tl tl flds;
	}

	cfd := sys->open("/net/tcp/clone", Sys->ORDWR);
	if(cfd == nil){
		sys->fprint(sys->fildes(2), "rcpu: open /net/tcp/clone: %r\n");
		if(fallbacksh)
			launchsh();
		raise "fail:dial";
	}
	buf := array[32] of byte;
	nr := sys->read(cfd, buf, len buf);
	if(nr <= 0){
		sys->fprint(sys->fildes(2), "rcpu: read clone: %r\n");
		if(fallbacksh)
			launchsh();
		raise "fail:dial";
	}
	cno := trimnum(string buf[0:nr]);
	if(sys->fprint(cfd, "connect %s!%s", host, port) < 0){
		sys->fprint(sys->fildes(2), "rcpu: connect %s!%s: %r\n", host, port);
		if(fallbacksh)
			launchsh();
		raise "fail:dial";
	}
	dfd := sys->open("/net/tcp/" + cno + "/data", Sys->ORDWR);
	if(dfd == nil){
		sys->fprint(sys->fildes(2), "rcpu: open data: %r\n");
		if(fallbacksh)
			launchsh();
		raise "fail:dial";
	}

	sys->print("rcpu: exporting %s to %s!%s\n", dir, host, port);
	if(sys->export(dfd, dir, Sys->EXPWAIT) < 0){
		sys->fprint(sys->fildes(2), "rcpu: export %s: %r\n", dir);
		if(fallbacksh)
			launchsh();
		raise "fail:export";
	}
	sys->print("rcpu: session ended\n");
	if(fallbacksh)
		launchsh();
}

launchsh()
{
	sh := load Command "/dis/tiny/sh.dis";
	if(sh != nil)
		spawn sh->init(nil, "sh" :: nil);
}

trimnum(s: string): string
{
	i := 0;
	while(i < len s && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
		i++;
	j := len s;
	while(j > i && (s[j-1] == ' ' || s[j-1] == '\t' || s[j-1] == '\n' || s[j-1] == '\r'))
		j--;
	return s[i:j];
}

readenv(path: string): string
{
	fd := sys->open(path, Sys->OREAD);
	if(fd == nil)
		return nil;
	b := array[128] of byte;
	n := sys->read(fd, b, len b);
	if(n <= 0)
		return nil;
	return trimnum(string b[0:n]);
}

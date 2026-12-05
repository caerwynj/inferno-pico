implement Init;

include "sys.m";
	sys: Sys;
include "draw.m";
include "sh.m";

Init: module
{
	init: fn();
};

init()
{
	sys = load Sys Sys->PATH;
	sys->print("Hello world! from Dis!\n");

	sys->bind("/", "/", Sys->MREPL);
	dobind("#p", "/prog", sys->MREPL);	# prog
	dobind("#c", "/dev", sys->MREPL);	# console & keyboard
	dobind("#i", "/dev", sys->MAFTER);	# draw
	dobind("#m", "/dev", sys->MAFTER);	# pointer & cursor
	dobind("#S", "/dev", sys->MAFTER);	# sd card
	sys->bind("#d", "/fd", Sys->MREPL);
	sys->bind("#e", "/env", sys->MREPL|sys->MCREATE);	# environment

	setsysname("houseboy");			# set system name
	sys->chdir("/");

	sdstartup();

	sh := load Command "/dis/tiny/sh.dis";
	if(sh == nil){
		err(sys->sprint("can't load /dis/tiny/sh.dis: %r"));
		return;
	}
	spawn sh->init(nil, "sh" :: nil);
}

sdstartup()
{
	cfg, dev, cfgname: string;
	devs := "/dev/sdM0/dos" :: "/dev/sdM0/data" :: nil;
	names := "/houseboy.cfg" :: "/picow.cfg" :: "/picocalc.cfg" :: nil;
	for(dl := devs; dl != nil && cfg == nil; dl = tl dl){
		tfd := sys->open(hd dl, Sys->OREAD);
		if(tfd == nil)
			continue;
		tfd = nil;
		for(nl := names; nl != nil && cfg == nil; nl = tl nl){
			cfg = readfatfile(hd dl, hd nl);
			if(cfg != nil){
				dev = hd dl;
				cfgname = hd nl;
			}
		}
	}

	ssid, pass, ip, gw, rcpu, port, sname, scriptpath: string;
	autorcpu := 0;
	cmds: list of string;

	if(cfg != nil){
		sys->print("init: loaded %s from %s\n", cfgname, dev);
		lines := splitlines(cfg);
		for(; lines != nil; lines = tl lines){
			line := trim(hd lines);
			if(line == "" || line[0] == '#')
				continue;
			eq := indexof(line, '=');
			if(eq <= 0)
				continue;
			k := trim(line[0:eq]);
			v := trim(line[eq+1:]);
			case k {
			"ssid" =>	ssid = v;
			"pass" =>	pass = v;
			"ip" =>		ip = v;
			"gw" =>		gw = v;
			"rcpu" =>	rcpu = v;
			"port" =>	port = v;
			"sysname" =>	sname = v;
			"script" =>	scriptpath = v;
			"autorcpu" =>
				if(v == "1" || v == "true" || v == "yes")
					autorcpu = 1;
			"cmd" =>
				if(v != "")
					cmds = v :: cmds;
			}
		}
	}

	# Read optional startup script BEFORE bringing up Wi-Fi/DHCP to keep peak RAM low
	if(scriptpath != nil && scriptpath != ""){
		script := readfatfile(dev, scriptpath);
		if(script != nil){
			slines := splitlines(script);
			for(; slines != nil; slines = tl slines){
				line := trim(hd slines);
				if(line == "" || line[0] == '#')
					continue;
				cmds = line :: cmds;
			}
		}
	}

	if(sname != nil && sname != "")
		setsysname(sname);
	if(rcpu != nil && rcpu != "")
		writeenv("/env/rcpu", rcpu);
	if(port != nil && port != "")
		writeenv("/env/rcpuport", port);

	if(ssid != nil && ssid != "")
		connectwifi(ssid, pass, ip, gw);

	# Reverse cmds to preserve file order and run each via tiny sh
	if(cmds != nil){
		sh := load Command "/dis/tiny/sh.dis";
		if(sh != nil){
			ordered: list of string;
			for(; cmds != nil; cmds = tl cmds)
				ordered = hd cmds :: ordered;
			for(; ordered != nil; ordered = tl ordered){
				c := hd ordered;
				{
					sh->init(nil, "sh" :: "-n" :: "-e" :: "-c" :: c :: nil);
				} exception {
				* =>
					sys->print("init: cmd failed: %s\n", c);
				}
			}
		}
	}

	if(autorcpu && rcpu != nil && rcpu != ""){
		rmod := load Command "/dis/rcpu.dis";
		if(rmod != nil){
			sys->print("init: autorcpu -> %s\n", rcpu);
			{
				rmod->init(nil, "rcpu" :: nil);
			} exception {
			* =>
				sys->print("init: rcpu failed\n");
			}
		}
	}
}

connectwifi(ssid, pass, ip, gw: string)
{
	cmd: string;
	if(pass != nil && pass != "")
		cmd = "join " + quote(ssid) + " " + quote(pass);
	else
		cmd = "join " + quote(ssid);

	up := 0;
	for(attempt := 0; attempt < 2 && !up; attempt++){
		fd := sys->open("/net/ether0/clone", Sys->ORDWR);
		if(fd == nil){
			err(sys->sprint("open /net/ether0/clone: %r"));
			return;
		}
		if(attempt == 0)
			sys->print("init: joining Wi-Fi %q...\n", ssid);
		else
			sys->print("init: retrying Wi-Fi %q...\n", ssid);
		if(sys->fprint(fd, "%s", cmd) < 0){
			err(sys->sprint("wifi join failed: %r"));
			fd = nil;
			if(attempt == 0){
				sys->sleep(500);
				continue;
			}
			return;
		}
		fd = nil;

		# Wait up to 10s per attempt for Wi-Fi link up
		for(i := 0; i < 40; i++){
			if(wifilinkup()){
				up = 1;
				break;
			}
			sys->sleep(250);
		}
		if(!up && attempt == 0)
			sys->sleep(500);
	}
	if(!up){
		err("Wi-Fi link timeout");
		return;
	}

	if(ip != nil && ip != ""){
		cfd := sys->open("/net/ipifc/0/ctl", Sys->OWRITE);
		if(cfd == nil || sys->fprint(cfd, "add %s", ip) < 0)
			err(sys->sprint("static ip %s: %r", ip));
		else
			sys->print("init: ip %s\n", ip);
		if(gw != nil && gw != ""){
			rfd := sys->open("/net/iproute", Sys->OWRITE);
			if(rfd == nil || sys->fprint(rfd, "add 0.0.0.0 0.0.0.0 %s", gw) < 0)
				err(sys->sprint("default gw %s: %r", gw));
		}
		return;
	}

	# Run in-kernel DHCP (bootp) with one retry
	sys->print("init: dhcp...\n");
	ok := 0;
	for(try := 0; try < 2; try++){
		cfd := sys->open("/net/ipifc/0/ctl", Sys->OWRITE);
		if(cfd != nil && sys->fprint(cfd, "bootp") >= 0){
			ok = 1;
			break;
		}
		sys->sleep(500);
	}
	if(!ok){
		err("dhcp failed");
		return;
	}

	bfd := sys->open("/net/bootp", Sys->OREAD);
	if(bfd != nil){
		b := array[512] of byte;
		n := sys->read(bfd, b, len b);
		if(n > 0){
			lines := splitlines(string b[0:n]);
			for(; lines != nil; lines = tl lines){
				l := trim(hd lines);
				if(startswith(l, "ipaddr") || startswith(l, "gwip"))
					sys->print("init: %s\n", l);
			}
		}
	}
}

wifilinkup(): int
{
	fd := sys->open("/net/ether0/ifstats", Sys->OREAD);
	if(fd == nil)
		return 0;
	b := array[512] of byte;
	n := sys->read(fd, b, len b);
	if(n <= 0)
		return 0;
	s := string b[0:n];
	return contains(s, "linkup: 1");
}

fatcatproc(dev, path: string, outfd: ref Sys->FD, sync, done: chan of int)
{
	sys->pctl(Sys->FORKFD, nil);
	sys->dup(outfd.fd, 1);
	outfd = nil;
	nfd := sys->open("/dev/null", Sys->OWRITE);
	if(nfd != nil){
		sys->dup(nfd.fd, 2);
		nfd = nil;
	}
	sync <-= 1;

	fat := load Command "/dis/fat.dis";
	if(fat != nil){
		{
			fat->init(nil, "fat" :: "cat" :: dev :: path :: nil);
		} exception {
		* =>
			;
		}
	}
	done <-= 1;
}

readfatfile(dev, path: string): string
{
	p := array[2] of ref Sys->FD;
	if(sys->pipe(p) < 0)
		return nil;
	sync := chan of int;
	done := chan of int;
	spawn fatcatproc(dev, path, p[1], sync, done);
	<-sync;
	p[1] = nil;

	out := "";
	buf := array[512] of byte;
	total := 0;
	while(total < 4096){
		n := sys->read(p[0], buf, len buf);
		if(n <= 0)
			break;
		out += string buf[0:n];
		total += n;
	}
	p[0] = nil;
	<-done;
	if(len out == 0)
		return nil;
	return out;
}

writeenv(path, val: string)
{
	fd := sys->create(path, Sys->OWRITE, 8r666);
	if(fd != nil){
		b := array of byte val;
		sys->write(fd, b, len b);
	}
}

quote(s: string): string
{
	r := "'";
	for(i := 0; i < len s; i++){
		if(s[i] == '\'')
			r += "''";
		else
			r[len r] = s[i];
	}
	r += "'";
	return r;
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

splitlines(s: string): list of string
{
	rev: list of string;
	start := 0;
	for(i := 0; i < len s; i++){
		if(s[i] == '\n'){
			rev = s[start:i] :: rev;
			start = i + 1;
		}
	}
	if(start < len s)
		rev = s[start:] :: rev;
	out: list of string;
	for(; rev != nil; rev = tl rev)
		out = hd rev :: out;
	return out;
}

indexof(s: string, c: int): int
{
	for(i := 0; i < len s; i++)
		if(s[i] == c)
			return i;
	return -1;
}

startswith(s, pfx: string): int
{
	if(len s < len pfx)
		return 0;
	return s[0:len pfx] == pfx;
}

contains(s, sub: string): int
{
	n := len sub;
	if(n == 0)
		return 1;
	for(i := 0; i + n <= len s; i++)
		if(s[i:i+n] == sub)
			return 1;
	return 0;
}

setsysname(def: string)
{
	v := array of byte def;

	fd := sys->open("/env/sysname", sys->OREAD);
	if(fd != nil){
		buf := array[Sys->NAMEMAX] of byte;
		nr := sys->read(fd, buf, len buf);
		while(nr > 0 && buf[nr-1] == byte '\n')
			nr--;
		if(nr > 0)
			v = buf[0:nr];
	}
	fd = sys->open("/dev/sysname", sys->OWRITE);
	if(fd != nil)
		sys->write(fd, v, len v);
}

err(s: string)
{
	sys->fprint(sys->fildes(2), "init: %s\n", s);
}

dobind(f, t: string, flags: int)
{
	if(sys->bind(f, t, flags) < 0)
		err(sys->sprint("can't bind %s on %s: %r", f, t));
}

implement Rstyxd;

include "sys.m";
include "draw.m";
include "sh.m";
include "string.m";

sys: Sys;
str: String;
stderr: ref Sys->FD;

PROBE_INTERVAL: con 1000;	# ms between Styx mount health probes
PROBE_TIMEOUT:  con 4000;	# ms without reply -> client dead

Rstyxd: module
{
	init: fn(ctxt: ref Draw->Context, argv: list of string);
};

#
# Run under `listen -A` (no authentication/encryption) or normal `listen`.
# If invoked with command arguments (e.g. `auxi/rstyxd wm/wm wm/sh`), runs
# that command directly after mounting fd 0; if invoked with no arguments,
# reads the standard rstyxd length-prefixed command line from fd 0 first.
# Monitors the mounted client connection and terminates every Limbo prog
# forked during the session (including NEWPGRP/FORKNS children) on exit or
# disconnect.
#
init(nil: ref Draw->Context, argv: list of string)
{
	sys = load Sys Sys->PATH;
	str = load String String->PATH;
	if(str == nil)
		badmod(String->PATH);

	fd := sys->fildes(0);
	stderr = sys->fildes(2);
	netdir := fd0netdir();
	sys->pctl(Sys->FORKFD, fd.fd :: stderr.fd :: nil);

	if(argv != nil)
		argv = tl argv;

	args: list of string;
	if(argv != nil){
		args = argv;
	}else{
		args = readargs(fd);
		if(args == nil)
			err(sys->sprint("error reading arguments: %r"));
	}

	cmd := hd args;
	s := "";
	for(a := args; a != nil; a = tl a)
		s += hd a + " ";
	sys->fprint(stderr, "rstyxd: cmd: %s(%s)\n", s, netdir);
	s = nil;

	mod := loadcmd(cmd);
	if(mod == nil)
		badmod(cmd);

	# Supervisor runs in its own namespace holding the /n/client mount,
	# WITHOUT the /n/local session tag so killsession never kills us.
	sys->pctl(Sys->FORKNS | Sys->FORKENV | Sys->NEWPGRP, nil);

	if(sys->mount(fd, nil, "/n/client", Sys->MREPL, "") < 0)
		err(sys->sprint("cannot mount connection on /n/client: %r"));
	fd = nil;

	devdir := "/n/client/dev";
	if(!exists(devdir))
		devdir = "/n/client";
	probe := devdir + "/sysname";

	spidch := chan of int;
	done := chan[1] of int;
	spawn runcmd(mod, args, netdir, devdir, spidch, done);
	sesspgrp := <-spidch;

	wpidch := chan of int;
	dead := chan[1] of string;
	wstop := chan[1] of int;
	spawn watchdog(probe, wpidch, dead, wstop);
	watchpgrp := <-wpidch;

	reason := "session ended";
	alt {
	<-done =>
		alt {
		wstop <-= 1 => ;
		* => ;
		}
	reason = <-dead =>
		;
	}

	killpgrp(watchpgrp);
	killsession(netdir, sesspgrp);
	sys->fprint(stderr, "rstyxd: %s (%s)\n", reason, netdir);
}

loadcmd(cmd: string): Command
{
	file: string;
	if(cmd == "sh")
		file = "/dis/sh.dis";
	else if(len cmd > 4 && cmd[len cmd - 4:] == ".dis")
		file = cmd;
	else
		file = cmd + ".dis";

	mod := load Command file;
	if(mod == nil && (len file == 0 || file[0] != '/'))
		mod = load Command "/dis/" + file;
	return mod;
}

runcmd(mod: Command, args: list of string, netdir, devdir: string,
	spidch: chan of int, done: chan of int)
{
	sys->pctl(Sys->FORKNS | Sys->FORKFD | Sys->FORKENV | Sys->NEWPGRP, nil);
	spidch <-= sys->pctl(0, nil);

	if(netdir != nil)
		sys->bind(netdir, "/n/local", Sys->MAFTER);

	if(sys->bind(devdir, "/dev", Sys->MBEFORE) < 0){
		sys->fprint(stderr, "rstyxd: cannot bind %s to /dev: %r\n", devdir);
		alt {
		done <-= 1 => ;
		* => ;
		}
		return;
	}
	if(!exists("/dev/cursor"))
		sys->bind("/dev/null", "/dev/cursor", Sys->MREPL);

	cfd := sys->open("/dev/cons", Sys->OREAD);
	if(cfd == nil)
		cfd = sys->open("/dev/null", Sys->OREAD);
	if(cfd != nil)
		sys->dup(cfd.fd, 0);

	cfd = sys->open("/dev/cons", Sys->OWRITE);
	if(cfd == nil)
		cfd = sys->open("/dev/null", Sys->OWRITE);
	if(cfd != nil){
		sys->dup(cfd.fd, 1);
		sys->dup(cfd.fd, 2);
	}
	cfd = nil;

	{
		mod->init(nil, args);
	} exception {
	* =>
		;
	}
	alt {
	done <-= 0 => ;
	* => ;
	}
}

probeproc(path: string, res: chan of int)
{
	(ok, nil) := sys->stat(path);
	alt {
	res <-= (ok >= 0) => ;
	* => ;
	}
}

timerproc(ms: int, pidch: chan of int, ch: chan of int)
{
	pidch <-= sys->pctl(0, nil);
	sys->sleep(ms);
	alt {
	ch <-= 1 => ;
	* => ;
	}
}

watchdog(probe: string, wpidch: chan of int, dead: chan of string, stop: chan of int)
{
	sys->pctl(Sys->NEWPGRP, nil);
	wpid := sys->pctl(0, nil);
	wpidch <-= wpid;

	for(;;){
		tpidch := chan of int;
		tick := chan[1] of int;
		spawn timerproc(PROBE_INTERVAL, tpidch, tick);
		tpid := <-tpidch;
		alt {
		<-stop =>
			killpgrp(wpid);
			return;
		<-tick =>
			;
		}

		res := chan[1] of int;
		tout := chan[1] of int;
		spawn probeproc(probe, res);
		spawn timerproc(PROBE_TIMEOUT, tpidch, tout);
		tpid = <-tpidch;
		alt {
		<-stop =>
			killpgrp(wpid);
			return;
		ok := <-res =>
			killprog(tpid);
			if(!ok){
				alt {
				dead <-= "client disconnected" => ;
				* => ;
				}
				killpgrp(wpid);
				return;
			}
		<-tout =>
			alt {
			dead <-= "client timed out" => ;
			* => ;
			}
			killpgrp(wpid);
			return;
		}
	}
}

#
# Extract connection directory (e.g. "/net/tcp/1") from fd 0 in /prog/<pid>/fd.
#
fd0netdir(): string
{
	pid := sys->pctl(0, nil);
	s := readall(sys->sprint("/prog/%d/fd", pid));
	if(s == nil)
		return nil;
	(nil, lines) := sys->tokenize(s, "\n");
	if(lines != nil)
		lines = tl lines;	# skip cwd line
	for(; lines != nil; lines = tl lines){
		(nil, flds) := sys->tokenize(hd lines, " \t");
		if(flds == nil || hd flds != "0")
			continue;
		last := "";
		for(; flds != nil; flds = tl flds)
			last = hd flds;
		if(len last > 5 && last[len last - 5:] == "/data")
			return last[0:len last - 5];
		return nil;
	}
	return nil;
}

killsession(tag: string, fallbackpgrp: int)
{
	if(fallbackpgrp > 0)
		killpgrp(fallbackpgrp);
	if(tag == nil)
		return;
	mypid := sys->pctl(0, nil);
	for(pass := 0; pass < 3; pass++){
		found := 0;
		pfd := sys->open("/prog", Sys->OREAD);
		if(pfd == nil)
			return;
		for(;;){
			(n, dirs) := sys->dirread(pfd);
			if(n <= 0)
				break;
			for(i := 0; i < n; i++){
				pid := int dirs[i].name;
				if(pid <= 0 || pid == mypid)
					continue;
				if(hasnstag(dirs[i].name, tag)){
					found = 1;
					writeprogctl(dirs[i].name, "killgrp");
					writeprogctl(dirs[i].name, "kill");
				}
			}
		}
		if(!found)
			break;
	}
}

hasnstag(pidstr, tag: string): int
{
	s := readall("/prog/" + pidstr + "/ns");
	if(s == nil)
		return 0;
	(nil, toks) := sys->tokenize(s, " \t\r\n");
	for(; toks != nil; toks = tl toks)
		if(hd toks == tag)
			return 1;
	return 0;
}

readall(path: string): string
{
	fd := sys->open(path, Sys->OREAD);
	if(fd == nil)
		return nil;
	out := "";
	buf := array[4096] of byte;
	for(;;){
		n := sys->read(fd, buf, len buf);
		if(n <= 0)
			break;
		out += string buf[0:n];
	}
	return out;
}

writeprogctl(pidstr, msg: string)
{
	fd := sys->open("/prog/" + pidstr + "/ctl", Sys->OWRITE);
	if(fd != nil)
		sys->fprint(fd, "%s", msg);
}

killprog(pid: int)
{
	if(pid > 0)
		writeprogctl(string pid, "kill");
}

killpgrp(pid: int)
{
	if(pid > 0)
		writeprogctl(string pid, "killgrp");
}

exists(path: string): int
{
	(ok, nil) := sys->stat(path);
	return ok >= 0;
}

readargs(fd: ref Sys->FD): list of string
{
	buf := array[1024] of byte;
	c := array[1] of byte;
	for(i := 0; ; i++){
		if(i >= len buf || sys->read(fd, c, 1) != 1)
			return nil;
		buf[i] = c[0];
		if(c[0] == byte '\n')
			break;
	}
	nb := int string buf[0:i];
	if(nb <= 0)
		return nil;
	args := readn(fd, nb);
	if(args == nil)
		return nil;
	return str->unquoted(string args[0:nb]);
}

readn(fd: ref Sys->FD, nb: int): array of byte
{
	buf := array[nb] of byte;
	if(sys->readn(fd, buf, nb) != nb)
		return nil;
	return buf;
}

err(s: string)
{
	sys->fprint(stderr, "rstyxd: %s\n", s);
	raise "fail:error";
}

badmod(s: string)
{
	sys->fprint(stderr, "rstyxd: can't load %s: %r\n", s);
	raise "fail:load";
}

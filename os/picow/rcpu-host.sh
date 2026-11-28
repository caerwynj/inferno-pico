#!/bin/sh
# Unauthenticated Inferno host listener for PicoCalc `rcpu`.
# Mounts the PicoCalc's exported /dev (/dev/draw, /dev/cons, /dev/keyboard),
# binds /dev/null over /dev/cursor (for headless emu), and starts a remote shell
# (or optional command passed as $1, e.g. "wm/wm wm/sh").

INFERNO_ROOT="${INFERNO_ROOT:-/home/caerwyn/inferno64}"
EMU="${EMU:-$INFERNO_ROOT/Linux/arm64/bin/emu}"
PORT="${PORT:-17010}"
CMD="${1:-sh -i </dev/cons >/dev/cons >[2=1]}"

echo "rcpu-host: listening on tcp!*!$PORT (emu=$EMU)"
exec "$EMU" -r"$INFERNO_ROOT" /dis/sh.dis -c "
listen -v -A -s tcp!*!$PORT {
	load std
	echo rcpu-host: client connected >[1=2]
	if {mount -A /fd/0 /n/client} {
		bind -b /n/client /dev
		if {! ftest -e /n/client/cursor} {
			bind /dev/null /dev/cursor
		}
		echo '=== Connected to inferno64 host ===' >/dev/cons
		$CMD
		echo rcpu-host: session ended >[1=2]
	} {
		echo rcpu-host: mount failed >[1=2]
	}
}
"

#!/bin/sh
# Mount a Pico W's exported /dev and run FAT32 dossrv on the Inferno host.
# On the Pico W:
#   listen -A -v tcp!*!6666 export /dev
# On the host:
#   ./os/picow/dossrv-host.sh <picow-ip> [command]

if [ $# -lt 1 ]; then
	echo "Usage: $0 <picow-ip> [sh-command]" >&2
	exit 1
fi

HOST="$1"
CMD="${2:-sh -i}"
INFERNO_ROOT="${INFERNO_ROOT:-/home/caerwyn/inferno64}"
EMU="${EMU:-$INFERNO_ROOT/Linux/arm64/bin/emu}"
PORT="${PORT:-6666}"
SDDEV="${SDDEV:-sdM0/dos}"
MTPT="${MTPT:-/n/remote}"

exec "$EMU" -r"$INFERNO_ROOT" /dis/sh.dis -c "
load std
if {mount -A tcp!$HOST!$PORT /n/client} {
	if {dossrv -S 4 -f /n/client/$SDDEV -m $MTPT} {
		echo 'Mounted tcp!$HOST!$PORT/$SDDEV at $MTPT' >[1=2]
		$CMD
		unmount $MTPT
	} {
		echo 'dossrv-host: dossrv failed' >[1=2]
	}
	unmount /n/client
} {
	echo 'dossrv-host: mount tcp!$HOST!$PORT failed' >[1=2]
}
"

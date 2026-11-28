#!/bin/sh
# Unauthenticated Inferno host listener for PicoCalc `rcpu`.
# Runs a normal `listen -A` service backed by `auxi/rstyxd` in a single
# persistent `emu` instance.
#
# Usage:
#   ./os/picow/rcpu-host.sh [command]
# Example:
#   ./os/picow/rcpu-host.sh "wm/wm wm/sh"

INFERNO_ROOT="${INFERNO_ROOT:-/home/caerwyn/inferno64}"
EMU="${EMU:-$INFERNO_ROOT/Linux/arm64/bin/emu}"
PORT="${PORT:-17010}"
CMD="${1:-sh -i}"

echo "rcpu-host: listening on tcp!*!$PORT (emu=$EMU)"
exec "$EMU" -I -r"$INFERNO_ROOT" /dis/sh.dis -c "
load std
listen -v -A -s tcp!*!$PORT { auxi/rstyxd $CMD & }
"

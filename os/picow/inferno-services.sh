#!/bin/sh
# Launch a single Inferno emu instance hosting:
#   - ndb/registry        (tcp!*!6675, noauth Styx export of /mnt/registry)
#   - noauth fileservice  (tcp!*!6666, Styx export of $EXPORT_DIR, registered)
#   - ttsfs (Piper TTS)   (tcp!*!6670, Styx export of /n/tts, registered)
#   - sttfs (Whisper STT) (tcp!*!6671, Styx export of /n/stt, registered)
#   - llmfs (OpenRouter)  (tcp!*!6672, optional if OPENROUTER_API_KEY or orkey exists)
#   - clawfs (agent)      (tcp!*!6673, persistent Claw daemon with SQLite/FTS5 & jobs)
#   - rcpu service        (tcp!*!17010, auxi/rstyxd sh -i, registered)
#   - hbmenu service      (tcp!*!17011, auxi/rstyxd hbmenu, registered)
#
# Usage:
#   inferno-services [options]
#
# Options:
#   --host <ip>         Advertised IP/hostname in registry (default: auto LAN IP)
#   --export <dir>      Directory exported by fileservice (default: /)
#   --reg-port <port>   Registry listen port (default: 6675)
#   --fs-port <port>    Fileservice listen port (default: 6666)
#   --tts-port <port>   ttsfs listen port (default: 6670)
#   --stt-port <port>   sttfs listen port (default: 6671)
#   --llm-port <port>   llmfs listen port (default: 6672)
#   --llm-model <id>    OpenRouter model for llmfs (optional)
#   --claw-port <port>  clawfs listen port (default: 6673)
#   --claw-db <path>    SQLite DB path for clawfs (default: /usr/inferno/claw.db)
#   --rcpu-port <port>  rcpu listen port (default: 17010)
#   --hbmenu-port <p>   hbmenu listen port (default: 17011)
#   --reg-db <file>     Optional initial ndb/registry db file inside Inferno
#   --shell             Start interactive Inferno sh after launching services
#   --gui               Launch graphical emu (omit -I) with wm/wm
#   -h, --help          Show this help

set -eu

INFERNO_ROOT="${INFERNO_ROOT:-/home/caerwyn/inferno64}"
EMU="${EMU:-$INFERNO_ROOT/Linux/arm64/bin/emu}"
REG_PORT="${REG_PORT:-6675}"
FS_PORT="${FS_PORT:-6666}"
TTS_PORT="${TTS_PORT:-6670}"
STT_PORT="${STT_PORT:-6671}"
LLM_PORT="${LLM_PORT:-6672}"
LLM_MODEL="${LLM_MODEL:-}"
CLAW_PORT="${CLAW_PORT:-6673}"
CLAW_DB="${CLAW_DB:-/usr/inferno/claw.db}"
RCPU_PORT="${RCPU_PORT:-17010}"
HBMENU_PORT="${HBMENU_PORT:-17011}"
EXPORT_DIR="${EXPORT_DIR:-/}"
REG_DB="${REG_DB:-}"
SYSNAME="${SYSNAME:-$(hostname -s 2>/dev/null || echo inferno)}"
MODE="headless"

detect_ip() {
	if command -v hostname >/dev/null 2>&1; then
		for ip in $(hostname -I 2>/dev/null || true); do
			case "$ip" in
				*.*) echo "$ip"; return 0 ;;
			esac
		done
	fi
	echo "127.0.0.1"
}

HOST_IP="${HOST_IP:-$(detect_ip)}"

while [ $# -gt 0 ]; do
	case "$1" in
		--host)        HOST_IP="$2"; shift 2 ;;
		--export)      EXPORT_DIR="$2"; shift 2 ;;
		--reg-port)    REG_PORT="$2"; shift 2 ;;
		--fs-port)     FS_PORT="$2"; shift 2 ;;
		--tts-port)    TTS_PORT="$2"; shift 2 ;;
		--stt-port)    STT_PORT="$2"; shift 2 ;;
		--llm-port)    LLM_PORT="$2"; shift 2 ;;
		--llm-model)   LLM_MODEL="$2"; shift 2 ;;
		--claw-port)   CLAW_PORT="$2"; shift 2 ;;
		--claw-db)     CLAW_DB="$2"; shift 2 ;;
		--rcpu-port)   RCPU_PORT="$2"; shift 2 ;;
		--hbmenu-port) HBMENU_PORT="$2"; shift 2 ;;
		--reg-db)      REG_DB="$2"; shift 2 ;;
		--shell)       MODE="shell"; shift ;;
		--gui)         MODE="gui"; shift ;;
		-h|--help)
			sed -n '2,28p' "$0" | sed 's/^# \{0,1\}//'
			exit 0
			;;
		*)
			echo "Unknown option: $1" >&2
			exit 1
			;;
	esac
done

if [ ! -x "$EMU" ]; then
	echo "inferno-services: emu not found or not executable: $EMU" >&2
	exit 1
fi

EMU_FLAGS="-I"
if [ "$MODE" = "gui" ]; then
	EMU_FLAGS=""
fi

REG_CMD="ndb/registry"
if [ -n "$REG_DB" ]; then
	REG_CMD="ndb/registry -f $REG_DB"
fi

if [ "$MODE" = "shell" ]; then
	HBMENU_LISTEN="listen -A -v tcp!*!$HBMENU_PORT {auxi/rstyxd hbmenu &}"
	TAIL_CMD="sh -i"
elif [ "$MODE" = "gui" ]; then
	HBMENU_LISTEN="listen -A -v tcp!*!$HBMENU_PORT {auxi/rstyxd hbmenu &}"
	TAIL_CMD="wm/wm"
else
	HBMENU_LISTEN="listen -A -v -s tcp!*!$HBMENU_PORT {auxi/rstyxd hbmenu &}"
	TAIL_CMD=""
fi

LLM_MFLAG=""
if [ -n "$LLM_MODEL" ]; then
	LLM_MFLAG="-M $LLM_MODEL"
fi

echo "inferno-services: starting emu ($EMU -r$INFERNO_ROOT)"
echo "  host:        $HOST_IP ($SYSNAME)"
echo "  registry:    tcp!*!$REG_PORT"
echo "  fileservice: tcp!*!$FS_PORT (export $EXPORT_DIR, noauth, registered)"
echo "  ttsfs:       tcp!*!$TTS_PORT (Piper TTS at /n/tts, registered)"
echo "  sttfs:       tcp!*!$STT_PORT (Whisper STT at /n/stt, registered)"
echo "  llmfs:       tcp!*!$LLM_PORT (OpenRouter at /n/llm if key present)"
echo "  clawfs:      tcp!*!$CLAW_PORT (persistent Claw at /n/claw, db $CLAW_DB)"
echo "  rcpu:        tcp!*!$RCPU_PORT (auxi/rstyxd sh -i, registered)"
echo "  hbmenu:      tcp!*!$HBMENU_PORT (auxi/rstyxd hbmenu, registered)"

# shellcheck disable=SC2086
exec "$EMU" $EMU_FLAGS -r"$INFERNO_ROOT" /dis/sh.dis -c "
load std

# Start connection server if not already running
or {ftest -e /net/cs} {ndb/cs}

# 1. Mount and export the Inferno registry (noauth)
mount -A -c {$REG_CMD} /mnt/registry
listen -A -v tcp!*!$REG_PORT {export /mnt/registry &}

# 2. Export noauth fileservice and register it
listen -A -v tcp!*!$FS_PORT {export $EXPORT_DIR &}
echo 'tcp!$HOST_IP!$FS_PORT resource fs proto styx auth none sysname $SYSNAME export $EXPORT_DIR description ''inferno noauth fileservice'' persist 1' > /mnt/registry/new

# 3. Start ttsfs (Piper TTS) and sttfs (Whisper STT), export & register them
mkdir -p /n/tts /n/stt /n/llm /n/claw
mount -A -c {ttsfs} /n/tts
listen -A -v tcp!*!$TTS_PORT {export /n/tts &}
echo 'tcp!$HOST_IP!$TTS_PORT resource tts proto styx auth none sysname $SYSNAME engine piper rate 22050 chans 1 bits 16 enc pcm description ''piper text-to-speech'' persist 1' > /mnt/registry/new

mount -A -c {sttfs} /n/stt
listen -A -v tcp!*!$STT_PORT {export /n/stt &}
echo 'tcp!$HOST_IP!$STT_PORT resource stt proto styx auth none sysname $SYSNAME engine whisper rate 16000 chans 1 bits 16 enc pcm description ''whisper speech-to-text'' persist 1' > /mnt/registry/new

# 4. Optionally start llmfs and clawfs if /usr/inferno/orkey or OPENROUTER_API_KEY is available
if {ftest -f /usr/inferno/orkey} {
	OPENROUTER_API_KEY=\`{cat /usr/inferno/orkey}
	llmfs -m /n/llm $LLM_MFLAG
	listen -A -v tcp!*!$LLM_PORT {export /n/llm &}
	echo 'tcp!$HOST_IP!$LLM_PORT resource llm proto styx auth none sysname $SYSNAME provider openrouter description ''openrouter llmfs'' persist 1' > /mnt/registry/new
	clawfs -m /n/claw -d $CLAW_DB
	listen -A -v tcp!*!$CLAW_PORT {export /n/claw &}
	echo 'tcp!$HOST_IP!$CLAW_PORT resource claw proto styx auth none sysname $SYSNAME description ''persistent clawfs agent'' persist 1' > /mnt/registry/new
} {~ \$OPENROUTER_API_KEY ?*} {
	llmfs -m /n/llm $LLM_MFLAG
	listen -A -v tcp!*!$LLM_PORT {export /n/llm &}
	echo 'tcp!$HOST_IP!$LLM_PORT resource llm proto styx auth none sysname $SYSNAME provider openrouter description ''openrouter llmfs'' persist 1' > /mnt/registry/new
	clawfs -m /n/claw -d $CLAW_DB
	listen -A -v tcp!*!$CLAW_PORT {export /n/claw &}
	echo 'tcp!$HOST_IP!$CLAW_PORT resource claw proto styx auth none sysname $SYSNAME description ''persistent clawfs agent'' persist 1' > /mnt/registry/new
}

# 5. Start rcpu service (unauthenticated remote shell) and register it
listen -A -v tcp!*!$RCPU_PORT {auxi/rstyxd sh -i &}
echo 'tcp!$HOST_IP!$RCPU_PORT resource rcpu proto rstyxd auth none sysname $SYSNAME description ''inferno rcpu shell'' persist 1' > /mnt/registry/new

# 6. Register hbmenu service and start listener
echo 'tcp!$HOST_IP!$HBMENU_PORT resource hbmenu proto rstyxd auth none sysname $SYSNAME description ''houseboy menu'' persist 1' > /mnt/registry/new

echo '--- registered services (/mnt/registry/index) ---'
cat /mnt/registry/index
echo '-------------------------------------------------'

$HBMENU_LISTEN
$TAIL_CMD
"

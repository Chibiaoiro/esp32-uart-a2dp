#!/bin/sh
#
# start-uart.sh - keep uartrelay running on OpenWrt.
#
# Waits for the USB-serial adapter, creates the FIFOs, then supervises the
# host daemon: if it exits (USB replug, speaker trouble, a crash) the script
# starts it again. Safe to run from procd, from /etc/rc.local, or by hand.
#
#   sh start-uart.sh          run in the foreground, log to $LOG
#   sh start-uart.sh &        run in the background
#
# Everything is overridable from the environment, e.g.
#
#   UART_DEV=/dev/ttyUSB1 AIRPLAY_FIFO=/tmp/shairport-sync-audio \
#     sh start-uart.sh
#
# procd init script (/etc/init.d/uartrelay), for reference:
#
#   #!/bin/sh /etc/rc.common
#   START=95
#   STOP=10
#   USE_PROCD=1
#   start_service() {
#     procd_open_instance
#     procd_set_param command /usr/bin/start-uart.sh
#     procd_set_param respawn 3600 5 0
#     procd_set_param stdout 1
#     procd_set_param stderr 1
#     procd_close_instance
#   }
#
# Tested on OpenWrt 24.x with a CP2102 adapter; no udev required.

set -u

RELAY="${RELAY:-/usr/bin/uartrelay}"
UART_DEV="${UART_DEV:-/dev/ttyUSB0}"
AIRPLAY_RATE="${AIRPLAY_RATE:-48000}"
RUN_DIR="${RUN_DIR:-/tmp/pcm-run}"
AIRPLAY_FIFO="${AIRPLAY_FIFO:-$RUN_DIR/pcm.fifo}"
# Accept either this script's names (SPOTIFY_FIFO/META_FIFO) or the
# relay's own UARTRELAY_* names, then export the UARTRELAY_* forms:
# the relay only reads those, so without this a non-default RUN_DIR
# (or FIFO override) silently fell back to /tmp/pcm-run/... in the
# relay while shairport/PipeWire wrote to the custom paths.
SPOTIFY_FIFO="${SPOTIFY_FIFO:-${UARTRELAY_SPOTIFY_FIFO:-$RUN_DIR/spotify.fifo}}"
META_FIFO="${META_FIFO:-${UARTRELAY_META:-$RUN_DIR/meta.fifo}}"
export UARTRELAY_SPOTIFY_FIFO="$SPOTIFY_FIFO"
export UARTRELAY_META="$META_FIFO"
export UARTRELAY_LAST_VOL="${UARTRELAY_LAST_VOL:-$RUN_DIR/last-vol}"
# UARTRELAY_AIRPLAY_FORMAT / UARTRELAY_DUMP, if set by the caller,
# pass through untouched (exported variables are inherited).
LOG="${LOG:-$RUN_DIR/relay.log}"
LOG_MAX_KB="${LOG_MAX_KB:-256}"
RESTART_DELAY="${RESTART_DELAY:-3}"
NICE_LEVEL="${NICE_LEVEL:--5}"

log() {
    printf '%s start-uart: %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >>"$LOG"
}

# --- one-time preparation --------------------------------------------------

mkdir -p "$RUN_DIR"

for fifo in "$AIRPLAY_FIFO" "$SPOTIFY_FIFO" "$META_FIFO"; do
    if [ ! -p "$fifo" ]; then
        mkfifo -m 0666 "$fifo" 2>/dev/null && log "created $fifo"
        chmod 0666 "$fifo" 2>/dev/null
    fi
done

# The host daemon creates its FIFOs itself; this is only so the audio
# producers (shairport-sync, PipeWire) can open them before the first start.
if [ ! -x "$RELAY" ]; then
    log "relay not found at $RELAY"
    exit 1
fi

# Serial modules, best effort: on a kernel that has them built in this is a
# no-op, and on a DHCP-only router it does not hurt.
for mod in usbserial cp210x; do
    grep -qw "$mod" /proc/modules 2>/dev/null || \
        modprobe "$mod" 2>/dev/null
done

# --- helpers ---------------------------------------------------------------

rotate_log() {
    [ -f "$LOG" ] || return 0
    size_kb=$(( $(wc -c <"$LOG") / 1024 ))
    if [ "$size_kb" -gt "$LOG_MAX_KB" ]; then
        mv -f "$LOG" "$LOG.1" 2>/dev/null
    fi
}

wait_for_device() {
    waited=0
    while [ ! -c "$UART_DEV" ]; do
        if [ "$waited" -eq 0 ]; then
            log "waiting for $UART_DEV"
        fi
        if [ "$waited" -ge 60 ]; then
            return 1
        fi
        sleep 2
        waited=$((waited + 2))
    done
    return 0
}

# Audio must not be starved by background work, so the reference setup gives
# the relay a negative nice level (-n -5), which needs root. Without root the
# same amount of priority goes the other way (+5) instead of failing.
nice_cmd="nice -n $NICE_LEVEL"
if [ "$NICE_LEVEL" -lt 0 ] && [ "$(id -u)" -ne 0 ]; then
    nice_cmd="nice -n $(( -NICE_LEVEL ))"
fi

# --- supervision -----------------------------------------------------------

child=""
stop() {
    log "stopping"
    [ -n "$child" ] && kill "$child" 2>/dev/null
    exit 0
}
trap stop INT TERM

log "supervisor starting (device=$UART_DEV rate=$AIRPLAY_RATE)"

while :; do
    if ! wait_for_device; then
        log "$UART_DEV still missing after 60 s, retrying"
        sleep "$RESTART_DELAY"
        continue
    fi

    rotate_log
    log "starting $RELAY $AIRPLAY_FIFO $UART_DEV $AIRPLAY_RATE"

    # shellcheck disable=SC2086  # nice_cmd is intentionally word-split
    $nice_cmd "$RELAY" "$AIRPLAY_FIFO" "$UART_DEV" "$AIRPLAY_RATE" \
        >>"$LOG" 2>&1 &
    child=$!

    wait "$child"
    rc=$?
    child=""

    log "uartrelay exited with $rc, restarting in ${RESTART_DELAY}s"
    sleep "$RESTART_DELAY"
done

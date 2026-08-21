#!/usr/bin/env bash
# Supervised recorder. Runs forever, rotates hourly, restarts on any exit.
#
# This exists because of a measured failure, not a hypothetical one: the
# unattended Python recorder died quietly on 2026-08-20 and left a 238-minute
# hole in the middle of the sample. Recorded market data accrues at wall-clock
# speed and cannot be reconstructed afterwards, so a recorder that stops is the
# single most expensive failure in this project — more expensive than a bug,
# because a bug can be fixed retroactively and a missing hour cannot.
#
# Design rules, each earned:
#   - Rotate hourly. One corrupt file costs an hour, not a fortnight.
#   - Restart on ANY exit, zero or not. A clean exit is still an exit.
#   - Back off gently on repeated rapid failure, so a venue outage does not
#     turn into a hot loop against someone's public endpoint.
#   - Log every transition with a timestamp. "When did it stop?" must be
#     answerable without guessing.
#
# Usage:
#   bash supervise.sh              # record until killed
#   bash supervise.sh 1800         # 30-minute files instead of hourly
set -uo pipefail

export PATH="/c/msys64/mingw64/bin:$PATH"
cd "$(dirname "$0")"

ROTATE_S=${1:-3600}
OUT_DIR="../data/ws"
LOG="$OUT_DIR/supervisor.log"

mkdir -p "$OUT_DIR"

log() { echo "[$(date -u '+%Y-%m-%d %H:%M:%S')Z] $*" | tee -a "$LOG"; }

if [ ! -x ./build/record.exe ]; then
    log "FATAL: ./build/record.exe not found — run build.sh first"
    exit 2
fi

# Single instance only.
#
# The logon shortcut means this can be launched again while an earlier copy is
# still running — log in twice, or log out and back in without a reboot, and
# you get two supervisors driving two recorders against the same endpoints.
# That is worse than not recording: the venues see doubled request rates and
# the data lands split across two files with nothing saying so.
LOCK="$OUT_DIR/supervisor.lock"
if [ -f "$LOCK" ]; then
    prev=$(cat "$LOCK" 2>/dev/null || echo "")
    if [ -n "$prev" ] && kill -0 "$prev" 2>/dev/null; then
        log "already running as pid $prev - refusing to start a second supervisor"
        exit 0
    fi
    log "stale lock from pid ${prev:-?} - taking over"
fi
echo $$ > "$LOCK"
trap 'rm -f "$LOCK"' EXIT

log "supervisor starting: ${ROTATE_S}s per file -> $OUT_DIR"
log "venues: coindcx (ws), wazirx (ws), zebpay (rest, monitor only)"

backoff=2
runs=0

# Forward a Ctrl-C to the child rather than orphaning it mid-write.
child=""
cleanup() {
    log "supervisor stopping (signal)"
    [ -n "$child" ] && kill "$child" 2>/dev/null
    wait "$child" 2>/dev/null
    log "supervisor stopped after $runs run(s)"
    exit 0
}
trap cleanup INT TERM

while true; do
    stamp=$(date -u '+%Y%m%dT%H%M%SZ')
    out="$OUT_DIR/ws_${stamp}.arb1"
    runs=$((runs + 1))

    log "run $runs -> $out"
    started=$(date +%s)

    ./build/record.exe "$out" "$ROTATE_S" >> "$LOG" 2>&1 &
    child=$!
    wait "$child"
    rc=$?
    child=""

    elapsed=$(( $(date +%s) - started ))
    events=0
    if [ -f "$out" ]; then
        bytes=$(stat -c%s "$out" 2>/dev/null || echo 24)
        events=$(( (bytes - 24) / 2104 ))
    fi
    log "run $runs ended rc=$rc after ${elapsed}s, $events events"

    # A run that lasted roughly its full rotation is a healthy rotation, not a
    # failure — reset the backoff. A run that died early is a real problem.
    if [ "$elapsed" -ge $((ROTATE_S - 30)) ]; then
        backoff=2
    else
        log "  early exit after ${elapsed}s — backing off ${backoff}s"
        sleep "$backoff"
        backoff=$(( backoff * 2 ))
        [ "$backoff" -gt 120 ] && backoff=120
    fi
done

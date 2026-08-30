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
#   - Restart on a stall, too. An exit is not the only way to stop recording,
#     and the quiet way is worse: on 2026-08-30 three runs in a row recorded
#     for 60 minutes, stopped writing, and sat alive and mute until their
#     rotation deadline tripped an hour later. Every one exited rc=0. Half a
#     day of wall clock produced no data and the log said nothing was wrong.
#   - Back off gently on repeated rapid failure, so a venue outage does not
#     turn into a hot loop against someone's public endpoint.
#   - Log every transition with a timestamp. "When did it stop?" must be
#     answerable without guessing.
#
# Usage:
#   bash supervise.sh              # record until killed
#   bash supervise.sh 1800         # 30-minute files instead of hourly
#   bash supervise.sh 3600 300     # ... and kill a recorder idle for 300 s
set -uo pipefail

export PATH="/c/msys64/mingw64/bin:$PATH"
cd "$(dirname "$0")"

ROTATE_S=${1:-3600}
# Kill a recorder whose output file has not grown for this long. Zebpay alone
# writes every 5 s, so a flat file for minutes on end is never a quiet market.
STALL_S=${2:-300}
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

log "supervisor starting: ${ROTATE_S}s per file, ${STALL_S}s stall limit -> $OUT_DIR"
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

    # Watch the file, not the process.
    #
    # `wait` cannot see a recorder that is alive but frozen, which is exactly
    # the failure this supervisor kept missing. The recorder now notices its
    # own stalls, but a process too starved to run its own loop cannot notice
    # anything, so the check that counts lives out here in a separate process:
    # is the file growing? Nothing else is evidence that data is being
    # recorded, and recording data is the entire job.
    last_size=0
    last_growth=$started
    while kill -0 "$child" 2>/dev/null; do
        sleep 30
        now=$(date +%s)
        size=$(stat -c%s "$out" 2>/dev/null || echo 0)
        if [ "$size" -gt "$last_size" ]; then
            last_size=$size
            last_growth=$now
        elif [ $((now - last_growth)) -ge "$STALL_S" ]; then
            log "  STALL: $out flat for $((now - last_growth))s - killing pid $child"
            kill "$child" 2>/dev/null
            sleep 5
            kill -9 "$child" 2>/dev/null
            break
        fi
    done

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

#!/usr/bin/env bash
# run_guard_t.sh — the guard sweep on the t-series recorder.
#
#   TAGS="t005 t006 t007 t008 t009" STAGE_MIN=120 GUARDS="500 250 125 75 0" ./run_guard_t.sh
#   TAGS="t020 t021" STAGE_MIN=5 GUARDS="500 0" ./run_guard_t.sh              # rehearsal
#
# One stage per tag: the graze cap fixed at CAP_US, only BERPS_GUARD_US moves.
# LOAD=BREATHE (the 11-node table; t005-t009 showed it does not saturate at
# 11 nodes, so the guard had nothing to protect) or LOAD=FIXED with LOAD_PCT
# (every node offers LOAD_PCT % of its guard-adjusted fair share: at 105 the
# cycle is full at every guard and the last node yields -- the guard test). Every stage is a full run_test.sh -all,
# so loss, throughput, both analyzers, announces and status are all there; the
# stage's geometry is written to guard.txt beside the data. run_suite.sh injects
# TAGS and STAGE_MIN from the registry row; GUARDS comes from the row's env.
#
# A failed stage is logged and the sweep continues (a night should not end on
# one flash hiccup); the exit code says whether every stage passed.
set -u

HERE=$(cd "$(dirname "$0")" && pwd); cd "$HERE" || exit 1

read -r -a S_TAG <<< "${TAGS:?TAGS=\"tNNN ...\" is required}"
read -r -a S_GUARD <<< "${GUARDS:-500 250 125 75 0}"
STAGE_MIN=${STAGE_MIN:-120}
CAP_US=${CAP_US:-250}
LOAD=${LOAD:-BREATHE}        # BREATHE (the 11-node table) or FIXED (LOAD_PCT % of the guard-adjusted fair share)
LOAD_PCT=${LOAD_PCT:-105}    # FIXED only: 100 = cycle exactly full, 105 = the last node yields a bit
EVENTS=${EVENTS:-}           # "MIN:ACTION:BOARD ..." -> one -event=... per entry (as in run_cap_t.sh)
FLEET_N=${FLEET_N:-11}
REC_ROOT=thesis/recordings
LOG="$REC_ROOT/guard_$(date +%F).log"

[ ${#S_TAG[@]} -eq ${#S_GUARD[@]} ] \
  || { echo "!! TAGS has ${#S_TAG[@]} entries but GUARDS has ${#S_GUARD[@]}" >&2; exit 2; }

export BUILD_CONFIG=Release
# FLEET_N: boards that must answer the fleet check. BERPS_FLEET_N: boards the fair share is
# divided by. They differ once a board that sends nothing (a dedicated time server) is plugged in.
export BERPS_FLEET_N=${BERPS_FLEET_N:-$FLEET_N} FLEET_N
export BERPS_LOAD_MODE=BERPS_LOAD_${LOAD} BERPS_LOAD_PCT=${LOAD_PCT} BERPS_GRAZE_CAP_US=${CAP_US}U
LTAG=$([ "$LOAD" = FIXED ] && echo "f${LOAD_PCT}" || tr '[:upper:]' '[:lower:]' <<< "$LOAD")

EVFLAGS=()
for ev in $EVENTS; do
  EVFLAGS+=("-event=$ev")
done

log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG"; }

log "=== guard sweep: ${#S_TAG[@]} stages x ${STAGE_MIN} min, guards [${GUARDS:-500 250 125 75 0}], cap ${CAP_US}, load ${LOAD}${LOAD_PCT:+ (${LOAD_PCT} %)}, events [${EVENTS:-none}] ==="
rc=0
for i in "${!S_TAG[@]}"; do
  tag=${S_TAG[$i]}; guard=${S_GUARD[$i]}
  label="guard-${LTAG}-g${guard}c${CAP_US}"
  log "=== stage $((i + 1))/${#S_TAG[@]}: $tag guard ${guard} us ==="
  if BERPS_GUARD_US="${guard}U" ./run_test.sh -all -dur="$STAGE_MIN" -tag="$tag" -label="$label" \
       ${EVFLAGS[@]+"${EVFLAGS[@]}"} >> "$LOG" 2>&1; then
    d=$(ls -dt $REC_ROOT/*_test_${tag}_* 2>/dev/null | head -1)
    printf 'guard_us=%s\ngraze_cap_us=%s\nload=%s\nload_pct=%s\ntag=%s\nfleet_n=%s\nevents=%s\n' \
      "$guard" "$CAP_US" "$LOAD" "$LOAD_PCT" "$tag" "$FLEET_N" "${EVENTS:-none}" > "$d/guard.txt"
    log "stage ok -> $d"
    grep -h 'cycles where digests differ' "$d/sink.txt" 2>/dev/null | sed 's/^/    /' | tee -a "$LOG"
  else
    rc=1
    log "!! stage $tag FAILED (see $LOG); continuing with the next guard"
  fi
done
log "=== guard sweep finished (rc=$rc) ==="
exit $rc

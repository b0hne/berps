#!/usr/bin/env bash
# run_cap_t.sh — the graze-cap sweep on the t-series recorder.
#
#   TAGS="t025 t026 t027 t028 t029 t030" STAGE_MIN=30 \
#     CAPS="62 125 250 500 1000 30000" ./run_cap_t.sh
#
# One stage per tag: the guard fixed at GUARD_US, only BERPS_GRAZE_CAP_US
# moves. On the demand-growth firmware the cap never touches the boundary;
# it is the request regulator (contract growth <= cap per epoch), so this
# sweep measures adaptation timing and churn, not boundary spill. Each stage
# schedules the same board resets (EVENTS): the reset board rejoins with its
# contract at the floor and climbs back under full load, so every cap sees
# identical mid-run steps, and announces.csv holds the staircase at cycle
# resolution. LOAD/LOAD_PCT as in run_guard_t.sh. A failed stage is logged
# and the sweep continues; the exit code says whether every stage passed.
set -u

HERE=$(cd "$(dirname "$0")" && pwd); cd "$HERE" || exit 1

read -r -a S_TAG <<< "${TAGS:?TAGS=\"tNNN ...\" is required}"
read -r -a S_CAP <<< "${CAPS:-62 125 250 500 1000 30000}"
STAGE_MIN=${STAGE_MIN:-30}
GUARD_US=${GUARD_US:-500}
LOAD=${LOAD:-FIXED}
LOAD_PCT=${LOAD_PCT:-105}
EVENTS=${EVENTS:-}           # "MIN:ACTION:BOARD ..." -> one -event=... per entry
FLEET_N=${FLEET_N:-11}
REC_ROOT=thesis/recordings
LOG="$REC_ROOT/cap_$(date +%F).log"

[ ${#S_TAG[@]} -eq ${#S_CAP[@]} ] \
  || { echo "!! TAGS has ${#S_TAG[@]} entries but CAPS has ${#S_CAP[@]}" >&2; exit 2; }

EVFLAGS=()
for ev in $EVENTS; do
  EVFLAGS+=("-event=$ev")
done

export BUILD_CONFIG=Release
export BERPS_FLEET_N=$FLEET_N FLEET_N
export BERPS_LOAD_MODE=BERPS_LOAD_${LOAD} BERPS_LOAD_PCT=${LOAD_PCT} BERPS_GUARD_US=${GUARD_US}U
LTAG=$([ "$LOAD" = FIXED ] && echo "f${LOAD_PCT}" || echo "$(tr '[:upper:]' '[:lower:]' <<< "$LOAD")")

log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG"; }

log "=== cap sweep: ${#S_TAG[@]} stages x ${STAGE_MIN} min, caps [${CAPS:-62 125 250 500 1000 30000}], guard ${GUARD_US}, load ${LOAD}${LOAD_PCT:+ (${LOAD_PCT} %)}, events [${EVENTS:-none}] ==="
rc=0
for i in "${!S_TAG[@]}"; do
  tag=${S_TAG[$i]}; cap=${S_CAP[$i]}
  label="cap-${LTAG}-g${GUARD_US}c${cap}"
  log "=== stage $((i + 1))/${#S_TAG[@]}: $tag cap ${cap} us ==="
  if BERPS_GRAZE_CAP_US="${cap}U" ./run_test.sh -all -dur="$STAGE_MIN" -tag="$tag" -label="$label" \
       ${EVFLAGS[@]+"${EVFLAGS[@]}"} >> "$LOG" 2>&1; then
    d=$(ls -dt $REC_ROOT/*_test_${tag}_* 2>/dev/null | head -1)
    printf 'guard_us=%s\ngraze_cap_us=%s\nload=%s\nload_pct=%s\ntag=%s\nfleet_n=%s\nevents=%s\n' \
      "$GUARD_US" "$cap" "$LOAD" "$LOAD_PCT" "$tag" "$FLEET_N" "${EVENTS:-none}" > "$d/guard.txt"
    log "stage ok -> $d"
    grep -h 'cycles where digests differ' "$d/sink.txt" 2>/dev/null | sed 's/^/    /' | tee -a "$LOG"
  else
    rc=1
    log "!! stage $tag FAILED (see $LOG); continuing with the next cap"
  fi
done
log "=== cap sweep finished (rc=$rc) ==="
exit $rc

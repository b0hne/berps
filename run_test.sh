#!/usr/bin/env bash
# run_test.sh — one t-series experiment: build, flash, prove, record.
#
#   ./run_test.sh -logic -counters -schedule -status -sync -dur=120 -tag=t001 -label=breathe11
#   BERPS_LOAD_MODE=BERPS_LOAD_BREATHE ./run_test.sh -all -dur=120 -tag=auto -label=breathe11
#   ./run_test.sh -logic -dur=30 -tag=t007 -mode=both          # watch it while it records
#   ./run_test.sh -all -dur=5 -tag=t007 -no-flash               # fleet already on t007
#   ./run_test.sh -logic -dur=60 -tag=t008 -bottleneck=any      # link speed irrelevant
#   ./run_test.sh -all -dur=30 -tag=t020 -event=10:hold:pri3:60 -event=20:reset:pri7
#                                    # at minute 10 hold pri 3 for 60 s (then reset it),
#                                    # at minute 20 reset pri 7; events.txt records both
#
# The blocks (-logic -counters -schedule -status -sync, or -all) select the
# sources of scripts/berps_debugger.py, which is the single recorder AND the
# window: -mode=test records headless (default, survives a closed terminal
# under setsid nohup), -mode=both records with the window open. Firmware knobs
# travel in the environment exactly as for run_single.sh; build.sh compiles
# them in with -D and the tree stays untouched.
#
# The tag is a build knob (BERPS_BUILD_TAG). -tag=auto takes the next free
# tNNN after the highest one in thesis/recordings/ and experiments.tsv.
# -event=MIN:ACTION:BOARD[:SEC[:reset|resume]] (repeatable) drives a board over
# its ST-LINK during the recording via scripts/board_ctl.py: hold (halt SEC
# seconds, then reset or resume), reset, erase, flash. Membership experiments
# without anyone touching a cable; every action lands in events.txt.
# Everything after the flash is unattended. Judged by artefacts, not exit codes.
set -u

HERE=$(cd "$(dirname "$0")" && pwd); cd "$HERE" || exit 1

# ---- flags -------------------------------------------------------------------
VIEWS=(); EVENTS=()
DUR=""; TAG=""; LABEL="test"; MODE="test"; FLASH=1
SETTLE=${SETTLE:-45}; FLEET_N=${FLEET_N:-11}; LA_RATE=${LA_RATE:-1m}
BOTTLENECK=${BOTTLENECK:-100}; SINK_NIC=${SINK_NIC:-enp7s0}
SWITCH_IP=${SWITCH_IP:-10.100.1.11}   # managed switch to read counters from; empty = none
BUILD_CONFIG=${BUILD_CONFIG:-Debug}; export BUILD_CONFIG
for a in "$@"; do
  case "$a" in
    -logic|-counters|-schedule|-status|-sync) VIEWS+=("${a#-}") ;;
    -all)        VIEWS=(logic counters schedule status sync) ;;
    -dur=*)      DUR=${a#-dur=} ;;
    -tag=*)      TAG=${a#-tag=} ;;
    -label=*)    LABEL=${a#-label=} ;;
    -mode=*)     MODE=${a#-mode=} ;;
    -settle=*)   SETTLE=${a#-settle=} ;;
    -fleet=*)    FLEET_N=${a#-fleet=} ;;
    -la-rate=*)  LA_RATE=${a#-la-rate=} ;;
    -bottleneck=*) BOTTLENECK=${a#-bottleneck=} ;;   # 100 (default) | 1000 | any
    -switch=*)   SWITCH_IP=${a#-switch=} ;;           # SNMP host for port counters; -switch= disables
    -event=*)    EVENTS+=("${a#-event=}") ;;         # MIN:ACTION:BOARD[:SEC[:reset|resume]]
    -no-flash)   FLASH=0 ;;
    -h|--help)   sed -n '2,20p' "$0"; exit 0 ;;
    *) echo "unknown flag: $a (see -h)" >&2; exit 2 ;;
  esac
done
[ ${#VIEWS[@]} -gt 0 ] || { echo "no blocks: give -logic/-counters/-schedule/-status/-sync or -all" >&2; exit 2; }
[[ "$DUR" =~ ^[0-9]+([.][0-9]+)?$ ]] || { echo "-dur=<minutes> is required" >&2; exit 2; }
[ -n "$TAG" ] || { echo "-tag=tNNN (or -tag=auto) is required" >&2; exit 2; }
[[ "$MODE" == test || "$MODE" == both ]] || { echo "-mode must be test or both" >&2; exit 2; }
if [ "$TAG" = auto ]; then
  last=$( { ls thesis/recordings 2>/dev/null | grep -oE '_t[0-9]+_' | tr -d '_t';
            grep -oE '\bt[0-9]+' experiments.tsv 2>/dev/null | tr -d t; } \
          | sort -n | tail -1)
  TAG=$(printf 't%03d' $(( ${last:-0} + 1 )))
fi
[[ "$TAG" =~ ^[a-z]+[0-9]+$ ]] || { echo "tag must look like t001, got '$TAG'" >&2; exit 2; }
VIEWS_CSV=$(IFS=,; echo "${VIEWS[*]}")
for ev in "${EVENTS[@]}"; do
  [[ "$ev" =~ ^[0-9]+([.][0-9]+)?:(hold|reset|erase|flash):[^:]+(:[0-9]+([.][0-9]+)?(:(reset|resume))?)?$ ]] \
    || { echo "bad -event '$ev' (want MIN:ACTION:BOARD[:SEC[:reset|resume]])" >&2; exit 2; }
  python3 - "$(cut -d: -f3 <<<"$ev")" <<'PY' || exit 2
import sys; sys.path.insert(0, "scripts"); import board_ctl; board_ctl.resolve(sys.argv[1])
PY
done

REC_ROOT=${REC_ROOT:-thesis/recordings}
mkdir -p "$REC_ROOT"
LOG="$REC_ROOT/test_$(date +%F).log"
log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG"; }
die() { log "ABORT: $*"; exit 1; }

[ -f scripts/berps_debugger.py ] || die "run from the repo root"
if pgrep -f "run_ram[p]\.sh|run_singl[e]\.sh|berps_debugge[r]\.py --mode (test|both)|sigrok-cl[i]" >/dev/null; then
  die "a capture is already running — refusing to compete for the fleet"
fi

log "=== $TAG: blocks [$VIEWS_CSV], ${DUR} min, mode $MODE, label $LABEL ==="

# ---- the shared bottleneck ------------------------------------------------------
# Every t-series claim is "at one 100 Mbit bottleneck": the sink uplink. The
# NetworkManager profile berps-sink pins it (auto-negotiate yes, speed 100,
# duplex full, set 2026-08-15); this only checks, without privilege, that the
# pin held. -bottleneck=any skips the check for runs that do not need it.
if [ "$BOTTLENECK" != any ]; then
  speed=$(cat "/sys/class/net/$SINK_NIC/speed" 2>/dev/null || echo "?")
  duplex=$(cat "/sys/class/net/$SINK_NIC/duplex" 2>/dev/null || echo "?")
  [ "$speed" = "$BOTTLENECK" ] && [ "$duplex" = full ] \
    || die "$SINK_NIC is ${speed} Mb/s $duplex, expected ${BOTTLENECK} full — the bottleneck is not the one the claim is about (nmcli connection up berps-sink; or -bottleneck=any)"
  log "bottleneck ok: $SINK_NIC ${speed} Mb/s $duplex"
fi

# ---- build, flash, settle ------------------------------------------------------
if [ "$FLASH" = 1 ]; then
  ELF_PATH="$HERE/$BUILD_CONFIG/berps.elf"
  BERPS_BUILD_TAG="$TAG" ./build.sh >> "$LOG" 2>&1 || die "build failed (see $LOG)"
  strings -n 3 "$ELF_PATH" | grep -qx "$TAG" \
    || die "tag $TAG missing from $ELF_PATH — stale build?"
  for try in 1 2 3; do
    out=$(ELF="$ELF_PATH" ./flash.sh 2>&1); echo "$out" >> "$LOG"
    fail=$(grep -oP 'done: \d+ ok, \K\d+' <<<"$out" || echo 99)
    [ "${fail:-99}" = 0 ] && break
    log "flash try $try: ${fail} board(s) failed, retrying"
    [ "$try" = 3 ] && die "flashing $TAG failed three times"
    sleep 5
  done
  log "flashed; settling ${SETTLE}s"
  sleep "$SETTLE"
fi

# ---- prove the fleet is on this tag before spending the run -------------------
# A board that misses the first query is usually only late out of its boot: the
# per-board dark-boot race (a cold board sometimes does not come up). Six stages died on
# this check during the loss map of 09-15/16, every one of them a single board
# short after a clean flash, and every retry of the whole stage passed. So ask
# again a few times before giving up, and name the boards when giving up: the
# board that is missing from "answered" is the one that did not come back.
# Measured 09-16 on an idle fleet: with the query's default 1 s collection window
# 7 of 10 broadcasts came back short of eleven, with the misses spread over five
# different boards; at a 3 s window only 1 of 10 did. The boards answer late, they
# do not fail to answer, so the window matters more than the retry.
FLEET_TRIES=${FLEET_TRIES:-3}
FLEET_RETRY_S=${FLEET_RETRY_S:-10}
FLEET_WINDOW_S=${FLEET_WINDOW_S:-3.0}
for ftry in $(seq 1 "$FLEET_TRIES"); do
  answers=$(timeout 20 python3 scripts/berps_status_query.py 10.100.1.255 "$FLEET_WINDOW_S" 2>/dev/null)
  ready=$(grep -cE "b=${TAG}([^0-9]|$)" <<<"$answers")
  [ "${ready:-0}" -ge "$FLEET_N" ] && break
  log "fleet check ${ftry}/${FLEET_TRIES}: ${ready:-0}/${FLEET_N} on $TAG"
  [ "$ftry" = "$FLEET_TRIES" ] || sleep "$FLEET_RETRY_S"
done
if [ "${ready:-0}" -lt "$FLEET_N" ]; then
  seen=$(grep -oE 'k=[0-9A-F]{8}' <<<"$answers" | sed 's/k=//' | sort -u | tr '\n' ' ')
  other=$(grep -vE "b=${TAG}([^0-9]|$)" <<<"$answers" | grep -oE 'k=[0-9A-F]{8}' \
          | sed 's/k=//' | sort -u | tr '\n' ' ')
  die "only ${ready:-0}/${FLEET_N} boards report b=$TAG after ${FLEET_TRIES} tries — refusing to record the wrong firmware; answered: [${seen:-none}]; on another tag: [${other:-none}]"
fi
log "fleet ok: ${ready}/${FLEET_N} on $TAG after ${ftry} check(s)"

# ---- record ------------------------------------------------------------------
STAMP=$(date +%F_%H%M%S)
REC="$REC_ROOT/${STAMP}_test_${TAG}_${DUR}min_${LABEL}"
mkdir -p "$REC"
if [ "${BERPS_SLOT_PROBE:-0}" = 1 ]; then
  printf 'BERPS_SLOT_PROBE=1: PB14 carries slot occupancy as a LEVEL for the\nduration of each send, not the 1 us cycle-boundary pulse.\n' \
    > "$REC/PROBE_SLOT_OCCUPANCY.txt"
fi
{ env | grep -E '^(BERPS_|BUILD_CONFIG|FLEET_N|SETTLE|LA_RATE)' | sort
  echo "SINK_NIC_SPEED=$(cat /sys/class/net/$SINK_NIC/speed 2>/dev/null)"
  echo "SINK_NIC_DUPLEX=$(cat /sys/class/net/$SINK_NIC/duplex 2>/dev/null)"; } > "$REC/env.txt"
# Switch counters at the two instants that bracket the recording, so the
# switch's own view (what entered, what left towards the PC, what it
# discarded) belongs to exactly this window. Read-only SNMP; a switch that
# does not answer costs a warning, not the run.
sw_snap() {
  [ -n "$SWITCH_IP" ] || return 0
  timeout 30 python3 scripts/switch_counters.py snapshot --host "$SWITCH_IP" > "$REC/$1" 2>>"$LOG" \
    || { log "!! switch $SWITCH_IP did not answer SNMP ($1)"; rm -f "$REC/$1"; }
}
sw_snap switch_start.json
log "recording -> $REC"
# Scheduled board events run beside the recorder; each action's line goes to
# events.txt (t_unix action board serial detail) and to the chain log.
EVPID=""
if [ ${#EVENTS[@]} -gt 0 ]; then
  (
    t0=$(date +%s.%N)
    for ev in $(printf '%s\n' "${EVENTS[@]}" | sort -t: -k1,1n); do
      IFS=: read -r emin eact eboard esec emode <<<"$ev"
      target=$(python3 -c "print($t0 + $emin*60)")
      while python3 -c "import time,sys; sys.exit(0 if time.time() < $target else 1)"; do sleep 1; done
      extra=(); [ -n "${esec:-}" ] && extra+=(--for "$esec"); [ -n "${emode:-}" ] && extra+=(--release "$emode")
      # In the background: a hold blocks for its SEC, so events of the same
      # minute (several boards held at once) must not wait for each other.
      python3 scripts/board_ctl.py "$eboard" "$eact" "${extra[@]}" 2>>"$LOG" | tee -a "$REC/events.txt" | sed 's/^/    event: /' | tee -a "$LOG" &
    done
    wait
  ) &
  EVPID=$!
  log "events scheduled: ${EVENTS[*]}"
fi
python3 scripts/berps_debugger.py --mode "$MODE" --record "$REC" --dur "$DUR" \
    --views "$VIEWS_CSV" --tag "$TAG" --label "$LABEL" --la-rate "$LA_RATE" \
    2>&1 | tee "$REC/run.log"
rc=${PIPESTATUS[0]}
if [ -n "$EVPID" ] && kill -0 "$EVPID" 2>/dev/null; then
  kill "$EVPID" 2>/dev/null; pkill -P "$EVPID" 2>/dev/null
  log "!! recorder ended with events still pending; the remainder was cancelled"
fi
sw_snap switch_end.json
if [ -s "$REC/switch_start.json" ] && [ -s "$REC/switch_end.json" ]; then
  python3 scripts/switch_counters.py diff "$REC/switch_start.json" "$REC/switch_end.json" > "$REC/switch_diff.txt" 2>>"$LOG"
  tail -1 "$REC/switch_diff.txt" | sed 's/^/    /' | tee -a "$LOG"
fi

# ---- judge by artefacts ------------------------------------------------------
bad=""
has() { [[ " ${VIEWS[*]} " == *" $1 "* ]]; }
if has logic; then
  vcd=$(ls -S "$REC"/la_*.vcd 2>/dev/null | head -1)
  [ -n "$vcd" ] && [ "$(stat -c%s "$vcd")" -gt 20000 ] || bad+=" no-usable-vcd"
fi
if has counters || has schedule; then
  [ "$(wc -l < "$REC/sink_ts.csv" 2>/dev/null || echo 0)" -gt 2 ] || bad+=" sink_ts-empty"
  [ -s "$REC/sink.txt" ] || bad+=" sink.txt-missing"
fi
has schedule && { [ "$(wc -l < "$REC/announces.csv" 2>/dev/null || echo 0)" -gt 2 ] || bad+=" announces-empty"; }
has status   && { [ -s "$REC/status.log" ] || bad+=" status.log-empty"; }
has sync     && { [ -s "$REC/9000.log" ]   || bad+=" 9000.log-empty"; }
[ -s "$REC/record.json" ] || bad+=" record.json-missing"
if [ -n "$bad" ]; then
  die "$REC incomplete:$bad (recorder rc=$rc)"
fi
log "=== ok: $REC (recorder rc=$rc) ==="
grep -E 'cycles where digests differ|WARNING' "$REC/sink.txt" 2>/dev/null | sed 's/^/    /' | tee -a "$LOG"

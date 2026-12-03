#!/usr/bin/env bash
# run_thesis_suite.sh — the seven load profiles as one command, with the settings of t110-t119.
# Older than the final runs of the thesis (t1070-t1083): their settings are the registry rows t-final*.
#
#   ./run_thesis_suite.sh                          # 5-min rehearsal, both analyzers
#   ./run_thesis_suite.sh -dur=120                 # the full campaign (~15 h)
#   ./run_thesis_suite.sh -dur=5 -out=/data/try1   # explicit output folder
#   NO_SIGROK=1 ./run_thesis_suite.sh              # without the logic analyzers
#   PLAN=1 ./run_thesis_suite.sh -dur=5            # print the stages, run nothing
#
# Seven stages, one per load profile of the definitive t-series (t110–t119):
# multirate, fixed-100, ramp, breathe, churn, staircase, double-ramp — all on
# the 123.05 us tick lattice at zero guard, graze cap 250 us. The time-shaped
# knobs scale with -dur so the shapes survive shortening: at -dur=120 the
# stages reproduce the registry rows exactly (ramp period 7200 s, double-ramp
# 3600 s, stagger 600 s, a reset every 5 min rotating all boards); at -dur=5
# the same shapes play out in five minutes. Everything lands in one fresh
# timestamped folder unless -out names one. Tags are s001–s007: suite runs,
# never evidence — the evidence path remains ./run_suite.sh with the registry.
#
# A failed stage is logged and the suite continues (as in run_guard_t.sh);
# the exit code says whether every stage passed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd); cd "$HERE" || exit 1

DUR=5
OUT=""
for a in "$@"; do
  case "$a" in
    -dur=*)    DUR=${a#-dur=} ;;
    -out=*)    OUT=${a#-out=} ;;
    -h|--help) sed -n '2,21p' "$0"; exit 0 ;;
    *) echo "unknown flag: $a (see -h)" >&2; exit 2 ;;
  esac
done
[[ "$DUR" =~ ^[0-9]+$ ]] || { echo "-dur=<whole minutes>, got '$DUR'" >&2; exit 2; }

FLEET_N=${FLEET_N:-11}
export REC_ROOT=${OUT:-thesis/recordings/suite_$(date +%F_%H%M%S)}
export BUILD_CONFIG=${BUILD_CONFIG:-Release} PKT_LOG=${PKT_LOG:-1}
export FLEET_N BERPS_FLEET_N=$FLEET_N
export BERPS_GUARD_US=0U BERPS_GRAZE_CAP_US=250U
export BERPS_TICK_CENTI_US=${BERPS_TICK_CENTI_US:-12305}

# Both analyzers record by default; NO_SIGROK=1 drops the logic view (and with
# it run_test.sh's VCD gate) so the suite runs without any analyzer attached.
VIEWS=(-all)
[ "${NO_SIGROK:-0}" = 1 ] && VIEWS=(-counters -schedule -status -sync)

# The time-shaped knobs, scaled to the stage length (registry values at 120):
RAMP_S=$((DUR * 60))    # one full triangle per stage        (7200 at -dur=120)
DOUBLE_S=$((DUR * 30))  # two triangles per stage            (3600 at -dur=120)
STAGGER_S=$((DUR * 5))  # joins spread over the stage        (600 at -dur=120)
EV=()                   # 24 resets rotating the fleet       (every 5 min at -dur=120)
for i in $(seq 1 24); do
  EV+=("-event=$(awk "BEGIN{printf \"%.2f\", $i * $DUR / 24}"):reset:pri$(( (i - 1) % FLEET_N ))")
done

LOG="$REC_ROOT/suite.log"
log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG"; }

rc=0
stage() { # stage <tag> <label> <VAR=val ...> [--events]
  local tag=$1 label=$2; shift 2
  local a envs=() ev=()
  for a in "$@"; do
    if [ "$a" = --events ]; then ev=("${EV[@]}"); else envs+=("$a"); fi
  done
  if [ "${PLAN:-0}" = 1 ]; then
    printf '  %-5s %-10s %s\n' "$tag" "$label" \
      "${envs[*]} ./run_test.sh ${VIEWS[*]} -dur=$DUR$([ ${#ev[@]} -gt 0 ] && echo ' +24 rotating resets')"
    return 0
  fi
  log "=== stage $tag: $label ==="
  if env "${envs[@]}" ./run_test.sh "${VIEWS[@]}" -dur="$DUR" -tag="$tag" -label="$label" \
       ${ev[@]+"${ev[@]}"} >> "$LOG" 2>&1; then
    local d; d=$(ls -dt "$REC_ROOT"/*_test_"${tag}"_* 2>/dev/null | head -1)
    log "stage ok -> $d"
    grep -h 'cycles where digests differ' "$d/sink.txt" 2>/dev/null | sed 's/^/    /' | tee -a "$LOG"
  else
    rc=1
    log "!! stage $tag FAILED (see $LOG); continuing with the next stage"
  fi
}

if [ "${PLAN:-0}" = 1 ]; then
  echo "thesis suite plan: 7 stages x ${DUR} min -> $REC_ROOT"
else
  mkdir -p "$REC_ROOT"
  log "=== thesis suite: 7 stages x ${DUR} min -> $REC_ROOT ==="
fi
stage s001 multirate  BERPS_LOAD_MODE=BERPS_LOAD_GRADED BERPS_MULTIRATE=1
stage s002 fixed100   BERPS_LOAD_MODE=BERPS_LOAD_FIXED BERPS_LOAD_PCT=100
stage s003 ramp       BERPS_LOAD_MODE=BERPS_LOAD_RAMP BERPS_RAMP_PERIOD_S=$RAMP_S
stage s004 breathe    BERPS_LOAD_MODE=BERPS_LOAD_BREATHE
stage s005 churn      BERPS_LOAD_MODE=BERPS_LOAD_BREATHE --events
stage s006 staircase  BERPS_LOAD_MODE=BERPS_LOAD_FIXED BERPS_LOAD_PCT=100 BERPS_STAGGER_S=$STAGGER_S
stage s007 rampdouble BERPS_LOAD_MODE=BERPS_LOAD_RAMP BERPS_RAMP_PERIOD_S=$DOUBLE_S
[ "${PLAN:-0}" = 1 ] || log "=== suite finished (rc=$rc) -> $REC_ROOT ==="
exit $rc

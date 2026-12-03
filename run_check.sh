#!/usr/bin/env bash
# run_check.sh -- the check suite: the seven evaluation profiles at five minutes each,
# run after every patch. The two-hour suite is the FINAL test, this is the in-between one.
#
# One pass = one folder thesis/recordings/check/<time>_<label>/ with
#   head.txt      firmware commit and the state of the tree
#   patch.diff    the uncommitted changes under test (Core, LWIP, build and run scripts)
#   runs.txt      profile -> recording folder
#   check.log     everything the runs print
#   verdict.txt   one table, a gate per profile, and the comparison with the reference
# The reference pass is named in thesis/recordings/check/REFERENCE (one line, a folder).
# `./run_check.sh <label> --as-reference` makes the pass the new reference if it passes.
# `./run_check.sh <label> --into <pass folder> <profiles>` reruns profiles INTO an existing
# pass: their entries in runs.txt are replaced (the old ones move to superseded.txt).
#
# The time server gets NO updates while we measure. The Pi learns the time from this PC's chrony, once per 64 s, and
# its request leaves the switch through the PC's port: the port the fleet saturates. With a
# queue standing there the request arrives late, the Pi believes it is milliseconds off,
# corrects itself within milliseconds, and the whole fleet follows the jump; at exact fill
# the jump makes slots overlap, the queue grows and the next correction is larger (pass
# 2026-09-21_134725, fixed profile: -0.9, +2.6, +2.9, +5.4 ms at four successive polls, 61
# packets lost). So: the Pi is started and does its initial sync, then THIS PC's chrony is
# stopped for the length of the pass and the Pi runs free on the rate it has learned. The PC's
# chrony has no source of its own (local stratum 8), so stopping it changes nothing on the PC.
# It is started again when the pass ends. scripts/check_verdict.py still flags a run in which
# the fleet followed a step of the time server, and such a profile is rerun once.
#
# Usage, DETACHED and as a bare command (about 50 minutes for all seven):
#   setsid nohup ./run_check.sh <label> >> thesis/recordings/check/check.out 2>&1 < /dev/null & disown
#   setsid nohup ./run_check.sh <label> fixed ramp >> thesis/recordings/check/check.out 2>&1 < /dev/null & disown
# Profiles: fixed multirate ramp rampdouble breathe churn staircase (default: all seven).
cd "$(dirname "$(readlink -f "$0")")" || exit 1

LABEL=${1:-unnamed}
shift || true
AS_REF=0
INTO=""
PROFILES=()
while [ $# -gt 0 ]; do
  a=$1; shift
  case "$a" in
    --as-reference) AS_REF=1 ;;
    --into) INTO=${1:-}; shift || true ;;
    fixed|multirate|ramp|rampdouble|breathe|churn|staircase) PROFILES+=("$a") ;;
    *) echo "unknown argument: $a" >&2; exit 2 ;;
  esac
done
[ ${#PROFILES[@]} -eq 0 ] && PROFILES=(fixed multirate ramp rampdouble breathe churn staircase)

ROOT=thesis/recordings/check
if [ -n "$INTO" ]; then
  PASS=${INTO%/}
  [ -f "$PASS/runs.txt" ] || { echo "$PASS is not a pass folder" >&2; exit 2; }
else
  PASS="$ROOT/$(date '+%F_%H%M%S')_${LABEL//[^A-Za-z0-9_.-]/-}"
  mkdir -p "$PASS" || exit 1
fi
L="$PASS/check.log"
PT=scripts/pi_timeserver/pi_timeserver.sh
say() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$L"; }
abort() { say "ABORT: $*"; exit 1; }
PI_STARTED=0
PC_CHRONY_STOPPED=0
on_exit() {
  if [ "$PI_STARTED" = 1 ]; then
    "$PT" stop >> "$L" 2>&1 && say "Pi time server stopped"
  fi
  if [ "$PC_CHRONY_STOPPED" = 1 ]; then
    sudo -n systemctl start chrony && say "the PC's chrony is running again"
  fi
  kill "${KEEPALIVE:-}" 2>/dev/null
}

sudo -n true 2>/dev/null || abort "no sudo credentials -- run 'sudo -v' first"
busy=$(ps -eo args= | awk '($1=="bash" && $2 ~ /(run_guard_t|run_test|[a-z_0-9]+_launch)\.sh$/) || ($1 ~ /python3?$/ && $2 ~ /(grid_fill|width_search|encase|lowload|edge_bisect)\.py$/)')
[ -n "$busy" ] && abort "something is already driving the fleet: $busy"
exec 9> "$ROOT/.lock"
flock -n 9 || abort "another check pass is running"
grep -q 'PLL.PLLN = 216' Core/Src/main.c || abort "this is not the 216 MHz build"
grep -q 'htim2.Init.Prescaler = 107' Core/Src/main.c || abort "TIM2's prescaler is not 107"
grep -q 'ETHIF_TX_TIMEOUT (5U)' LWIP/Target/ethernetif.c || abort "ethernetif.c is the generated one again, not ours"
if [ "$(systemctl is-active chrony 2>/dev/null)" != active ]; then
  say "the PC's chrony is not running (a pass that was killed?): starting it for the Pi's initial sync"
  sudo -n systemctl start chrony || abort "cannot start the PC's chrony"
  sleep 5
fi
./run_suite.sh validate >> "$L" 2>&1 || abort "registry does not validate"

if [ -z "$INTO" ]; then
  {
    echo "label:    $LABEL"
    echo "profiles: ${PROFILES[*]}"
    echo "commit:   $(git rev-parse --short HEAD) $(git log -1 --format=%s | cut -c1-90)"
    echo "tree:     $(git status --porcelain -- Core LWIP build.sh run_test.sh run_suite.sh run_guard_t.sh | wc -l) changed firmware or runner files"
    git status --porcelain -- Core LWIP build.sh run_test.sh run_suite.sh run_guard_t.sh
  } > "$PASS/head.txt"
  git diff HEAD -- Core LWIP build.sh run_test.sh run_suite.sh run_guard_t.sh > "$PASS/patch.diff"
  : > "$PASS/runs.txt"
else
  if ! git diff HEAD -- Core LWIP build.sh run_test.sh run_suite.sh run_guard_t.sh | cmp -s - "$PASS/patch.diff"; then
    abort "the tree no longer matches the patch this pass was recorded with ($PASS/patch.diff)"
  fi
  echo "rerun $(date '+%F %T') '$LABEL': ${PROFILES[*]}" >> "$PASS/head.txt"
fi
say "check pass '$LABEL': ${PROFILES[*]} -> $PASS"
say "firmware: $(sed -n '3p' "$PASS/head.txt" | cut -c11-), patch under test: $(wc -l < "$PASS/patch.diff") diff lines"

( exec 9>&-; while true; do sudo -n true 2>/dev/null; sleep 60; done ) & KEEPALIVE=$!   # the lock stays with the parent
trap on_exit EXIT
trap 'exit 130' INT TERM

say "starting the Pi time server"
"$PT" start >> "$L" 2>&1 || abort "the Pi's chrony did not start"
PI_STARTED=1

# The Pi has followed the PC since its start (the port's "start" waits for that). Give its
# initial burst time to finish, then cut its updates for the length of the pass.
sleep 20
"$PT" status 2>/dev/null | grep -E '^(Reference ID|System time|Last offset)' >> "$L"
if sudo -n systemctl stop chrony; then
  PC_CHRONY_STOPPED=1
  say "the PC's chrony is stopped: the time server gets no updates during this pass"
else
  say "WARNING: could not stop the PC's chrony; the time server may step during the pass"
fi

declare -A TAG=([fixed]=s018 [multirate]=s019 [ramp]=s020 [rampdouble]=s021 [breathe]=s022 [churn]=s023 [staircase]=s024)

# run one profile and enter it into runs.txt, replacing an older entry of the same profile
run_profile() {
  local p=$1 tag=${TAG[$1]} before after d
  say "$p ($tag): five minutes"
  before=$(ls -d thesis/recordings/*_test_${tag}_* 2>/dev/null | wc -l)
  # 9>&-: the runner's own keep-alive helper must not inherit the pass lock (its sleep outlives the run)
  KEEP_GOING=1 ./run_suite.sh run "t-check-$p" 9>&- >> "$L" 2>&1 || say "WARNING: $p did not complete cleanly"
  d=$(ls -dt thesis/recordings/*_test_${tag}_* 2>/dev/null | head -1)
  after=$(ls -d thesis/recordings/*_test_${tag}_* 2>/dev/null | wc -l)
  grep "^$p " "$PASS/runs.txt" >> "$PASS/superseded.txt" 2>/dev/null
  grep -v "^$p " "$PASS/runs.txt" > "$PASS/runs.tmp"; mv "$PASS/runs.tmp" "$PASS/runs.txt"
  if [ -n "$d" ] && [ "$after" -gt "$before" ]; then
    echo "$p $d" >> "$PASS/runs.txt"
    say "$p summary: $(python3 scripts/eval_summary.py "$d" 2>&1)"
  else
    echo "$p -" >> "$PASS/runs.txt"
    say "WARNING: no new recording for $p"
  fi
}

for p in "${PROFILES[@]}"; do
  run_profile "$p"
done

# A profile in which the time server stepped says nothing about the firmware: once more.
for p in $(python3 scripts/check_verdict.py --list-disturbed "$PASS" 2>/dev/null); do
  case " ${PROFILES[*]} " in *" $p "*)
    say "$p was disturbed by a step of the time server: rerunning it once"
    run_profile "$p" ;;
  esac
done

REF=""
[ -f "$ROOT/REFERENCE" ] && REF=$(head -1 "$ROOT/REFERENCE")
if [ -n "$REF" ] && [ -d "$REF" ]; then
  python3 scripts/check_verdict.py "$PASS" --ref "$REF" 2>&1 | tee "$PASS/verdict.txt" >> "$L"
else
  python3 scripts/check_verdict.py "$PASS" 2>&1 | tee "$PASS/verdict.txt" >> "$L"
fi
rc=${PIPESTATUS[0]}
if [ "$rc" = 0 ]; then
  say "CHECK PASSED"
  if [ "$AS_REF" = 1 ]; then
    echo "$PASS" > "$ROOT/REFERENCE"
    say "this pass is the new reference"
  fi
elif [ "$rc" = 2 ]; then
  say "CHECK INCOMPLETE: a profile was disturbed by the time server even in its rerun (see $PASS/verdict.txt)"
else
  say "CHECK FAILED (see $PASS/verdict.txt)"
fi
say "check pass finished"
exit "$rc"

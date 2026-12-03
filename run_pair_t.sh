#!/usr/bin/env bash
# run_pair_t.sh — the coordinated / uncoordinated pair on the t-series recorder.
#
#   phase 1  TAG_CO  MIN min          RAMP, chrony up            -> coordinated
#   phase 2  TAG_UN  MIN + REUNIFY    RAMP, chrony down, then up -> uncoordinated + reunify tail
#
#   TAG_CO=t002 TAG_UN=t003 ./run_pair_t.sh
#   TAG_CO=t002 TAG_UN=t003 MIN=10 REUNIFY_MIN=3 ./run_pair_t.sh    # rehearsal
#
# Same triangle, same cap, same binary, same 100 Mbit bottleneck, back to back:
# that is what makes it a comparison. Every phase is one run_test.sh -all, so
# both halves carry both analyzers, the sink, announces, status and sync.
#
# The transition is chrony down FIRST, then the reflash: booting into a dead
# time server puts each board on its own free-running clock, and the sequential
# flash spreads the boots far enough apart that no board accepts another's
# announces (each believes it is alone; the isolation count says how many did).
# REUNIFY_MIN minutes before the end of phase 2, chrony is started again while
# the recorder keeps running; the instant is written to chrony_start.txt in the
# recording, in unix seconds, so the analysis can find the reunification.
#
# Unattended: chrony stop/start run through the passwordless sudoers rule
# (/etc/sudoers.d/berps-chrony, 2026-08-15); an EXIT trap restarts chrony
# however this ends, so an abort never leaves the fleet islanded.
set -u

HERE=$(cd "$(dirname "$0")" && pwd); cd "$HERE" || exit 1

TAG_CO=${TAG_CO:?TAG_CO=tNNN (coordinated tag) is required}
TAG_UN=${TAG_UN:?TAG_UN=tNNN (uncoordinated tag) is required}
MIN=${MIN:-120}
REUNIFY_MIN=${REUNIFY_MIN:-15}
FLEET_N=${FLEET_N:-11}
REC_ROOT=thesis/recordings
LOG="$REC_ROOT/pair_$(date +%F).log"

# pinned: the tables are calibrated for -Os, and the pair is defined by RAMP
export BUILD_CONFIG=Release
export BERPS_FLEET_N=$FLEET_N FLEET_N
export BERPS_LOAD_MODE=BERPS_LOAD_RAMP BERPS_GUARD_US=500U BERPS_GRAZE_CAP_US=250U
export SYNC_ROUNDTRIPS=${SYNC_ROUNDTRIPS:-8}

log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG"; }
die() { log "ABORT: $*"; exit 1; }
cleanup() {
  if ! systemctl is-active --quiet chrony; then
    log "restoring chrony"
    sudo -n systemctl start chrony 2>/dev/null \
      || log "!! could not restart chrony — do it by hand: sudo systemctl start chrony"
  fi
}
trap cleanup EXIT INT TERM

# ---- preflight: everything that has ever cost a run, before the first flash --
[ -x run_test.sh ] || die "run from the repo root"
grep -q '^#define RAMP_PERIOD 7200000000ULL' Core/Src/main.c \
  || die "RAMP_PERIOD is not 7200 s — the two phases would offer different loads"
[ "$((MIN * 60))" = 7200 ] || log "NOTE: MIN=$MIN is not the 7200 s ramp period — a rehearsal, not the pair"
systemctl is-active --quiet chrony || die "chrony is down; phase 1 needs it up"
if chronyc sources 2>/dev/null | grep -q '^\^'; then
  die "chrony has upstream sources — island it first, or its re-steps land in the capture"
fi
sudo -n systemctl start chrony 2>/dev/null \
  || die "passwordless 'systemctl start chrony' not allowed — check /etc/sudoers.d/berps-chrony"

log "=== pair: $TAG_CO coordinated ($MIN min), then $TAG_UN uncoordinated ($MIN + $REUNIFY_MIN min) ==="

# ---- phase 1: coordinated ------------------------------------------------------
log "=== phase 1/2: coordinated ramp ($TAG_CO) ==="
./run_test.sh -all -dur="$MIN" -tag="$TAG_CO" -label=pair-coordinated >> "$LOG" 2>&1 \
  || die "phase 1 failed (see $LOG)"
d1=$(ls -dt $REC_ROOT/*_test_${TAG_CO}_* 2>/dev/null | head -1)
log "phase 1 done -> $d1"

# ---- transition ------------------------------------------------------------------
log "=== transition: chrony down, reflash $TAG_UN (isolates the fleet) ==="
sudo -n systemctl stop chrony || die "could not stop chrony"

# ---- phase 2: uncoordinated + reunify tail ---------------------------------------
# run_test.sh does build, flash, settle, tag proof, then records; the chrony
# restart is scheduled from here so that it lands REUNIFY_MIN before the end.
log "=== phase 2/2: uncoordinated ramp ($TAG_UN, $MIN + $REUNIFY_MIN min) ==="
./run_test.sh -all -dur="$((MIN + REUNIFY_MIN))" -tag="$TAG_UN" -label=pair-uncoordinated >> "$LOG" 2>&1 &
P2=$!
# find the recording directory once the recorder has created it
d2=""
for _ in $(seq 1 600); do
  d2=$(ls -dt $REC_ROOT/*_test_${TAG_UN}_* 2>/dev/null | head -1)
  [ -n "$d2" ] && [ -f "$d2/record.json" -o -f "$d2/run.log" ] && break
  kill -0 "$P2" 2>/dev/null || die "phase 2 ended before recording started (see $LOG)"
  sleep 2
done
[ -n "$d2" ] || die "phase 2 recording directory never appeared"
log "phase 2 recording -> $d2"

# isolation: after the staggered reflash every board should see only itself.
# The recorder's own 5 s status poll says so; read its first complete round.
sleep 30
python3 - "$d2/status.log" "$FLEET_N" <<'PY' | tee "$d2/isolation.txt" | tee -a "$LOG"
import re, sys
rounds = {}
for line in open(sys.argv[1]):
    p = line.split(maxsplit=2)
    if len(p) < 3:
        continue
    rounds.setdefault(p[0], {})[p[1]] = p[2]
if not rounds:
    print("isolation: no status poll yet"); sys.exit()
t, r = max(rounds.items())
alone = sum(1 for l in r.values() if re.search(r"\bn=1([^0-9]|$)", l))
print(f"isolation after the chaos reflash: {alone}/{len(r)} boards report n=1 (alone) "
      f"in the poll at {t}; fleet is {sys.argv[2]}. Fewer than all = resets landed too close.")
PY

# reunification: chrony back REUNIFY_MIN before the recorder stops
if [ "$REUNIFY_MIN" -gt 0 ]; then
  sleep "$(( MIN * 60 - 30 ))"   # the 30 s isolation wait above already elapsed
  sudo -n systemctl start chrony && log "chrony started (reunification)" \
    || log "!! chrony start failed at the reunify mark"
  date +%s.%N > "$d2/chrony_start.txt"
fi
wait "$P2" || die "phase 2 failed (see $LOG)"
log "phase 2 done -> $d2"

log "=== pair complete: $d1 / $d2 ==="
grep -h 'cycles where digests differ' "$d1/sink.txt" "$d2/sink.txt" 2>/dev/null | sed 's/^/    /' | tee -a "$LOG"
exit 0

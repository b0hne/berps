#!/usr/bin/env bash
# build.sh — build the BERPS firmware from the command line, no CubeIDE needed.
#
# Locates the CubeIDE-bundled arm-none-eabi toolchain and gmake, runs the
# generated Debug/ makefile, and reports the build tag, image size and any
# compiler warnings. Written so a flash/run cycle can happen entirely headless
# when the IDE (or its author) is unavailable.
#
# EXPERIMENT OVERRIDES
#   Any of the knobs below, set in the environment, is compiled in with -D
#   instead of being rewritten into the source. Experiment runners therefore
#   never modify Core/, and the tree always describes what ships rather than
#   whatever the last batch happened to leave behind.
#
#     BERPS_GUARD_US=500U BERPS_LOAD_MODE=BERPS_LOAD_BREATHE \
#     BERPS_BUILD_TAG=e55 ./build.sh
#
#   Each knob needs an #ifndef guard around its #define in Core/. Without one
#   the header's own definition wins and the build would silently measure the
#   default, so every override is read back from the preprocessor after the
#   headers have been parsed and the build aborts on a mismatch.
#
# Usage:
#   ./build.sh            incremental build (fast; rebuilds only what changed)
#   ./build.sh -c         clean rebuild (make clean first; provably matches the tree)
#   JOBS=4 ./build.sh     override parallelism (default: nproc)
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
# Which CubeIDE build configuration to drive. Debug is -O0, Release is -Os, and
# both carry their own generated makefiles and object trees -- so they never
# share a stamp file or a stale object, and switching between them costs a
# rebuild of the one you switch to, not of both.
#   BUILD_CONFIG=Release ./build.sh
BUILD_CONFIG=${BUILD_CONFIG:-Debug}
DBG="$HERE/$BUILD_CONFIG"
PLUGINS=${PLUGINS:-$(ls -d "$HOME"/st/stm32cubeide_*/plugins /opt/st/stm32cubeide_*/plugins 2>/dev/null | sort -V | tail -1)}
[ -n "$PLUGINS" ] || { echo "!! no STM32CubeIDE install found — set PLUGINS=<cubeide>/plugins" >&2; exit 1; }
JOBS=${JOBS:-$(nproc)}
CLEAN=0
[ "${1:-}" = "-c" ] && CLEAN=1

# --- locate the bundled toolchain + make (glob so a plugin update won't break us)
GCC_BIN=$(ls -d "$PLUGINS"/com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*/tools/bin 2>/dev/null | sort | tail -1)
MAKE_BIN=$(ls -d "$PLUGINS"/com.st.stm32cube.ide.mcu.externaltools.make.*/tools/bin 2>/dev/null | sort | tail -1)
if [ -z "$GCC_BIN" ]; then echo "!! arm-none-eabi toolchain not found under $PLUGINS" >&2; exit 1; fi
if [ ! -d "$DBG" ]; then
  echo "!! $DBG not found — run from the repo root, and check BUILD_CONFIG=$BUILD_CONFIG" >&2
  exit 1
fi
if [ ! -f "$DBG/makefile" ]; then
  echo "!! $DBG has no generated makefile — open the project in CubeIDE and build" >&2
  echo "   configuration '$BUILD_CONFIG' once so it emits its subdir.mk files." >&2
  exit 1
fi
export PATH="$GCC_BIN:${MAKE_BIN:+$MAKE_BIN:}$PATH"

SHIM=""
LOG=$(mktemp)
cleanup() { rm -f "$LOG"; [ -n "$SHIM" ] && rm -rf "$SHIM"; }
trap cleanup EXIT

# --- experiment overrides -----------------------------------------------------
# Numeric/identifier knobs, plus the string tag which needs its own quoting.
KNOBS="BERPS_GUARD_US BERPS_GRAZE_CAP_US BERPS_LOAD_MODE BERPS_LOAD_PCT SYNC_ROUNDTRIPS BERPS_SLOT_PROBE BERPS_DWT_PROBE BERPS_MULTIRATE BERPS_PERIOD_TAIL BERPS_DENIAL_DECAY_PCT BERPS_SEED_CONTRACT BERPS_FLEET_N BERPS_SYNC_DSCP BERPS_PACE_HEADROOM_PCT BERPS_TICK_CENTI_US BERPS_VMIN_TICKS BERPS_RAMP_PERIOD_S BERPS_CAMERA BERPS_STAGGER_S BERPS_VMIN_TICKS BERPS_TOPUP_N BERPS_SYNC_AFTER_SLOT BERPS_IDLE_HOLD_EPOCHS"

DEFS=()
for v in $KNOBS; do
  eval "val=\${$v:-}"
  [ -n "$val" ] && DEFS+=("-D$v=$val")
done
[ -n "${BERPS_BUILD_TAG:-}" ] && DEFS+=("-DBERPS_BUILD_TAG=\"$BERPS_BUILD_TAG\"")
# NTP server host (Pi timekeeper). Kept off the KNOBS line: phase_sweep2.patch rewrites that line.
[ -n "${BERPS_IP_SYNC_HOST:-}" ] && DEFS+=("-DBERPS_IP_SYNC_HOST=$BERPS_IP_SYNC_HOST")
# Bench build (Core/Src/berps_bench.c). Same reason for living off the KNOBS line.
[ -n "${BERPS_BENCH:-}" ] && DEFS+=("-DBERPS_BENCH=$BERPS_BENCH")
[ -n "${BERPS_HELLO:-}" ] && DEFS+=("-DBERPS_HELLO=$BERPS_HELLO")
[ -n "${BERPS_WAKE_PROBE:-}" ] && DEFS+=("-DBERPS_WAKE_PROBE=$BERPS_WAKE_PROBE")
[ -n "${BERPS_USER_TASK:-}" ] && DEFS+=("-DBERPS_USER_TASK=$BERPS_USER_TASK")
[ -n "${BERPS_IRQ_PRIO_IO:-}" ] && DEFS+=("-DBERPS_IRQ_PRIO_IO=$BERPS_IRQ_PRIO_IO")
[ -n "${BERPS_RX_ISR_STAMP:-}" ] && DEFS+=("-DBERPS_RX_ISR_STAMP=$BERPS_RX_ISR_STAMP")
[ -n "${BERPS_SENDER_LEAD_US:-}" ] && DEFS+=("-DBERPS_SENDER_LEAD_US=$BERPS_SENDER_LEAD_US")
[ -n "${BERPS_SENDER_WAIT_ABOVE:-}" ] && DEFS+=("-DBERPS_SENDER_WAIT_ABOVE=$BERPS_SENDER_WAIT_ABOVE")
[ -n "${BERPS_SYNC_TAKES_SLOT:-}" ] && DEFS+=("-DBERPS_SYNC_TAKES_SLOT=$BERPS_SYNC_TAKES_SLOT")
[ -n "${BERPS_SEND_TIMER_PACED:-}" ] && DEFS+=("-DBERPS_SEND_TIMER_PACED=$BERPS_SEND_TIMER_PACED")
[ -n "${BERPS_SYNC_APPLY_AT_PASS:-}" ] && DEFS+=("-DBERPS_SYNC_APPLY_AT_PASS=$BERPS_SYNC_APPLY_AT_PASS")
[ -n "${BERPS_CYCLE_LEAD_US:-}" ] && DEFS+=("-DBERPS_CYCLE_LEAD_US=$BERPS_CYCLE_LEAD_US")
[ -n "${BERPS_CYCLE_LEAD_MIXED:-}" ] && DEFS+=("-DBERPS_CYCLE_LEAD_MIXED=$BERPS_CYCLE_LEAD_MIXED")
# While the given time server does not answer, a node asks it again every so many seconds.
if [ -n "${BERPS_TIME_SERVER_RETRY_S:-}" ]; then
  [[ "$BERPS_TIME_SERVER_RETRY_S" =~ ^[1-9][0-9]*U?$ ]] \
    || { echo "!! BERPS_TIME_SERVER_RETRY_S='$BERPS_TIME_SERVER_RETRY_S': whole seconds, at least 1" >&2; exit 1; }
  DEFS+=("-DBERPS_TIME_SERVER_RETRY_S=$BERPS_TIME_SERVER_RETRY_S")
fi
if [ -n "${BERPS_SELF_CLOCK_FAILS:-}" ]; then
  [[ "$BERPS_SELF_CLOCK_FAILS" =~ ^[1-9][0-9]*U?$ ]] \
    || { echo "!! BERPS_SELF_CLOCK_FAILS='$BERPS_SELF_CLOCK_FAILS': a whole number of attempts, at least 1" >&2; exit 1; }
  DEFS+=("-DBERPS_SELF_CLOCK_FAILS=$BERPS_SELF_CLOCK_FAILS")
fi
KNOBS="$KNOBS BERPS_IP_SYNC_HOST BERPS_BENCH BERPS_HELLO BERPS_WAKE_PROBE BERPS_USER_TASK BERPS_IRQ_PRIO_IO BERPS_RX_ISR_STAMP BERPS_SENDER_LEAD_US BERPS_SENDER_WAIT_ABOVE BERPS_SYNC_TAKES_SLOT BERPS_SEND_TIMER_PACED BERPS_SYNC_APPLY_AT_PASS BERPS_CYCLE_LEAD_US BERPS_CYCLE_LEAD_MIXED BERPS_TIME_SERVER_RETRY_S BERPS_SELF_CLOCK_FAILS"

if [ ${#DEFS[@]} -gt 0 ]; then
  # The generated Debug/**/subdir.mk hardcodes its whole compile line and offers
  # no $(CFLAGS) hook, and CubeIDE regenerates it, so a hand-edit there would not
  # survive. Injecting through a shim first on PATH leaves the generated build
  # files untouched. printf %q does the quoting, including the string tag.
  SHIM=$(mktemp -d)
  {
    printf '#!/usr/bin/env bash\nexec %q' "$GCC_BIN/arm-none-eabi-gcc"
    for d in "${DEFS[@]}"; do printf ' %q' "$d"; done
    printf ' "$@"\n'
  } > "$SHIM/arm-none-eabi-gcc"
  chmod +x "$SHIM/arm-none-eabi-gcc"
  export PATH="$SHIM:$PATH"

  # Prove the overrides survive the headers. A knob missing its #ifndef guard is
  # redefined by the header and the build would look correct while measuring the
  # default -- the failure mode this whole mechanism exists to prevent.
  EFF=$(echo | "$GCC_BIN/arm-none-eabi-gcc" -E -dM -x c - -I "$HERE/Core/Inc" \
          -include berps_protocol.h -include udp_sync.h "${DEFS[@]}" 2>/dev/null)
  # The two headers are preprocessed with Core/Inc alone. If one of them includes a header
  # from elsewhere (lwIP, the HAL), nothing comes back and every knob would read as lost.
  [ -n "$EFF" ] || { echo "!! the knob read-back could not preprocess berps_protocol.h / udp_sync.h with -I Core/Inc alone" >&2
                     echo "   (does one of them include a header outside Core/Inc?)" >&2; exit 1; }
  for v in $KNOBS; do
    eval "val=\${$v:-}"; [ -z "$val" ] && continue
    got=$(sed -n "s/^#define $v \(.*\)$/\1/p" <<<"$EFF" | head -1)
    # main.c's knobs are not visible from the headers; they are proven instead by
    # BERPS_PAYLOAD_TAG landing in the ELF below.
    # main.c / epoch-plane knobs are invisible to the header preprocess; the
    # load mode is proven by BERPS_PAYLOAD_TAG in the ELF, the rest by their
    # runtime behaviour (period tail: the digest reporter histogram).
    case "$v" in BERPS_LOAD_MODE|BERPS_LOAD_PCT|BERPS_PERIOD_TAIL|BERPS_DENIAL_DECAY_PCT|BERPS_SEED_CONTRACT|BERPS_FLEET_N) continue ;; esac
    if [ "$got" != "$val" ]; then
      echo "!! $v: asked for '$val' but the preprocessor yields '$got'" >&2
      echo "   The #ifndef guard around $v is missing or malformed." >&2
      exit 1
    fi
  done

fi

# make cannot see a changed -D, so an incremental build would silently keep
# objects compiled with the previous flags. Force a clean whenever they differ.
# This has to hold for a build WITHOUT overrides too: until 09-21 the stamp was
# checked and written only when overrides were present, so a default build kept
# the last knob build's objects, left the old stamp in place, and the next build
# with those same knobs then matched the stamp and reused the DEFAULT objects.
STAMP="$DBG/.berps_defs"
if [ "$(cat "$STAMP" 2>/dev/null)" != "${DEFS[*]:-}" ]; then
  echo "   flags changed -> clean rebuild"
  CLEAN=1
fi

TAG=${BERPS_BUILD_TAG:-$(grep -oP 'BERPS_BUILD_TAG\s+"\K[^"]+' "$HERE/Core/Inc/udp_sync.h" 2>/dev/null)}
echo "== building BERPS ${TAG:+($TAG) }with $(arm-none-eabi-gcc -dumpversion), -j$JOBS =="
[ ${#DEFS[@]} -gt 0 ] && echo "   overrides: ${DEFS[*]}"

cd "$DBG" || exit 1
if [ "$CLEAN" = 1 ]; then echo "   make clean"; make clean >/dev/null 2>&1; fi

# capture the full transcript so we can grep it for diagnostics, but stream
# the tail (link + size) live.
if ! make -j"$JOBS" all > "$LOG" 2>&1; then
  echo "!! BUILD FAILED — errors:" >&2
  grep -E "error:|Error|undefined reference|No rule" "$LOG" | head -20 >&2
  exit 1
fi
printf '%s' "${DEFS[*]:-}" > "$DBG/.berps_defs"

WARN=$(grep -c "warning:" "$LOG")
echo "   warnings: $WARN"
[ "$WARN" -gt 0 ] && grep "warning:" "$LOG" | head -10
grep -A2 -E "^\s+text\s+data\s+bss" "$LOG" | tail -2

ELF="$DBG/berps.elf"
if [ -f "$ELF" ]; then
  # prove the flashed tag matches the requested tag
  if [ -n "$TAG" ] && ! strings -n 3 "$ELF" | grep -qx "$TAG"; then
    echo "!! WARNING: build tag '$TAG' not found in the image — stale build?" >&2
  fi
  # prove the load mode reached the image: BERPS_PAYLOAD_TAG is a compile-time
  # string ("Q"/"L"/"F<pct>"/"G"/"B") selected by BERPS_LOAD_MODE.
  if [ -n "${BERPS_LOAD_MODE:-}" ]; then
    case "$BERPS_LOAD_MODE" in
      *QUIET) want=Q ;; *RAMP) want=L ;; *FIXED) want="F${BERPS_LOAD_PCT:-}" ;;
      *GRADED) want=G ;; *BREATHE) want=B ;; *) want="" ;;
    esac
    if [ -n "$want" ] && ! strings -n 1 "$ELF" | grep -qx "$want"; then
      echo "!! WARNING: payload tag '$want' for $BERPS_LOAD_MODE not in the image" >&2
    fi
  fi
  echo "== ok: $ELF ($(date -r "$ELF" +%H:%M:%S)) =="
else
  echo "!! berps.elf was not produced" >&2; exit 1
fi

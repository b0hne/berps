#!/usr/bin/env bash
# flash.sh — flash the BERPS firmware to every connected board over ST-LINK.
#
# Every board runs the SAME image; its identity (IP, priority) is derived at
# runtime from the hardware UID, so flashing needs no per-board map — we simply
# enumerate the connected ST-LINK probes and program each one. This sidesteps
# the network entirely, so a board that struggles to link at boot is irrelevant
# to getting firmware onto it.
#
# Boards are flashed sequentially, each connected under reset and released to
# run when done. The ~10-15 s per board naturally staggers the fleet's boots,
# which is exactly what the chaos run wants (distinct triangle phases).
#
# Usage:
#   ./flash.sh                 flash all connected probes with Debug/berps.elf
#   ./flash.sh <sn> [<sn>...]  flash only these ST-LINK serials (from readout.sh)
#   ELF=path/to.elf ./flash.sh use a specific image
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
PLUGINS=${PLUGINS:-$(ls -d "$HOME"/st/stm32cubeide_*/plugins /opt/st/stm32cubeide_*/plugins 2>/dev/null | sort -V | tail -1)}
[ -n "$PLUGINS" ] || { echo "!! no STM32CubeIDE install found — set PLUGINS=<cubeide>/plugins" >&2; exit 1; }
ELF=${ELF:-$HERE/Debug/berps.elf}

# newest *executable* programmer: an IDE update can leave a newer plugin dir whose
# binary is not runnable yet (2026-08-23: 2.2.500 appeared mid-chain, Permission denied)
CP=""; for c in $(ls -d "$PLUGINS"/com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.*/tools/bin/STM32_Programmer_CLI 2>/dev/null | sort -r); do
  if [ -x "$c" ]; then CP=$c; break; fi
done
if [ -z "$CP" ]; then echo "!! STM32_Programmer_CLI not found under $PLUGINS" >&2; exit 1; fi
if [ ! -f "$ELF" ]; then echo "!! image not found: $ELF  (run ./build.sh first)" >&2; exit 1; fi

TAG=$(strings -n 3 "$ELF" | grep -m1 -oP '^e[0-9]+$')
echo "== flashing $ELF ${TAG:+[$TAG] }=="

# Which probes? Explicit serials on the command line, else every one connected.
if [ "$#" -gt 0 ]; then
  SERIALS="$*"
else
  # --list prints the serials in two sections; keep first-seen, drop repeats.
  SERIALS=$("$CP" --list 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' \
            | grep -oP 'ST-LINK SN\s*:\s*\K\S+' | awk '!seen[$0]++')
fi
if [ -z "$SERIALS" ]; then echo "!! no ST-LINK probes found" >&2; exit 1; fi

N=$(echo "$SERIALS" | wc -w)
echo "== $N probe(s) to flash =="
ok=0; fail=0; failed_sn=""
i=0
for sn in $SERIALS; do
  i=$((i+1))
  printf -- "-- [%d/%d] %s ... " "$i" "$N" "$sn"
  # mode=UR: connect under reset (clean program regardless of running state);
  # -rst: release and run afterwards.
  if "$CP" -c port=SWD sn="$sn" mode=UR -d "$ELF" -rst \
       > "/tmp/flash_${sn}.log" 2>&1; then
    echo "OK"
    ok=$((ok+1))
  else
    echo "FAILED (see /tmp/flash_${sn}.log)"
    fail=$((fail+1)); failed_sn="$failed_sn $sn"
  fi
done

echo "== done: $ok ok, $fail failed =="
if [ "$fail" -gt 0 ]; then
  echo "   failed:$failed_sn" >&2
  exit 1
fi

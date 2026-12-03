#!/usr/bin/env bash
# dump_fault.sh — attach to a running (or hard-faulted) STM32 over ST-LINK
# WITHOUT resetting it, and dump the Cortex-M7 fault state.
#
# Why not CubeIDE: the IDE's normal Debug button downloads and resets, which
# destroys exactly the evidence we are after. This uses ST-LINK_gdbserver's
# --attach (-g) and never passes --initialize-reset (-k), so the core keeps
# whatever state it was in. Plugging the USB cable itself still pulses NRST on
# a Nucleo, so the probe must already be connected when the fault happens.
#
# Reads, in order:
#   CFSR  0xE000ED28  configurable fault status (which fault, and why)
#   HFSR  0xE000ED2C  hard fault status (FORCED bit = escalated from below)
#   MMFAR 0xE000ED34  faulting data address for a memory-management fault
#   BFAR  0xE000ED38  faulting data address for a bus fault
#   the exception-stacked frame on both PSP and MSP; word 7 is the PC at fault
#
# Usage: ./dump_fault.sh [outfile]
set -u

OUT=${1:-fault_dump_$(date +%Y%m%d_%H%M%S).txt}
ELF=${ELF:-Debug/berps.elf}
PORT=${PORT:-61234}

B=${PLUGINS:-$(ls -d "$HOME"/st/stm32cubeide_*/plugins /opt/st/stm32cubeide_*/plugins 2>/dev/null | sort -V | tail -1)}
[ -n "$B" ] || { echo "!! no STM32CubeIDE install found — set PLUGINS=<cubeide>/plugins" >&2; exit 1; }
GDBSRV=$(ls -d "$B"/com.st.stm32cube.ide.mcu.externaltools.stlink-gdb-server.linux64_*/tools/bin/ST-LINK_gdbserver 2>/dev/null | sort | tail -1)
CUBEPROG=$(ls -d "$B"/com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.linux64_*/tools/bin 2>/dev/null | sort | tail -1)
GDB=$(ls -d "$B"/com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*/tools/bin/arm-none-eabi-gdb 2>/dev/null | sort | tail -1)

for t in "$GDBSRV" "$CUBEPROG" "$GDB"; do
  if [ -z "$t" ]; then echo "!! missing a CubeIDE tool; is the IDE installed at $B ?" >&2; exit 1; fi
done
if [ ! -f "$ELF" ]; then
  echo "!! $ELF not found — build first so addresses can be mapped to source." >&2
  exit 1
fi
if pgrep -f 'ST-LINK_gdbserver' >/dev/null; then
  echo "!! an ST-LINK_gdbserver is already running (CubeIDE debug session?)." >&2
  echo "   Close it first: only one client can own the probe." >&2
  exit 1
fi

echo "== attaching to the running target (no reset) =="
"$GDBSRV" -g -d -p "$PORT" -cp "$CUBEPROG" > /tmp/gdbsrv_$$.log 2>&1 &
SRV=$!
trap 'kill "$SRV" 2>/dev/null' EXIT

for _ in $(seq 30); do
  if grep -q "Waiting for debugger connection\|Listening at" /tmp/gdbsrv_$$.log 2>/dev/null; then break; fi
  sleep 0.2
done

cat > /tmp/fault_$$.gdb <<GDBCMD
set confirm off
set pagination off
target extended-remote localhost:${PORT}
printf "\n===== FAULT STATUS =====\n"
printf "CFSR  = 0x%08x\n", *(unsigned int*)0xE000ED28
printf "HFSR  = 0x%08x\n", *(unsigned int*)0xE000ED2C
printf "MMFAR = 0x%08x\n", *(unsigned int*)0xE000ED34
printf "BFAR  = 0x%08x\n", *(unsigned int*)0xE000ED38
printf "ICSR  = 0x%08x\n", *(unsigned int*)0xE000ED04
printf "SHCSR = 0x%08x\n", *(unsigned int*)0xE000ED24
printf "ABFSR = 0x%08x\n", *(unsigned int*)0xE000EFA8
printf "\n===== CORE REGISTERS =====\n"
info registers
printf "\n===== STACKED FRAME @ PSP (word 7 = PC at fault) =====\n"
x/8xw \$psp
printf "\n===== STACKED FRAME @ MSP =====\n"
x/8xw \$msp
printf "\n===== BACKTRACE =====\n"
bt
printf "\n===== WHERE IS PC NOW =====\n"
info symbol \$pc
detach
quit
GDBCMD

"$GDB" -q -batch -x /tmp/fault_$$.gdb "$ELF" 2>&1 | tee "$OUT"
rm -f /tmp/fault_$$.gdb /tmp/gdbsrv_$$.log
echo
echo "== saved to $OUT =="

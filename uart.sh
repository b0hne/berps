#!/usr/bin/env bash
# uart.sh — timestamped capture of a BERPS board's USART2 log.
#
# BERPS logs on USART2. On the Nucleo-F767ZI the ST-LINK virtual COM port is
# USART3, NOT USART2, so the board's boot/link prints do NOT appear on the
# /dev/ttyACM* probe ports — only on the external USB-serial adapter wired to
# USART2 (the CH341, /dev/ttyUSB0). Whichever board that adapter is clipped to
# is the one you see here; move the adapter to watch a different board.
#
# Each line is stamped with the host clock (HH:MM:SS.mmm) so link-state
# transitions can be lined up against a ./reset.sh or a switch power-cycle.
#
# Usage:
#   ./uart.sh                     watch on the terminal
#   ./uart.sh boot_103.log        also append (timestamped) to a file
#   DEV=/dev/ttyUSB1 ./uart.sh    different adapter
#   BAUD=115200 ./uart.sh         different baud (default 115200)
set -u

DEV=${DEV:-/dev/ttyUSB0}
BAUD=${BAUD:-115200}
LOG=${1:-}

if [ ! -e "$DEV" ]; then
  echo "!! $DEV not present. Adapters currently attached:" >&2
  ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null >&2
  exit 1
fi

# Put the line into raw 8N1 at the requested baud so we read bytes verbatim.
if ! stty -F "$DEV" "$BAUD" cs8 -cstopb -parenb -icanon -echo raw 2>/dev/null; then
  echo "!! could not configure $DEV (in use by another logger? busy port?)" >&2
  exit 1
fi

echo "== $DEV @ ${BAUD} 8N1  ${LOG:+-> $LOG }(Ctrl-C to stop) =="

exec python3 -u - "$DEV" "$LOG" <<'PYEOF'
import sys, datetime
dev, logpath = sys.argv[1], sys.argv[2]
logf = open(logpath, "a", buffering=1) if logpath else None
if logf:
    logf.write(f"# --- capture start {datetime.datetime.now().isoformat(timespec='seconds')} on {dev}\n")
try:
    with open(dev, "rb", buffering=0) as p:
        buf = bytearray()
        while True:
            b = p.read(1)
            if not b:
                continue
            if b == b"\n":
                ts = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
                line = ts + " " + buf.decode("ascii", "replace").rstrip("\r")
                print(line)
                if logf:
                    logf.write(line + "\n")
                buf.clear()
            else:
                buf += b
except KeyboardInterrupt:
    pass
PYEOF

#!/usr/bin/env bash
# Kill leftover BERPS collection processes and free the logic analyzer + UDP ports.
# Run after a capture is interrupted (Ctrl-C, crash, or a run script left in `wait`)
# and sigrok holds the FX2 or the sink/log ports stay bound.
#   bash kill_collectors.sh
set -u

PATS='sigrok-cli|run_e2[0-9].*\.sh|berps_9000_log|status_poll_log|berps_sink|berps_status_query|berps_10min_log'

echo "== BEFORE =="
pgrep -af "$PATS" || echo "  (no collector processes found)"

# 1. Parent run scripts first, so they stop relaunching children / hanging in wait.
pkill -f 'run_e2[0-9].*\.sh' 2>/dev/null

# 2. The logic analyzer: TERM, give it a moment to release the FX2, then KILL.
pkill -TERM -x sigrok-cli 2>/dev/null
sleep 1
pkill -KILL -x sigrok-cli 2>/dev/null

# 3. The python collectors and any timeout wrapper around them.
for p in berps_9000_log status_poll_log berps_sink berps_status_query berps_10min_log; do
  pkill -f "scripts/${p}.py" 2>/dev/null
done
pkill -f 'timeout .*berps_9000_log' 2>/dev/null

sleep 1

echo
echo "== AFTER: survivors? =="
if pgrep -af "$PATS"; then
  echo "  ^ still alive — kill -9 those PIDs by hand"
else
  echo "  clean."
fi

echo
echo "== UDP ports 9000 / 9001 / 3192 =="
if command -v ss >/dev/null; then
  ss -lunp 2>/dev/null | grep -E ':(9000|9001|3192)\b' || echo "  all free."
else
  echo "  (ss not found — skipping port check)"
fi

echo
echo "== logic analyzer reachable? =="
timeout 5 sigrok-cli --driver fx2lafw --scan 2>/dev/null \
  || echo "  fx2lafw not found — unplug/replug the FX2 if it stays missing."

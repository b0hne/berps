#!/bin/bash
# awake_load.sh - keep every CPU of the sink PC awake during a recording, at the lowest priority.
#
# Why: with the PC idle, the profiles with idle time show the first frames after a 15-31 ms silence stamped
# late, as one batch, by up to 2.6 ms. Under a heavy load (32 x yes plus a dd loop, both at nice 5; t1005,
# t1006, t1008, t1011) those batches were gone and nothing else changed. Inference, not tested: a CPU that
# never idles needs no wake-up. This load keeps
# every CPU from idling with the least weight possible:
#   - one busy loop per CPU, pinned to it (taskset), so no CPU ever enters its idle loop;
#   - scheduling class SCHED_IDLE (chrt --idle 0), below every normal task: the sink recorder and the
#     network stack take the CPU at once whenever they need it (nice 19 as well, which ps shows as
#     "-" for a SCHED_IDLE task);
#   - a pure shell loop: no system calls, no memory or disk traffic.
# Side effect: the CPUs run at full clock and warm up; under the A/B load the PC's clock ran about
# 3.2 ppm slower against the boards. Start the load at least 15 min before the first recording and keep
# it on until the last one has ended, so the crystal is warm and steady throughout.
#
# Usage: awake_load.sh start | status | stop
# The PIDs go to $PIDFILE (environment AWAKE_PIDFILE, default below); stop ends exactly those processes.

set -u
PIDFILE=${AWAKE_PIDFILE:-${TMPDIR:-/tmp}/berps_awake_load.pids}

start() {
  if [ -s "$PIDFILE" ]; then
    echo "already running: $(wc -l < "$PIDFILE") loops listed in $PIDFILE"
    return 1
  fi
  : > "$PIDFILE"
  local cpus cpu
  cpus=$(nproc --all)
  for cpu in $(seq 0 $((cpus - 1))); do
    # setsid, taskset, chrt and nice each exec the next program, so $! is the loop's own PID
    setsid taskset -c "$cpu" chrt --idle 0 nice -n 19 sh -c 'while :; do :; done' \
      < /dev/null > /dev/null 2>&1 &
    echo $! >> "$PIDFILE"
  done
  echo "$(date '+%F %T') started $cpus loops (one per CPU, SCHED_IDLE, nice 19)"
}

status() {
  if [ ! -s "$PIDFILE" ]; then
    echo "not running"
    return 0
  fi
  echo "$(date '+%F %T') loops listed: $(wc -l < "$PIDFILE"); load average: $(cut -d' ' -f1-3 /proc/loadavg)"
  ps -o pid=,psr=,cls=,ni=,pcpu=,etime= -p "$(paste -sd, "$PIDFILE")"
}

stop() {
  if [ ! -s "$PIDFILE" ]; then
    echo "not running"
    return 0
  fi
  kill $(cat "$PIDFILE") 2> /dev/null
  : > "$PIDFILE"
  echo "$(date '+%F %T') stopped"
}

case "${1:-}" in
  start) start ;;
  status) status ;;
  stop) stop ;;
  *) echo "usage: $0 start | status | stop"; exit 2 ;;
esac

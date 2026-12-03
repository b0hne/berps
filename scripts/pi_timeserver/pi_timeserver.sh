#!/usr/bin/env bash
# pi_timeserver.sh -- drive the Raspberry Pi timekeeper from the BERPS PC.
#
#   pi_timeserver.sh start    start chrony on the Pi, wait until it follows the PC's clock
#   pi_timeserver.sh stop     stop it; the Pi goes quiet on the test network again
#   pi_timeserver.sh status   running or not, what it follows, which boards ask it
#   pi_timeserver.sh check    8 NTP exchanges from this PC: round trip and offset to the Pi
#
# No ssh: start/stop/status go to the Pi's control port (see pi_setup.sh), which
# understands only those three words. Every command crosses the test network,
# and the Pi's replies enter the switch through the sink's own port, so each one
# refuses to run while a fleet measurement is active; --force overrides that
# (only between probes).
#
# Environment: PI_HOST (default 10.100.1.250), PI_PORT (default 5123).
set -u
PI_HOST=${PI_HOST:-10.100.1.250}
PI_PORT=${PI_PORT:-5123}

cmd=""
force=0
for arg in "$@"; do
  case "$arg" in
    --force) force=1 ;;
    start|stop|status|check) cmd=$arg ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done
if [ -z "$cmd" ]; then
  sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
fi

fleet_busy() {
  # the process set the launchers themselves treat as "a measurement is running"
  ps -eo args= | awk '
    ($1 == "bash" && $2 ~ /(run_guard_t|run_test|grid_fill_launch|encase_launch|width_search_launch|edge_bisect_launch|right_side_launch|phase_sweep4?_launch)\.sh$/) ||
    ($1 ~ /python3?$/ && $2 ~ /(grid_fill|width_search|encase|edge_bisect|right_side)\.py$/) ||
    ($1 ~ /sigrok-cli$/)'
}

busy=$(fleet_busy)
if [ -n "$busy" ] && [ "$force" = 0 ]; then
  echo "!! a fleet measurement is running; not touching the test network:" >&2
  echo "$busy" | head -5 | sed 's/^/   /' >&2
  echo "   stop it first, or rerun with --force between probes" >&2
  exit 3
fi

if [ "$cmd" != check ]; then
  exec python3 - "$PI_HOST" "$PI_PORT" "$cmd" <<'PY'
"""Send one word to the Pi's control port and print its reply; exit 1 on ERR."""
import socket, sys

host, port, req = sys.argv[1], int(sys.argv[2]), sys.argv[3]
try:
    conn = socket.create_connection((host, port), timeout=5)
except OSError as exc:
    sys.exit(f"!! cannot reach the control port {host}:{port}: {exc}")
conn.settimeout(70)          # "start" waits up to 40 s for chrony to follow the PC
conn.sendall((req + "\n").encode())
reply = b""
while True:
    chunk = conn.recv(4096)
    if not chunk:
        break
    reply += chunk
text = reply.decode(errors="replace")
print(text, end="" if text.endswith("\n") else "\n")
sys.exit(1 if any(line.startswith("ERR") for line in text.splitlines()) else 0)
PY
fi

python3 - "$PI_HOST" <<'PY'
"""Query the Pi as an NTP server from this PC: round trip and clock offset."""
import socket, statistics, struct, sys, time

NTP_EPOCH = 2208988800

def ntp_to_ns(b):
    """Convert an 8-byte NTP timestamp to Unix nanoseconds."""
    sec, frac = struct.unpack("!II", b)
    return (sec - NTP_EPOCH) * 1_000_000_000 + (frac * 1_000_000_000 >> 32)

host = sys.argv[1]
sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.settimeout(1.0)
rtts, offs, stratum, ref = [], [], None, None
for _ in range(8):
    pkt = bytearray(48)
    pkt[0] = 0x23                                   # LI 0, version 4, mode 3 (client)
    t1 = time.time_ns()
    struct.pack_into("!II", pkt, 40, t1 // 1_000_000_000 + NTP_EPOCH,
                     ((t1 % 1_000_000_000) << 32) // 1_000_000_000)
    try:
        sock.sendto(pkt, (host, 123))
        data, _ = sock.recvfrom(512)
    except socket.timeout:
        print("   no reply (is chrony started? is the Pi on 10.100.1.0/24?)")
        continue
    t4 = time.time_ns()
    stratum, ref = data[1], data[12:16]
    t2, t3 = ntp_to_ns(data[32:40]), ntp_to_ns(data[40:48])
    rtts.append(((t4 - t1) - (t3 - t2)) / 1000)
    offs.append((((t2 - t1) + (t3 - t4)) / 2) / 1000)
    time.sleep(0.25)
if not rtts:
    sys.exit("!! the Pi did not answer NTP")
refs = ".".join(str(x) for x in ref) if stratum and stratum > 1 else ref.decode(errors="replace")
print(f"== {len(rtts)}/8 replies, stratum {stratum}, reference {refs}")
print(f"   round trip  median {statistics.median(rtts):7.1f} us   min {min(rtts):7.1f} us")
print(f"   Pi - PC     median {statistics.median(offs):7.1f} us")
PY

#!/usr/bin/env bash
# pi_setup.sh -- one-time setup of a Raspberry Pi as the BERPS fleet's NTP server.
#
# Run ON THE PI, once, while it has internet (e.g. over its WiFi):
#     sudo ./pi_setup.sh             chrony, its config, the control port
#     sudo ./pi_setup.sh --quiet     the same, plus silence the Pi's own chatter on eth0
#     sudo ./pi_setup.sh --remove    undo everything this script installed
#
# The PC gets NO ssh, login or sudo rights. It controls the time server through
# one TCP port that understands exactly three words:
#     start    start chrony, reply once it follows the PC's clock
#     stop     stop chrony
#     status   whether it runs, what it follows, which boards query it
# Anything else is refused. The port listens only on the test-network address
# (10.100.1.250:5123) and the kernel drops every connection that does not come
# from the PC (10.100.1.100). There is no long-running daemon: systemd holds
# the port and runs the handler once per connection, sandboxed so that it
# cannot see /home or /root and finds /usr, /boot and /etc read-only.
#
# Files it writes (all removed again by --remove):
#   /etc/chrony/chrony.conf                     original kept as chrony.conf.orig-berps
#   /usr/local/sbin/berps-timectl               the request handler, ~50 lines: read it
#   /etc/systemd/system/berps-timectl.socket    the port
#   /etc/systemd/system/berps-timectl@.service  one sandboxed handler run per connection
#   /etc/sysctl.d/90-berps-quiet.conf           only with --quiet
set -euo pipefail

PI_IP=10.100.1.250
PC_IP=10.100.1.100
NET=10.100.1.0/24
PORT=5123
ETH=eth0

HANDLER=/usr/local/sbin/berps-timectl
SOCKET_UNIT=/etc/systemd/system/berps-timectl.socket
SERVICE_UNIT=/etc/systemd/system/berps-timectl@.service
QUIET_CONF=/etc/sysctl.d/90-berps-quiet.conf
CONF=/etc/chrony/chrony.conf

say() { echo "== $*"; }

if [ "$(id -u)" -ne 0 ]; then
  echo "run it as: sudo ./pi_setup.sh" >&2
  exit 1
fi

if [ "${1:-}" = "--remove" ]; then
  systemctl disable --now berps-timectl.socket 2>/dev/null || true
  rm -f "$SOCKET_UNIT" "$SERVICE_UNIT" "$HANDLER"
  systemctl daemon-reload
  systemctl stop chrony 2>/dev/null || true
  if [ -f "$CONF.orig-berps" ]; then
    mv "$CONF.orig-berps" "$CONF"
  fi
  if [ -f "$QUIET_CONF" ]; then
    rm -f "$QUIET_CONF"
    sysctl -q -w "net.ipv6.conf.$ETH.disable_ipv6=0" || true
    systemctl enable --now avahi-daemon.socket avahi-daemon.service 2>/dev/null || true
  fi
  say "removed; chrony itself stays installed (sudo apt remove chrony to drop it)"
  exit 0
fi

QUIET=0
if [ "${1:-}" = "--quiet" ]; then
  QUIET=1
fi

# ---- 1. chrony ---------------------------------------------------------------
if ! command -v chronyd >/dev/null; then
  say "installing chrony (needs internet)"
  apt-get update
  apt-get install -y chrony
fi
systemctl disable --now systemd-timesyncd 2>/dev/null || true

if [ ! -f "$CONF.orig-berps" ]; then
  cp "$CONF" "$CONF.orig-berps"
fi
cat > "$CONF" <<CONFEOF
# BERPS timekeeper, written by pi_setup.sh. Serves the fleet on $NET.
# Follows the PC's chrony so board time and the sink's timestamps share one
# time base; if the PC is unreachable the Pi serves its own clock at stratum 9.
# No pool and no DHCP-supplied servers: the test network has no internet.
#
# maxdelay and maxslewrate (2026-09-21): the request to the PC leaves the switch
# through the PC's port, the port the fleet saturates. With a queue standing
# there the request is late, the measured offset is wrong by half that delay, and
# chrony's default (correct within milliseconds) made the Pi jump by 1 to 5 ms;
# all eleven boards followed each jump and their slots overlapped until they had
# re-synced (61 packets lost in one five-minute run). A queued request has a long
# round trip, so such samples are now REJECTED: clean round trips on this LAN are
# about 0.27 ms, anything above 0.5 ms is dropped and the Pi coasts on its
# learned rate. What is accepted is corrected at 20 ppm at most, so the fleet
# sees a rate change it can follow, never a step.
server $PC_IP iburst minpoll 6 maxpoll 10 maxdelay 0.0005
maxslewrate 20
local stratum 9
allow $NET
makestep 1 3
driftfile /var/lib/chrony/chrony.drift
logdir /var/log/chrony
log tracking measurements statistics
CONFEOF
systemctl disable chrony 2>/dev/null || true
systemctl stop chrony
say "chrony configured, stopped, not started at boot (the PC starts it through the port)"

# ---- 2. the request handler ---------------------------------------------------
cat > "$HANDLER" <<'HANDLEREOF'
#!/bin/bash
# berps-timectl: one request per connection from the BERPS PC, run by systemd
# (berps-timectl@.service) with the connection on stdin/stdout. Reads one word,
# acts on chrony, replies, exits. It never runs a command built from its input.
set -u
PC_IP=10.100.1.100
PC_REF_ID=0A640164      # chrony's Reference ID for 10.100.1.100

if [ "${REMOTE_ADDR:-}" != "$PC_IP" ]; then
  echo "ERR not allowed from ${REMOTE_ADDR:-unknown}"
  exit 1
fi
if ! IFS= read -r -t 5 req; then
  echo "ERR no request"
  exit 1
fi
req=${req%$'\r'}

follows_pc() {
  chronyc -n tracking 2>/dev/null | grep -q "^Reference ID *: $PC_REF_ID"
}
summary() {
  chronyc -n tracking 2>&1 | grep -E '^(Reference ID|Stratum|System time|Last offset|Leap status)'
}

case "$req" in
  start)
    if ! systemctl start chrony; then
      echo "ERR chrony did not start"
      exit 1
    fi
    for _ in $(seq 1 40); do
      follows_pc && break
      sleep 1
    done
    summary
    if follows_pc; then
      echo "OK serving, following the PC"
    else
      echo "WARN serving from its own clock at stratum 9, not following the PC yet"
    fi
    ;;
  stop)
    if systemctl stop chrony; then
      echo "OK stopped"
    else
      echo "ERR stop failed"
    fi
    ;;
  status)
    echo "chronyd: $(systemctl is-active chrony)"
    if systemctl -q is-active chrony; then
      summary
      echo
      chronyc -n sources 2>&1
      echo
      echo "clients (boards that asked it):"
      chronyc -n clients 2>&1
    fi
    echo "OK"
    ;;
  *)
    echo "ERR unknown request; the port understands start, stop and status"
    exit 1
    ;;
esac
HANDLEREOF
chmod 0755 "$HANDLER"

# ---- 3. the port: systemd listens, one sandboxed handler run per connection ----
cat > "$SOCKET_UNIT" <<UNITEOF
[Unit]
Description=BERPS time-server control port (start, stop, status of chrony; nothing else)

[Socket]
ListenStream=$PI_IP:$PORT
FreeBind=yes
Accept=yes
MaxConnections=2
IPAddressDeny=any
IPAddressAllow=$PC_IP

[Install]
WantedBy=sockets.target
UNITEOF

cat > "$SERVICE_UNIT" <<UNITEOF
[Unit]
Description=BERPS time-server control request
CollectMode=inactive-or-failed

[Service]
ExecStart=$HANDLER
StandardInput=socket
StandardOutput=socket
StandardError=journal
RuntimeMaxSec=60
# sandbox: start, stop and query chrony, and nothing else on this machine
ProtectHome=yes
ProtectSystem=full
PrivateTmp=yes
PrivateDevices=yes
NoNewPrivileges=yes
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
RestrictAddressFamilies=AF_UNIX AF_INET AF_INET6
IPAddressDeny=any
IPAddressAllow=localhost $PC_IP
UNITEOF

systemctl daemon-reload
systemctl enable --now berps-timectl.socket
say "control port $PI_IP:$PORT is up (accepts only $PC_IP)"

# ---- 4. optional: keep the Pi quiet on the test switch -------------------------
if [ "$QUIET" = 1 ]; then
  systemctl disable --now avahi-daemon.service avahi-daemon.socket 2>/dev/null || true
  echo "net.ipv6.conf.$ETH.disable_ipv6 = 1" > "$QUIET_CONF"
  sysctl -q -p "$QUIET_CONF"
  say "quiet: avahi off, IPv6 off on $ETH"
fi

say "$ETH now:"
ip -4 -br addr show "$ETH" 2>/dev/null || true
say "done. $ETH must show $PI_IP/24, set statically: the test network has no DHCP server."

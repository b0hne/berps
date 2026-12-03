#!/usr/bin/env bash
# reset.sh — reboot a BERPS board (or all of them) over ST-LINK, by IP octet.
#
# A software reset through the debug probe: no reflash, and it works even when
# the board's network stack has crashed, since the IP-octet -> ST-LINK-serial
# mapping is resolved over SWD (via readout.sh) rather than over the network.
# Made for bug-hunting the boot/link fault: reboot a single node on demand and
# watch it come up, without power-cycling the whole fleet.
#
# Usage:
#   ./reset.sh          reset every connected board (staggered)
#   ./reset.sh 103      reset only 10.100.1.103
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
PLUGINS=${PLUGINS:-$(ls -d "$HOME"/st/stm32cubeide_*/plugins /opt/st/stm32cubeide_*/plugins 2>/dev/null | sort -V | tail -1)}
[ -n "$PLUGINS" ] || { echo "!! no STM32CubeIDE install found — set PLUGINS=<cubeide>/plugins" >&2; exit 1; }
CP=$(ls -d "$PLUGINS"/com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.*/tools/bin/STM32_Programmer_CLI 2>/dev/null | sort | tail -1)
if [ -z "$CP" ]; then echo "!! STM32_Programmer_CLI not found under $PLUGINS" >&2; exit 1; fi

ARG=${1:-}

# The identity map (serial + .IP) comes straight from readout.sh, so this
# script has no board table of its own to keep in sync.
MAP=$("$HERE/readout.sh")
# data rows look like: <serial> <uid word x3> <key> .<octet> <pri>.
# Find the ".<octet>" field wherever it sits (no other field starts with a dot)
# so column changes in readout.sh can't silently break the mapping.
MAPROWS=$(echo "$MAP" | awk '{for(i=1;i<=NF;i++) if($i ~ /^\.[0-9]+$/){print $1, $i}}')
if [ -z "$MAPROWS" ]; then
  echo "!! no probes resolved; readout.sh said:" >&2
  echo "$MAP" | tail -3 >&2
  exit 1
fi

reset_one() {
  local sn=$1 ip=$2
  printf -- "-- reset %-7s (%s) ... " "$ip" "$sn"
  if "$CP" -c port=SWD sn="$sn" mode=Hotplug -rst > "/tmp/reset_${sn}.log" 2>&1 \
     && grep -q "Software reset is performed" "/tmp/reset_${sn}.log"; then
    echo "OK"
  else
    echo "FAILED (see /tmp/reset_${sn}.log)"
    return 1
  fi
}

if [ -n "$ARG" ]; then
  want=".$ARG"
  sn=$(echo "$MAPROWS" | awk -v w="$want" '$2==w {print $1; exit}')
  if [ -z "$sn" ]; then
    echo "!! no board with IP $want among connected probes:" >&2
    echo "$MAPROWS" | awk '{printf "   %s  %s\n", $2, $1}' >&2
    exit 1
  fi
  reset_one "$sn" "$want"
else
  echo "== resetting all $(echo "$MAPROWS" | wc -l) connected board(s) =="
  rc=0
  # highest octet first is arbitrary but deterministic; the per-board connect
  # time staggers the reboots, which the chaos run wants anyway.
  while read -r sn ip; do
    reset_one "$sn" "$ip" || rc=1
  done <<< "$(echo "$MAPROWS" | sort -k2)"
  exit $rc
fi

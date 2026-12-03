#!/usr/bin/env bash
# toggle-chrony.sh — stop chrony if it is running, start it if it is stopped.
# Prints the resulting state so you can A/B a network-slowness suspicion.
set -euo pipefail

if systemctl is-active --quiet chrony; then
    echo "chrony active -> stopping"
    sudo systemctl stop chrony
else
    echo "chrony inactive -> starting"
    sudo systemctl start chrony
fi

sleep 1
echo "--- state now ---"
echo "service: $(systemctl is-active chrony)"
chronyc tracking 2>/dev/null | grep -E 'Reference ID|Stratum|System time' \
    || echo "(chronyc unreachable — daemon is down)"

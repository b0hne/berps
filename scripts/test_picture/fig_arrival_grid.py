#!/usr/bin/env python3
"""Expected-vs-actual arrival figure from a per-packet timestamp log.

Two panels from a recording's pkt_ts.bin (written by the sink when
PKT_LOG=1): a close-up of one slot's expected tick comb against the kernel
RX timestamps, and the deviation distribution over a 10-minute window.
"Expected" is the 123.05 us comb anchored at each slot's first arrival, so
constant transit cancels and the figure measures pacing fidelity through
the switch. Slot bursts are segmented at inter-arrival gaps > 500 us;
bursts shorter than 20 packets are skipped (join/partial slots).

Usage:
    python3 scripts/test_picture/fig_arrival_grid.py <recording-dir> [out.png]
"""
import os
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(__file__))
import fig_style  # noqa: E402

fig_style.setup()
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import berps_nodes as bn  # noqa: E402

PITCH_US = 123.05
REC = struct.Struct("<IIQQ")
SKIP_RECORDS = 24_000_000  # start the window mid-run
READ_RECORDS = 4_800_000   # ~10 min at full FIXED-100 rate
CLOSEUP_KEY = 0x524D80A4   # pri 0


def main(rec_dir, out_path):
    """Render the two-panel arrival figure for one recording."""
    per = defaultdict(list)
    with open(os.path.join(rec_dir, "pkt_ts.bin"), "rb") as f:
        f.seek(REC.size * SKIP_RECORDS)
        data = f.read(REC.size * READ_RECORDS)
    for key, _seq, _tx, rxns in REC.iter_unpack(data):
        per[key].append(rxns / 1000.0)

    devs = []
    close_up = None
    for key, rx in per.items():
        rx = np.array(rx)
        starts = np.where(np.diff(rx) > 500)[0] + 1
        idx = np.concatenate(([0], starts, [len(rx)]))
        for a, b in zip(idx, idx[1:]):
            n = b - a
            if n < 20:
                continue
            slot = rx[a:b]
            devs.append(slot - (slot[0] + PITCH_US * np.arange(n)))
            if close_up is None and n == 24 and key == CLOSEUP_KEY:
                close_up = slot - slot[0]
    devs = np.concatenate(devs)
    frac_late = np.mean(devs > 60) * 100

    fig, (ax1, ax2) = plt.subplots(
        1, 2, figsize=(10, 3.6), gridspec_kw={"width_ratios": [1.2, 1]})
    c0 = bn.color_for_pri(0)
    ax1.vlines(PITCH_US * np.arange(24), 0.55, 1.0, colors="#b0afac", lw=1,
               label="expected (grid ticks)")
    ax1.vlines(close_up, 0.0, 0.45, colors=c0, lw=1.6, label="actual arrival")
    ax1.set_yticks([])
    ax1.set_xlabel("time within slot (µs)")
    ax1.set_title("one pri-0 slot: expected comb vs kernel RX", fontsize=10)
    ax1.legend(loc="upper right", fontsize=8, frameon=False)
    ax1.set_xlim(-60, 24 * PITCH_US + 60)

    ax2.hist(devs, bins=200, range=(-35, 135), color=c0, edgecolor="none")
    ax2.set_yscale("log")
    ax2.set_xlabel("arrival deviation from expected (µs)")
    ax2.set_ylabel("packets (log)")
    ax2.axvline(0, color="#b0afac", lw=1)
    ax2.axvline(PITCH_US, color="#b0afac", lw=1, ls="--")
    ax2.annotate(f"one tick late\n({frac_late:.1f} % of packets)",
                 xy=(PITCH_US, 2e3), xytext=(58, 2e4), fontsize=8,
                 color="#57565b",
                 arrowprops=dict(arrowstyle="-", color="#b0afac", lw=0.8))
    ax2.set_title(f"deviation, {len(devs)/1e6:.1f}M packets (10 min window)",
                  fontsize=10)
    fig.tight_layout()
    fig.savefig(out_path, dpi=160)
    print(f"saved {out_path}  median={np.median(devs):+.2f}  "
          f"p99={np.percentile(devs, 99):+.1f}  late>{60}us={frac_late:.2f}%")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    out = (sys.argv[2] if len(sys.argv) > 2
           else "thesis/figures/fig_arrival_expected_vs_actual.png")
    main(sys.argv[1], out)

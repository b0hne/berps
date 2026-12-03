#!/usr/bin/env python3
"""Figure: the guard curve at link saturation (registry row oss-guard,
e144-e148, five 2 h stages, 2026-08-05).

Left: aggregate delivered throughput vs the inter-slot guard, annotated
with each stage's fleet packet loss. Producing this figure on 2026-08-14
FALSIFIED the recorded 08-05 claim of zero loss at all five geometries:
the recordings show a clean dose-response, 0.0000 % at guard 500 rising
monotonically to 0.28 % at guard 0, spread evenly through each 2 h run
(not a startup artifact -- verified per quarter). The corrected finding:
the switch absorbs almost all overlap as queueing, and the guard's loss
protection is real but small -- removing it entirely buys 3.74 Mbit/s at
0.28 % loss. Right: worst graze past the announced width, same stages.

One measure per axis; the shared x is the guard geometry.
"""
import sys
import os
import re
import glob

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style as st

STAGES = [  # guard_us -> recording glob
    (500, "thesis/recordings/*e144*"),
    (250, "thesis/recordings/*e145*"),
    (125, "thesis/recordings/*e146*"),
    (75,  "thesis/recordings/*e147*"),
    (0,   "thesis/recordings/*e148*"),
]


def stage_stats(pattern):
    d = sorted(glob.glob(pattern))[-1]
    sink = st.load_sink_ts(os.path.join(d, "sink_ts.csv"))
    span = max(x["t"][-1] for x in sink.values())
    total_bits = sum((x["cum_pkts"][-1]) * 1472 * 8 for x in sink.values())
    # payload bytes at the sink; wire adds framing, but the comparison is
    # internally consistent across stages
    mbps = total_bits / span / 1e6
    lost = sum(x["cum_lost"][-1] for x in sink.values())
    pkts = sum(x["cum_pkts"][-1] for x in sink.values())
    bmax = 0
    with open(os.path.join(d, "status.log")) as f:
        for line in f:
            m = re.search(r"bmax=(\d+)", line)
            if m:
                bmax = max(bmax, int(m.group(1)))
    return mbps, lost, pkts, bmax


def main():
    st.setup()
    import matplotlib.pyplot as plt

    guards, mbps, grazes, losses = [], [], [], []
    for g, pat in STAGES:
        m, lost, pkts, bmax = stage_stats(pat)
        guards.append(g)
        mbps.append(m)
        grazes.append(bmax / 1000.0)
        losses.append(100.0 * lost / (lost + pkts) if (lost + pkts) else 0.0)

    fig, (a, b) = plt.subplots(1, 2, figsize=(6.6, 2.8))

    a.plot(guards, mbps, "o-", color=st.CAT[0], markersize=5)
    for g, m, l in zip(guards, mbps, losses):
        a.annotate(f"{l:.4f} %", xy=(g, m), xytext=(0, -14),
                   textcoords="offset points", ha="center",
                   fontsize=6.5, color=st.TEXT2)
    a.set_xlabel("inter-slot guard (µs)")
    a.set_ylabel("fleet delivered (Mbit/s)")
    a.set_title("throughput, with per-stage loss", loc="left", fontsize=9)
    a.invert_xaxis()

    b.plot(guards, grazes, "o-", color=st.CAT[1], markersize=5)
    b.set_xlabel("inter-slot guard (µs)")
    b.set_ylabel("worst graze past width (ms)")
    b.set_title("schedule tidiness", loc="left", fontsize=9)
    b.invert_xaxis()

    fig.suptitle("e144–e148: shrinking the guard to zero — loss rises "
                 "0.0000 → 0.28 %, throughput gains 3.74 Mbit/s",
                 fontsize=9, y=1.04)
    st.save(fig, "guard_curve_e144_e148")


if __name__ == "__main__":
    main()

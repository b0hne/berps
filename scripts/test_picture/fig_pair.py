#!/usr/bin/env python3
"""Figure: the headline pair -- coordinated vs uncoordinated at one 100 Mbit
bottleneck (registry rows oss-pair, e160/e161, 2026-08-05).

Two panels: delivered throughput per node over time, seven nodes sharing one
bottleneck under the identical ramping load. Coordinated (top): a strict
priority cascade -- as offered load grows past the wire, the lowest
priorities are shed first, one at a time, and pri 0 rides to the per-node
ceiling untouched; 0.00 % loss on every node (shed traffic is never sent, so
the sink counts no loss). Uncoordinated (bottom, clock server down):
contention decides, every node collapses to a near-equal share, and the
per-node loss range across the fleet is printed in the title -- everyone
loses, indiscriminately.

5 s rolling mean over 1 s bins; the visible waves are the load pattern, not
noise.
"""
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style as st

CO = "thesis/recordings/2026-08-05_181418_ramp_e160_120min_100mbit-coordinated"
UN = "thesis/recordings/2026-08-05_201517_chaos_e161_135min_reunify"
UNCOORD_S = 7200  # e161's first 120 min; the tail is reunification


def panel(ax, sink, tmax):
    losses = []
    for uid in sorted(sink, key=lambda u: st.PRI_BY_UID[u]):
        p = st.PRI_BY_UID[uid]
        d = sink[uid]
        n = sum(1 for t in d["t"] if t <= tmax)
        ax.plot([t / 60 for t in d["t"][:n]],
                st.rolling(d["mbps"][:n], 5),
                color=st.color_for_pri(p), label=f"pri {p}")
        lost, pkts = d["cum_lost"][-1], d["cum_pkts"][-1]
        losses.append(100.0 * lost / (lost + pkts) if (lost + pkts) else 0.0)
    ax.set_xlim(0, tmax / 60)
    ax.set_ylabel("delivered (Mbit/s)")
    return losses


def main():
    st.setup()
    import matplotlib.pyplot as plt
    fig, (a, b) = plt.subplots(2, 1, figsize=(6.6, 4.6), sharex=True)

    lc = panel(a, st.load_sink_ts(f"{CO}/sink_ts.csv"), 7200)
    a.set_title(f"coordinated (BERPS), e160 — loss "
                f"{max(lc):.2f} % on every node", loc="left")

    lu = panel(b, st.load_sink_ts(f"{UN}/sink_ts.csv"), UNCOORD_S)
    b.set_title(f"uncoordinated (no clock server), e161 — loss "
                f"{min(lu):.0f}–{max(lu):.0f} % on every node", loc="left")

    b.set_xlabel("time (min)")
    a.legend(ncol=7, loc="upper center", bbox_to_anchor=(0.5, 1.36),
             fontsize=7, columnspacing=1.0, handlelength=1.2)
    st.save(fig, "pair_coordinated_vs_uncoordinated")


if __name__ == "__main__":
    main()

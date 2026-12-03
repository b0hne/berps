#!/usr/bin/env python3
"""Figure: graceful degradation as a function -- the breathe fold (e244,
the RC-stamp run: 11 nodes, 2 h of 60 s breathing periods, 2026-08-14).

Every 1 s throughput bin is folded onto its phase within the fleet-wide 60 s
breathing wave (the phase is shared: the wave is computed from the same
corrected clock on every node) and averaged over the ~120 periods. What
emerges is the scheduler's steady-state response to periodic overload:

  - offered load (dashed) crosses the wire's capacity around the peak;
  - the cameras (pri 0-2) ride through the whole wave untouched;
  - the shed lands on the LOWEST priorities (7-10): strict priority cuts
    from the bottom, and at this demand the cut never climbs past them --
    even the greedy pri-6 tail rides through untouched;
  - degradation is a deterministic function of demand, not an accident of
    timing: the dip's edges sit where offered crosses the wire.

Sources: sink_ts.csv (1 s bins); the offered curve is the BREATHE-11 load
table {60,47,38,6,3,2,55,4,3,2,1} pkts/cycle with a +/-12 pkt triangle on
pri 0-2, at 1538 wire bytes per packet and a 33 ms cycle.
"""
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style as st

REC = "thesis/recordings/2026-08-14_080916_ramp_e244_120min_breathe11-rc4"
TABLE = [60, 47, 38, 6, 3, 2, 55, 4, 3, 2, 1]
AMP = 12
WIRE_B = 1538
CYCLE_S = 0.033


def offered_total(phase_s):
    """Fleet offered load in Mbit/s at a phase of the 60 s triangle."""
    half = 30.0
    if phase_s < half:
        delta = int(2 * AMP * phase_s / half) - AMP
    else:
        delta = AMP - int(2 * AMP * (phase_s - half) / half)
    pkts = sum(TABLE) + 3 * delta  # the triangle rides on pri 0-2 only
    return pkts * WIRE_B * 8 / CYCLE_S / 1e6


def main():
    st.setup()
    import matplotlib.pyplot as plt

    sink = st.load_sink_ts(f"{REC}/sink_ts.csv")
    # per-node phase fold; phase from the sink's unix stamp (same chrony
    # discipline as the fleet's corrected clock)
    with open(f"{REC}/sink_ts.csv") as f:
        import csv
        unix0 = {}
        for r in csv.DictReader(f):
            unix0.setdefault(float(r["t_s"]),
                             int(r["t_unix_us"]))
    fold = {}   # uid -> [sum per phase-second], counts
    for uid, d in sink.items():
        acc = [0.0] * 60
        cnt = [0] * 60
        for t, m in zip(d["t"], d["mbps"]):
            u = unix0.get(t)
            if u is None:
                continue
            ph = int((u / 1e6) % 60)
            acc[ph] += m
            cnt[ph] += 1
        fold[uid] = [a / c if c else 0.0 for a, c in zip(acc, cnt)]

    def summed(pris):
        out = [0.0] * 60
        for uid, ys in fold.items():
            if st.PRI_BY_UID[uid] in pris:
                out = [a + b for a, b in zip(out, ys)]
        return out

    xs = list(range(60))
    fig, ax = plt.subplots(figsize=(6.6, 3.6))

    ax.plot(xs, [offered_total(x) for x in xs], ls="--", lw=1.2,
            color=st.TEXT2, label="offered (fleet total)")
    ax.plot(xs, summed(range(11)), color=st.TEXT, lw=1.8,
            label="delivered (fleet total)")
    for p in (0, 1, 2):
        ax.plot(xs, summed({p}), color=st.color_for_pri(p),
                label=f"pri {p} (camera)")
    ax.plot(xs, summed({6}), color=st.color_for_pri(6),
            label="pri 6 (greedy tail)")
    ax.plot(xs, summed({3, 4, 5}), color=st.GRAYS[2], label="pri 3–5")
    shed = summed({7, 8, 9, 10})
    ax.plot(xs, shed, color=st.GRAYS[0], lw=2.0, label="pri 7–10 (shed)")
    lo = min(range(60), key=lambda i: shed[i])
    ax.annotate("pri 7–10 denied while\noffered exceeds the wire",
                xy=(lo, shed[lo]), xytext=(lo + 9, 12), fontsize=7,
                color=st.TEXT2,
                arrowprops=dict(arrowstyle="->", color=st.TEXT2, lw=0.8))

    ax.set_xlim(0, 59)
    ax.set_ylim(bottom=0)
    ax.set_xlabel("phase within the 60 s breathing period (s)")
    ax.set_ylabel("throughput (Mbit/s)")
    ax.set_title("e244: 120 breathing periods folded — the lowest priorities are\n"
                 "shed exactly while offered load exceeds the wire", loc="left",
                 fontsize=9)
    ax.legend(ncol=2, fontsize=7, loc="center left")
    st.save(fig, "breathe_fold_e244")


if __name__ == "__main__":
    main()

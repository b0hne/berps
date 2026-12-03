#!/usr/bin/env python3
"""Cross-board cycle-boundary band across all eleven boards, from the t-series.

The seven-board predecessor (divergence_e31_collapse.png, July, analyzer A
alone) had two limits this figure removes.

FLEET MEDIAN, NOT A REFERENCE BOARD. Plotting every board against one chosen
board makes that board the yardstick, so when IT slips the whole picture
plunges. That is exactly what the two dips in the e31 figure are: at 132 s and
165 s the reference board runs 68 and 103 us late while the other six hold a
67 and 76 us spread against a 65 us baseline, i.e. the band never widened, the
ruler moved. Referencing each cycle to the fleet's own median makes a single
board's excursion look like one board's excursion.

ELEVEN BOARDS, VIA THE TWIN. The fleet needs two analyzers: A carries pri 0-6,
B carries pri 7-10. Their sample clocks are independent -- measured 2.8 ppm
apart on t163, which accumulates 20 ms over a two-hour run against a band of
about 70 us -- so the captures cannot simply be overlaid. B's D4 is wired to
pri 0 in parallel with A's D0: the same physical signal on both instruments.
Fitting B's timebase to A's on that one channel calibrates the pair. A single
fit over the whole run leaves 39 us, which would be half the signal; fitting
in windows tracks the nonlinearity and leaves 0.4 us sd, 1.2 us worst case,
three orders of magnitude below what is being measured. Hence --fit-window.

The residual is reported on every run, because it is the instrument floor and
a figure that does not state its own noise is not worth much.

Usage:
    python3 scripts/test_picture/fig_boundary_band.py <run-dir> [<run-dir> ...]
    python3 scripts/test_picture/fig_boundary_band.py --tag t163 --tag t166
"""
import argparse
import bisect
import glob
import os
import statistics as st
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", ".."))
import fig_style  # noqa: E402
from fig_style import plt, save, color_for_pri  # noqa: E402

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                ".."))
from analize_vcd import parse_vcd, active_channels  # noqa: E402

REC = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "..", "..", "thesis", "recordings")
CYCLE_US = 33000.0

# Which priority each channel carries. Keyed by how many cycle channels the
# capture has rather than by file name, so a re-plugged analyzer (the conn ids
# in la_channels.json change on re-plug) cannot silently mislabel a board.
MAP_7 = {"D0": 0, "D1": 1, "D2": 2, "D3": 3, "D4": 4, "D5": 5, "D6": 6}
MAP_5 = {"D0": 7, "D1": 8, "D2": 9, "D3": 10}   # D4 is the pri-0 twin
TWIN = "D4"


def cycle_channels(path):
    """Parse one VCD and keep only the channels carrying a per-cycle edge.

    @param path: VCD file written by the sigrok capture.
    @return: dict channel name -> sorted list of edge times in microseconds.
    """
    _, edges = parse_vcd(path)
    return active_channels(edges, CYCLE_US, 200)


def index_offset(a, b, probe=200):
    """Edge-index shift that lines two recordings of the same signal up.

    The two analyzers arm a few milliseconds apart, so one may miss the first
    edge or catch an extra one. Trying a handful of integer shifts and keeping
    the steadiest difference is enough; a wrong shift is a whole cycle out and
    stands out immediately.

    @param a: edge times from analyzer A, microseconds.
    @param b: edge times from analyzer B, microseconds.
    @param probe: how many leading edges to score.
    @return: integer k such that a[i + k] pairs with b[i].
    """
    best = None
    for k in range(-5, 6):
        d = [a[i + k] - b[i] for i in range(probe)
             if 0 <= i + k < len(a) and i < len(b)]
        if len(d) < 2:
            continue
        sd = st.pstdev(d)
        if best is None or sd < best[1]:
            best = (k, sd)
    return best[0] if best else 0


def fit_b_to_a(a_twin, b_twin, window_s):
    """Piecewise-linear map from analyzer B's timebase onto analyzer A's.

    Both arguments are the SAME physical signal seen by the two instruments,
    so their difference is pure instrument skew: real jitter of the probed
    board appears identically in both and cancels. A least-squares line per
    window follows the slow clock wander; the segments are returned in order
    so a lookup is a bisect.

    @param a_twin: pri-0 edges as analyzer A saw them, microseconds.
    @param b_twin: the same edges as analyzer B saw them, microseconds.
    @param window_s: seconds of capture per fit segment.
    @return: (segments, residuals) where each segment is
             (t_start_us, t_end_us, intercept_us, slope) applied to B times,
             and residuals are the per-sample fit errors in microseconds.
    """
    k = index_offset(a_twin, b_twin)
    n = min(len(a_twin) - max(k, 0), len(b_twin))
    xs = [b_twin[i] for i in range(n)]
    ys = [a_twin[i + k] - b_twin[i] for i in range(n)]

    segs, res = [], []
    i, win_us = 0, window_s * 1e6
    while i < n:
        j = i
        while j < n and xs[j] - xs[i] < win_us:
            j += 1
        sx, sy = xs[i:j], ys[i:j]
        if len(sx) > 2:
            mx, my = st.mean(sx), st.mean(sy)
            den = sum((x - mx) ** 2 for x in sx)
            sl = (sum((x - mx) * (y - my) for x, y in zip(sx, sy)) / den
                  if den else 0.0)
            segs.append((sx[0], sx[-1], my - sl * mx, sl))
            res += [y - (my + sl * (x - mx)) for x, y in zip(sx, sy)]
        i = j
    return segs, res


def apply_fit(segs, t):
    """Map one analyzer-B timestamp onto analyzer A's timebase.

    @param segs: segments from fit_b_to_a.
    @param t: timestamp in microseconds on B's clock.
    @return: the same instant in microseconds on A's clock.
    """
    i = bisect.bisect_right([s[0] for s in segs], t) - 1
    i = min(max(i, 0), len(segs) - 1)
    _, _, c, sl = segs[i]
    return t + c + sl * t


def nearest(sorted_edges, x):
    """Edge closest to x, by binary search (same rule as analize_vcd)."""
    i = bisect.bisect_left(sorted_edges, x)
    c = []
    if i < len(sorted_edges):
        c.append(sorted_edges[i])
    if i > 0:
        c.append(sorted_edges[i - 1])
    return min(c, key=lambda e: abs(e - x))


def merged_band(run_dir, window_s):
    """Per-cycle deviation of every board from the fleet median.

    @param run_dir: recording directory holding la_A.vcd and la_B.vcd.
    @param window_s: fit window for the twin calibration, seconds.
    @return: (times_s, {pri: [deviation_us]}, [spread_us], residuals_us)
    """
    caps = []
    for f in ("la_A", "la_B"):
        p = os.path.join(run_dir, f + ".vcd")
        if not os.path.exists(p):
            raise SystemExit(f"missing {p}")
        caps.append(cycle_channels(p))

    seven = [c for c in caps if len(c) == 7]
    five = [c for c in caps if len(c) == 5]
    if not seven or not five:
        raise SystemExit("expected one 7-channel and one 5-channel capture; "
                         f"got {[len(c) for c in caps]}")
    A, B = seven[0], five[0]

    segs, res = fit_b_to_a(A["D0"], B[TWIN], window_s)

    board = {pri: A[ch] for ch, pri in MAP_7.items() if ch in A}
    for ch, pri in MAP_5.items():
        if ch in B:
            board[pri] = [apply_fit(segs, t) for t in B[ch]]

    pris = sorted(board)
    ref = board[0]
    half = CYCLE_US / 2.0
    times, dev, spread = [], {p: [] for p in pris}, []
    for tr in ref:
        row = {}
        for p in pris:
            e = nearest(board[p], tr)
            if abs(e - tr) >= half:
                row = None
                break
            row[p] = e - tr
        if row is None:
            continue
        mid = st.median(row.values())
        times.append(tr / 1e6)
        for p in pris:
            dev[p].append(row[p] - mid)
        spread.append(max(row.values()) - min(row.values()))
    return times, dev, spread, res


def plot(run_dir, tag, window_s, stride, ylim_ms):
    """Render one run's band and print the numbers the caption needs."""
    times, dev, spread, res = merged_band(run_dir, window_s)
    n = len(spread)
    srt = sorted(spread)
    pct = lambda q: srt[min(n - 1, int(n * q))]  # noqa: E731
    print(f"{tag}: {n:,} cycles, {len(dev)} boards")
    print(f"   instrument floor (twin residual): sd {st.pstdev(res):.1f} us, "
          f"max {max(abs(r) for r in res):.1f} us")
    print(f"   band  median {st.median(spread):.0f}  p90 {pct(.9):.0f}  "
          f"p99 {pct(.99):.0f}  max {max(spread):.0f} us")

    fig, (ax1, ax2) = plt.subplots(
        2, 1, figsize=(9, 5.2), sharex=True,
        gridspec_kw={"height_ratios": [3, 1], "hspace": 0.08})
    for p in sorted(dev):
        ax1.plot(times[::stride], [v / 1000.0 for v in dev[p][::stride]],
                 lw=0.5, color=color_for_pri(p), label=f"pri {p}")
    ax1.axhline(0, color=fig_style.TEXT, lw=0.6)
    ax1.set_ylabel("offset from the fleet median (ms)")
    ax1.legend(ncol=6, fontsize=7, loc="lower left", framealpha=0.9)
    ax2.plot(times[::stride], [v / 1000.0 for v in spread[::stride]],
             lw=0.5, color="#c0392b")
    ax2.set_ylabel("band (ms)")
    ax2.set_xlabel("run time (s)")
    ax2.set_ylim(bottom=0)
    if ylim_ms:
        off = sum(1 for p in dev for v in dev[p] if abs(v) / 1000.0 > ylim_ms)
        big = sum(1 for v in spread if v / 1000.0 > 2 * ylim_ms)
        print(f"   clipped to +/-{ylim_ms} ms: {off:,} board-cycles off the "
              f"offset panel, {big:,} cycles off the band panel")
        ax1.set_ylim(-ylim_ms, ylim_ms)
        ax2.set_ylim(0, 2 * ylim_ms)
    for ax in (ax1, ax2):
        ax.grid(alpha=0.3)
    save(fig, f"fig_boundary_band_{tag}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dirs", nargs="*")
    ap.add_argument("--tag", action="append", default=[],
                    help="registry tag; the recording is looked up under "
                         "thesis/recordings/")
    ap.add_argument("--fit-window", type=float, default=120.0,
                    help="seconds per twin-calibration segment (120 measured "
                         "at 0.4 us sd; the whole run leaves 39 us)")
    ap.add_argument("--stride", type=int, default=20,
                    help="plot every Nth cycle; statistics always use all")
    ap.add_argument("--ylim-ms", type=float, default=None,
                    help="clip the offset axis to +/- this many ms so the "
                         "band stays readable next to reset excursions; the "
                         "excursions then run off the panel and the count is "
                         "printed. Statistics are never clipped.")
    a = ap.parse_args()

    runs = [(os.path.basename(d.rstrip("/")).split("_test_")[-1].split("_")[0], d)
            for d in a.run_dirs]
    for t in a.tag:
        hits = sorted(glob.glob(os.path.join(REC, f"*_test_{t}_*")))
        if not hits:
            raise SystemExit(f"no recording for tag {t}")
        runs.append((t, hits[-1]))
    if not runs:
        raise SystemExit("give a run directory or --tag")

    fig_style.setup()
    for tag, d in runs:
        plot(d, tag, a.fit_window, a.stride, a.ylim_ms)


if __name__ == "__main__":
    main()

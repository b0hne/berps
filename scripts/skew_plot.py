#!/usr/bin/env python3
"""Cross-board cycle-boundary skew from sigrok VCDs, as a time series or an ECDF.

Each digital channel is one board's cycle-boundary probe, so the spread of the
seven rising edges belonging to the same cycle is the fleet's instantaneous
alignment error. This is the same quantity skew_stats.txt reports as
"skew (max-min/cycle)"; the point here is to keep it resolved rather than
summarised, so two captures can be laid next to each other.

Three views, because the questions differ:

  timeseries  per-bin median and p90 against capture time. Answers "does the
              alignment hold for the whole run", which is what a guard or load
              comparison needs.
  ecdf        the distribution itself. Answers "how do two configurations
              compare across the whole range", since the interesting part of a
              pairwise comparison is the tail.
  depth       median and p99 against burst depth, one curve family per load
              regime. Answers "how many exchanges per sync are worth paying
              for", which needs a whole sweep rather than a pair, and which
              only separates the regimes when a loaded sweep is laid over a
              quiet one.

Cycles are indexed by round(t / cycle_us) against a common origin rather than by
position, so a channel that misses a pulse stays aligned with the others instead
of shifting every later cycle by one.

Usage:
  scripts/skew_plot.py timeseries --out fig.png LABEL=capture.vcd ...
  scripts/skew_plot.py ecdf       --out fig.png LABEL=dir ...
  scripts/skew_plot.py stats      LABEL=dir ...
  scripts/skew_plot.py depth      --out fig.png LABEL='dir-glob' ...

Depth mode takes one glob (or comma-separated globs) per label, expanding to the
whole sweep. Quote it, or the shell expands it into separate arguments:
  scripts/skew_plot.py depth --skip-s 120 --out fig.png \\
      quiet='thesis/recordings/*_quiet-depth*' \\
      breathe='thesis/recordings/*_breathe-depth*'
"""
import argparse
import glob
import os
import re
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")  # never try to open a display; this runs headless
import matplotlib.pyplot as plt  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analize_vcd import parse_vcd, active_channels  # noqa: E402

CYCLE_US = 33000.0


def resolve(spec):
    """Turn LABEL=path into (label, vcd_path), accepting a directory for path."""
    label, _, path = spec.partition("=")
    if not path:
        label, path = os.path.basename(spec.rstrip("/")), spec
    path = path.rstrip("/")
    if os.path.isdir(path):
        # A slot-probe capture puts slot occupancy on the same pin the boundary
        # pulse normally uses. Both transition once per cycle, so the parser
        # cannot tell them apart and would return a confident wrong answer.
        # Refuse rather than mislead.
        if os.path.isfile(os.path.join(path, "PROBE_SLOT_OCCUPANCY.txt")):
            raise SystemExit(
                f"{path} is a slot-occupancy capture: PB14 carries the send "
                f"interval, not the cycle boundary. Cross-board skew is not "
                f"defined for it. Use an overlap reader instead.")
        vcds = sorted(glob.glob(os.path.join(path, "*.vcd")), key=os.path.getsize)
        if not vcds:
            raise SystemExit(f"no .vcd in {path}")
        path = vcds[-1]
    return label, path


def depth_of(d):
    """Burst depth for one capture directory.

    depth.txt is written by run_depth_sweep.sh and is authoritative; the
    directory name is the fallback, because a capture copied out of a sweep
    keeps its name but not always its sidecar.
    """
    f = os.path.join(d, "depth.txt")
    if os.path.isfile(f):
        with open(f) as fh:
            for line in fh:
                key, _, val = line.strip().partition("=")
                if key == "sync_roundtrips":
                    return int(val)
    m = re.search(r"depth0*(\d+)", os.path.basename(d.rstrip("/")))
    if m:
        return int(m.group(1))
    raise SystemExit(f"cannot tell the burst depth of {d}: no depth.txt with "
                     f"sync_roundtrips=, and the name carries no depthNN")


def resolve_group(spec):
    """Turn LABEL=glob[,glob...] into (label, [directories]) ordered by depth."""
    label, _, pattern = spec.partition("=")
    if not pattern:
        raise SystemExit(f"depth mode needs LABEL=PATTERN, got {spec!r}")
    found = []
    for part in pattern.split(","):
        hits = [h for h in glob.glob(part) if os.path.isdir(h)]
        if not hits:
            raise SystemExit(f"{label}: nothing matched {part!r} "
                             f"(quote the glob so the shell leaves it alone)")
        found += hits
    return label, sorted(set(found), key=depth_of)


def trim(label, t, s, skip_s, until_s=0.0):
    """Keep the window [skip_s, until_s), re-basing time on what remains.

    until_s exists for captures that change regime partway through. A chaos run
    with a reunification tail holds two populations that differ by four orders
    of magnitude, and any statistic over the pair describes neither: the median
    lands wherever the phase boundary happens to fall. Cutting at the recorded
    transition (see chrony_start.txt) is the only way to report either.
    """
    if skip_s <= 0 and until_s <= 0:
        return t, s
    hi = until_s if until_s > 0 else float("inf")
    keep = [(ti - skip_s, si) for ti, si in zip(t, s) if skip_s <= ti < hi]
    if not keep:
        raise SystemExit(f"{label}: the window [{skip_s}, {until_s}) leaves nothing")
    where = f"outside [{skip_s:.0f}s, {until_s:.0f}s)" if until_s > 0 \
        else f"in the first {skip_s:.0f}s as acquisition ramp"
    print(f"  ({label}: dropped {len(t) - len(keep)} cycles {where})")
    return [k[0] for k in keep], [k[1] for k in keep]


def per_cycle_skew(vcd, cycle_us=CYCLE_US, artefact_us=0.0):
    """Return (t_s, skew_us) for every cycle in which all boards pulsed.

    A cycle is identified by its index round((t - origin) / cycle_us), so the
    series survives dropped pulses. Cycles seen by fewer than every active
    channel are skipped: a partial spread understates the true one.
    """
    _, edges = parse_vcd(vcd)
    chans = active_channels(edges, cycle_us, 200)
    if not chans:
        raise SystemExit(f"no cycle-boundary channels in {vcd}")
    origin = min(ev[0] for ev in chans.values())
    buckets = {}
    for ev in chans.values():
        for t in ev:
            buckets.setdefault(round((t - origin) / cycle_us), []).append(t)
    n = len(chans)
    # A spread of half a cycle or more is not a fleet event: it is the sigrok
    # sample hiccup documented in skew_stats.txt, where several channels jump
    # by a whole cycle together. Left in, a handful of these set the x-axis for
    # the entire distribution, so they are masked and counted instead.
    # Default 0.5 cycle. This is a sigrok-hiccup filter and it assumes the
    # fleet is coordinated: a synced fleet never spreads that far, so anything
    # beyond it is the capture, not the boards. On an UNCOORDINATED capture the
    # assumption inverts -- free-running boards drift through the whole cycle,
    # most cycles genuinely exceed half of one, and the default silently
    # truncates the distribution to its lower half. Pass --artefact-us 33000
    # (a full cycle, the geometric maximum) to keep every real cycle.
    artefact = artefact_us if artefact_us > 0 else 0.5 * cycle_us
    out_t, out_s, masked = [], [], 0
    for idx in sorted(buckets):
        got = buckets[idx]
        if len(got) != n:
            continue  # dropped pulse or merged cycle: not a fleet measurement
        skew = max(got) - min(got)
        if skew >= artefact:
            masked += 1
            continue
        out_t.append((min(got) - origin) / 1e6)
        out_s.append(skew)
    if masked:
        print(f"  ({os.path.basename(vcd)}: masked {masked} artefact cycle(s) "
              f"at >= {artefact:.0f} us)")
    return out_t, out_s


def pct(sorted_vals, q):
    """Percentile q (0..1) of an already-sorted sequence."""
    if not sorted_vals:
        return float("nan")
    return sorted_vals[min(len(sorted_vals) - 1, int(len(sorted_vals) * q))]


def summarise(label, t, s):
    """One line of headline statistics, and the tuple behind it."""
    ss = sorted(s)
    row = (len(s), st.median(ss), pct(ss, 0.90), pct(ss, 0.99), max(ss))
    print(f"{label:<28} cycles={row[0]:>7}  median={row[1]:>6.0f}  "
          f"p90={row[2]:>6.0f}  p99={row[3]:>6.0f}  max={row[4]:>7.0f} us")
    return row


def plot_timeseries(series, out, bin_s=60.0):
    """Median and p90 skew per time bin, one panel per capture, shared axes."""
    fig, axes = plt.subplots(len(series), 1, figsize=(9, 2.4 * len(series)),
                             sharex=True, sharey=True)
    if len(series) == 1:
        axes = [axes]
    for ax, (label, t, s) in zip(axes, series):
        bins = {}
        for ti, si in zip(t, s):
            bins.setdefault(int(ti // bin_s), []).append(si)
        xs = sorted(bins)
        # The capture stops mid-bin, so the last bin holds a fraction of the
        # cycles and its percentiles are noise. Drop any bin under half full.
        if len(xs) > 1 and len(bins[xs[-1]]) < 0.5 * len(bins[xs[len(xs) // 2]]):
            xs.pop()
        med = [st.median(bins[b]) for b in xs]
        p90 = [pct(sorted(bins[b]), 0.90) for b in xs]
        mins = [x * bin_s / 60.0 for x in xs]
        ax.fill_between(mins, med, p90, alpha=0.25, linewidth=0, color="C0")
        ax.plot(mins, p90, linewidth=0.8, color="C0", alpha=0.7, label="p90")
        ax.plot(mins, med, linewidth=1.2, color="C1", label="median")
        ax.set_ylabel("skew (µs)")
        ax.set_title(label, fontsize=9, loc="left")
        ax.grid(alpha=0.3)
    axes[0].legend(loc="upper right", fontsize=8)
    axes[-1].set_xlabel("capture time (min)")
    fig.tight_layout()
    fig.savefig(out, dpi=150)
    print(f"saved -> {out}")


def plot_ecdf(series, out):
    """Empirical CDF of per-cycle skew, all captures on one axis."""
    fig, ax = plt.subplots(figsize=(7, 4.2))
    hi = 0.0
    for label, _, s in series:
        ss = sorted(s)
        ys = [i / len(ss) for i in range(len(ss))]
        ax.plot(ss, ys, linewidth=1.4, label=label)
        hi = max(hi, pct(ss, 0.999))
    ax.set_xlim(0, hi * 1.05)  # the tail beyond p99.9 would flatten the body
    ax.set_xlabel("cross-board skew (µs)")
    ax.set_ylabel("fraction of cycles")
    ax.grid(alpha=0.3)
    ax.legend(loc="lower right", fontsize=9)
    fig.tight_layout()
    fig.savefig(out, dpi=150)
    print(f"saved -> {out}")


def plot_depth(groups, out):
    """Median and p99 skew against burst depth, one colour per load regime.

    The ordinate is logarithmic: a single exchange under load sits an order of
    magnitude above everything else, and on a linear axis it flattens the part
    of the figure that carries the argument.
    """
    fig, ax = plt.subplots(figsize=(7.5, 4.4))
    for i, (label, rows) in enumerate(groups):
        colour = f"C{i}"
        depths = [r[0] for r in rows]
        ax.plot(depths, [r[1] for r in rows], "o-", color=colour,
                linewidth=1.6, markersize=4, label=f"{label}, median")
        ax.plot(depths, [r[2] for r in rows], "s--", color=colour,
                linewidth=1.1, markersize=3.5, alpha=0.7, label=f"{label}, p99")
    ax.set_yscale("log")
    ax.set_xticks(sorted({r[0] for _, rows in groups for r in rows}))
    ax.set_xlabel("burst depth (exchanges per sync)")
    ax.set_ylabel("cross-board skew (µs)")
    ax.grid(alpha=0.3, which="both")
    ax.legend(fontsize=8)
    fig.tight_layout()
    fig.savefig(out, dpi=150)
    print(f"saved -> {out}")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["timeseries", "ecdf", "stats", "depth"])
    ap.add_argument("captures", nargs="+", metavar="LABEL=PATH")
    ap.add_argument("--out", default=None)
    ap.add_argument("--bin-s", type=float, default=60.0)
    ap.add_argument("--cycle-us", type=float, default=CYCLE_US)
    ap.add_argument("--artefact-us", type=float, default=0.0,
                    help="mask cycles whose spread reaches this (default half a "
                         "cycle). Raise it to a full cycle for uncoordinated "
                         "captures, where a large spread is the measurement "
                         "rather than a capture fault.")
    ap.add_argument("--until-s", type=float, default=0.0,
                    help="drop everything at or after this capture second. Use "
                         "it on runs that change regime partway through, such "
                         "as a chaos capture with a reunification tail: cut at "
                         "the offset in chrony_start.txt so the two phases are "
                         "reported separately rather than averaged.")
    ap.add_argument("--skip-s", type=float, default=0.0,
                    help="drop this many leading seconds. Use it on captures "
                         "that record the acquisition ramp (the depth sweep "
                         "does) so steady-state figures are not dragged by "
                         "convergence. 120 is the usual value.")
    a = ap.parse_args()

    if a.mode == "depth":
        groups = []
        for spec in a.captures:
            label, dirs = resolve_group(spec)
            rows = []
            for d in dirs:
                depth = depth_of(d)
                tag = f"{label} d{depth:02d}"
                _, vcd = resolve(d)
                t, s = per_cycle_skew(vcd, a.cycle_us, a.artefact_us)
                t, s = trim(tag, t, s, a.skip_s, a.until_s)
                _, med, _, p99, _ = summarise(tag, t, s)
                rows.append((depth, med, p99))
            groups.append((label, rows))
        plot_depth(groups, a.out or "skew_depth.png")
        return

    series = []
    for spec in a.captures:
        label, vcd = resolve(spec)
        t, s = per_cycle_skew(vcd, a.cycle_us, a.artefact_us)
        t, s = trim(label, t, s, a.skip_s, a.until_s)
        summarise(label, t, s)
        series.append((label, t, s))

    if a.mode == "timeseries":
        plot_timeseries(series, a.out or "skew_timeseries.png", a.bin_s)
    elif a.mode == "ecdf":
        plot_ecdf(series, a.out or "skew_ecdf.png")


if __name__ == "__main__":
    main()

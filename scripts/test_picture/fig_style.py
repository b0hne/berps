"""Shared style for every thesis figure (parked in scripts/test_picture/
until the evaluation chapter needs them; the recordings they read are the
debugging-era e-tags and will be redone on the t-series).

Node identity and colours live in berps_nodes.py (one table for the figures
and the live debugger); this module adds the print styling on top and forces
the headless Agg backend, so it must not be imported by GUI tools.

Figures are written for print first: light surface, PDF (vector) for LaTeX
plus a PNG preview at 200 dpi.
"""
import os
import csv
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

# node table + palette live one level up, in scripts/berps_nodes.py
sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from berps_nodes import PRI_BY_UID, CAT, GRAYS, color_for_pri  # noqa: E402,F401

TEXT = "#0b0b0b"
TEXT2 = "#52514e"
GRID = "#d9d8d5"
SURFACE = "#fcfcfb"


def setup():
    """House rcParams: recessive grid and axes, readable print sizes."""
    plt.rcParams.update({
        "figure.facecolor": SURFACE,
        "axes.facecolor": SURFACE,
        "savefig.facecolor": SURFACE,
        "axes.edgecolor": TEXT2,
        "axes.labelcolor": TEXT,
        "text.color": TEXT,
        "xtick.color": TEXT2,
        "ytick.color": TEXT2,
        "axes.grid": True,
        "grid.color": GRID,
        "grid.linewidth": 0.6,
        "axes.spines.top": False,
        "axes.spines.right": False,
        "font.size": 9,
        "axes.titlesize": 10,
        "legend.frameon": False,
        "lines.linewidth": 1.6,
    })


def save(fig, name):
    """Write PNG preview + vector PDF into thesis/figures/."""
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "..", "..", "thesis", "figures")
    os.makedirs(out, exist_ok=True)
    for ext, kw in (("png", {"dpi": 200}), ("pdf", {})):
        fig.savefig(os.path.join(out, f"{name}.{ext}"),
                    bbox_inches="tight", **kw)
    print(f"  -> thesis/figures/{name}.png + .pdf")


def load_sink_ts(path):
    """sink_ts.csv -> {uid: {t, mbps, cum_lost, cum_pkts, lat_p99}}.

    Columns are cumulative per 1 s bin; throughput is the discrete derivative
    of cum_bytes, so the first bin of each node is dropped.
    """
    rows = {}
    with open(path) as f:
        for r in csv.DictReader(f):
            u = rows.setdefault(r["uid_key"], {"t": [], "bytes": [],
                                               "lost": [], "pkts": [],
                                               "p99": []})
            u["t"].append(float(r["t_s"]))
            u["bytes"].append(int(r["cum_bytes"]))
            u["lost"].append(int(r["cum_lost"]))
            u["pkts"].append(int(r["cum_pkts"]))
            u["p99"].append(int(r["lat_p99_us"]))
    out = {}
    for uid, u in rows.items():
        t, b = u["t"], u["bytes"]
        mbps, tt = [], []
        for i in range(1, len(t)):
            dt = t[i] - t[i - 1]
            if dt > 0:
                tt.append(t[i])
                mbps.append((b[i] - b[i - 1]) * 8 / dt / 1e6)
        out[uid] = {"t": tt, "mbps": mbps,
                    "cum_lost": u["lost"], "cum_pkts": u["pkts"],
                    "t_raw": t, "p99": u["p99"]}
    return out


def rolling(xs, n):
    """Centered-ish moving mean for readability; honest window, no padding."""
    if n <= 1 or len(xs) < n:
        return xs
    out = []
    acc = sum(xs[:n])
    out.append(acc / n)
    for i in range(n, len(xs)):
        acc += xs[i] - xs[i - n]
        out.append(acc / n)
    return [out[0]] * (n - 1) + out

#!/usr/bin/env python3
"""Evaluate a BERPS :9000 capture (berps_9000_log.py output).

Parses the sync status lines
    HH:MM:SS.mmm <src-ip> ip=... k=... cnt=.. sync=.. hookmiss=.. off=..
                 rtt=.. margin=.. rtt5=.. doff=.. n=<got>/<depth>
and reports, per board and fleet-wide:
  - burst counts, sync health (hookmiss, short bursts, gaps)
  - RTT distribution (median/p90/max)
  - the paired 5-vs-8 comparison: fraction of bursts where the 8-deep
    minimum beat the 5-deep one (rtt < rtt5), and |doff| percentiles

If every line reports burst depth 5, the paired comparison is void by
construction (the first-5 latch covers the whole burst) and the script
says so instead of printing misleading zeros.

Usage: eval_sync_log.py <logfile> [<logfile> ...]
"""
import re
import sys
import statistics as st
from collections import defaultdict

LINE = re.compile(
    r"^(?P<ts>\d\d:\d\d:\d\d\.\d\d\d)\s+(?P<src>\S+)\s+ip=(?P<ip>\S+)\s+k=(?P<k>\S+)"
    r".*?\bsync=(?P<sync>\d+)\s+hookmiss=(?P<hookmiss>\d+)\s+off=(?P<off>-?\d+)"
    r"\s+rtt=(?P<rtt>-?\d+)\s+margin=(?P<margin>-?\d+)"
    r"(?:\s+rtt5=(?P<rtt5>-?\d+)\s+doff=(?P<doff>-?\d+))?"
    r"(?:\s+sdur=(?P<sdur>\d+))?"
    r"(?:\s+dslot=(?P<dslot>\d+))?"
    r"\s+n=(?P<got>\d+)/(?P<depth>\d+)"
    r"(?:\s+esl=(?P<esl>\d+)\s+lts=(?P<lts>\d+))?"
    r"(?:\s+stale=(?P<stale>\d+)\s+fut=(?P<fut>\d+)\s+qdrop=(?P<qdrop>\d+))?"
    r"(?:\s+b=(?P<tag>\S+))?")


def pct(values, p):
    """p-th percentile (nearest-rank) of a non-empty list."""
    v = sorted(values)
    idx = max(0, min(len(v) - 1, round(p / 100 * len(v)) - 1))
    return v[idx]


def hms_to_s(ts):
    """'HH:MM:SS.mmm' -> seconds since midnight (float)."""
    h, m, s = ts.split(":")
    return int(h) * 3600 + int(m) * 60 + float(s)


def main(paths):
    boards = defaultdict(list)
    depths = set()
    tags = defaultdict(set)
    for path in paths:
        with open(path) as f:
            for raw in f:
                m = LINE.match(raw)
                if m:
                    d = m.groupdict()
                    boards[d["ip"]].append(d)
                    depths.add(int(d["depth"]))
                    if d["tag"]:
                        tags[d["ip"]].add(d["tag"])

    if not boards:
        print("no sync status lines found")
        return

    all_tags = set().union(*tags.values()) if tags else set()
    if len(all_tags) > 1 or any(len(t) > 1 for t in tags.values()):
        print(f"WARNING: mixed build tags in capture: "
              f"{ {ip: sorted(t) for ip, t in tags.items()} } "
              f"-> fleet not homogeneous, treat results with suspicion\n")
    elif all_tags:
        print(f"build tag: {next(iter(all_tags))} on all reporting boards\n")

    paired_valid = depths and max(depths) > 5

    print(f"{'board':<14}{'bursts':>7}{'hookmiss':>9}{'stale':>6}{'fut':>5}{'qdrop':>6}{'short':>6}"
          f"{'rtt med':>9}{'p90':>7}{'max':>7}"
          f"{'8beat5':>8}{'|doff| med':>11}{'p90':>7}{'max':>7}"
          f"{'sdur med':>10}{'max':>8}{'dslot med':>10}{'max':>8}{'gap max':>9}")
    fleet_doff, fleet_improved, fleet_paired = [], 0, 0

    for ip in sorted(boards):
        rows = boards[ip]
        rtts = [int(r["rtt"]) for r in rows]
        short = sum(1 for r in rows if int(r["got"]) < int(r["depth"]))
        hookmiss = max(int(r["hookmiss"]) for r in rows)
        # membership rejection counters (absent in logs from older firmware)
        def cmax(key):
            v = [int(r[key]) for r in rows if r[key] is not None]
            return f"{max(v)}" if v else "-"
        stale, fut, qdrop = cmax("stale"), cmax("fut"), cmax("qdrop")
        times = [hms_to_s(r["ts"]) for r in rows]
        gaps = [b - a for a, b in zip(times, times[1:])] or [0.0]

        improved = ndoff = 0
        doffs = []
        for r in rows:
            if r["rtt5"] is None or int(r["rtt5"]) < 0:
                continue
            ndoff += 1
            doffs.append(abs(int(r["doff"])))
            if int(r["rtt"]) < int(r["rtt5"]):
                improved += 1
        fleet_doff += doffs
        fleet_improved += improved
        fleet_paired += ndoff

        beat = f"{improved}/{ndoff}" if ndoff else "-"
        dmed = f"{pct(doffs, 50)}" if doffs else "-"
        d90 = f"{pct(doffs, 90)}" if doffs else "-"
        dmax = f"{max(doffs)}" if doffs else "-"
        sdurs = [int(r["sdur"]) for r in rows if r["sdur"] is not None]
        smed = f"{int(st.median(sdurs))}" if sdurs else "-"
        smax = f"{max(sdurs)}" if sdurs else "-"
        dslots = [int(r["dslot"]) for r in rows if r["dslot"] is not None]
        dsmed = f"{int(st.median(dslots))}" if dslots else "-"
        dsmax = f"{max(dslots)}" if dslots else "-"
        print(f"{ip:<14}{len(rows):>7}{hookmiss:>9}{stale:>6}{fut:>5}{qdrop:>6}{short:>6}"
              f"{int(st.median(rtts)):>9}{pct(rtts, 90):>7}{max(rtts):>7}"
              f"{beat:>8}{dmed:>11}{d90:>7}{dmax:>7}"
              f"{smed:>10}{smax:>8}{dsmed:>10}{dsmax:>8}{max(gaps):>9.1f}")

    print()
    if not paired_valid:
        print(f"burst depth(s) seen: {sorted(depths)} -> paired 5-vs-8 data is"
              " VOID: with depth 5 the first-5 latch covers the whole burst,"
              " so rtt5==rtt and doff==0 by construction."
              " Reflash with SYNC_ROUNDTRIPS=8 and re-capture.")
    elif fleet_paired:
        print(f"fleet: 8-deep beat 5-deep in {fleet_improved}/{fleet_paired}"
              f" bursts ({100 * fleet_improved / fleet_paired:.1f}%);"
              f" |doff| median {pct(fleet_doff, 50)} us,"
              f" p90 {pct(fleet_doff, 90)} us, max {max(fleet_doff)} us")


if __name__ == "__main__":
    main(sys.argv[1:] or sys.exit(__doc__))

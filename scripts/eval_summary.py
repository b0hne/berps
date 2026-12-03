#!/usr/bin/env python3
"""One summary line per evaluation run: the evaluation-table columns plus sync and drop health.

peak_dem   highest single-cycle demand any node reported (status dem=, us; > 33000 = over-subscribed)
mean/peak  delivered Mbit/s at the sink: run mean, and the busiest 60 s window
lost       packets lost at the sink        denied   contracts refused (status deny=, summed)
div        cycles whose schedule digests differ   lts  slots lost to sync
drops      frames dropped in the send loop (late/shb/shw/shr, :9000, first-to-last line)
nowin      lead wakes whose window never opened   stale  announces rejected as stale

Counters absent from older firmware print '-'. Usage: eval_summary.py <recording dir>
"""
import csv, os, re, sys
from collections import defaultdict

KV = re.compile(r"(\w+)=(\S+)")
d = sys.argv[1]
txt = open(os.path.join(d, "sink.txt")).read()
secs = float(re.search(r"sink ran ([\d.]+)s", txt).group(1))
m = re.search(r"digests differ\s+([\d,]+)", txt)
div = m.group(1) if m else "?"

cum = defaultdict(dict); last = {}
for r in csv.DictReader(open(os.path.join(d, "sink_ts.csv"))):
    cum[float(r["t_s"])][r["uid_key"]] = int(r["cum_pkts"]); last[r["uid_key"]] = r
ts = sorted(cum)
fleet = {t: sum(cum[t].values()) for t in ts if len(cum[t]) == len(last)}
tt = sorted(fleet)
got = sum(int(r["cum_pkts"]) for r in last.values()); lost = sum(int(r["cum_lost"]) for r in last.values())
mean = got * 1472 * 8 / secs / 1e6
peak = max(((fleet[tt[i + 60]] - fleet[tt[i]]) * 1472 * 8 / (tt[i + 60] - tt[i]) / 1e6
            for i in range(len(tt) - 60)), default=float("nan"))

first, lastst, dem = {}, {}, 0
for ln in open(os.path.join(d, "status.log")):
    f = ln.split()
    if len(f) < 4 or f[2] != "stat":
        continue
    kv = dict(x.split("=", 1) for x in f[3:] if "=" in x)
    first.setdefault(f[1], kv); lastst[f[1]] = kv
    dem = max(dem, int(kv.get("dem", 0)))
denied = sum(int(lastst[i].get("deny", 0)) - int(first[i].get("deny", 0)) for i in first)

per = defaultdict(list)
for ln in open(os.path.join(d, "9000.log")):
    if "ip=" in ln and "lts=" in ln:
        kv = dict(KV.findall(ln)); per[kv["ip"]].append(kv)
def delta(key):
    if not all(key in L[-1] for L in per.values() if L):
        return "-"
    return str(sum(int(L[-1][key]) - int(L[0][key]) for L in per.values() if len(L) > 1))
drops = "-" if delta("shb") == "-" else str(sum(int(delta(k)) for k in ("late", "shb", "shw", "shr")) - int(delta("late")))
print(f"boards={len(lastst)} peak_dem={dem} mean={mean:.2f} peak={peak:.2f} lost={lost} denied={denied} div={div} "
      f"lts={delta('lts')} drops={drops} late={delta('late')} nowin={delta('nowin')} stale={delta('stale')}")

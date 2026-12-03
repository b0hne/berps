#!/usr/bin/env python3
"""The clock sawtooth of a recording: how far the boards drift apart between two syncs, and what
that predicts for other sync intervals (2026-09-24, for the clock-drift limit the research
question names).

Two sources. The 9000 log: one status line per sync result, so the change of off= between
consecutive lines is the correction the board applied, its interval the sync ladder's, and the
sum of corrections over the run its drift against the time server in ppm. The logic analyzers:
every board's cycle-boundary pulse against the group median per cycle, cut at that board's own
sync instants (aligned through record.json's start_unix), which gives its drift against the
GROUP between syncs and the size of its step on the wire. The model at the end takes the two
boards at the fleet's extreme drifts, each up to one interval since its last sync: spread ~
(max ppm - min ppm) x T. At 9.2 s it reproduces the measured worst spread (t475/t481/t488:
87-90 us modelled, 96-98 us measured); the graze cap of two ticks is reached near T = 25 s.

Usage: sawtooth.py <recording dir> [more ...]"""
import sys, os, re, json, glob, datetime
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lattice_check as lc
KV = re.compile(r"(\w+)=(\S+)")
TICK = 123.05

def log_syncs(d, start_unix):
    """per board ip: (times s since capture start, off values) from the status lines"""
    out = {}
    day0 = datetime.datetime.fromtimestamp(start_unix).replace(hour=0, minute=0, second=0, microsecond=0).timestamp()
    for ln in open(os.path.join(d, "9000.log"), errors="replace"):
        if " cnt=" not in ln or " off=" not in ln:
            continue
        s = lc.seconds(ln)
        if s is None:
            continue
        kv = dict(KV.findall(ln))
        t = day0 + s - start_unix
        if t < -3600:
            t += 86400
        out.setdefault(kv["ip"], []).append((t, int(kv["off"]), int(kv.get("rtt", 0)), kv.get("n", "")))
    return {ip: np.array(v, dtype=object) for ip, v in out.items()}

def board_stats(rows):
    """sync intervals, applied steps (Delta off, reboots excluded), drift vs the server in ppm"""
    t = np.array([r[0] for r in rows], float); off = np.array([r[1] for r in rows], float)
    dt = np.diff(t); doff = np.diff(off)
    ok = (np.abs(doff) < 100000) & (dt > 0.2) & (dt < 200)
    dt, doff = dt[ok], doff[ok]
    ppm = -doff.sum() / dt.sum() if dt.sum() > 0 else float("nan")   # a positive correction undoes a negative drift
    return dt, doff, ppm

def main():
    for d in sys.argv[1:]:
        rec = json.load(open(os.path.join(d, "record.json")))
        start = rec["start_unix"]
        syncs = log_syncs(d, start)
        print(f"== {os.path.basename(d)}: {rec['dur_min']:.0f} min, sync ladder in steady state 9.2 s")
        print("   per board from the 9000 log: syncs, interval s (median / p10 / p90), applied step us (mean / sd / |max|), drift vs the server")
        drift = {}
        for ip in sorted(syncs):
            dt, doff, ppm = board_stats(syncs[ip])
            drift[ip] = ppm
            print(f"     {ip:<13} {dt.size:5d}  {np.median(dt):5.2f} / {np.percentile(dt,10):5.2f} / {np.percentile(dt,90):5.2f}"
                  f"   {doff.mean():+6.1f} / {doff.std():5.1f} / {np.abs(doff).max():5.0f}   {ppm:+6.2f} ppm")
        ppms = np.array(list(drift.values()))
        span = ppms.max() - ppms.min()
        print(f"   drift span across the fleet: {span:.2f} ppm ({ppms.min():+.2f} .. {ppms.max():+.2f})")
        # the analyzer: per-cycle offsets against the group median, and each board's excursion vs time since ITS last sync
        names_all = lc.channel_names(d)
        worst_spread = []
        for path in sorted(glob.glob(os.path.join(d, "la_*.vcd"))):
            unit = os.path.basename(path)[3:-4]
            _, ch = lc.parse_vcd(path)
            CY = lc.CYCLE_US
            ch = {n: ev for n, ev in ch.items() if ev.size > 200 and np.count_nonzero(np.abs(np.diff(ev) - CY) < CY / 4) > ev.size / 2}
            if len(ch) < 2:
                continue
            refn = max(ch, key=lambda n: ch[n].size); base = ch[refn][ch[refn] >= ch[refn][0] + 30e6]
            cols = []
            for n in sorted(ch):
                ev = ch[n]; i = np.clip(np.searchsorted(ev, base), 1, ev.size - 1)
                near = np.where(np.abs(ev[i] - base) < np.abs(ev[i - 1] - base), ev[i], ev[i - 1])
                cols.append(np.where(np.abs(near - base) < CY / 2, near - base, np.nan))
            m = np.vstack(cols); rel = m - np.nanmedian(m, axis=0)
            far = ~(np.abs(rel) <= 1000.0); rel = np.where(far, np.nan, rel); good = ~far.any(axis=0)
            spread = np.nanmax(rel[:, good], axis=0) - np.nanmin(rel[:, good], axis=0)
            worst_spread.append(spread)
            tcyc = base / 1e6   # capture seconds (the VCD starts at record start)
            print(f"   analyzer {unit}: {len(ch)} boards, spread per cycle median {np.median(spread):.0f}, p99 {np.percentile(spread,99):.0f}, worst {spread.max():.0f} us")
            print(f"     board        drift vs group (us/s, from the offset rise between its syncs)   excursion at its median interval   mean |step| seen on the analyzer")
            for k, n in enumerate(sorted(ch)):
                label = names_all.get(unit, {}).get(n, "")
                mpri = re.search(r"pri (\d+)", label); ip = f"10.100.1.{101 + int(mpri.group(1))}" if mpri else None
                r = rel[k]
                if ip not in syncs:
                    continue
                ts = np.array([row[0] for row in syncs[ip]], float)
                # cut the series at the board's own sync instants; fit a slope inside each interval
                idx = np.searchsorted(tcyc, ts)
                slopes, steps = [], []
                for a, b in zip(idx[:-1], idx[1:]):
                    if b - a < 40 or b >= r.size:
                        continue
                    seg = r[a + 3:b - 1]; x = tcyc[a + 3:b - 1]
                    okm = ~np.isnan(seg)
                    if okm.sum() > 30:
                        slopes.append(np.polyfit(x[okm] - x[okm][0], seg[okm], 1)[0])
                    if not np.isnan(r[a - 2]) and not np.isnan(r[a + 3]):
                        steps.append(r[a + 3] - r[a - 2])
                sl = np.array(slopes); st = np.array(steps)
                dt, _, _ = board_stats(syncs[ip])
                print(f"     {n} {label:<8} {np.median(sl):+6.2f} us/s (sd {sl.std():4.2f}, {sl.size} intervals)"
                      f"                 {abs(np.median(sl)) * np.median(dt):5.1f} us over {np.median(dt):4.1f} s"
                      f"         {np.abs(st).mean():5.1f} us ({st.size} syncs)")
        if worst_spread:
            allsp = np.concatenate(worst_spread)
            print(f"   measured spread over the whole run: median {np.median(allsp):.0f}, p99 {np.percentile(allsp,99):.0f}, worst {allsp.max():.0f} us")
        print(f"   model: two boards at the fleet's extreme drifts, each up to one interval since its sync -> spread ~ {span:.2f} ppm x T:")
        print("     interval T   1 s    5 s    9.2 s   20 s    60 s    120 s")
        print("     spread us  " + "  ".join(f"{span * T:5.0f}" for T in (1, 5, 9.2, 20, 60, 120)))
        print(f"     in ticks   " + "  ".join(f"{span * T / TICK:5.2f}" for T in (1, 5, 9.2, 20, 60, 120)) + "   (graze cap = 2 ticks, 250 us)")
        print()

if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Arrival stamps taken in the ETH interrupt, per board, from the 'rxs' lines of a :9000 log
(BERPS_RX_ISR_STAMP=1 builds).

The ETH handler stamps every received frame's descriptor with the TIM2 count read at its
entry. When the EthIf thread later reads the frame it books how OLD that stamp is against its
own clock read, which is exactly the delay the thread stamp used to include (semaphore
hand-over, task wake, waiting behind the sender's slot). Two statistics, cumulative since boot:

  all   every frame that carried an interrupt stamp (announces, sync replies, ARP, ...)
  syn   matched sync replies only: the error the thread stamp put into t4
  isr / fb   frames with an interrupt stamp / frames that fell back to the thread's clock

The report differences the first line after a settling time against the last line, per board.
Percentiles are bin upper edges (<8 <16 <32 <64 <128 <256 <512 <1024 <4096 >=4096 us); max is
since boot (the firmware keeps one running maximum).

Usage: rxstamp_report.py [--settle S] <9000.log> [more.log ...]      (S defaults to 30 s)
"""
import re
import sys

KV = re.compile(r"(\w+)=(\S+)")
STAMP = re.compile(r"^(\d\d):(\d\d):(\d\d)\.(\d+)")
EDGES = [8, 16, 32, 64, 128, 256, 512, 1024, 4096, None]
WRAP = 1 << 32


def seconds(line):
    """Time of day of a log line in seconds, or None if it has no stamp.

    Args:
        line: one line of a :9000 log, starting with HH:MM:SS.mmm.
    Returns:
        Seconds since midnight as a float, or None.
    """
    m = STAMP.match(line)
    if not m:
        return None
    h, mi, s, frac = m.groups()
    return int(h) * 3600 + int(mi) * 60 + int(s) + int(frac) / (10 ** len(frac))


def pct(hist, q):
    """Upper edge of the bin holding quantile q.

    Args:
        hist: list of bin counts.
        q: quantile in 0..1.
    Returns:
        The bin's upper edge as a string, '>=4096' for the last bin, '-' if empty.
    """
    total = sum(hist)
    if total == 0:
        return "-"
    need, run = q * total, 0
    for c, e in zip(hist, EDGES):
        run += c
        if run >= need:
            return f"<={e}" if e else ">=4096"
    return ">=4096"


def load(paths):
    """Collect the 'rxs' lines per board, in file order.

    Args:
        paths: list of :9000 log files.
    Returns:
        dict ip -> list of (t_seconds, kv dict).
    """
    boards = {}
    for path in paths:
        for ln in open(path, errors="replace"):
            if " rxs " not in ln:
                continue
            t = seconds(ln)
            kv = dict(KV.findall(ln))
            if t is None or "ip" not in kv or "isr" not in kv:
                continue
            rows = boards.setdefault(kv["ip"], [])
            if rows and t < rows[-1][0] - 43200:
                t += 86400
            rows.append((t, kv))
    return boards


def main():
    """Print one table per statistic, one row per board."""
    args = sys.argv[1:]
    settle = 30.0
    if args[:1] == ["--settle"]:
        settle = float(args[1])
        args = args[2:]
    if not args:
        raise SystemExit(__doc__)
    boards = load(args)
    if not boards:
        raise SystemExit("no 'rxs' lines found: is this a BERPS_RX_ISR_STAMP=1 build?")

    order = sorted(boards, key=lambda s: int(s.rsplit(".", 1)[1]))
    print(f"arrival stamps from the ETH interrupt, {len(boards)} boards, first {settle:.0f} s of each board skipped")
    print(f"\n  {'board':<6}{'window s':>9}{'isr':>9}{'fallback':>9}{'frames/s':>9}")
    wins = {}
    for ip in order:
        rows = boards[ip]
        win = [r for r in rows if r[0] >= rows[0][0] + settle]
        if len(win) < 2:
            print(f"  .{ip.rsplit('.', 1)[1]:<5} too few lines after the settling time ({len(rows)} in all)")
            continue
        wins[ip] = win
        a, b = win[0][1], win[-1][1]
        span = win[-1][0] - win[0][0]
        isr = (int(b["isr"]) - int(a["isr"])) % WRAP
        fb = (int(b["fb"]) - int(a["fb"])) % WRAP
        print(f"  .{ip.rsplit('.', 1)[1]:<5}{span:>9.1f}{isr:>9}{fb:>9}{(isr + fb) / span if span else 0:>9.1f}")

    for key, title in (("all", "every stamped frame"), ("syn", "matched sync replies (the t4 error removed)")):
        print(f"\n{key}: age of the interrupt stamp when the EthIf thread read the frame, {title}  [us]")
        print(f"  {'board':<6}{'n':>8}{'mean':>8}{'p50':>8}{'p90':>8}{'p99':>8}{'max':>8}   histogram <8 <16 <32 <64 <128 <256 <512 <1024 <4096 >=4096")
        tot = [0] * len(EDGES)
        for ip in order:
            if ip not in wins:
                continue
            a, b = wins[ip][0][1], wins[ip][-1][1]
            h0 = [int(x) for x in a[f"{key}_h"].split("/")]
            h1 = [int(x) for x in b[f"{key}_h"].split("/")]
            hist = [(y - x) % WRAP for x, y in zip(h0, h1)]
            n = sum(hist)
            dn = (int(b[f"{key}_n"]) - int(a[f"{key}_n"])) % WRAP
            ds = (int(b[f"{key}_sum"]) - int(a[f"{key}_sum"])) % WRAP
            mean = ds / dn if dn else 0.0
            tot = [x + y for x, y in zip(tot, hist)]
            print(f"  .{ip.rsplit('.', 1)[1]:<5}{n:>8}{mean:>8.1f}{pct(hist, 0.5):>8}{pct(hist, 0.9):>8}{pct(hist, 0.99):>8}"
                  f"{b[f'{key}_max']:>8}   {' '.join(str(x) for x in hist)}")
        n = sum(tot)
        if n:
            print(f"  fleet: n {n}, p50 {pct(tot, 0.5)}, p90 {pct(tot, 0.9)}, p99 {pct(tot, 0.99)} us; "
                  f"{100.0 * sum(tot[5:]) / n:.2f} % of the stamps were 128 us or older")


if __name__ == "__main__":
    main()

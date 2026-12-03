#!/usr/bin/env python3
"""What the stand-in for user code got, per board, from the 'user' lines of a :9000 log
(BERPS_USER_TASK builds).

The user task spins at the lowest priority and books, with the DWT cycle counter, its own
CPU time (run_us) and every stretch in which an interrupt or another task had the core
(gap_us, gaps, a histogram of gap lengths). All counters are cumulative, so the report
differences the first line after a settling time against the last line, per board, modulo
2^32 (the microsecond counters wrap after 71 min):

  share   run / (run + gap): the part of the controller left to user code
  gaps/s  lock-outs per second (interrupts and task switches alike)
  mean    mean lock-out
  max     longest single lock-out in the window (gmax is per line; the max over lines)
  heap    FreeRTOS heap free at the last line / at its lowest since boot, bytes
  irq     NVIC levels of TIM2/ETH/USART2 as read back on the board (header line)

Histogram bins: <10 <50 <100 <250 <500 <1000 <2000 <4000 <8000 >=8000 us.

Usage: user_report.py [--settle S] <9000.log> [more.log ...]      (S defaults to 30 s)
"""
import re
import sys

KV = re.compile(r"(\w+)=(\S+)")
STAMP = re.compile(r"^(\d\d):(\d\d):(\d\d)\.(\d+)")
EDGES = ["<10", "<50", "<100", "<250", "<500", "<1000", "<2000", "<4000", "<8000", ">=8000"]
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


def load(paths):
    """Collect the 'user' lines per board, in file order.

    Args:
        paths: list of :9000 log files.
    Returns:
        dict ip -> list of (t_seconds, kv dict); a run over midnight is unrolled.
    """
    boards = {}
    for path in paths:
        for ln in open(path, errors="replace"):
            if " user " not in ln:
                continue
            t = seconds(ln)
            kv = dict(KV.findall(ln))
            if t is None or "ip" not in kv or "run_us" not in kv:
                continue
            rows = boards.setdefault(kv["ip"], [])
            if rows and t < rows[-1][0] - 43200:
                t += 86400
            rows.append((t, kv))
    return boards


def main():
    """Print one row per board and a fleet summary."""
    args = sys.argv[1:]
    settle = 30.0
    if args[:1] == ["--settle"]:
        settle = float(args[1])
        args = args[2:]
    if not args:
        raise SystemExit(__doc__)
    boards = load(args)
    if not boards:
        raise SystemExit("no 'user' lines found: is this a BERPS_USER_TASK build?")

    irq = sorted({rows[-1][1].get("irq", "?") for rows in boards.values()})
    print(f"user task, {len(boards)} boards, first {settle:.0f} s of each board skipped; "
          f"NVIC levels TIM2/ETH/USART2: {' and '.join(irq)}")
    print(f"  {'board':<6}{'window s':>9}{'share %':>9}{'gaps/s':>8}{'mean us':>9}{'max us':>8}"
          f"{'heap':>8}{'hmin':>8}   histogram " + " ".join(EDGES))
    shares, maxes = [], []
    for ip in sorted(boards, key=lambda s: int(s.rsplit(".", 1)[1])):
        rows = boards[ip]
        t0 = rows[0][0]
        win = [r for r in rows if r[0] >= t0 + settle]
        if len(win) < 2:
            print(f"  .{ip.rsplit('.', 1)[1]:<5} too few lines after the settling time ({len(rows)} in all)")
            continue
        # A reboot restarts every counter on the board, which looks like a wrap. gap_us
        # cannot wrap inside a run (2^32 us of gap is about 21 h of running at these
        # shares), so a fall in it is the reliable reboot mark; run_us does wrap, every
        # 71.6 min, and the modulo is what handles that. The interval that crosses a
        # reboot is left out everywhere: in the sums, in the histogram, and in gmax,
        # whose first value after a boot is the start-up gap (churn: 24 resets per run,
        # which read as a share of 53 % instead of 95 % before this).
        run = gap = gaps = 0
        hist = [0] * len(win[0][1]["gap_h"].split("/"))
        rebooted = set()
        for i, ((_, a), (_, b)) in enumerate(zip(win, win[1:])):
            if int(b["gap_us"]) < int(a["gap_us"]):
                rebooted.add(i + 1)
                continue
            run += (int(b["run_us"]) - int(a["run_us"])) % WRAP
            gap += int(b["gap_us"]) - int(a["gap_us"])
            gaps += (int(b["gaps"]) - int(a["gaps"])) % WRAP
            ha = [int(x) for x in a["gap_h"].split("/")]
            hb = [int(x) for x in b["gap_h"].split("/")]
            hist = [h + (y - x) % WRAP for h, x, y in zip(hist, ha, hb)]
        first, last = win[0][1], win[-1][1]
        gmax = max((int(kv["gmax"]) for i, (_, kv) in enumerate(win)
                    if i >= 1 and i not in rebooted), default=0)
        span = win[-1][0] - win[0][0]
        total = run + gap
        share = 100.0 * run / total if total else 0.0
        shares.append(share)
        maxes.append(gmax)
        print(f"  .{ip.rsplit('.', 1)[1]:<5}{span:>9.1f}{share:>9.2f}{gaps / span if span else 0:>8.0f}"
              f"{gap / gaps if gaps else 0:>9.1f}{gmax:>8}{last.get('heap', '-'):>8}{last.get('hmin', '-'):>8}"
              f"   {' '.join(str(x) for x in hist)}")
        if total and abs(total / 1e6 - span) > 0.02 * span + 1.0:
            print(f"         note: run+gap covers {total / 1e6:.1f} s of a {span:.1f} s window")
    if shares:
        print(f"  fleet: user share {min(shares):.2f}..{max(shares):.2f} %, mean {sum(shares) / len(shares):.2f} %; "
              f"longest lock-out {max(maxes)} us")


if __name__ == "__main__":
    main()

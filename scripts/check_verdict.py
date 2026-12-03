#!/usr/bin/env python3
"""Verdict for one pass of the check suite (run_check.sh): one row per profile, a gate per
profile, and the comparison with a reference pass.

Reads <pass>/runs.txt ("<profile> <recording folder>" per line) and, per recording:
  sink.txt, sink_ts.csv   delivered Mbit/s, packets lost, divergent cycles
  9000.log                the boards' counters, read RESET-AWARE (a counter that falls is a
                          board that rebooted, so the churn profile counts correctly):
                            lts   slots given up to a sync burst        (gate: 0)
                            lign  lead wakes ignored as not current      (gate: 0)
                            nowin lead wakes whose window never opened
                            late  slots that started at least a tick late
                            sovl  slots sent while a sync burst was in flight (information)
                            stale announces rejected as stale            (information)
                          srv ppm: the time server's rate against the fleet's median crystal
                          'pass' lines: jovr = cycle jobs that finished after their own slot
                          start (gate: 0), lead = boards whose job runs on the fixed lead
                          'user' lines: share of the CPU left to the stand-in for the
                          application and its longest lock-out
  pkt_ts.bin              frames per board and cycle (fixed profile only)

A run is DISTURBED, and says nothing about the firmware, when the time server stepped during
it: at least six boards take an offset step of 300 us or more, of the same size, within twelve
seconds. The Pi's chrony corrects its clock once per poll of the PC (64 s) and applies the
correction within milliseconds, so after some starts the whole fleet follows jumps of 1 to 5 ms;
until every board has re-synced, neighbouring slots overlap by that much, and at exact fill the
switch queue needs half a minute to drain afterwards (pass 2026-09-21_134725: 61 packets lost
in the fixed profile after jumps of -0.9, +2.6, +2.9 and +5.4 ms). run_check.sh reruns such a
profile once. `--list-disturbed` prints the disturbed profiles, one per line, and nothing else.

Gates:
  every profile   boards == 11, lost == 0, divergent == 0, lts == 0
  fixed           every slot sent in full, lign == late == nowin == 0, delivery >= 95.55 Mbit/s
  multirate, breathe, staircase    lign == late == nowin == 0
  churn           lign == 0; late and nowin at most 4: every board starts its very first slot
                  after a boot late, once, and the profile reboots four boards
  ramp, rampdouble    lign, late and nowin are the known two-task hand-over on the node whose slot
                      grows to the whole cycle (t474: both ignored lead wakes fell on .101 as its
                      contract reached 268 of 268 ticks; open until restructure step 6): reported,
                      and failed only if they exceed 1.5 times the reference pass plus 5; without
                      a reference they are not gated
With --ref: in fixed, multirate and breathe, which repeat to the frame, every single board must
deliver at least 98 % of what it delivered in the reference (a fleet total hides a small
board); and delivery must not fall more than 0.5 % below the reference (1.5 % on the two ramps,
which scatter by 1 % between identical runs) (more is
fine: the ramps deliver more once fewer slots start late).

A common step across which the boards turn to another time server is the fleet's own doing and
never DISTURBED: the turn to a member must be continuous and FAILS the profile if it steps; the
return to the given time server may step (it is another clock) and is printed with the row,
whose gates are judged as usual.
With --member-clock (a pass without the given time server: a member of the fleet serves the
time) nothing outside the fleet can step the clock, so every other common step FAILS the
profile as well, and `--list-disturbed` prints nothing.
In every pass a board whose clock jumps by more than 100 ms although it had a clock and did not
reboot (it changed its time line) fails the profile: 'leaps'.
The boards gate counts the boards of the node list (scripts/berps_nodes.py); a board outside it
(a dedicated time server at .200) is reported as 'extra' and does not count.

Exit status 0 if every gate holds, 1 if a gate fails, 2 if nothing fails but a profile was disturbed.

Usage: check_verdict.py <pass folder> [--ref <reference pass folder>] [--member-clock]
"""
import csv
import os
import re
import subprocess
import sys

KV = re.compile(r"(\w+)=(\S+)")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import berps_nodes  # noqa: E402  (the node list: which addresses are fleet boards)

LISTED = {f"{berps_nodes.SUBNET}.{octet}" for octet, _pri in berps_nodes.NODE_TABLE.values()}
PROFILES = ["fixed", "multirate", "ramp", "rampdouble", "breathe", "churn", "staircase"]
COUNTERS = ["lts", "lign", "nowin", "late", "sovl", "stale"]
WRAP = 1 << 32


def grow(prev, cur):
    """Growth of a cumulative counter between two lines, reset- and wrap-aware.

    Args:
        prev: earlier value.
        cur: later value.
    Returns:
        cur - prev normally; cur if the board rebooted in between (the counter fell from a
        small value); the modulo-2^32 difference if a large counter wrapped.
    """
    if cur >= prev:
        return cur - prev
    if prev > 0xC0000000:
        return (cur - prev) % WRAP
    return cur


def board_counters(path):
    """Sum every counter's growth over the recording, per counter, over all boards.

    Args:
        path: 9000.log of a recording.
    Returns:
        (dict counter -> total growth or None if the firmware does not print it,
         number of boards of the node list seen,
         dict with the user task's figures: share_min, share_mean, lockout_max, and
         'extra': boards seen that are not in the node list)
    """
    status, user, job = {}, {}, {}
    for ln in open(path, errors="replace"):
        if " cnt=" in ln and " lts=" in ln:
            kv = dict(KV.findall(ln))
            status.setdefault(kv["ip"], []).append(kv)
        elif " user " in ln and "run_us=" in ln:
            kv = dict(KV.findall(ln))
            user.setdefault(kv["ip"], []).append(kv)
        elif " pass " in ln and "jovr=" in ln:
            kv = dict(KV.findall(ln))
            job.setdefault(kv["ip"], []).append(kv)
    totals = {}
    for c in COUNTERS:
        if not status or not all(c in rows[-1] for rows in status.values()):
            totals[c] = None
            continue
        totals[c] = sum(grow(int(a[c]), int(b[c])) for rows in status.values()
                        for a, b in zip(rows, rows[1:]) if c in a and c in b)
    shares, gmax = [], 0
    for rows in user.values():
        run = gap = 0
        for a, b in zip(rows, rows[1:]):
            run += grow(int(a["run_us"]), int(b["run_us"]))
            gap += grow(int(a["gap_us"]), int(b["gap_us"]))
            gmax = max(gmax, int(b["gmax"]))
        if run + gap:
            shares.append(100.0 * run / (run + gap))
    u = {"share_min": min(shares) if shares else None,
         "share_mean": sum(shares) / len(shares) if shares else None,
         "lockout_max": gmax if shares else None,
         # cycle jobs that finished after their own slot start (fixed-lead builds), and how
         # many boards run their job on a lead at all (a mixed fleet shows e.g. 5 of 11)
         "jovr": (sum(grow(int(a["jovr"]), int(b["jovr"])) for rows in job.values()
                      for a, b in zip(rows, rows[1:])) if job else None),
         "on_lead": (sum(1 for rows in job.values() if int(rows[-1].get("lead", 0)) > 0) if job else None),
         "extra": sum(1 for ip in status if ip not in LISTED)}
    return totals, sum(1 for ip in status if ip in LISTED), u


def offset_step(prev, cur):
    """Difference of two off= values. The log prints the low 32 bits of the offset.

    Args:
        prev: earlier off=.
        cur: later off=.
    Returns:
        the step in us, in -2^31 .. 2^31 - 1.
    """
    return ((cur - prev + (1 << 31)) % WRAP) - (1 << 31)


def time_server_steps(path):
    """Moments at which the fleet's clock stepped, and the boards that changed their time line.

    Args:
        path: 9000.log of a recording.
    Returns:
        (list of (time of day as text, median step in us, boards that took it, change):
         change is None if the boards asked the same time server before and after the step,
         "given" if they turned to the given time server with it, "member" if to a member,
         list of (time of day as text, board, step in us): clock jumps of more than 100 ms on a
         board that had a clock and did not reboot)
    """
    ev, prev, leaps = [], {}, []
    for ln in open(path, errors="replace"):
        if " cnt=" not in ln or " off=" not in ln:
            continue
        kv = dict(KV.findall(ln))
        ip, off, cnt = kv.get("ip"), int(kv["off"]), int(kv["cnt"])
        src, srv = kv.get("tsrc"), kv.get("tsip")
        if ip in prev:
            p_off, p_cnt, p_src, p_srv = prev[ip]
            step = offset_step(p_off, off)
            # a node without a clock prints offset 0: its first offset is no jump
            had_clock = (p_src != "0") if p_src is not None else (p_off != 0)
            if 300 <= abs(step) <= 100000:
                h, m, sec = ln[:8].split(":")
                change = None if srv == p_srv else ("given" if src == "1" else "member")
                ev.append((int(h) * 3600 + int(m) * 60 + float(sec), ln[:8], ip, step, change))
            elif abs(step) > 100000 and cnt > p_cnt and had_clock:
                leaps.append((ln[:8], ip, step))        # cnt kept counting: no reboot, the clock jumped
        prev[ip] = (off, cnt, src, srv)
    ev.sort()
    out, i = [], 0
    while i < len(ev):
        win = [e for e in ev[i:] if e[0] - ev[i][0] <= 12.0]
        steps = sorted(e[3] for e in win)
        med = steps[len(steps) // 2]
        same = {e[2] for e in win if abs(e[3] - med) <= 300}
        if len(same) >= 6:
            changes = [e[4] for e in win if abs(e[3] - med) <= 300 and e[4] is not None]
            change = None
            if 2 * len(changes) >= len(same):   # most boards changed their server across the step
                change = "given" if 2 * changes.count("given") >= len(changes) else "member"
            out.append((ev[i][1], med, len(same), change))
            i += len(win)
        else:
            i += 1
    return out, leaps


def server_rate_ppm(path):
    """Rate of the time server against the boards' crystals: the fleet's median, in ppm.

    Every board corrects its offset at each sync by what its crystal drifted against the
    server since the last one. The sum of those corrections over the run, divided by the run's
    length, is that board's rate against the server; the median over the boards tells how well
    the server's own rate sits inside the fleet (a server 30 ppm off makes every board step by
    165 us per sync). Steps above 100 ms are reboots and are left out.

    Args:
        path: 9000.log of a recording.
    Returns:
        fleet median in ppm, or None.
    """
    rows = {}
    for ln in open(path, errors="replace"):
        if " cnt=" in ln and " off=" in ln:
            kv = dict(KV.findall(ln))
            h, m, sec = ln[:8].split(":")
            rows.setdefault(kv["ip"], []).append((int(h) * 3600 + int(m) * 60 + float(sec), int(kv["off"])))
    rates = []
    for v in rows.values():
        drift = sum(offset_step(a[1], b[1]) for a, b in zip(v, v[1:]) if abs(offset_step(a[1], b[1])) <= 100000)
        span = v[-1][0] - v[0][0]
        if span > 30:
            rates.append(drift / span)
    rates.sort()
    return rates[len(rates) // 2] if rates else None


def sink(d):
    """Delivered rate, packets lost, divergent cycles and per-board packets of a recording.

    Args:
        d: recording folder.
    Returns:
        (mean Mbit/s, packets lost, divergent cycles as int or None, dict uid_key -> packets)
    """
    txt = open(os.path.join(d, "sink.txt")).read()
    secs = float(re.search(r"sink ran ([\d.]+)s", txt).group(1))
    m = re.search(r"digests differ\s+([\d,]+)", txt)
    div = int(m.group(1).replace(",", "")) if m else None
    last = {}
    for r in csv.DictReader(open(os.path.join(d, "sink_ts.csv"))):
        last[r["uid_key"]] = r
    got = sum(int(r["cum_pkts"]) for r in last.values())
    lost = sum(int(r["cum_lost"]) for r in last.values())
    return got * 1472 * 8 / secs / 1e6, lost, div, {k: int(r["cum_pkts"]) for k, r in last.items()}


def measure(profile, d):
    """All figures of one recording.

    Args:
        profile: profile name.
        d: recording folder.
    Returns:
        dict of figures, or None if the recording is unusable.
    """
    if not d or d == "-" or not os.path.isdir(d):
        return None
    try:
        mbit, lost, div, per_board = sink(d)
        cnt, boards, user = board_counters(os.path.join(d, "9000.log"))
    except (OSError, AttributeError, ValueError, KeyError) as e:
        print(f"  {profile}: cannot read {d}: {e}")
        return None
    steps, leaps = time_server_steps(os.path.join(d, "9000.log"))
    r = {"dir": d, "mbit": mbit, "lost": lost, "div": div, "boards": boards, **cnt, **user, "fill": None,
         "per_board": per_board,
         "steps": steps, "leaps": leaps,
         "srv_ppm": server_rate_ppm(os.path.join(d, "9000.log"))}
    if profile == "fixed":
        p = subprocess.run([sys.executable, os.path.join(HERE, "slot_fill_check.py"), d],
                           capture_output=True, text=True)
        r["fill"] = (p.returncode == 0)
    return r


def load_pass(folder):
    """Read runs.txt of a pass and measure every recording in it.

    Args:
        folder: pass folder.
    Returns:
        dict profile -> figures (or None).
    """
    runs = {}
    for ln in open(os.path.join(folder, "runs.txt")):
        f = ln.split()
        if len(f) == 2:
            runs[f[0]] = measure(f[0], f[1])
    return runs


def outside_steps(r):
    """Common steps of a run that came from the time server itself.

    Args:
        r: the run's figures.
    Returns:
        the steps across which the boards kept asking the same time server.
    """
    return [e for e in r["steps"] if e[3] is None]


def gate(profile, r, ref, member_clock=False):
    """List of the gates a run fails.

    Args:
        profile: profile name.
        r: the run's figures.
        ref: the reference run's figures, or None.
        member_clock: the pass ran without the given time server.
    Returns:
        list of strings, empty if every gate holds.
    """
    bad = []
    if r["boards"] != 11:
        bad.append(f"boards {r['boards']}")
    if r["leaps"]:
        t, ip, step = max(r["leaps"], key=lambda e: abs(e[2]))
        bad.append(f"leaps {len(r['leaps'])} (a clock jumped without a reboot, e.g. {ip} by {step:+d} us at {t})")
    own = [e for e in r["steps"] if e[3] == "member" or (member_clock and e[3] is None)]
    if own:
        worst = max(own, key=lambda e: abs(e[1]))
        bad.append(f"the fleet's clock stepped {len(own)} times (worst {worst[1]:+d} us at {worst[0]}, "
                   f"{worst[2]} boards): a hand-over that was not continuous")
    if r["lost"] != 0:
        bad.append(f"lost {r['lost']}")
    if r["div"] not in (0,):
        bad.append(f"divergent {r['div']}")
    if r["lts"] not in (0, None):
        bad.append(f"lts {r['lts']}")
    if r.get("jovr") not in (0, None):
        bad.append(f"jovr {r['jovr']} (cycle jobs that overran their lead)")
    if profile in ("ramp", "rampdouble"):
        for c in ("lign", "late", "nowin"):
            if ref and ref.get(c) is not None and r[c] is not None and r[c] > 1.5 * ref[c] + 5:
                bad.append(f"{c} {r[c]} against {ref[c]} in the reference")
    elif profile == "churn":
        if r["lign"] not in (0, None):
            bad.append(f"lign {r['lign']}")
        for c in ("late", "nowin"):
            if r[c] is not None and r[c] > 4:
                bad.append(f"{c} {r[c]} (one per reboot allowed, four reboots)")
    else:
        for c in ("lign", "late", "nowin"):
            if r[c] not in (0, None):
                bad.append(f"{c} {r[c]}")
    if profile == "fixed":
        if r["fill"] is False:
            bad.append("slots not sent in full")
        if r["mbit"] < 95.55:
            bad.append(f"delivery {r['mbit']:.2f} Mbit/s")
    if ref and profile in ("fixed", "multirate", "breathe"):
        # These profiles repeat to the frame, so every BOARD must deliver what it delivered in
        # the reference. A fleet total hides a small board: step6-mixed-fleet lost 12 % of
        # .110's slots in breathe and the total moved by 0.07 %.
        for k, pk in sorted(r["per_board"].items()):
            q = ref.get("per_board", {}).get(k)
            if q and pk < 0.98 * q - 50:
                bad.append(f"board {k} delivered {pk} packets against {q} in the reference")
    # the ramps run in overload, where who gets the remainder of a cycle depends on the contracts
    # of the moment: four runs of the same firmware scattered over 1 % (83.88 .. 84.74 Mbit/s)
    tol = 0.015 if profile in ("ramp", "rampdouble") else 0.005
    if ref and (ref["mbit"] - r["mbit"]) > tol * ref["mbit"]:
        bad.append(f"delivery {r['mbit']:.2f} against {ref['mbit']:.2f} Mbit/s in the reference")
    return bad


def num(v, fmt="{}"):
    """Format a figure that may be missing."""
    return "-" if v is None else fmt.format(v)


def main():
    """Print the table, the gates and the comparison; set the exit status."""
    args = sys.argv[1:]
    ref_dir = None
    if "--ref" in args:
        i = args.index("--ref")
        ref_dir = args[i + 1]
        del args[i:i + 2]
    list_disturbed = "--list-disturbed" in args
    if list_disturbed:
        args.remove("--list-disturbed")
    member_clock = "--member-clock" in args
    if member_clock:
        args.remove("--member-clock")
    if len(args) != 1:
        raise SystemExit(__doc__)
    folder = args[0]
    runs = load_pass(folder)
    if list_disturbed:
        for p in PROFILES:
            if runs.get(p) and outside_steps(runs[p]) and not member_clock:
                print(p)
        sys.exit(0)
    ref = load_pass(ref_dir) if ref_dir and os.path.abspath(ref_dir) != os.path.abspath(folder) else {}

    head = os.path.join(folder, "head.txt")
    if os.path.exists(head):
        print(open(head).read().rstrip())
    print(f"reference: {ref_dir if ref else 'none'}")
    print("time: " + ("a member of the fleet (no given time server): 'srv ppm' is the reference board's crystal against the fleet's median\n"
                      if member_clock else "the given time server\n"))
    print(f"  {'profile':<11}{'Mbit/s':>8}{'lost':>6}{'div':>5}{'lts':>5}{'lign':>6}{'nowin':>7}{'late':>7}"
          f"{'sovl':>6}{'stale':>7}{'user % min':>12}{'mean':>7}{'lock-out us':>13}{'srv ppm':>9}{'jovr':>6}{'lead':>6}   gate")
    failed = 0
    disturbed = 0
    for p in PROFILES:
        if p not in runs:
            continue
        r = runs[p]
        if r is None:
            print(f"  {p:<11} no usable recording                                                          FAIL")
            failed += 1
            continue
        bad = gate(p, r, ref.get(p), member_clock)
        outside = outside_steps(r)
        if outside and not member_clock:
            worst = max(outside, key=lambda e: abs(e[1]))
            disturbed += 1
            print(f"  {p:<11}{r['mbit']:>8.2f}{r['lost']:>6}{num(r['div']):>5}   DISTURBED, not a verdict on the firmware: "
                  f"the time server stepped {len(outside)} times (worst {worst[1]:+d} us at {worst[0]}, "
                  f"{worst[2]} boards followed); rerun this profile")
            continue
        back = [e for e in r["steps"] if e[3] == "given"]
        failed += 1 if bad else 0
        fill = "" if r["fill"] is None else ("  slots full" if r["fill"] else "  SLOTS MISSING")
        print(f"  {p:<11}{r['mbit']:>8.2f}{r['lost']:>6}{num(r['div']):>5}{num(r['lts']):>5}{num(r['lign']):>6}"
              f"{num(r['nowin']):>7}{num(r['late']):>7}{num(r['sovl']):>6}{num(r['stale']):>7}"
              f"{num(r['share_min'], '{:.2f}'):>12}{num(r['share_mean'], '{:.2f}'):>7}{num(r['lockout_max']):>13}"
              f"{num(r['srv_ppm'], '{:+.1f}'):>9}{num(r.get('jovr')):>6}{num(r.get('on_lead')):>6}"
              f"   {'ok' if not bad else 'FAIL: ' + '; '.join(bad)}{fill}"
              + (f"  (+{r['extra']} board(s) outside the node list)" if r.get("extra") else "")
              + "".join(f"  (return to the given time server at {e[0]}: step {e[1]:+d} us, {e[2]} boards)" for e in back))
    if ref:
        print(f"\n  against the reference ({ref_dir}):")
        print(f"  {'profile':<11}{'Mbit/s':>10}{'user % mean':>16}{'user % min':>16}{'lock-out us':>20}{'late':>14}")
        for p in PROFILES:
            r, q = runs.get(p), ref.get(p)
            if not r or not q:
                continue

            def pair(k, fmt):
                """Format 'reference -> this pass' for one figure."""
                if r.get(k) is None or q.get(k) is None:
                    return "-"
                return f"{fmt.format(q[k])} -> {fmt.format(r[k])}"
            print(f"  {p:<11}{pair('mbit', '{:.2f}'):>10}{pair('share_mean', '{:.2f}'):>16}"
                  f"{pair('share_min', '{:.2f}'):>16}{pair('lockout_max', '{}'):>20}{pair('late', '{}'):>14}")
    if failed:
        print(f"\n  verdict: {failed} profile(s) FAILED" + (f", {disturbed} disturbed" if disturbed else ""))
        sys.exit(1)
    if disturbed:
        print(f"\n  verdict: INCOMPLETE, {disturbed} profile(s) disturbed by the time server; the others pass")
        sys.exit(2)
    print("\n  verdict: PASS")
    sys.exit(0)


if __name__ == "__main__":
    main()

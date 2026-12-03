#!/usr/bin/env python3
"""Who keeps the fleet's time, per board over time. From one recording, files only.

Sources (every one is optional; what is missing is said, not guessed):

  status.log     the 5 s status poll.  Keys of DESIGN.md section 5, appended by the member time
                 server:  tsrc  clock source   0 never, 1 given, 2 member, 3 own, 4 lost
                          tsrv  the status the node declares in its announces (0..3)
                          tsip  last octet of the server asked, 0 = none
                          tchg  its part in a change of the fleet's time: 0 none, 1/2 it leads
                                (flag down/up), 3/4 it follows, 5 it noticed a step of the
                                given server's time
                          tcn   steps of such a change it has added to its clock
  9000.log       one status line per published sync result, with the same three keys; finer
                 than the poll around a hand-over, and it carries off= (the clock offset), so
                 the size of the clock step a hand-over cost is read here.
  announces.csv  every announce heard by the PC (3 per board and epoch). Column time_server
                 (the announce's byte 20) once berps_debugger.py records it; the announce's
                 source address is the server's address. From wire version 7 on its bit 3 (+8)
                 is the change flag; it is read apart from the status. The epoch column is used as well:
                 epoch - PC time / 500 ms tells which TIME LINE a board is on, as a distance
                 from the PC's time. Whose line it is says tsrc, not the distance: a given
                 server may run apart from the PC's time.
  events.txt     the resets the runner made (churn), printed for orientation.

Sections printed:
  1  per board: runs of equal (clock source, declared status, server asked)   [status + :9000]
  2  declared status per board from the announces, and the fallback server that comes first
     over time (the lowest serving node in election order: largest priority value; ties by
     address here, by UID in the firmware). The fleet asks it only while tsip names it.
  3  who asks whom: every change of tsip per board, and the clock step across it (off=), per
     pair of old and new server. The time printed is that of the first observation after the
     change: the status poll runs every 5 s and the :9000 log keeps to one set per 8 s.
  4  time lines: how many the fleet is on, and every board that changed its line without a reboot
  5  --expect given | member | fails: the observations against the configuration, as an exit
     status. given: the given time server answers throughout. member: there is none. fails:
     it serves at the start and at the end and is away in between.
  6  changes of the fleet's time: per step, the boards that added it (tcn) and the window in
     which all of them did, from the last observation before and the first after on each
     board; with announces.csv also from the change flags, which bound it per board to the
     gap between two announces.

Exit status without --expect: 0. With --expect: 0 as expected, 1 not as expected, 2 the keys
are not in the recording (firmware before the member time server), 3 a board reported the
GIVEN server as its source in a member run, or none reported a member in a fails run: the run
was not what --expect names.

Usage: timeserver_trace.py [--expect given|member|fails] [--given OCTET] [--all] <recording dir>
       --given: last octet of the given time server (default 250)
       --all:   print every run of section 1 (default: at most 12 per board)
"""
import collections
import csv
import datetime
import json
import os
import re
import sys

KV = re.compile(r"(\w+)=(\S+)")
STAMP = re.compile(r"^(\d\d):(\d\d):(\d\d)\.(\d+)")
SRC_NAME = {"0": "never", "1": "given", "2": "member", "3": "own", "4": "lost"}
SRV_NAME = {"0": "no", "1": "serves/given", "2": "serves/member", "3": "serves/own",
            "5": "claims/given", "6": "claims/member", "7": "claims/own"}
CHANGE_FLAG = 8       # BERPS_TIME_SERVER_CHANGE in the announce's status byte
EPOCH_US = 500000
HOLD_S = 1.0          # BERPS_TIME_SERVER_HOLD_EPOCHS (2) * 500 ms: a server not heard for this long is gone
LINE_TOL = 2          # epochs: boards within this of each other are on one time line
WRAP = 1 << 32


def octet(ip):
    """Last octet of a dotted address as an int."""
    return int(ip.rsplit(".", 1)[1])


def wrap32(v):
    """A difference of two off= values: the log prints the low 32 bits of the offset."""
    return ((v + (1 << 31)) % WRAP) - (1 << 31)


def load_start(d):
    """Unix time of the recording's start, or None.

    Args:
        d: recording folder.
    Returns:
        start_unix of record.json, else the first stamp of status.log, else None.
    """
    try:
        return float(json.load(open(os.path.join(d, "record.json")))["start_unix"])
    except (OSError, ValueError, KeyError):
        pass
    try:
        with open(os.path.join(d, "status.log")) as f:
            return float(f.readline().split()[0])
    except (OSError, ValueError, IndexError):
        return None


def load_status(d):
    """status.log -> list of (unix time, ip, kv dict), in file order."""
    out = []
    path = os.path.join(d, "status.log")
    if not os.path.exists(path):
        return out
    for ln in open(path, errors="replace"):
        f = ln.split()
        if len(f) < 4 or f[2] != "stat":
            continue
        try:
            out.append((float(f[0]), f[1], dict(x.split("=", 1) for x in f[3:] if "=" in x)))
        except ValueError:
            continue
    return out


def load_log(d, start):
    """Status lines of 9000.log -> list of (unix time, ip, kv dict), in file order.

    The log stamps are times of day; the recording's start gives the day.

    Args:
        d: recording folder.
        start: unix time of the recording's start, or None (then times count from midnight).
    """
    out = []
    path = os.path.join(d, "9000.log")
    if not os.path.exists(path):
        return out
    day0 = 0.0
    if start is not None:
        day0 = datetime.datetime.fromtimestamp(start).replace(hour=0, minute=0, second=0, microsecond=0).timestamp()
    for ln in open(path, errors="replace"):
        if " cnt=" not in ln or " off=" not in ln:
            continue
        m = STAMP.match(ln)
        if not m:
            continue
        h, mi, s, frac = m.groups()
        t = day0 + int(h) * 3600 + int(mi) * 60 + int(s) + int(frac) / (10 ** len(frac))
        if start is not None and t < start - 3600:
            t += 86400                                   # the recording crossed midnight
        kv = dict(KV.findall(ln))
        if "ip" in kv:
            out.append((t, kv["ip"], kv))
    return out


def load_announces(d):
    """announces.csv -> (rows, has_time_server, flags).

    Returns:
        rows: list of (unix time, ip, priority, epoch, time_server or None), in file order;
              time_server without the change flag.
        has_time_server: the file has the time_server column.
        flags: list of (unix time, ip, change flag set), in file order.
    """
    rows, flags = [], []
    path = os.path.join(d, "announces.csv")
    if not os.path.exists(path):
        return rows, False, flags
    with open(path, errors="replace") as fh:
        rd = csv.DictReader(fh)
        has = "time_server" in (rd.fieldnames or [])
        for r in rd:
            try:
                ts = r.get("time_server")
                ts = int(ts) if ts not in (None, "") else None
                t = int(r["t_unix_us"]) / 1e6
                rows.append((t, r["ip"], int(r["pri"]), int(r["epoch"]),
                             ts & ~CHANGE_FLAG if ts is not None else None))
                if ts is not None:
                    flags.append((t, r["ip"], bool(ts & CHANGE_FLAG)))
            except (ValueError, KeyError, TypeError):
                continue
    return rows, has, flags


def runs(obs):
    """Runs of equal state.

    Args:
        obs: list of (t, state), time ordered.
    Returns:
        list of [t_first, t_last, state, observations].
    """
    out = []
    for t, st in obs:
        if out and out[-1][2] == st:
            out[-1][1] = t
            out[-1][3] += 1
        else:
            out.append([t, t, st, 1])
    return out


def rel(t, start):
    """A time as seconds after the recording's start, for printing."""
    return f"{t - (start or 0.0):+8.1f}s"


def section_states(stat, log, start, show_all):
    """Section 1: per board, the runs of (tsrc, tsrv, tsip) seen in status.log and 9000.log.

    Returns:
        (dict ip -> time ordered list of (t, tsrc, tsrv, tsip, source), keys present?)
    """
    per = collections.defaultdict(list)
    for src, rows in (("stat", stat), ("log", log)):
        for t, ip, kv in rows:
            if all(k in kv for k in ("tsrc", "tsrv", "tsip")):  # a line cut off in between is no observation
                per[ip].append((t, kv["tsrc"], kv["tsrv"], kv["tsip"], src))
    print("  1  clock source, declared status, server asked: per board, from status.log and 9000.log")
    if not per:
        seen = collections.Counter()
        for t, ip, kv in stat:
            seen[(ip, kv.get("sync", "?"), kv.get("mem", "?"))] += 1
        print("     the keys tsrc / tsrv / tsip are not in this recording (firmware before the member time server).")
        print("     What the old keys say (status.log):  board  sync  mem  polls")
        for (ip, sy, me), n in sorted(seen.items(), key=lambda x: (octet(x[0][0]), x[0][1:])):
            print(f"       .{octet(ip):<5} {sy:>4} {me:>4} {n:>6}")
        return per, False
    for ip in sorted(per, key=octet):
        rows = sorted(per[ip])
        per[ip] = rows
        rr = runs([(t, (a, b, c)) for t, a, b, c, _ in rows])
        print(f"     .{octet(ip)}: {len(rows)} observations, {len(rr)} runs")
        shown = rr if show_all or len(rr) <= 12 else rr[:6] + [None] + rr[-5:]
        for r in shown:
            if r is None:
                print(f"         ... {len(rr) - 11} more runs (--all prints them)")
                continue
            a, b, (sc, sv, si), n = r
            print(f"       {rel(a, start)} .. {rel(b, start)}  clock={SRC_NAME.get(sc, sc):<7} declares={SRV_NAME.get(sv, sv):<14}"
                  f" asks={'-' if si in ('0', '?') else '.' + si:<5} ({n} obs)")
    return per, True


def lower(a, b):
    """Is server a lower than server b in the election order? (priority, octet) pairs.

    The firmware breaks a priority tie by the 12-byte UID; the PC sees only the address, so a
    tie is broken by the address here and said so in the output.
    """
    return (a[0], -a[1]) > (b[0], -b[1])


def section_declared(ann, has_ts, start, events):
    """Section 2: declared status per board from the announces, and the first fallback server over time.

    Returns:
        list of changes (t, old server octet or None, new server octet or None).
    """
    print("  2  declared status in the announces (byte 20), and the fallback server that comes first")
    if not ann:
        print("     no announces.csv")
        return []
    if not has_ts:
        print("     announces.csv has no time_server column (recorded by a berps_debugger.py before the edit, or wire version 5).")
        return []
    per = collections.defaultdict(list)
    pri = {}
    for t, ip, p, _ep, ts in ann:
        per[ip].append((t, ts))
        pri[ip] = p
    for ip in sorted(per, key=octet):
        rr = runs(per[ip])
        if len(rr) == 1 and rr[0][2] in (0, None):
            continue
        txt = ", ".join(f"{rel(a, start).strip()} {SRV_NAME.get(str(st), st)}" for a, _b, st, _n in rr[:10])
        print(f"     .{octet(ip)} (priority {pri[ip]}): {txt}" + (f", ... {len(rr) - 10} more" if len(rr) > 10 else ""))
    quiet = [octet(ip) for ip in per if all(st in (0, None) for _t, st in per[ip])]
    print(f"     never declared a status: {', '.join('.' + str(o) for o in sorted(quiet)) or 'nobody'}")

    heard = {}                      # octet -> (last heard, priority, status)
    ref, handovers = None, []
    for t, ip, p, _ep, ts in ann:
        o = octet(ip)
        if ts:
            heard[o] = (t, p, ts)
        else:
            heard.pop(o, None)
        live = {k: v for k, v in heard.items() if t - v[0] < HOLD_S}
        best = None
        for k, v in live.items():
            if best is None or lower((v[1], k), (live[best][1], best)):
                best = k
        if best != ref:
            if t - ann[0][0] >= 1.0:        # before that: the order in which the first announces arrived
                handovers.append((t, ref, best))
            ref = best
    print(f"     the fallback server that comes first (lowest serving node heard within {HOLD_S:.0f} s; "
          f"asked only while tsip names it): {len(handovers)} changes after the first second")
    ev = sorted(events)
    for t, old, new in handovers[:40]:
        near = [e for e in ev if -1.0 <= t - e[0] <= 15.0]
        why = f"   <- {near[-1][1]} {near[-1][2]} {t - near[-1][0]:.1f} s before" if near else ""
        print(f"       {rel(t, start)}  {'none' if old is None else '.' + str(old):>5} -> {'none' if new is None else '.' + str(new):<5}{why}")
    if len(handovers) > 40:
        print(f"       ... {len(handovers) - 40} more")
    return handovers


def section_asks(per, log, start):
    """Section 3: every change of the server asked per board, and the clock step across it.

    Args:
        per: dict ip -> list of (t, tsrc, tsrv, tsip, source) from section 1.
        log: status lines of 9000.log (they carry off=).
    """
    print("  3  who asks whom: changes of tsip per board, and the clock step across the change (off=, :9000)")
    if not per:
        print("     needs the tsip key")
        return
    offs = collections.defaultdict(list)
    for t, ip, kv in log:
        if "off" in kv and "tsip" in kv:
            try:
                offs[ip].append((t, int(kv["off"]), kv["tsip"], int(kv.get("cnt", 0))))
            except ValueError:
                continue
    changes, steps = [], []
    for ip in sorted(per, key=octet):
        prev = None
        for t, _sc, _sv, si, _src in per[ip]:
            if prev is not None and si != prev:
                changes.append((t, octet(ip), prev, si))
            prev = si
        for (t0, o0, s0, c0), (t1, o1, s1, c1) in zip(offs[ip], offs[ip][1:]):
            if s0 != s1 and c1 > c0:                     # the server changed and the board did not reboot
                steps.append((t1, octet(ip), s0, s1, wrap32(o1 - o0), t1 - t0))
    if not changes:
        print("     no board changed the server it asks")
    def name(si):
        """Text for a tsip value: '-' for nobody."""
        return "-" if si == "0" else "." + si

    for t, o, a, b in sorted(changes)[:60]:
        print(f"       {rel(t, start)}  .{o:<4} {name(a)} -> {name(b)}   (first observation)")
    if len(changes) > 60:
        print(f"       ... {len(changes) - 60} more")
    if steps:
        print(f"     clock step across a change of server, {len(steps)} cases between two :9000 lines, per pair:")
        pairs = collections.defaultdict(list)
        for st in steps:
            pairs[(st[2], st[3])].append(st)
        for (a, b), rows in sorted(pairs.items(), key=lambda kv: min(r[0] for r in kv[1])):
            val = sorted(r[4] for r in rows)
            print(f"       {name(a)} -> {name(b)}: {len(rows)} cases, median {val[len(val) // 2]:+d} us, "
                  f"from {val[0]:+d} to {val[-1]:+d} us")
        for t, o, a, b, st, dt in sorted(steps, key=lambda s: -abs(s[4]))[:5]:
            print(f"       {rel(t, start)}  .{o:<4} {name(a)} -> {name(b)}  step {st:+d} us over {dt:.1f} s"
                  + ("   (a LEAP: more than one sub-epoch)" if abs(st) > EPOCH_US // 3 else ""))


def section_lines(ann, log, start):
    """Section 4: the time lines the fleet is on, from the announces' epoch numbers.

    Returns:
        (time lines at the start, time lines at the end, leaps without a reboot)
    """
    print("  4  time lines: announce epoch minus PC time / 500 ms (0 = the PC's time; whose line it is says tsrc)")
    if not ann:
        print("     no announces.csv")
        return None, None, 0
    reboots = collections.defaultdict(list)
    last_cnt = {}
    for t, ip, kv in log:
        try:
            c = int(kv.get("cnt", 0))
        except ValueError:
            continue
        if ip in last_cnt and c < last_cnt[ip]:
            reboots[ip].append(t)
        last_cnt[ip] = c
    per = collections.defaultdict(list)
    for t, ip, _p, ep, _ts in ann:
        per[ip].append((t, ep - int(t * 1e6) // EPOCH_US))
    leaps, t_lo, t_hi = [], min(r[0] for r in ann), max(r[0] for r in ann)
    first, last = {}, {}
    for ip, v in per.items():
        first[ip] = v[0][1] if v[0][0] - t_lo < 2.0 else None
        last[ip] = v[-1][1] if t_hi - v[-1][0] < 2.0 else None
        for (t0, s0), (t1, s1) in zip(v, v[1:]):
            if abs(s1 - s0) > LINE_TOL:
                rebooted = any(t0 - 1.0 <= r <= t1 + 20.0 for r in reboots[ip]) or (t1 - t0) > 2.0
                leaps.append((t1, octet(ip), s0, s1, rebooted))

    def count(skews):
        """Number of time lines among the boards' skews (within LINE_TOL epochs of each other)."""
        vals = sorted(s for s in skews.values() if s is not None)
        n, prev = 0, None
        for s in vals:
            if prev is None or s - prev > LINE_TOL:
                n += 1
            prev = s
        return n, vals

    n0, v0 = count(first)
    n1, v1 = count(last)
    for label, n, vals in (("first", n0, v0), ("last", n1, v1)):
        if vals:
            where = "the PC's time" if abs(vals[len(vals) // 2]) <= LINE_TOL else f"{vals[len(vals) // 2]:+d} epochs from the PC's time"
            print(f"     {label} 2 s: {len(vals)} boards on {n} time line{'s' if n != 1 else ''}; the median board is on {where}")
    hard = [x for x in leaps if not x[4]]
    print(f"     changes of time line: {len(leaps)}, of them without a reboot or a silence of the board (LEAPS): {len(hard)}")
    for t, o, s0, s1, rb in leaps[:20]:
        print(f"       {rel(t, start)}  .{o:<4} {s0:+d} -> {s1:+d} epochs" + ("   (after a reboot or a silence)" if rb else "   LEAP"))
    return n0, n1, len(hard)


def expect(mode, given, per, ann, has_ts, lines):
    """Section 5: the observations against the configuration.

    Args:
        mode: 'given' (the given time server answers), 'member' (there is none) or 'fails'
            (it serves at the start and at the end, a member in between).
        given: last octet of the given time server.
        per: dict ip -> list of (t, tsrc, tsrv, tsip, source).
        ann: announce rows.
        has_ts: announces.csv has the time_server column.
        lines: (time lines at start, at end, leaps) from section 4.
    Returns:
        exit status (see the module text).
    """
    what = {"given": "the given time server serves", "member": "no given time server, a member serves",
            "fails": "the given time server serves, is away, and serves again"}[mode]
    print(f"  5  expectation: {what}")
    if not per:
        print("     cannot judge: the keys are not in the recording")
        return 2
    bad = []
    seen = collections.Counter(sc for rows in per.values() for _t, sc, _sv, _si, _s in rows)
    final = {ip: rows[-1] for ip, rows in per.items()}
    if seen.get("4"):
        bad.append(f"{seen['4']} observations with a lost clock (tsrc=4)")
    if mode == "fails":
        if not seen.get("2"):
            print("     NOT a run in which the given time server failed: no board reported a member as its source")
            return 3
        early = sorted(octet(ip) for ip, rows in per.items() if rows[0][1] != "1")
        if early:
            bad.append("at the start not on the given server: " + ", ".join(f".{o}" for o in early))
        if lines[0] not in (None, 1) or lines[1] not in (None, 1):
            bad.append(f"the fleet is on {lines[0]} time lines at the start and {lines[1]} at the end")
    if mode in ("given", "fails"):
        for code in (("2", "3") if mode == "given" else ()):
            if seen.get(code):
                bad.append(f"{seen[code]} observations on {'a member' if code == '2' else 'its own'} clock "
                           f"although the given server serves")
        wrong = [octet(ip) for ip, r in final.items() if r[1] != "1" or r[3] != str(given)]
        if wrong:
            bad.append("at the end not on the given server: " + ", ".join(f".{o}" for o in sorted(wrong)))
        serving = sorted(octet(ip) for ip, r in final.items() if r[2] != "0")
        if [r[2] for r in final.values() if r[2] not in ("0", "1")]:
            bad.append("a node declares a status other than 0 or 1")
        if len(serving) != 2:
            bad.append(f"{len(serving)} nodes declare a status at the end (two expected): {serving}")
        print(f"     serving at the end: {', '.join('.' + str(o) for o in serving) or 'nobody'}")
    else:
        if seen.get("1"):
            who = sorted({octet(ip) for ip, rows in per.items() if any(r[1] == "1" for r in rows)})
            print(f"     NOT without the given time server: {seen['1']} observations with tsrc=1 on {', '.join('.' + str(o) for o in who)}")
            return 3
        own = sorted(octet(ip) for ip, r in final.items() if r[1] == "3")
        if len(own) != 1:
            bad.append(f"{len(own)} boards on their own clock at the end (one expected): {own}")
        else:
            ref = own[0]
            ok_ask = {str(ref), str(given)}                 # tsip may show the retry of the given server
            stray = sorted(octet(ip) for ip, r in final.items() if octet(ip) != ref and (r[1] != "2" or r[3] not in ok_ask))
            if stray:
                bad.append(f"at the end not following .{ref}: " + ", ".join(f".{o}" for o in stray))
            decl = {octet(ip): int(r[2]) for ip, r in final.items()}
            if decl.get(ref, 0) & 3 != 3:
                bad.append(f"the reference .{ref} declares {decl.get(ref)}, not its own clock")
            claims = decl.get(ref, 0) & 4
            standby = sorted(o for o, v in decl.items() if o != ref and v & 3 == 2)
            want = 2 if claims else 1       # the fallback servers that are not the reference
            if len(standby) != want:
                bad.append(f"{len(standby)} nodes declare a member's clock at the end ({want} expected): {standby}")
            print(f"     reference at the end: .{ref}; standby: {', '.join('.' + str(o) for o in standby) or 'none'}")
        if lines[0] not in (None, 1) or lines[1] not in (None, 1):
            bad.append(f"the fleet is on {lines[0]} time lines at the start and {lines[1]} at the end")
    if lines[2]:
        bad.append(f"{lines[2]} leaps of a board's time line without a reboot")
    if not has_ts and ann:
        print("     note: announces.csv has no time_server column, the declared status was read from tsrv only")
    if bad:
        for b in bad:
            print(f"     NOT AS EXPECTED: {b}")
        return 1
    print("     as expected")
    return 0


def section_changes(stat, log, flags, start):
    """Section 6: the changes of the fleet's time, from tcn and from the change flags.

    Every board adds the step of a change in the same cycle job. The PC sees that through two
    keyholes: tcn in the status lines (the count of steps added), and the change flag of the
    announces, which a board takes down when it has added the step. Each bounds the instant
    per board by the last observation before and the first after; if the bounds of all
    boards have a common part, the recording does not contradict one instant.

    Args:
        stat, log: the status replies and the :9000 status lines, (unix time, ip, kv dict).
        flags: list of (unix time, ip, change flag set) from the announces.
        start: unix time of the recording's start, or None.
    """
    print("  6  changes of the fleet's time: steps added (tcn), and the change flag of the announces")
    obs = collections.defaultdict(list)
    for rows in (stat, log):
        for t, ip, kv in rows:
            if kv.get("tcn", "").isdigit():
                obs[ip].append((t, int(kv["tcn"])))
    if not obs:
        print("     no tcn in the recording (firmware before the change of the fleet's time)")
        return
    steps = collections.defaultdict(dict)        # step number -> ip -> (last before, first after)
    for ip, rr in obs.items():
        rr.sort()
        for (t0, n0), (t1, n1) in zip(rr, rr[1:]):
            for k in range(n0 + 1, n1 + 1):
                steps[k][ip] = (t0, t1)
    final = collections.Counter(rr[-1][1] for rr in obs.values())
    print("     steps added at the end: " + ", ".join(f"{n} on {c} boards" for n, c in sorted(final.items())))
    for k in sorted(steps):
        lo = max(v[0] for v in steps[k].values())
        hi = min(v[1] for v in steps[k].values())
        verdict = (f"all within {rel(lo, start).strip()} .. {rel(hi, start).strip()}" if lo <= hi
                   else f"NOT ONE INSTANT: a board still had the old count at {rel(lo, start).strip()}, "
                        f"another the new one at {rel(hi, start).strip()}")
        print(f"     step {k}: {len(steps[k])} boards; {verdict}")
    if not any(f for _t, _ip, f in flags):
        print("     no change flag in the announces" if flags else "     no announces.csv: the flags are not seen")
        return
    per = collections.defaultdict(list)
    for t, ip, f in flags:
        per[ip].append((t, f))
    downs = []                                   # (last flagged, first without the flag, ip)
    for ip, rr in per.items():
        for (t0, f0), (t1, f1) in zip(rr, rr[1:]):
            if f0 and not f1:
                downs.append((t0, t1, ip))
    downs.sort()
    groups = []
    for dn in downs:
        if groups and dn[0] - groups[-1][0][0] < 8.0:
            groups[-1].append(dn)
        else:
            groups.append([dn])
    for g in groups:
        lo = max(x[0] for x in g)
        hi = min(x[1] for x in g)
        ups = [min(t for t, f in per[x[2]] if f and x[0] - 60.0 < t <= x[0]) for x in g]
        text = (f"all between {rel(lo, start).strip()} and {rel(hi, start).strip()}" if lo <= hi
                else f"NOT ONE INSTANT: {rel(lo, start).strip()} against {rel(hi, start).strip()}")
        print(f"     flags of {len(g)} boards up from {rel(min(ups), start).strip()}, down: {text}")


def main():
    """Print the six sections for one recording and set the exit status."""
    args = sys.argv[1:]
    mode, given, show_all = None, 250, False
    while args and args[0].startswith("--"):
        a = args.pop(0)
        if a == "--expect" and args:
            mode = args.pop(0)
        elif a == "--given" and args:
            given = int(args.pop(0))
        elif a == "--all":
            show_all = True
        else:
            raise SystemExit(__doc__)
    if len(args) != 1 or mode not in (None, "given", "member", "fails"):
        raise SystemExit(__doc__)
    d = args[0]
    start = load_start(d)
    stat = load_status(d)
    log = load_log(d, start)
    ann, has_ts, flags = load_announces(d)
    events = []
    try:
        for ln in open(os.path.join(d, "events.txt")):
            f = ln.split()
            if len(f) >= 4:
                events.append((float(f[0]), f[1], f[2]))
    except (OSError, ValueError):
        pass
    span = (max([r[0] for r in stat] + [r[0] for r in log] + [r[0] for r in ann] + [start or 0.0]) - (start or 0.0))
    print(f"{os.path.basename(d.rstrip('/'))}: {len(stat)} status replies, {len(log)} :9000 status lines, "
          f"{len(ann)} announces, {span:.0f} s; times are seconds after the recording's start")
    for t, act, board in events:
        print(f"     event {rel(t, start)}  {act} {board}")
    per, _have = section_states(stat, log, start, show_all)
    section_declared(ann, has_ts, start, events)
    section_asks(per, log, start)
    lines = section_lines(ann, log, start)
    rc = 0
    if mode:
        rc = expect(mode, given, per, ann, has_ts, lines)
    section_changes(stat, log, flags, start)
    sys.exit(rc)


if __name__ == "__main__":
    main()

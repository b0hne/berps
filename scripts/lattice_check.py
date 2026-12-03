#!/usr/bin/env python3
"""Does the lattice hold, and is every planned send tick sent? From one recording.

Slot borders and frames sit on one lattice of BERPS_TICK_CENTI_US (123.05 us) anchored at the
cycle boundary. Three views, each from a different source:

  1  THE SEND PATH HOLDS THE LATTICE                                    (pkt_ts.bin, sender's stamp)
     Every data frame carries the sender's corrected clock, read the instant before the frame
     is handed to the stack. Its position in the cycle minus its lattice edge is the wake-up of
     the sender plus the stamp itself: a few microseconds, never negative. Per board: median,
     99th, 99.9th percentile and the worst; frames more than 25 us after their edge are listed
     as late wakes, frames more than half a tick (61 us) from their edge are OFF THE LATTICE.
     Edges are whole microseconds, round(k * 123.05), as in the firmware.
     The cycle job makes a new sync result the clock 500 us before the cycle boundary
     (BERPS_CYCLE_LEAD_US). A slot that is still running then sends its last ticks on timer
     targets of the old clock and stamps them with the new one, so those frames show the size
     of the clock correction, not a late send. They are listed on their own ('after the latch').
     This view cannot see a clock that is wrong: that is view 3.

  2  EVERY PLANNED SEND TICK IS SENT                        (pkt_ts.bin, digests.csv, 9000.log)
     From outside, per board and cycle, the ticks that carry a frame:
       skipped     a tick inside the slot's run without a frame, with consecutive sequence
                   numbers around it: the sender left it out.
       lost on way the same with a sequence gap: sent, and lost behind the board (the sink's
                   loss count has it too). Not the send path's fault, listed for completeness.
       doubled     two frames on one tick.
       late start  (not counted within 15 s after the node's reboot: a joining node starts as
                   soon as it can) cycles with the same schedule digest give a node the same slot. A slot whose
                   first frame sits on a later tick than in the other cycles of that schedule
                   started late; the ticks before it were planned and not sent. Cycles the sink
                   has no digest for (a single node sending) are held against the node's slot
                   before and after.
                   A slot in the cycle's last ticks whose first frame carries a clock
                   correction (see view 1) can read one tick late; that is not counted.
       silent      cycles of a schedule the node sends in, without a frame of the node. A node
                   with nothing to send is silent too, so this column is information only; a
                   slot that was planned and not opened is counted by the board (nowin, lign).
     Ticks given up at the END of a slot cannot be told from outside from a node that had
     nothing more to send. For those the boards' own counters are read (reset-aware):
       shw  frames left when the window closed          shr  frames left when the TX ring was full
       late slots that missed tick 0                     nowin slots whose window never opened
       lign lead wakes ignored    lts slots given to a sync burst    jovr cycle jobs that overran
       uns  ticks of a granted slot that carried no frame although a frame was offered: the
            exact 'in schedule, not sent' (firmware from 2026-09-22; listed where reported)
     Growth within 15 s after a board's reboot is start-up (a joining node sends as soon as it
     can and sheds what does not fit) and is listed apart.
     shb (frames beyond the slot's border) is demand above the contract: the scheduler's part.

  3  THE BOARDS AGREE WHERE THE LATTICE IS                                  (la_*.vcd, 1 us samples)
     Every board pulses a pin at its cycle boundary, the lattice's anchor. A logic analyzer
     records the pins of the boards wired to it, so the spread of the pulses inside one cycle
     is the disagreement of the boards' clocks in true time, without any board's or the PC's
     clock in the measurement. Per analyzer: each board against the median of its group, and
     the spread (latest minus earliest board) per cycle. One tick is 123 us. A pulse more than
     1 ms from the group is a board that is booting or not synced; those are counted apart.
     Information only: it measures the clock discipline, which no send path can repair.

  4  THE TASKS WAKE IN TIME                       (9000.log: 'wake', 'pass', 'rxs' and status lines)
     The boards' own probes (BERPS_WAKE_PROBE builds), differenced reset-aware over the recording:
       timer     compare event -> first instruction of the TIM2 handler
       send      tick interrupt (CH3) -> sender running again. View 1 has the same from outside for
                 every frame, and splits it: first frame of a slot (woken by the slot start, CH2)
                 against the frames inside the slot (CH3).
       deriving  lead interrupt (CH4, 500 us before the boundary) -> cycle task running, then how
                 long the cycle job takes (drain of the announce FIFO, build of the schedule). The
                 job has to fit into the lead: margin = lead - worst wake - worst job; jovr counts
                 the jobs that did not fit.
       sync      arrival interrupt of a sync reply -> the input thread has the frame (the arrival
                 time itself is the interrupt's stamp, so this delay does not enter the offset);
                 round trip picked per burst (the smallest of eight) and the spread inside the
                 burst; exchanges answered per burst; bursts that overlapped a slot start (sovl),
                 slots given to a burst (lts); the clock correction per sync (the sawtooth of view 3).
     Histogram percentiles are upper bin edges. Information only, except jovr (counted in view 2).

Not used: the sink's arrival stamps. The link to the sink is 99.92 % full, the switch re-times
every frame behind a queue of a few frames, so arrivals say little about when a frame was sent.

Exit status 1 if a frame is off the lattice, a planned tick is missing, or a board counter of
view 2 grew outside a start-up. Needs numpy. Reads files only, so it can run on a recording
that is still being written.

Usage: lattice_check.py [--trim CYCLES] [--no-la] <recording dir> [more ...]
       --trim: cycles ignored at both ends of the recording (default 2; a cut slot is no hole)
"""
import collections
import datetime
import csv
import glob
import json
import os
import re
import sys

import numpy as np

CYCLE_US = 33000
TICK_CENTI = 12305
TICKS = CYCLE_US * 100 // TICK_CENTI            # 268 whole ticks in a cycle
LATCH_US = CYCLE_US - 500                       # the cycle job: BERPS_CYCLE_LEAD_US before the boundary
EARLY_US = 40                                   # a stamp up to this far BEFORE an edge still belongs to it
LATE_WAKE_US = 25                               # listed
OFF_US = TICK_CENTI // 200                      # half a tick: counted as off the lattice
STARTUP_S = 15.0
FAR_US = 1000.0
REC = np.dtype([("uid", "<u4"), ("seq", "<u4"), ("tx", "<u8"), ("rx", "<u8")])
KV = re.compile(r"(\w+)=(\S+)")
STAMP = re.compile(r"^(\d\d):(\d\d):(\d\d)\.(\d+)")
BOARD_COUNTERS = ("shw", "shr", "late", "nowin", "lign", "lts", "uns")   # uns: where the firmware reports it
HERE = os.path.dirname(os.path.abspath(__file__))


def edges():
    """Lattice edges inside one cycle, in whole microseconds, as the firmware rounds them."""
    k = np.arange(0, TICKS + 1, dtype=np.int64)
    return (k * TICK_CENTI + 50) // 100


def hist_pct(hist, lo, q):
    """Value at quantile q of an integer histogram whose bin 0 stands for the value lo."""
    run = np.cumsum(hist)
    return int(np.searchsorted(run, q * run[-1])) + lo


def load_digests(d):
    """cycle -> schedule digest, from the recording's digests.csv (the majority digest of a cycle)."""
    path = os.path.join(d, "digests.csv")
    seen = collections.defaultdict(collections.Counter)
    if os.path.exists(path):
        with open(path) as f:
            for r in csv.DictReader(f):
                try:
                    seen[int(r["cycle"])][r["digest"]] += 1
                except (KeyError, ValueError, TypeError):
                    continue                     # a line still being written
    return {c: v.most_common(1)[0][0] for c, v in seen.items()}


def late_starts(sc, st, digest):
    """Slots that started on a later tick than their schedule gives them.

    Args:
        sc, st: per slot of one board its cycle and the tick of its first frame (lists).
        digest: cycle -> schedule digest.
    Returns:
        list of (cycle, ticks skipped at the start).
    """
    out = []
    groups = collections.defaultdict(list)
    for i, (ci, ti) in enumerate(zip(sc, st)):
        if ci in digest:
            groups[digest[ci]].append((ci, ti))
        elif 0 < i < len(sc) - 1 and st[i - 1] == st[i + 1] and ti > st[i - 1]:
            out.append((ci, ti - st[i - 1]))     # no digest: against the slot before and after
    for rows in groups.values():
        if len(rows) < 3:
            continue
        first = min(ti for _, ti in rows)
        out += [(ci, ti - first) for ci, ti in rows if ti > first]
    return out


def open_frames(d):
    """The recording's frame log as a memory map, or None if it is missing or empty."""
    path = os.path.join(d, "pkt_ts.bin")
    n = os.path.getsize(path) // REC.itemsize if os.path.exists(path) else 0
    return np.memmap(path, dtype=REC, mode="r", shape=(n,)) if n else None


def cycle_range(a, digest, trim):
    """First and last cycle judged in the tick view.

    A recording still being written: the digest file lags the frame log by its write buffer.
    Slots are judged only as far as the digests reach, or the neighbour rule would be used
    where cycles legitimately differ (multirate).
    """
    c_lo = int(a["tx"][0] // CYCLE_US) + trim
    c_hi = int(a["tx"][a.size - 1] // CYCLE_US) - trim
    if digest:
        c_hi = min(c_hi, max(digest))
    return c_lo, c_hi


def board_frames(a, uid_col, uid):
    """One board's frames on the lattice: (cycle, tick, phase, residual to the edge, sequence).

    A stamp up to EARLY_US before an edge belongs to that edge; a stamp in the last EARLY_US of a
    cycle belongs to tick 0 of the next one.
    """
    e = edges()
    sel = uid_col == uid
    tx = np.asarray(a["tx"][sel]).astype(np.int64)
    seq = np.asarray(a["seq"][sel]).astype(np.int64)
    cyc, ph = tx // CYCLE_US, tx % CYCLE_US
    k = np.searchsorted(e, ph + EARLY_US, side="right") - 1
    # The cycle keeps 23 us of idle after its last tick ends, so only a stamp past the
    # cycle boundary belongs to the next cycle's tick 0; a stamp inside that tail is
    # still the last tick. Testing k >= TICKS moved one frame per run into the next
    # cycle, which read as 266 skipped ticks and, through the digest group in
    # late_starts(), as 1,809 late slot starts on the board whose slot ends the cycle.
    wrap = (ph + EARLY_US) >= CYCLE_US
    k = np.minimum(k, TICKS - 1)
    cyc = np.where(wrap, cyc + 1, cyc)
    res = np.where(wrap, ph - CYCLE_US, ph - e[np.minimum(k, TICKS)])
    k = np.where(wrap, 0, k)
    return cyc, k, ph, res, seq


def late_after_exclusions(sc, st, first_ph, first_res, reboot_cycles, digest):
    """One board's late slot starts, without the two cases that are no late start.

    A slot in the cycle's last ticks is armed on the old clock and stamped on the new one
    (view 1, 'after the latch'). A forward correction of more than about 65 us pushes its first
    frame's stamp past the window that assigns a stamp to its edge, so the frame reads as the
    next tick with a residual near -40: one tick "late" that the board did not start late. And
    a node within STARTUP_S after its reboot starts as soon as it can.

    Args:
        sc, st: per slot its cycle and first tick (lists).
        first_ph, first_res: per slot the phase and residual of its first frame.
        reboot_cycles: cycles in which the board's sequence numbers restarted.
        digest: cycle -> schedule digest.
    Returns:
        (late starts counted, late starts while joining) as lists of (cycle, ticks late).
    """
    late = late_starts(sc, st, digest)
    shifted = {int(ci) for ci, fp, fr in zip(sc, first_ph, first_res)
               if fp >= LATCH_US - EARLY_US and fr <= -20}
    late = [(ci, x) for ci, x in late if not (x == 1 and ci in shifted)]
    boots = reboot_cycles.tolist()
    fresh = [(ci, x) for ci, x in late if any(0 <= ci - rc <= STARTUP_S * 1e6 / CYCLE_US for rc in boots)]
    return [row for row in late if row not in fresh], fresh


def late_ticks_per_board(d, trim=2):
    """{uid: ticks planned and not sent at late slot starts} of a recording, start-ups left out.

    The outside view of view 2, for other reports (delivery_report.py). Empty without frames.
    """
    a = open_frames(d)
    if a is None:
        return {}
    digest = load_digests(d)
    c_lo, c_hi = cycle_range(a, digest, trim)
    uid_col = np.asarray(a["uid"])
    out = {}
    for uid in np.unique(uid_col):
        cyc, k, ph, res, seq = board_frames(a, uid_col, uid)
        m = (cyc >= c_lo) & (cyc <= c_hi)
        c, t, s = cyc[m], k[m], seq[m]
        if c.size == 0:
            continue
        starts = np.concatenate(([True], c[1:] != c[:-1]))
        late, _ = late_after_exclusions(c[starts].tolist(), t[starts].tolist(), ph[m][starts],
                                        res[m][starts], c[1:][s[1:] < s[:-1]], digest)
        out[int(uid)] = sum(x for _, x in late)
    return out


def views_from_frames(d, trim):
    """Views 1 and 2 (outside half) from pkt_ts.bin, board by board.

    Args:
        d: recording folder.
        trim: cycles ignored at both ends of the recording for the tick view.
    Returns:
        number of findings (frames off the lattice + planned ticks missing), or None without frames.
    """
    a = open_frames(d)
    if a is None:
        print(f"{d}: no frames")
        return None
    n = a.size
    e = edges()
    uid_col = np.asarray(a["uid"])
    uids = np.unique(uid_col)
    digest = load_digests(d)
    c_lo, c_hi = cycle_range(a, digest, trim)
    print(f"\n{os.path.basename(d.rstrip('/'))}: {n:,} frames, {uids.size} boards, "
          f"{c_hi - c_lo + 1 + 2 * trim:,} cycles = {(c_hi - c_lo + 1 + 2 * trim) * CYCLE_US / 60e6:.1f} min")

    rows1, rows2 = [], []
    steps = sync_steps(d)                       # for the doubles rule: each board's applied corrections
    lo_bin = -EARLY_US
    fleet_hist = np.zeros(EARLY_US + TICK_CENTI // 100 + 2, dtype=np.int64)
    first_hist = np.zeros_like(fleet_hist)
    latch_n = latch_stepped = latch_slots = 0
    latch_sizes = []
    findings = 0
    for uid in uids:
        cyc, k, ph, res, seq = board_frames(a, uid_col, uid)

        # --- view 1 ---
        before = ph < (LATCH_US - EARLY_US)
        r = res[before]
        hist = np.bincount(np.clip(r - lo_bin, 0, fleet_hist.size - 1), minlength=fleet_hist.size)
        fleet_hist += hist
        head = np.concatenate(([True], cyc[1:] != cyc[:-1]))      # first frame of a slot: woken by CH2
        first_hist += np.bincount(np.clip(res[before & head] - lo_bin, 0, fleet_hist.size - 1),
                                  minlength=fleet_hist.size)
        late_wake = int(np.count_nonzero(r > LATE_WAKE_US))
        off = int(np.count_nonzero(np.abs(r) > OFF_US))
        findings += off
        rows1.append((uid, r.size, hist_pct(hist, lo_bin, 0.5), hist_pct(hist, lo_bin, 0.99),
                      hist_pct(hist, lo_bin, 0.999), int(r.max()), int(r.min()), late_wake, off))
        ra = res[~before]
        typical = hist_pct(hist, lo_bin, 0.5)   # the board's residual: view 1's reference for a step
        if ra.size:
            stepped = np.abs(ra - typical) > 12
            latch_n += ra.size
            latch_stepped += int(stepped.sum())
            latch_slots += np.unique(cyc[~before][stepped]).size
            latch_sizes.append(ra[stepped] - typical)

        # --- view 2, outside ---
        m = (cyc >= c_lo) & (cyc <= c_hi)
        c, t, s = cyc[m], k[m], seq[m]
        if c.size == 0:
            continue
        same = c[1:] == c[:-1]
        dt, ds = (t[1:] - t[:-1])[same], (s[1:] - s[:-1])[same]
        gap = dt > 1
        skipped = int((dt[gap & (ds == 1)] - 1).sum())
        lost = int((dt[gap & (ds > 1)] - 1).sum())
        # Two frames a tick apart in raw time, stamped either side of a backward clock
        # correction latched in the cycle's last ticks, read as one tick (view 1, 'after
        # the latch'): t477 four pairs 63-71 us apart in tick 264, t478 two more 55 and
        # 61 us apart, which a spacing threshold of half a tick still counted. The exact
        # rule is per slot: after a correction every later frame of the slot sits on the
        # new grid, one tick apart with the same shifted residual as the second frame of
        # the pair; after a genuine double (a missed tick compare, the frame sent at
        # once) the next frame is back on its tick edge. Only a pair that ends its slot
        # has no frame after it, and there the spacing rule stays the fallback.
        p = ph[m]
        rm = res[m]
        pairs = np.nonzero(same & (t[1:] == t[:-1]))[0]
        doubled = 0
        st_t, st_c = steps.get(int(uid), (np.zeros(0), np.zeros(0)))
        for i in pairs.tolist():
            if p[i] < LATCH_US - EARLY_US:
                doubled += 1                                    # before the latch: no correction can sit here
            elif i + 2 < c.size and c[i + 2] == c[i]:
                if not (t[i + 2] == t[i + 1] + 1 and abs(int(rm[i + 2]) - int(rm[i + 1])) < 12):
                    doubled += 1                                # the slot did not continue on a new grid
            else:
                # The pair ends its slot, so there is no frame after it to show the new
                # grid. The board's own sync log decides: the correction is applied by the
                # cycle job within one cycle of its status line, so a correction of at
                # least 12 us published within that window is the cause. Two geometries
                # occur (t478, board 96FAD2A6): the step lands between the two frames
                # (spacing one tick minus the step, residuals typical and typical + tick
                # - step), or just before the first one (spacing one tick, the first
                # frame early by the step, inside the grace zone that keeps it on the
                # later tick). Both leave the same trace in the log.
                when = c[i] * CYCLE_US / 1e6
                near = (st_t > when - 0.10) & (st_t < when + 0.05)
                if not np.any(np.abs(st_c[near]) >= 12):
                    doubled += 1
        reboot_cycles = c[1:][s[1:] < s[:-1]]
        starts = np.concatenate(([True], ~same))
        sc, st = c[starts].tolist(), t[starts].tolist()
        late, fresh = late_after_exclusions(sc, st, ph[m][starts], res[m][starts], reboot_cycles, digest)
        per = np.diff(np.concatenate((np.nonzero(starts)[0], [c.size])))
        mine = set(sc)
        by_digest = collections.Counter(digest[ci] for ci in sc if ci in digest)
        with_me = {g for g, cnt in by_digest.items() if cnt >= 3}
        down = set()
        for rc in reboot_cycles.tolist():
            down.update(range(rc - 400, rc + 1))
        silent = sum(1 for ci, g in digest.items()
                     if c_lo <= ci <= c_hi and g in with_me and ci not in mine and ci not in down)
        late_ticks = sum(x for _, x in late)
        findings += skipped + doubled + late_ticks
        span = f"{per.min()}" if per.min() == per.max() else f"{per.min()}..{per.max()}"
        rows2.append((uid, len(sc), t.size, span, skipped, lost, doubled, len(late), late_ticks, silent,
                      reboot_cycles.size, len(fresh)))

    print("  1  the send path holds the lattice: send stamp minus lattice edge, us")
    print(f"     {'board':<10}{'frames':>12}{'median':>8}{'p99':>6}{'p99.9':>7}{'worst':>7}{'earliest':>10}"
          f"{'late wake >' + str(LATE_WAKE_US):>15}{'off >' + str(OFF_US):>9}")
    for uid, cnt, med, p99, p999, worst, first, lw, off in rows1:
        print(f"     {uid:08X}  {cnt:>12,}{med:>8d}{p99:>6d}{p999:>7d}{worst:>7d}{first:>10d}{lw:>15,}{off:>9,}")
    tot = int(fleet_hist.sum())
    print(f"     {'fleet':<10}{tot:>12,}{hist_pct(fleet_hist, lo_bin, 0.5):>8d}{hist_pct(fleet_hist, lo_bin, 0.99):>6d}"
          f"{hist_pct(fleet_hist, lo_bin, 0.999):>7d}{max(x[5] for x in rows1):>7d}{min(x[6] for x in rows1):>10d}"
          f"{sum(x[7] for x in rows1):>15,}{sum(x[8] for x in rows1):>9,}")
    for label, h in (("first frame of a slot (woken by the slot start)", first_hist),
                     ("frames inside a slot (woken by the tick)", fleet_hist - first_hist)):
        if h.sum():
            top = int(np.nonzero(h)[0].max()) + lo_bin
            print(f"       {label:<48}{int(h.sum()):>12,}  median {hist_pct(h, lo_bin, 0.5)}, "
                  f"p99 {hist_pct(h, lo_bin, 0.99)}, p99.9 {hist_pct(h, lo_bin, 0.999)}, worst {top}")
    if latch_n:
        line = (f"     after the latch (the cycle's last {TICKS - int(np.searchsorted(e, LATCH_US - EARLY_US))} ticks): "
                f"{latch_n:,} frames, {latch_stepped:,} of them in {latch_slots:,} slots carry a clock correction")
        sizes = np.concatenate(latch_sizes) if latch_sizes else np.zeros(0)
        if sizes.size:
            line += (f" (median {np.median(np.abs(sizes)):.0f} us, largest {np.abs(sizes).max():.0f} us, "
                     f"{int((sizes > 0).sum()):,} forward / {int((sizes < 0).sum()):,} back)")
        print(line)

    print("  2  every planned send tick is sent")
    print(f"     {'board':<10}{'slots':>9}{'ticks sent':>12}{'per slot':>10}{'skipped':>9}{'lost on way':>13}{'doubled':>9}"
          f"{'late starts':>13}{'(ticks)':>9}{'silent':>9}")
    for uid, slots, ticks, span, skipped, lost, doubled, nlate, lticks, silent, reboots, nfresh in rows2:
        print(f"     {uid:08X}  {slots:>9,}{ticks:>12,}{span:>10}{skipped:>9,}{lost:>13,}{doubled:>9,}"
              f"{nlate:>13,}{lticks:>9,}{silent:>9,}"
              + (f"   ({reboots} reboots, {nfresh} late starts while joining, not counted)" if reboots else ""))
    print(f"     {'fleet':<10}{sum(x[1] for x in rows2):>9,}{sum(x[2] for x in rows2):>12,}{'':>10}"
          f"{sum(x[4] for x in rows2):>9,}{sum(x[5] for x in rows2):>13,}{sum(x[6] for x in rows2):>9,}"
          f"{sum(x[7] for x in rows2):>13,}{sum(x[8] for x in rows2):>9,}{sum(x[9] for x in rows2):>9,}")
    return findings


def seconds(line):
    """Time of day of a log line in seconds, or None if it carries no stamp."""
    m = STAMP.match(line)
    if not m:
        return None
    h, mi, s, frac = m.groups()
    return int(h) * 3600 + int(mi) * 60 + int(s) + int(frac) / (10 ** len(frac))


def view_board_counters(d):
    """View 2, inside half: the boards' own counters of ticks and slots given up.

    Args:
        d: recording folder (for 9000.log).
    Returns:
        growth of the counters that stand for planned ticks not sent, start-ups left out.
    """
    path = os.path.join(d, "9000.log")
    status, job = collections.defaultdict(list), collections.defaultdict(list)
    if not os.path.exists(path):
        print("     no 9000.log: the boards' own counters are not available")
        return 0
    with open(path, errors="replace") as f:
        for ln in f:
            t = seconds(ln)
            if t is None:
                continue
            if " cnt=" in ln and " shw=" in ln:
                kv = dict(KV.findall(ln))
                status[kv.get("ip", "?")].append((t, kv))
            elif " pass " in ln and "jovr=" in ln:
                kv = dict(KV.findall(ln))
                job[kv.get("ip", "?")].append((t, kv))
    run, startup = collections.Counter(), collections.Counter()
    who = collections.defaultdict(collections.Counter)
    reported = set()                                   # the counters these status lines carry
    for ip, rows in list(status.items()) + list(job.items()):
        names = BOARD_COUNTERS + ("shb",) if "shw" in rows[0][1] else ("jovr",)
        boot_t = None
        for (_, x), (t1, y) in zip(rows, rows[1:]):
            try:
                # cnt only: sync= also falls when a node gives its time server up, which is no reboot
                rebooted = "cnt" in x and "cnt" in y and int(y["cnt"]) < int(x["cnt"])
                if rebooted:
                    boot_t = t1
                fresh = boot_t is not None and (t1 - boot_t) % 86400 <= STARTUP_S
                for c in names:
                    if c not in x or c not in y:
                        continue                       # not reported by this firmware (uns before 09-22)
                    reported.add(c)
                    g = int(y[c]) - int(x[c]) if int(y[c]) >= int(x[c]) else int(y[c])
                    (startup if fresh else run)[c] += g
                    if g and not fresh:
                        who[c][ip] += g
            except (KeyError, ValueError):
                continue
    names = tuple(c for c in BOARD_COUNTERS if c in reported or not status) + (("jovr",) if job else ())
    print("     the boards' own counters, growth over the recording, fleet:  "
          + "  ".join(f"{c} {run[c]:,}" for c in names)
          + f"   |  beyond the slot border (shb, the scheduler's part): {run['shb'] + startup['shb']:,} frames")
    if any(startup[c] for c in names):
        print(f"       apart, within {STARTUP_S:.0f} s after a reboot (start-up):  "
              + "  ".join(f"{c} {startup[c]:,}" for c in names if startup[c]))
    for c in names:
        if run[c]:
            print(f"       {c}: " + ", ".join(f".{ip.rsplit('.', 1)[-1]} +{g}" for ip, g in who[c].most_common()))
    return sum(run[c] for c in names)


WAKE_EDGES = (4, 8, 16, 32, 64, 128, 256, 512, 1024)
RXS_EDGES = (8, 16, 32, 64, 128, 256, 512, 1024, 4096)


class Probe:
    """One cumulative firmware statistic (n, sum or mean, max, histogram), summed over the fleet."""

    def __init__(self, edges_us):
        """Args: edges_us: upper edges of the histogram bins, the last bin is open."""
        self.edges = edges_us
        self.n = 0
        self.sum = 0.0
        self.max = 0
        self.max_ip = "-"
        self.hist = [0] * (len(edges_us) + 1)

    def add(self, ip, x, y, key, mean_field, cleared):
        """Book the growth of statistic `key` between two lines x -> y of board ip (no reboot between).

        Args:
            ip: board address (for the worst case).
            x, y: key/value dicts of two consecutive lines of the same kind.
            key: prefix of the fields (snd, brp, pas, ...).
            mean_field: True if the line carries <key>_mean instead of <key>_sum.
            cleared: True if the firmware clears <key>_max with every line; otherwise it is the
                     largest value since boot, and only a rise of it belongs to this interval.
        """
        n0, n1 = int(x[f"{key}_n"]), int(y[f"{key}_n"])
        if mean_field:
            s0, s1 = int(x[f"{key}_mean"]) * n0, int(y[f"{key}_mean"]) * n1     # whole us: coarse
        else:
            s0, s1 = int(x[f"{key}_sum"]), int(y[f"{key}_sum"])
        self.n += n1 - n0
        self.sum += s1 - s0
        h0 = [int(v) for v in x[f"{key}_h"].split("/")]
        h1 = [int(v) for v in y[f"{key}_h"].split("/")]
        for i, (a, b) in enumerate(zip(h0, h1)):
            self.hist[i] += b - a
        mx = int(y[f"{key}_max"])
        if (cleared or mx > int(x[f"{key}_max"])) and mx > self.max:
            self.max, self.max_ip = mx, ip

    def worst(self):
        """The worst value of the window as text: exact if seen, else the top bin's edge as a bound."""
        top = max((i for i, c in enumerate(self.hist) if c > 0), default=None)
        if top is None:
            return "-"
        lo = self.edges[top - 1] if top > 0 else 0
        if self.max >= lo:
            return str(self.max)
        return f"<{self.edges[top]}" if top < len(self.edges) else f">={self.edges[-1]}"

    def worst_us(self):
        """The worst value of the window as a number (the top bin's upper edge if not seen exactly)."""
        w = self.worst()
        return int(w.lstrip("<>=")) if w != "-" else 0

    def pct(self, q):
        """Upper edge of the bin holding quantile q, as text."""
        total = sum(self.hist)
        if total == 0:
            return "-"
        run = 0
        for c, e in zip(self.hist, self.edges + (None,)):
            run += c
            if run >= q * total:
                return f"<{e}" if e else f">={self.edges[-1]}"
        return "-"

    def row(self, label):
        """One table row."""
        mean = self.sum / self.n if self.n else 0.0
        return (f"       {label:<58}{self.n:>12,}{mean:>8.1f}{self.pct(0.5):>8}{self.pct(0.99):>8}"
                f"{self.pct(0.999):>8}{self.worst():>7}   .{self.max_ip.rsplit('.', 1)[-1]}")


def view_wakes(d, settle_s):
    """View 4: the boards' own wake and duration probes, and the sync figures of the status line.

    Args:
        d: recording folder (for 9000.log).
        settle_s: seconds skipped per board at the start (joining, first syncs).
    """
    print("  4  the tasks wake in time: the boards' own probes, us")
    path = os.path.join(d, "9000.log")
    lines = collections.defaultdict(lambda: collections.defaultdict(list))
    if os.path.exists(path):
        with open(path, errors="replace") as f:
            for ln in f:
                t = seconds(ln)
                if t is None:
                    continue
                kind = ("wake" if " wake " in ln and "snd_n=" in ln else "pass" if " pass " in ln and "pas_n=" in ln
                        else "rxs" if " rxs " in ln and "syn_n=" in ln else "status" if " cnt=" in ln and " rtt=" in ln
                        else None)
                if kind:
                    kv = dict(KV.findall(ln))
                    rows = lines[kind][kv.get("ip", "?")]
                    if rows and t < rows[-1][0] - 43200:
                        t += 86400
                    rows.append((t, kv))
    if not lines["wake"] and not lines["pass"] and not lines["rxs"]:
        print("     no probe lines in the log (not a BERPS_WAKE_PROBE build)")
    spec = (("wake", "isr", True, WAKE_EDGES, "timer: compare event -> TIM2 handler"),
            ("wake", "snd", True, WAKE_EDGES, "send: tick interrupt -> sender running"),
            ("wake", "brp", True, WAKE_EDGES, "deriving: lead interrupt -> cycle task running"),
            ("pass", "pas", False, WAKE_EDGES, "deriving: the whole cycle job"),
            ("pass", "drn", False, WAKE_EDGES, "deriving:   of that, draining the announce FIFO"),
            ("pass", "bld", False, WAKE_EDGES, "deriving:   of that, building the schedule"),
            ("rxs", "syn", False, RXS_EDGES, "sync: reply's arrival interrupt -> input thread has it"),
            ("rxs", "all", False, RXS_EDGES, "(every received frame: arrival interrupt -> input thread)"))
    probes = {}
    for kind, key, mean_field, edges_us, label in spec:
        pr = Probe(edges_us)
        for ip, rows in lines[kind].items():
            boot_t = rows[0][0] - 1e9 if not rows else rows[0][0] + settle_s - STARTUP_S   # the recording's start counts as a boot
            for (_, x), (t1, y) in zip(rows, rows[1:]):
                try:
                    if int(y[f"{key}_n"]) < int(x[f"{key}_n"]):
                        boot_t = t1                      # rebooted: what follows is a start-up
                    if t1 - boot_t <= STARTUP_S or int(y[f"{key}_n"]) < int(x[f"{key}_n"]):
                        continue
                    pr.add(ip, x, y, key, mean_field, kind == "pass")
                except (KeyError, ValueError):
                    continue
        probes[key] = pr
    if any(pr.n for pr in probes.values()):
        print(f"       {'':<58}{'n':>12}{'mean':>8}{'p50':>8}{'p99':>8}{'p99.9':>8}{'worst':>7}   on")
        for kind, key, _, _, label in spec:
            if probes[key].n:
                print(probes[key].row(label))
    lead = jovr = jomax = 0
    for rows in lines["pass"].values():
        for (_, x), (_, y) in zip(rows, rows[1:]):
            jovr += int(y["jovr"]) if int(y["jovr"]) < int(x["jovr"]) else int(y["jovr"]) - int(x["jovr"])
        lead = int(rows[-1][1].get("lead", 0))
        jomax = max(jomax, max(int(kv.get("jomax", 0)) for _, kv in rows))
    if lead:
        worst = probes["brp"].worst_us() + probes["pas"].worst_us()
        print(f"       deriving against its lead of {lead} us: worst wake {probes['brp'].worst()} + worst job {probes['pas'].worst()} "
              f"= {worst} us, margin {lead - worst} us (the two worst cases need not coincide); "
              f"jobs that overran: {jovr}" + (f", by up to {jomax} us" if jovr else ""))
    # sync, from the status lines
    rtt, margin, answered, steps, bursts, sovl, lts, miss = [], [], collections.Counter(), [], 0, 0, 0, 0
    for ip, rows in lines["status"].items():
        win = [r for r in rows if r[0] >= rows[0][0] + settle_s]
        for (_, x), (_, y) in zip(win, win[1:]):
            try:
                ds = int(y["sync"]) - int(x["sync"])
                if ds < 0:
                    continue                             # reboot: the first syncs of a boot are no sawtooth
                bursts += ds
                sovl += max(int(y["sovl"]) - int(x["sovl"]), 0)
                lts += max(int(y["lts"]) - int(x["lts"]), 0)
                miss += max(int(y["hookmiss"]) - int(x["hookmiss"]), 0)
                if ds >= 1:
                    rtt.append(int(y["rtt"]))
                    margin.append(int(y["margin"]))
                    answered[y["n"]] += 1
                if ds == 1:
                    steps.append(int(y["off"]) - int(x["off"]))
            except (KeyError, ValueError):
                continue
    if rtt:
        a_rtt, a_mar, a_st = np.asarray(rtt), np.asarray(margin), np.abs(np.asarray(steps)) if steps else np.zeros(1)
        full = sum(v for k2, v in answered.items() if k2.split("/")[0] == k2.split("/")[-1])
        print(f"       sync: {bursts:,} bursts; round trip picked: median {np.median(a_rtt):.0f}, p99 {np.percentile(a_rtt, 99):.0f}, "
              f"worst {a_rtt.max()} us; spread inside a burst (slowest minus fastest exchange): median {np.median(a_mar):.0f}, "
              f"worst {a_mar.max()} us")
        print(f"       sync: bursts with all exchanges answered {full:,} of {sum(answered.values()):,} seen; "
              f"bursts over a slot start (sovl) {sovl:,}; slots given to a burst (lts) {lts:,}; replies the hook missed {miss:,}")
        print(f"       sync: clock correction per sync: median {np.median(a_st):.0f}, p99 {np.percentile(a_st, 99):.0f}, "
              f"largest {a_st.max():.0f} us ({len(steps):,} single syncs between two status lines)")


def parse_vcd(path):
    """Rising edges per channel of a sigrok VCD.

    Args:
        path: the .vcd file.
    Returns:
        (microseconds per time unit, {channel name: numpy array of rising-edge times in us})
    """
    sym2name, rising, last = {}, {}, {}
    scale, t, in_defs = 1.0, 0, True
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if in_defs:
                if line.startswith("$timescale"):
                    p = line.replace("$end", "").split()
                    try:
                        scale = float(p[1]) * {"s": 1e6, "ms": 1e3, "us": 1.0, "ns": 1e-3}[p[2]]
                    except (IndexError, KeyError, ValueError):
                        pass
                elif line.startswith("$var"):
                    p = line.split()
                    sym2name[p[3]] = p[4]
                    rising[p[3]] = []
                    last[p[3]] = 0
                elif line.startswith("$enddefinitions"):
                    in_defs = False
                continue
            if line.startswith("#"):
                tok = line.split()
                try:
                    t = int(tok[0][1:])
                except ValueError:
                    continue
                rest = tok[1:]
            elif line.startswith("$"):
                continue
            else:
                rest = line.split()
            for tk in rest:
                if len(tk) >= 2 and tk[0] in "01" and tk[1:] in rising:
                    v = int(tk[0])
                    if v == 1 and last[tk[1:]] == 0:
                        rising[tk[1:]].append(t)
                    last[tk[1:]] = v
    return scale, {sym2name[s]: np.asarray(ev, dtype=np.float64) * scale for s, ev in rising.items()}


def sync_steps(d):
    """uid_key -> (unix seconds of each status line, correction applied by that sync in us).

    One status line per published sync result; the change of off= between consecutive lines
    is the correction. Lines are stamped by the PC, whose clock is disciplined to the same
    server as the boards', so they align with the frames' corrected stamps to milliseconds.
    """
    out = {}
    try:
        start = json.load(open(os.path.join(d, "record.json")))["start_unix"]
    except (OSError, ValueError, KeyError):
        return out
    day0 = datetime.datetime.fromtimestamp(start).replace(hour=0, minute=0, second=0, microsecond=0).timestamp()
    rows = {}
    for ln in open(os.path.join(d, "9000.log"), errors="replace"):
        if " cnt=" not in ln or " off=" not in ln:
            continue
        t = seconds(ln)
        if t is None:
            continue
        kv = dict(KV.findall(ln))
        t += day0
        if t < start - 3600:
            t += 86400
        try:
            rows.setdefault(int(kv["k"], 16), []).append((t, int(kv["off"])))
        except (KeyError, ValueError):
            continue
    for key, v in rows.items():
        t = np.array([x[0] for x in v]); off = np.array([x[1] for x in v], dtype=np.int64)
        out[key] = (t[1:], np.diff(off))
    return out


def channel_names(d):
    """Analyzer unit -> {channel: board label}, from la_channels.json and the recording's record.json.

    The sigrok connection id changes on re-plug, so an analyzer without a matching id gets the map
    that names as many boards as it has active channels.
    """
    names = {}
    try:
        chan = json.load(open(os.path.join(HERE, "la_channels.json")))
        rec = json.load(open(os.path.join(d, "record.json")))
    except (OSError, ValueError):
        return names
    maps = [v for v in chan.values() if isinstance(v, dict)]
    for unit, info in rec.get("logic", {}).items():
        n_act = len(info.get("active_channels", []))
        by_size = [v for v in maps if sum(1 for x in v.values() if "twin" not in x) == n_act]
        names[unit] = chan.get(info.get("conn", "")) or (by_size[0] if by_size else {})
    return names


def view_boundaries(d, settle_s):
    """View 3: the boards' cycle-boundary pulses against each other, per logic analyzer.

    Args:
        d: recording folder (for la_*.vcd and record.json).
        settle_s: seconds skipped at the start of the capture (the fleet is still joining).
    """
    print("  3  the boards agree where the lattice is: cycle-boundary pulses on the logic analyzer, us")
    files = sorted(glob.glob(os.path.join(d, "la_*.vcd")))
    if not files:
        print("     no logic analyzer capture in this recording (written when the recording ends)")
        return
    names = channel_names(d)
    for path in files:
        unit = os.path.basename(path)[3:-4]
        _, ch = parse_vcd(path)
        ch = {n: ev for n, ev in ch.items() if ev.size > 200
              and np.count_nonzero(np.abs(np.diff(ev) - CYCLE_US) < CYCLE_US / 4) > ev.size / 2}
        if len(ch) < 2:
            print(f"     analyzer {unit}: fewer than two boundary channels")
            continue
        ref = max(ch, key=lambda n: ch[n].size)
        base = ch[ref][ch[ref] >= ch[ref][0] + settle_s * 1e6]
        cols = []
        for n in sorted(ch):
            ev = ch[n]
            i = np.clip(np.searchsorted(ev, base), 1, ev.size - 1)
            near = np.where(np.abs(ev[i] - base) < np.abs(ev[i - 1] - base), ev[i], ev[i - 1])
            cols.append(np.where(np.abs(near - base) < CYCLE_US / 2, near - base, np.nan))
        m = np.vstack(cols)
        rel = m - np.nanmedian(m, axis=0)
        far = ~(np.abs(rel) <= FAR_US)           # booting, not synced, or no pulse at all
        rel = np.where(far, np.nan, rel)
        good = ~far.any(axis=0)
        spread = np.nanmax(rel[:, good], axis=0) - np.nanmin(rel[:, good], axis=0)
        print(f"     analyzer {unit}: {len(ch)} boards, {m.shape[1]:,} cycles after the first {settle_s:.0f} s; "
              f"{int((~good).sum()):,} cycles with a board more than 1 ms off or without a pulse (booting)")
        print(f"       {'board':<22}{'median':>8}{'p1':>7}{'p99':>7}{'earliest':>10}{'latest':>8}{'> 1 ms off':>12}"
              f"   against the median of the group")
        for n, r, f in zip(sorted(ch), rel, far):
            r = r[~np.isnan(r)]
            label = f"{n} {names.get(unit, {}).get(n, '')}".strip()
            print(f"       {label:<22}{np.median(r):>8.0f}{np.percentile(r, 1):>7.0f}{np.percentile(r, 99):>7.0f}"
                  f"{r.min():>10.0f}{r.max():>8.0f}{int(f.sum()):>12,}")
        print(f"       spread per cycle (latest minus earliest board): median {np.median(spread):.0f}, "
              f"p99 {np.percentile(spread, 99):.0f}, p99.9 {np.percentile(spread, 99.9):.0f}, worst {spread.max():.0f} us "
              f"= {100.0 * spread.max() / (TICK_CENTI / 100.0):.0f} % of a tick")


def check(d, trim, with_la):
    """Print the three views for one recording.

    Args:
        d: recording folder.
        trim: cycles ignored at both ends for the tick view.
        with_la: also read the logic analyzer captures (slow on long recordings).
    Returns:
        number of findings (frames off the lattice + planned ticks missing + board counters).
    """
    bad = views_from_frames(d, trim)
    if bad is None:
        return 0
    bad += view_board_counters(d)
    if with_la:
        view_boundaries(d, 30.0)
    view_wakes(d, 30.0)
    return bad


def main():
    """Run the views on every recording named; exit 1 on any finding."""
    args = sys.argv[1:]
    trim, with_la = 2, True
    while args and args[0].startswith("--"):
        if args[0] == "--trim":
            trim = int(args[1])
            args = args[2:]
        elif args[0] == "--no-la":
            with_la = False
            args = args[1:]
        else:
            raise SystemExit(__doc__)
    if not args:
        raise SystemExit(__doc__)
    bad = 0
    for d in args:
        bad += check(d, trim, with_la)
    sys.exit(0 if bad == 0 else 1)


if __name__ == "__main__":
    main()

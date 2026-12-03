#!/usr/bin/env python3
"""Cycle-exact simulator of the BERPS schedule under a multirate load table (2026-09-25).

What it models, each piece a port of the firmware at c1d9c32:
  scheduler   berps_scheduler.c: the due filter (period, phase), pending carry-over, the
              strict-priority build with the full cut, the zero-width branch, the pending
              reset at every epoch boundary. Cross-checked bit for bit against the C file
              compiled on the host (--selftest), including the hashed phase.
  estimator   berps_epoch_plane.c: 5-deep history of demand samples, the request regulator
              (a served slot reports at most width + graze cap), the history maximum as the
              announced width, the denial decay (halve, floor 2 ticks) for an epoch denied and
              never served, publish in epoch e valid from e+1, activation at the boundary.
  application main.c GRADED load: a served slot sends min(offered, width) frames and reports
              offered as its demand; a node that is not served sends nothing that cycle.
  timing      the cycle job builds cycle c from the contracts in effect for cycle c-1's
              epoch (the grid is anchored to the wake cycle); announces fire at the node's
              rank slot in each sub-epoch, the first one in a new scheduling epoch refreshes.

Phases: 'zero' (BERPS_HASH_PHASE 0), 'hash' (1: FNV-1a of the UID mod period, which is the
node's uid_key mod period), or an explicit list per priority.

Usage:
  multirate_sim.py --selftest
  multirate_sim.py --table 83,57,40,25,14,8,2,4,3,2,1 --phases zero --minutes 120
  multirate_sim.py --table ... --phases hash --json out.json
"""
import argparse
import collections
import ctypes
import json
import os
import subprocess
import sys
import tempfile

import numpy as np

CYCLE_US = 33000
EPOCH_US = 500000
SUBEPOCHS = 3
SUBEPOCH_US = EPOCH_US // SUBEPOCHS
JOIN_WINDOW_US = 10000
TICK_CENTI = 12305
CYCLE_TICKS = CYCLE_US * 100 // TICK_CENTI            # 268
MAX_SLOT = (CYCLE_US - 0) * 100 // TICK_CENTI         # 268 (guard 0)
CAP = 250 * 100 // TICK_CENTI                         # 2: BERPS_GRAZE_CAP_DUR
FLOOR = (200 * 100 + TICK_CENTI - 1) // TICK_CENTI    # 2: the bootstrap and the decay floor
HIST = 5
DECAY_PCT = 50
NO_SLOT = 0xFFFFFFFF
FRAME_BITS = 1472 * 8

# the fleet: priority -> uid_key (from the boards' status lines); priorities are distinct, so
# the UID tie-break of the sort never decides anything
FLEET_KEYS = [0x524D80A4, 0x772DEDD5, 0x5063650F, 0x4E862DD5, 0x549AD464, 0xFB2B349C,
              0xE3152B2F, 0x96FAD2A6, 0x8E9265B4, 0xC9F3DD9E, 0xC1415974]
PERIODS = [1, 1, 2, 3, 3, 15, 30, 3, 3, 15, 30]        # main.c g_period_by_prio
GRADED_OS = [83, 57, 40, 25, 14, 8, 2, 4, 3, 2, 1]     # main.c g_pkts_by_prio, -Os


def fnv(data):
    """32-bit FNV-1a, the fold of berps_uid_key() and berps_phase()."""
    h = 2166136261
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h


def epoch_of_cycle(c):
    """Scheduling epoch: the epoch owning the cycle's start (berps_grid_at)."""
    return (c * CYCLE_US) // EPOCH_US


class Scheduler:
    """Python port of berps_scheduler.c (filter, sort, build, pending)."""

    def __init__(self):
        self.pending = set()
        self.denied_total = 0
        self.killed = 0

    @staticmethod
    def is_due(node, cycle):
        if node.period <= 1:
            return True
        return cycle % node.period == node.phase

    def reset_pending(self):
        self.killed += len(self.pending)
        self.pending.clear()

    def candidates(self, nodes, cycle):
        return [n for n in nodes if self.is_due(n, cycle) or n.uid in self.pending]

    @staticmethod
    def sort(cands):
        return sorted(cands, key=lambda n: (n.priority, n.uid))

    @staticmethod
    def build(cands, widths):
        t, total, full = 0, 0, False
        offs = []
        for n in cands:
            w = widths[n.uid]
            if w > CYCLE_TICKS:
                offs.append(NO_SLOT)
            elif w == 0:
                offs.append(t)
                continue
            elif not full and t + w <= CYCLE_TICKS:
                offs.append(t)
                t += w
            else:
                full = True
                offs.append(NO_SLOT)
            total += w
        return offs, total

    def update_pending(self, cands, offs):
        for n, o in zip(cands, offs):
            if o == NO_SLOT:
                self.denied_total += 1
                self.pending.add(n.uid)
            else:
                self.pending.discard(n.uid)


class Node:
    """One board: identity, contract, estimator (berps_epoch_plane.c) and its load."""

    def __init__(self, priority, key, period, phase, offered, uid=None):
        self.priority, self.key, self.period, self.phase = priority, key, period, phase
        self.uid = uid if uid is not None else key.to_bytes(4, "big") + bytes(8)
        self.offered = offered
        self.hist = collections.deque(maxlen=HIST)
        self.published = (FLOOR, 0)
        self.prev = (FLOOR, 0)
        self.in_effect = FLOOR
        self.served_since = False
        self.denied_since = False
        self.last_announced = None
        # accounting
        self.dues = 0
        self.served = 0
        self.denied_builds = 0
        self.sent = 0
        self.shed = 0
        self.decays = 0
        self.defer = collections.Counter()     # cycles between a due point and its service
        self.open_due = None                   # cycle of the due point not served yet
        self.missed = 0                        # due points never served (killed or overtaken)

    def estimate(self):
        if not self.hist:
            return FLOOR
        return min(max(self.hist), MAX_SLOT)

    def announce(self, sched_epoch):
        if sched_epoch == self.last_announced:
            return
        self.last_announced = sched_epoch
        if self.denied_since and not self.served_since:
            est = self.estimate()
            if est > 0:
                self.hist.append(max(FLOOR, est * DECAY_PCT // 100))
                self.decays += 1
        self.denied_since = self.served_since = False
        self.prev = self.published
        self.published = (self.estimate(), sched_epoch + 1)

    def activate(self, epoch):
        if epoch >= self.published[1]:
            self.in_effect = self.published[0]
        elif epoch >= self.prev[1]:
            self.in_effect = self.prev[0]

    def serve(self, cycle):
        width = self.in_effect
        s = min(self.offered, width)
        self.sent += s
        self.shed += self.offered - s
        self.hist.append(min(self.offered, width + CAP))
        self.served_since = True
        self.served += 1
        if self.open_due is not None:
            self.defer[cycle - self.open_due] += 1
            self.open_due = None
        return s

    def note_denied(self):
        self.denied_since = True
        self.denied_builds += 1


def announce_rank_order(nodes):
    """Announce rank: members ordered by UID bytes (memcmp)."""
    return {n.uid: r for r, n in enumerate(sorted(nodes, key=lambda n: n.uid))}


def simulate(table, phases="zero", minutes=120.0, periods=PERIODS, keys=FLEET_KEYS,
             warmup_s=60.0, uids=None, trace=False):
    """Run the fleet for `minutes`; return the figures of the steady state after warmup_s."""
    n_nodes = len(table)
    if phases == "zero":
        ph = [0] * n_nodes
    elif phases == "hash":
        if uids is not None:
            ph = [fnv(u) % p if p > 1 else 0 for u, p in zip(uids, periods)]
        else:
            ph = [k % p if p > 1 else 0 for k, p in zip(keys, periods)]
    else:
        ph = list(phases)
    nodes = [Node(i, keys[i], periods[i], ph[i], table[i], None if uids is None else uids[i])
             for i in range(n_nodes)]
    rank = announce_rank_order(nodes)
    slot_w = (SUBEPOCH_US - JOIN_WINDOW_US) // n_nodes
    sched = Scheduler()
    n_cycles = int(minutes * 60e6 // CYCLE_US)
    warm = int(warmup_s * 1e6 // CYCLE_US)
    loads = np.zeros(n_cycles, dtype=np.int32)
    last_e = None
    # announce instants per node inside an epoch, relative to its wall start
    ann_off = {n.uid: [s * SUBEPOCH_US + rank[n.uid] * slot_w for s in range(SUBEPOCHS)] for n in nodes}
    killed_after_warm = 0
    denied_after_warm = 0
    tr = []
    for c in range(1, n_cycles):
        # announces falling in cycle c-1 (they refresh on the first copy of a new scheduling epoch)
        t0, t1 = (c - 1) * CYCLE_US, c * CYCLE_US
        we = t0 // EPOCH_US
        for n in nodes:
            for wall in (we, we + 1):
                for off in ann_off[n.uid]:
                    t = wall * EPOCH_US + off
                    if t0 <= t < t1:
                        n.announce(((t // CYCLE_US) * CYCLE_US) // EPOCH_US)
        # the cycle job for cycle c, anchored to the wake cycle c-1
        e = epoch_of_cycle(c - 1)
        if e != last_e:
            for n in nodes:
                n.activate(e)
            k0 = sched.killed
            for n in nodes:
                if n.uid in sched.pending and n.open_due is not None:
                    n.missed += 1
                    n.open_due = None
            sched.reset_pending()
            if c > warm:
                killed_after_warm += sched.killed - k0
            last_e = e
        for n in nodes:
            if Scheduler.is_due(n, c):
                if n.open_due is not None:            # the previous due point was never served
                    n.missed += 1
                n.open_due = c
                n.dues += 1
        cands = Scheduler.sort(sched.candidates(nodes, c))
        widths = {n.uid: n.in_effect for n in nodes}
        offs, total = Scheduler.build(cands, widths)
        sched.update_pending(cands, offs)
        load = 0
        for n, o in zip(cands, offs):
            if o == NO_SLOT:
                n.note_denied()
                if c > warm:
                    denied_after_warm += 1
            elif widths[n.uid] > 0:
                load += n.serve(c)
        loads[c] = load
        if trace and c > warm and len(tr) < 400:
            tr.append((c, c % 30, load, [(n.priority, o if o != NO_SLOT else -1) for n, o in zip(cands, offs)]))
    st = loads[warm + 1:]
    res = {
        "table": list(table), "periods": list(periods), "phases": ph, "minutes": minutes,
        "mean_ticks": float(st.mean()), "fill_pct": float(100 * st.mean() / CYCLE_TICKS),
        "mbit": float(st.mean() * FRAME_BITS / CYCLE_US), "min_ticks": int(st.min()), "max_ticks": int(st.max()),
        "cycles_full": float((st >= CYCLE_TICKS).mean()), "offered_ticks": float(sum(t / p for t, p in zip(table, periods))),
        "denied_after_warm": denied_after_warm, "killed_after_warm": killed_after_warm,
        "nodes": [{"pri": n.priority, "period": n.period, "phase": n.phase, "offered": n.offered,
                   "width": n.in_effect, "dues": n.dues, "served": n.served, "missed": n.missed,
                   "decays": n.decays, "denied_builds": n.denied_builds,
                   "defer": dict(sorted(n.defer.items())), "shed": n.shed} for n in nodes],
    }
    if trace:
        res["trace"] = tr
    return res, loads


# ---------------------------------------------------------------- selftest against the C file
def _build_c_lib(hash_phase):
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    so = os.path.join(tempfile.gettempdir(), f"berps_sched_hp{hash_phase}_{os.getpid()}.so")
    subprocess.check_call(["gcc", "-shared", "-fPIC", "-O2", "-std=gnu11", f"-I{root}/Core/Inc",
                           "-DBERPS_TICK_CENTI_US=12305", "-DBERPS_GUARD_US=0U", f"-DBERPS_HASH_PHASE={hash_phase}",
                           "-o", so, f"{root}/Core/Src/berps_scheduler.c"])
    return ctypes.CDLL(so)


class CNode(ctypes.Structure):
    _fields_ = [("uid", ctypes.c_uint8 * 12), ("priority", ctypes.c_uint8),
                ("est", ctypes.c_uint32), ("period", ctypes.c_uint16)]


def selftest(n_cycles=40000, seed=1):
    """Random fleets and widths, every cycle: the Python port and the C file must agree exactly."""
    rng = np.random.default_rng(seed)
    bad = 0
    for hp in (0, 1):
        lib = _build_c_lib(hp)
        lib.berps_schedule_build.restype = ctypes.c_uint32
        lib.berps_schedule_filter_candidates.restype = ctypes.c_uint32
        lib.berps_schedule_filter_candidates.argtypes = [ctypes.POINTER(CNode), ctypes.c_uint32,
                                                         ctypes.c_uint64, ctypes.POINTER(CNode)]
        n = 11
        uids = [bytes(rng.integers(0, 256, 12, dtype=np.uint8)) for _ in range(n)]
        pris = list(rng.permutation(n))
        pers = [int(x) for x in rng.choice([1, 1, 2, 3, 5, 15, 30], n)]
        py_nodes = [Node(int(pris[i]), fnv(uids[i]), pers[i], (fnv(uids[i]) % pers[i]) if (hp and pers[i] > 1) else 0, 1, uids[i])
                    for i in range(n)]
        sched = Scheduler()
        CArr = CNode * 16
        for c in range(1, n_cycles):
            if c % 16 == 0:
                sched.reset_pending()
                lib.berps_schedule_reset_deferred()
            widths = {nd.uid: int(rng.choice([0, 0, 2, 10, 24, 40, 83, 120, 200])) for nd in py_nodes}
            arr = CArr()
            for i, nd in enumerate(py_nodes):
                arr[i].uid[:] = list(nd.uid)
                arr[i].priority = nd.priority
                arr[i].est = widths[nd.uid]
                arr[i].period = nd.period
            out = CArr()
            cnt = lib.berps_schedule_filter_candidates(arr, n, ctypes.c_uint64(c), out)
            lib.berps_schedule_sort_nodes(out, cnt)
            offs_c = (ctypes.c_uint32 * 16)()
            total_c = lib.berps_schedule_build(out, cnt, offs_c)
            lib.berps_schedule_update_deferred(out, cnt, offs_c)
            cands = Scheduler.sort(sched.candidates(py_nodes, c))
            offs_p, total_p = Scheduler.build(cands, widths)
            sched.update_pending(cands, offs_p)
            same = (cnt == len(cands) and total_c == total_p and
                    all(bytes(out[i].uid) == cands[i].uid and offs_c[i] == offs_p[i] for i in range(cnt)))
            if not same:
                bad += 1
                if bad < 5:
                    print(f"  MISMATCH hash_phase={hp} cycle {c}: C {cnt} cands total {total_c}, py {len(cands)} total {total_p}")
        print(f"  selftest hash_phase={hp}: {n_cycles:,} cycles, {'identical' if bad == 0 else f'{bad} mismatches'}"
              f" (C denied {lib.berps_schedule_get_denied_total()}, py {sched.denied_total};"
              f" killed C {lib.berps_schedule_get_deferred_killed()}, py {sched.killed})")
    return bad == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--table", default=",".join(map(str, GRADED_OS)))
    ap.add_argument("--periods", default=",".join(map(str, PERIODS)))
    ap.add_argument("--phases", default="zero", help="zero | hash | comma list per priority")
    ap.add_argument("--minutes", type=float, default=20.0)
    ap.add_argument("--warmup", type=float, default=60.0)
    ap.add_argument("--json")
    a = ap.parse_args()
    if a.selftest:
        sys.exit(0 if selftest() else 1)
    table = [int(x) for x in a.table.split(",")]
    periods = [int(x) for x in a.periods.split(",")]
    phases = a.phases if a.phases in ("zero", "hash") else [int(x) for x in a.phases.split(",")]
    res, loads = simulate(table, phases, a.minutes, periods, warmup_s=a.warmup)
    print(f"table {table}, periods {periods}, phases {res['phases']}")
    print(f"offered {res['offered_ticks']:.1f} ticks/cycle; carried {res['mean_ticks']:.1f} = {res['fill_pct']:.2f} % "
          f"= {res['mbit']:.2f} Mbit/s; per cycle min {res['min_ticks']} max {res['max_ticks']}, full {100*res['cycles_full']:.1f} %; "
          f"denials {res['denied_after_warm']}, pending killed {res['killed_after_warm']}")
    for nd in res["nodes"]:
        print(f"  pri {nd['pri']:2d} P{nd['period']:<2d} ph {nd['phase']:2d} offered {nd['offered']:3d} width {nd['width']:3d} "
              f"dues {nd['dues']:6d} served {nd['served']:6d} missed {nd['missed']:4d} decays {nd['decays']:3d} "
              f"defer {nd['defer']}")
    if a.json:
        json.dump(res, open(a.json, "w"), indent=1)


if __name__ == "__main__":
    main()

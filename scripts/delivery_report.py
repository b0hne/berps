#!/usr/bin/env python3
"""Does the fleet deliver what the schedule gives it, and what the applications ask for? One line
per recording.

Frame counts per recording, summed over the boards:

  offered      frames the applications wanted to send: sent, plus every frame the send loop
               shed (beyond the slot border, window closed, TX ring full)
  in schedule  frames that had a tick in a slot the schedule granted: sent, plus the ticks
               of a granted slot that carried no frame although a frame was offered (window
               closed, TX ring full, the ticks a slot skipped because it started late). What
               the fleet was set to deliver.
  sent         frames that left the boards = delivered + lost, where lost = sequence gaps at
               the sink plus the frames missing at a restart (a rebooted board's frames below
               the first one the sink saw of the new boot: its first frame is dropped inside
               lwIP while ARP resolves; sink_ts.csv's cum_restart_gap, where the column exists)
  delivered    frames the sink received

and from them

  delivered of schedule   the criterion: 100 % means every tick the schedule granted was sent
                          and arrived
  of offered              how much of the applications' demand the schedule let through: below
                          100 % in the overload profiles (ramp, double ramp, breathe, churn),
                          where the load tables ask for more than the contracts grant and the
                          send loop sheds the excess at the slot border; that is the scheduler's
                          part, not the send path's
  of the wire             delivered frames as a share of a 100 Mbit/s link, counting a frame with
                          everything it occupies on the wire (1538 bytes: payload, UDP, IP,
                          Ethernet header and FCS, preamble, inter-frame gap)

'Not sent in schedule' is the growth of the boards' uns counter when the status lines carry
it (firmware from 2026-09-22: ticks of a granted slot that carried no frame although a frame
was offered, the exact figure). Older recordings fall back to shw + shr from the boards'
counters plus the ticks skipped at late slot starts from the frame log (lattice_check.py,
outside view); a late start loses frames only when the node had more to send than the ticks
that were left, so those ticks are counted at most up to the frames shed at the border. The
legend says which of the two was used. Offered is the same either way: sent plus every frame
the send loop shed (shb, shw, shr). Frames of cycles in which a node was refused a slot
altogether are not counted anywhere: refusing them is the scheduler's job in overload. Ticks
a node could not use within 15 s after its reboot are in the schedule but listed apart: a
joining node sends as soon as it can (the churn profile). Counters are read reset-aware, so
the churn profile counts correctly.

Usage: delivery_report.py <recording dir | check-run folder> [more ...]
"""
import csv
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lattice_check  # noqa: E402

KV = re.compile(r"(\w+)=(\S+)")
WIRE_BYTES = 1538
PAYLOAD_BYTES = 1472


def grow(prev, cur):
    """Growth of a cumulative counter; a counter that falls is a board that rebooted."""
    return cur - prev if cur >= prev else cur


def measure(d):
    """Frame counts of one recording.

    Args:
        d: recording folder.
    Returns:
        dict with secs, delivered, lost (sequence gaps at the sink plus the frames missing at a
        restart), shed per kind, uns ({"run", "startup"} growth of the boards' uns counter, or
        None when the status lines do not carry it), late ticks (the fallback's, else 0),
        boards; None if unusable.
    """
    try:
        txt = open(os.path.join(d, "sink.txt")).read()
        secs = float(re.search(r"sink ran ([\d.]+)s", txt).group(1))
        last = {}
        for r in csv.DictReader(open(os.path.join(d, "sink_ts.csv"))):
            last[r["uid_key"]] = (int(r["cum_pkts"]),
                                  int(r["cum_lost"]) + int(r.get("cum_restart_gap") or 0))
    except (OSError, AttributeError, KeyError, ValueError):
        return None
    rows = {}
    for ln in open(os.path.join(d, "9000.log"), errors="replace"):
        if " cnt=" in ln and " shb=" in ln:
            kv = dict(KV.findall(ln))
            kv["t"] = lattice_check.seconds(ln)
            if kv["t"] is not None:
                rows.setdefault(kv["ip"], []).append(kv)
    shed, startup = {c: 0 for c in ("shb", "shw", "shr")}, {c: 0 for c in ("shb", "shw", "shr")}
    uns, pairs, uns_pairs = {"run": 0, "startup": 0}, 0, 0
    for v in rows.values():
        boot_t = None
        for a, b in zip(v, v[1:]):
            if int(b["cnt"]) < int(a["cnt"]):
                boot_t = b["t"]                   # the board rebooted: what follows is a start-up
            fresh = boot_t is not None and (b["t"] - boot_t) % 86400 <= lattice_check.STARTUP_S
            for c in shed:
                (startup if fresh else shed)[c] += grow(int(a[c]), int(b[c]))
            pairs += 1
            if "uns" in a and "uns" in b:
                uns["startup" if fresh else "run"] += grow(int(a["uns"]), int(b["uns"]))
                uns_pairs += 1
    have_uns = pairs > 0 and uns_pairs == pairs       # every status line of every board carries it
    late_ticks = 0 if have_uns else sum(lattice_check.late_ticks_per_board(d).values())
    return {"secs": secs, "delivered": sum(p for p, _ in last.values()),
            "lost": sum(l for _, l in last.values()), "shed": shed, "startup": startup,
            "uns": uns if have_uns else None,
            "late_ticks": min(late_ticks, shed["shb"]), "boards": len(last)}


def main():
    """Print one line per recording; the legend names the source of 'not sent in schedule'."""
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    items = []
    for a in sys.argv[1:]:
        runs = os.path.join(a, "runs.txt")
        if os.path.exists(runs):
            for ln in open(runs):
                f = ln.split()
                if len(f) == 2 and f[1] != "-":
                    items.append((f[0], f[1]))
        else:
            items.append((os.path.basename(a.rstrip("/"))[18:30], a))
    measured = [(name, d, measure(d)) for name, d in items]
    sources = {m["uns"] is not None for _, _, m in measured if m}      # True: uns; False: the fallback
    mixed = len(sources) > 1
    print("  offered = what the applications wanted to send; in schedule = frames with a tick in a granted slot;")
    print("  sent = delivered + lost (sequence gaps at the sink, plus the frames missing at a restart where the")
    print("  sink recorded them). The criterion is 'delivered of schedule'; 'of offered' is the scheduler's cut.")
    if True in sources:
        print("  not sent in sched. = growth of the boards' uns counter: ticks of a granted slot that carried no"
              " frame although one was offered (exact)" + ("   [uns]" if mixed else ""))
    if False in sources:
        print("  not sent in sched. = shw + shr from the boards' counters + late-start ticks from the frame log"
              " (status lines without uns)" + ("   [shw+shr+late]" if mixed else ""))
    print(f"  {'recording':<13}{'offered':>11}{'in schedule':>13}{'sent':>11}{'delivered':>11}{'lost':>6}"
          f"{'not sent in sched.':>20}{'delivered of schedule':>23}{'of offered':>12}{'Mbit/s':>9}{'of the wire':>13}")
    for name, d, m in measured:
        if not m:
            print(f"  {name:<13} unusable")
            continue
        sent = m["delivered"] + m["lost"]
        if m["uns"] is not None:
            inside, boot = m["uns"]["run"], m["uns"]["startup"]           # in the schedule, not sent, exact
        else:
            inside = m["shed"]["shw"] + m["shed"]["shr"] + m["late_ticks"]  # in the schedule, not sent
            boot = m["startup"]["shw"] + m["startup"]["shr"]               # a joining node sends as soon as it can
        in_schedule = sent + inside + boot
        offered = sent + sum(m["shed"].values()) + sum(m["startup"].values())   # + every frame the send loop shed
        mbit = m["delivered"] * PAYLOAD_BYTES * 8 / m["secs"] / 1e6
        wire = m["delivered"] * WIRE_BYTES * 8 / m["secs"] / 1e6
        print(f"  {name:<13}{offered:>11,}{in_schedule:>13,}{sent:>11,}{m['delivered']:>11,}{m['lost']:>6,}"
              f"{inside:>20,}"
              f"{100.0 * m['delivered'] / in_schedule if in_schedule else 0:>22.4f}%"
              f"{100.0 * m['delivered'] / offered if offered else 0:>11.2f}%{mbit:>9.2f}{wire:>12.2f}%"
              + (f"   + {boot:,} in schedule, not sent within {lattice_check.STARTUP_S:.0f} s after a reboot"
                 if boot else "")
              + (("   [uns]" if m["uns"] is not None else "   [shw+shr+late]") if mixed else ""))


if __name__ == "__main__":
    main()

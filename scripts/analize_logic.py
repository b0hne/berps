
#!/usr/bin/env python3
"""Plot inter-board cycle-boundary skew from a sigrok VCD (PB14 pulses).
Usage: python3 skew_plot.py [capture.vcd]   (default: 0.vcd)
Needs: pip install matplotlib
"""
import sys, re, statistics as st
import matplotlib.pyplot as plt

VCD = sys.argv[1] if len(sys.argv) > 1 else "0.vcd"

# optional: rename channels to board IPs once you know the wiring, e.g.
# BOARD = {"D3": ".103", "D4": ".104", "D5": ".102", "D6": ".106", "D7": ".107"}
BOARD = {}

def parse_vcd(path):
    sym2name, ts_us, rises, in_defs = {}, 1.0, {}, True
    for line in open(path):
        s = line.strip()
        if in_defs:
            m = re.match(r'\$timescale\s+(\d+)\s*(\w+)', s)
            if m:
                ts_us = int(m.group(1)) * {"s":1e6,"ms":1e3,"us":1.0,"ns":1e-3}[m.group(2)]
            m = re.match(r'\$var\s+\w+\s+\d+\s+(\S+)\s+(\S+)', s)
            if m:
                sym2name[m.group(1)] = m.group(2)
            if s.startswith("$enddefinitions"):
                in_defs = False
            continue
        if not s.startswith('#'):
            continue
        p = s.split(); t = int(p[0][1:])
        for tok in p[1:]:
            if tok[0] == '1' and tok[1:] in sym2name:
                rises.setdefault(sym2name[tok[1:]], []).append(t * ts_us)  # us
    return rises

rises = parse_vcd(VCD)
active = [c for c in sorted(rises) if len(rises[c]) > 3]   # drop stuck/idle lines
if len(active) < 2:
    sys.exit(f"need >=2 active channels, got {active}")
print("active channels:", active)

ref = max(active, key=lambda c: len(rises[c]))             # most pulses = reference
period = st.median(b - a for a, b in zip(rises[ref], rises[ref][1:]))
half = period / 2
print(f"reference={ref}  cycle period={period:.0f} us")

times, spreads = [], []
per_board = {c: ([], []) for c in active}                  # c -> (t[s], offset[us])
for tr in rises[ref]:
    pts = {}
    for c in active:
        cand = [t for t in rises[c] if abs(t - tr) < half]  # same cycle, nearest pulse
        if cand:
            pts[c] = min(cand, key=lambda t: abs(t - tr))
    if len(pts) == len(active):                             # only full cycles
        times.append(tr / 1e6)
        spreads.append(max(pts.values()) - min(pts.values()))
        for c in active:
            per_board[c][0].append(tr / 1e6)
            per_board[c][1].append(pts[c] - tr)

if not spreads:
    sys.exit("no full cycles found — channels don't overlap in time")
print(f"spread us: min={min(spreads):.0f} med={st.median(spreads):.0f} "
      f"mean={st.mean(spreads):.0f} max={max(spreads):.0f}  (n={len(spreads)})")

fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(10, 7), sharex=True)
ax1.plot(times, spreads, '.-', ms=3)
ax1.set_ylabel("inter-board spread (µs)")
ax1.set_title(f"Cycle-boundary skew — {VCD}")
ax1.grid(True, alpha=0.3)
nz = [s for s in spreads if s > 0]
if nz and max(spreads) > 10 * min(nz):       # log if it spans orders of magnitude
    ax1.set_yscale("log")

for c in active:
    ax2.plot(per_board[c][0], per_board[c][1], '.-', ms=3, label=BOARD.get(c, c))
ax2.set_ylabel(f"offset from {ref} (µs)")
ax2.set_xlabel("time (s)")
ax2.legend(loc="upper right", fontsize=8); ax2.grid(True, alpha=0.3)
plt.tight_layout()
plt.savefig("skew.png", dpi=120)
print("saved skew.png")
plt.show()

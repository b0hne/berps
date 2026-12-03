"""Queue at each sequence gap of one recording, from the frames' wait, base delay detrended per board.

Also counts the boards sending within +-0.5 ms of the gap (concurrent senders).
Usage (from the repo root): python3 scripts/gap_queue.py <tag>
"""
import glob, os, sys
import numpy as np
REC = np.dtype([("uid", "<u4"), ("seq", "<u4"), ("tx", "<u8"), ("rx", "<u8")])
TICK = 123.05
tag = sys.argv[1]
d = sorted(glob.glob(f"thesis/recordings/*_test_{tag}_*"))[-1]
a = np.fromfile(os.path.join(d, "pkt_ts.bin"), dtype=REC)
rx = a["rx"] / 1000.0; tx = a["tx"].astype(np.float64); t0 = rx.min()
delay = rx - tx
q = np.empty(len(a))
for u in np.unique(a["uid"]):
    m = a["uid"] == u
    tt = (rx[m] - t0) / 1e6
    b = (tt // 10).astype(int)
    ks = np.unique(b)
    mins = np.array([delay[m][b == k].min() for k in ks])
    cents = np.array([tt[b == k].mean() for k in ks])
    c = np.polyfit(cents, mins, 1)
    q[m] = (delay[m] - np.polyval(c, tt)) / TICK
after = (rx - t0) > 10e6
print(f"{tag} {os.path.basename(d)}: {len(a):,} frames; queue median {np.median(q[after]):.0f}, p99.99 {np.percentile(q[after], 99.99):.0f}, max {q[after].max():.0f}")
for u in np.unique(a["uid"]):
    m = np.where(a["uid"] == u)[0]
    s = a["seq"][m].astype(np.int64)
    for j in np.where(np.diff(s) > 1)[0]:
        i0 = m[j]
        if rx[i0] - t0 < 10e6:
            continue
        T = tx[i0]
        win = (tx >= T - 3000) & (tx <= T + 3000)
        near = (tx >= T - 500) & (tx <= T + 500)
        print(f"  {u:08X} lost {int(s[j+1]-s[j]-1):2d} at {(rx[i0]-t0)/1e6:7.1f}s: queue {q[i0]:4.0f}, fleet max +-3 ms {q[win].max():4.0f}, "
              f"boards sending within +-0.5 ms {len(np.unique(a['uid'][near]))}, tick {int((tx[i0] % 33000) / TICK)}")

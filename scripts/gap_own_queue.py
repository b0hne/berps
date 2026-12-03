"""At each sequence gap: total frames queued at the PC port and how many of them belong to the losing board.

A frame is in the switch at time T if it was sent by T and has not yet left: tx <= T < tx + wait,
wait = the frame's delay above its board's (detrended) empty-queue delay. T = the send stamp of
the last frame before the gap. Usage (from the repo root): python3 scripts/gap_own_queue.py <tag> [<tag> ...]
"""
import glob, os, sys
import numpy as np
REC = np.dtype([("uid", "<u4"), ("seq", "<u4"), ("tx", "<u8"), ("rx", "<u8")])
for tag in sys.argv[1:]:
    d = sorted(glob.glob(f"thesis/recordings/*_test_{tag}_*"))[-1]
    a = np.fromfile(os.path.join(d, "pkt_ts.bin"), dtype=REC)
    rx = a["rx"] / 1000.0; tx = a["tx"].astype(np.float64); t0 = rx.min()
    delay = rx - tx; wait = np.empty(len(a))
    for u in np.unique(a["uid"]):
        m = a["uid"] == u; tt = (rx[m] - t0) / 1e6; b = (tt // 10).astype(int); ks = np.unique(b)
        c = np.polyfit([tt[b == k].mean() for k in ks], [delay[m][b == k].min() for k in ks], 1)
        wait[m] = delay[m] - np.polyval(c, tt)
    leave = tx + wait
    order = np.argsort(tx); txs = tx[order]; lvs = leave[order]; uids = a["uid"][order]
    rows = []
    for u in np.unique(a["uid"]):
        m = np.where(a["uid"] == u)[0]; s = a["seq"][m].astype(np.int64)
        for j in np.where(np.diff(s) > 1)[0]:
            i0 = m[j]
            if rx[i0] - t0 < 10e6:
                continue
            T = tx[i0]
            lo = np.searchsorted(txs, T - 40000); hi = np.searchsorted(txs, T, side="right")
            inq = lvs[lo:hi] > T
            total = int(inq.sum()); own = int((inq & (uids[lo:hi] == u)).sum())
            senders = len(np.unique(uids[lo:hi][txs[lo:hi] > T - 500]))
            rows.append((total, own, senders, int(s[j + 1] - s[j] - 1)))
    r = np.array(rows)
    print(f"{tag}: {len(r)} gaps; queued total {r[:,0].min()}-{r[:,0].max()} (median {np.median(r[:,0]):.0f}); "
          f"own frames queued {r[:,1].min()}-{r[:,1].max()} (median {np.median(r[:,1]):.0f}); senders in the last 0.5 ms {r[:,2].min()}-{r[:,2].max()}")

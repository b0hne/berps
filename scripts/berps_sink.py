# #!/usr/bin/env python3
# """PC-side load sink for the BERPS loaded-slot capture (UDP :9001).

# Each board's data slot fires a burst of sequence-numbered datagrams at this
# sink. The wire format written by berps_test_payload_send() in main.c is:

#     bytes 0..3  uid_key   (uint32, little-endian)   -- FNV-1a of the board UID
#     bytes 4..7  seq       (uint32, little-endian)   -- per-board, monotonic
#     bytes 8..   padding                             -- ignored

# Per node we track throughput and loss. Loss is inferred from sequence gaps
# (seq jumps forward by more than 1 -> the skipped seqs were dropped in the
# shared bottleneck). A board reset restarts seq near 0; a backward jump is
# counted as a reset boundary, not as loss, so a mid-capture reboot does not
# poison the loss figure.

# Stops after DURATION_S seconds (default 3600, matched to the :9000 logger) or
# on Ctrl-C, then prints a per-node table: packets, volume, mean rate, loss %,
# and reset count. Cross-reference uid_key with the k= field in the :9000 log to
# map a key back to a board IP.

# Usage: berps_sink.py [duration_s]
# """
# import os
import socket
# import struct
# import sys
# import time

# PORT = 9001
# DURATION_S = int(sys.argv[1]) if len(sys.argv) > 1 else 3600
# RESET_BACKSTEP = 16  # seq dropping by >= this many counts as a board reset


# class Node:
#     """Per-board accumulator: counts, byte volume, loss and reset tracking."""

#     def __init__(self):
#         self.pkts = 0
#         self.bytes = 0
#         self.lost = 0
#         self.resets = 0
#         self.prev_seq = None

#     def observe(self, seq, nbytes):
#         """Fold one datagram in, updating loss (forward gap) and resets."""
#         self.pkts += 1
#         self.bytes += nbytes
#         if self.prev_seq is None:
#             self.prev_seq = seq
#             return
#         delta = seq - self.prev_seq
#         if delta <= 0:
#             if self.prev_seq - seq >= RESET_BACKSTEP:
#                 self.resets += 1  # board rebooted; new seq segment, no loss charged
#             self.prev_seq = seq
#             return
#         if delta > 1:
#             self.lost += delta - 1  # seqs between prev+1 and seq-1 never arrived
#         self.prev_seq = seq


# def main():
#     sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
#     sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
#     sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
#     sock.bind(("", PORT))
#     sock.settimeout(1.0)  # wake regularly so the deadline is honored under silence

#     nodes = {}
#     t0 = time.monotonic()
#     print(f"sink on UDP :{PORT} for {DURATION_S/60:.0f} min  (Ctrl-C stops early)")
#     try:
#         while time.monotonic() - t0 < DURATION_S:
#             try:
#                 data, _ = sock.recvfrom(2048)
#             except socket.timeout:
#                 continue
#             if len(data) < 8:
#                 continue
#             key, seq = struct.unpack_from("<II", data, 0)
#             nodes.setdefault(key, Node()).observe(seq, len(data))
#     except KeyboardInterrupt:
#         pass

#     elapsed = time.monotonic() - t0
#     print(f"\nsink ran {elapsed:.1f}s, {len(nodes)} node(s)\n")
#     print(f"{'uid_key':>10}{'pkts':>10}{'MB':>10}{'Mbit/s':>9}"
#           f"{'loss%':>8}{'resets':>8}")
#     for key in sorted(nodes):
#         n = nodes[key]
#         seen = n.pkts + n.lost
#         loss = 100 * n.lost / seen if seen else 0.0
#         mb = n.bytes / 1e6
#         mbit = n.bytes * 8 / 1e6 / elapsed if elapsed else 0.0
#         print(f"{key:>10X}{n.pkts:>10}{mb:>10.1f}{mbit:>9.2f}"
#               f"{loss:>8.2f}{n.resets:>8}")


# if __name__ == "__main__":
#     main()

#!/usr/bin/env python3
"""PC-side load sink for the BERPS loaded-slot capture (UDP :9001).

Each board's data slot fires a burst of sequence-numbered datagrams at this
sink. The wire format written by berps_test_payload_send() in main.c is:

    bytes 0..3  uid_key   (uint32, little-endian)   -- FNV-1a of the board UID
    bytes 4..7  seq       (uint32, little-endian)   -- per-board, monotonic
    bytes 8..15 tx_us     (uint64, little-endian)   -- sender's corrected clock
    bytes 16..  padding                             -- ignored

Firmware older than the tx-stamp change leaves bytes 8..15 as padding; such
packets are still counted, they just carry no latency (see LAT_SANE_US).

Per node we track throughput and loss. Loss is inferred from sequence gaps
(seq jumps forward by more than 1 -> the skipped seqs were dropped in the
shared bottleneck). A board reset restarts seq near 0; a backward jump is
counted as a reset boundary, not as loss, so a mid-capture reboot does not
poison the loss figure.

Stops after DURATION_S seconds (default 3600) or on Ctrl-C, then prints a
per-node table: packets, volume, mean rate, loss %, and reset count.

An optional timeseries CSV (2nd arg) receives a snapshot of every node every
TS_INTERVAL_S seconds (3rd arg, default 5): columns
t_s,uid_key,cum_pkts,cum_lost,cum_bytes,lat_med_us,lat_p99_us,lat_max_us.
The three count columns are cumulative, so diff consecutive rows per node for
per-interval delivered/lost, i.e. loss-vs-time split by priority across a
phase transition. The three latency columns are per-bin, not cumulative, and
read -1 when no packet in that bin carried a usable pair of timestamps.
stdout stays the final summary so existing harnesses are unaffected.

Latency is one-way: the sender writes its corrected-clock time into the
payload and the kernel stamps arrival via SO_TIMESTAMPNS, so the figure
carries the fleet's sync error (order 100 us) as an offset. Absolute values
are therefore soft; comparisons between runs on the same fleet are not.

Usage: berps_sink.py [duration_s] [timeseries_csv] [interval_s]
"""
import os
import socket
import struct
import sys
import time

PORT = 9001
DURATION_S = int(sys.argv[1]) if len(sys.argv) > 1 else 3600
TS_PATH = sys.argv[2] if len(sys.argv) > 2 else None
TS_INTERVAL_S = float(sys.argv[3]) if len(sys.argv) > 3 else 5.0
RESET_BACKSTEP = 16  # seq dropping by >= this many counts as a board reset
# Widest |rx - tx| still read as a latency. Two cases produce a number that is
# arithmetically valid but meaningless: firmware without the tx stamp (bytes
# 8..15 are padding zeros, so the delta is the epoch itself), and a board that
# has not taken its first sync yet (its corrected clock still runs near counter
# zero). Both land many orders of magnitude outside this band; real one-way
# latency plus the fleet's sync error stays well under a millisecond.
LAT_SANE_US = 1_000_000
# Gap between the NTP epoch (1900-01-01) and the Unix epoch (1970-01-01).
# udp_sync.c is moving from stamping the former to stamping the latter; this
# sink accepts either and reports which it saw, so a fleet caught half-way
# through that flash cannot empty the latency column without saying so. That
# silence is what cost the e48-e50 runs.
NTP_UNIX_OFFSET_US = 2_208_988_800_000_000

# CPython does not export SO_TIMESTAMPNS. It is SO_TIMESTAMPNS_OLD == 35 on
# every Linux ABI where time_t matches __kernel_long_t, which holds on x86_64;
# SCM_TIMESTAMPNS carries the same value as the ancillary message type.
SO_TIMESTAMPNS = getattr(socket, "SO_TIMESTAMPNS", 35)


class Node:
    """Per-board accumulator: counts, byte volume, loss and reset tracking."""

    def __init__(self):
        self.pkts = 0
        self.bytes = 0
        self.lost = 0
        self.resets = 0
        self.prev_seq = None
        self.lat = []  # one-way latencies for the current bin; snapshot() drains it
        self.rejected = 0  # packets whose tx stamp was not usable (see main())
        self.reject_eg = 0  # one example delta, to name the cause in the warning

    def observe(self, seq, nbytes):
        """Fold one datagram in, updating loss (forward gap) and resets."""
        self.pkts += 1
        self.bytes += nbytes
        if self.prev_seq is None:
            self.prev_seq = seq
            return
        delta = seq - self.prev_seq
        if delta <= 0:
            if self.prev_seq - seq >= RESET_BACKSTEP:
                self.resets += 1  # board rebooted; new seq segment, no loss charged
            self.prev_seq = seq
            return
        if delta > 1:
            self.lost += delta - 1  # seqs between prev+1 and seq-1 never arrived
        self.prev_seq = seq


def snapshot(tsf, nodes, t):
    """Write one cumulative row per node at capture-relative time t (s).

    The absolute wall time goes in the last column so a periodic load can be
    phase-folded exactly: the breathing triangle is driven from the fleet's
    corrected clock, which is now the same epoch, so its phase is
    t_unix_us % BERPS_BREATHE_PERIOD_US. Capture-relative time cannot give
    that, since the sink starts at an arbitrary point in the cycle. The column
    is appended rather than inserted so existing readers, which index fields
    0..7 positionally, keep working.
    """
    now_us = int(time.time() * 1e6)
    for key in sorted(nodes):
        n = nodes[key]
        if n.lat:
            s = sorted(n.lat)
            med, p99, mx = s[len(s)//2], s[min(len(s)-1, int(len(s)*0.99))], s[-1]
            n.lat = []
        else:
            med = p99 = mx = -1
        tsf.write(f"{t:.1f},{key:08X},{n.pkts},{n.lost},{n.bytes},"
                  f"{med},{p99},{mx},{now_us}\n")



def decode_sched_blob(blob):
    """Schedule blob -> {uid_key: (offset_us, est_us)}, in schedule order.

    Layout mirrors the firmware's stamp: count u8, pad u8, then 12 bytes per
    candidate (uid_key u32, offset u32, est u32), all little-endian. A denied
    candidate carries offset 0xFFFFFFFF (BERPS_SCHEDULE_NO_SLOT).
    """
    cnt = blob[0]
    out = {}
    for i in range(cnt):
        k, off, est = struct.unpack_from("<III", blob, 2 + 12 * i)
        out[k] = (off, est)
    return out


def blob_diff_report(blob_kept, bad):
    """Print the VALUE-level difference behind each digest divergence.

    For each divergent cycle where both a majority and a minority schedule
    blob survived, decode both and print exactly which candidate's offset or
    width the minority disagreed about. This is the readable answer the
    one-way hash cannot give; three nights of corruption events were
    localized by wire forensics instead because only the hash existed.
    """
    if not blob_kept:
        return
    shown = 0
    last_cycle = None
    for c in sorted(bad):
        if c not in blob_kept or shown >= 10:
            continue
        if last_cycle is not None and c == last_cycle + 1:
            last_cycle = c
            continue  # one diff per contiguous event is enough
        last_cycle = c
        tally = {}
        for k, (h, _) in bad[c].items():
            tally.setdefault(h, []).append(k)
        by_size = sorted(tally.values(), key=len, reverse=True)
        maj_keys, min_keys = by_size[0], by_size[-1]
        maj_blob = next((blob_kept[c][k] for k in maj_keys
                         if k in blob_kept[c]), None)
        min_blob = next((blob_kept[c][k] for k in min_keys
                         if k in blob_kept[c]), None)
        if maj_blob is None or min_blob is None or maj_blob == min_blob:
            continue
        maj, mino = decode_sched_blob(maj_blob), decode_sched_blob(min_blob)
        print(f"  schedule diff, cycle {c} "
              f"(minority {', '.join(f'{k:08X}' for k in min_keys)}):")
        for k in sorted(set(maj) | set(mino)):
            a, b = maj.get(k), mino.get(k)
            if a == b:
                continue
            fa = "absent" if a is None else f"off={a[0]} est={a[1]}"
            fb = "absent" if b is None else f"off={b[0]} est={b[1]}"
            print(f"    {k:08X}: majority {fa}  |  minority {fb}")
        shown += 1


def digest_report(digests, path=None, blob_kept=None):
    """Do the nodes agree on the schedule, cycle by cycle?

    A cycle is only evidence if at least two nodes reported it: one node
    agreeing with itself proves nothing. Cycles where a node was not due carry
    no digest from it, which is expected under multi-rate and is not a
    disagreement.

    A handful of mismatches at epoch boundaries is normal -- a late announce
    leaves one node briefly holding a different width, and the digest is
    supposed to show that. A sustained rate is the bug.
    """
    comparable = {c: d for c, d in digests.items() if len(d) >= 2}
    if not comparable:
        print("\nschedule digest: no cycle seen by two or more nodes "
              "(is the firmware built with the digest?)")
        return
    bad = {c: d for c, d in comparable.items()
           if len({h for h, _ in d.values()}) > 1}
    span = max(comparable) - min(comparable) + 1
    print(f"\nschedule agreement")
    print(f"  cycles with >= 2 reporters   {len(comparable):,} of {span:,} spanned")
    print(f"  cycles where digests differ  {len(bad):,} "
          f"({100.0 * len(bad) / len(comparable):.4f} %)")
    if bad:
        worst = sorted(bad)[:5]
        print("  first divergences:")
        for c in worst:
            seen = {f"{k:08X}": f"{h:08X}" for k, (h, _) in bad[c].items()}
            print(f"    cycle {c}: {seen}")
        blob_diff_report(blob_kept or {}, bad)
    if path:
        with open(path, "w") as f:
            f.write("cycle,uid_key,digest,rx_us\n")
            for c in sorted(comparable):
                for k, (h, rx) in sorted(comparable[c].items()):
                    f.write(f"{c},{k:08X},{h:08X},{rx if rx else ''}\n")
        print(f"  per-cycle digests -> {path}")


def main():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    sock.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
    sock.bind(("", PORT))
    sock.settimeout(1.0)  # wake regularly so the deadline is honored under silence

    nodes = {}
    digests = {}   # cycle -> {uid_key: (digest, rx_us)}; see digest_report()
    # Full-schedule blobs, bytes 28+ of the payload (count u8, pad u8, then
    # per candidate: uid_key u32, offset u32, est u32). The digest says THAT
    # two nodes disagreed; the blob says WHAT the two schedules were, which
    # is the difference between an event count and a diagnosis -- three
    # nights of events were spent inferring the disputed value from wire
    # forensics because the hash is one-way. A sliding cache holds the last
    # blobs per cycle; the moment a cycle shows two distinct digests, its
    # blobs are moved to `kept` and survive for the report.
    blob_cache = {}  # cycle -> {uid_key: blob}, evicted past BLOB_WINDOW
    blob_kept = {}   # divergent cycles only, retained for the report
    BLOB_WINDOW = 2000
    epochs = set()  # epochs actually seen on the wire; >1 means a partial flash
    t0 = time.monotonic()
    print(f"sink on UDP :{PORT} for {DURATION_S/60:.0f} min  (Ctrl-C stops early)")

    tsf = open(TS_PATH, "w", buffering=1) if TS_PATH else None
    if tsf:
        tsf.write("t_s,uid_key,cum_pkts,cum_lost,cum_bytes,"
                  "lat_med_us,lat_p99_us,lat_max_us,t_unix_us\n")
    next_flush = t0 + TS_INTERVAL_S

    try:
        while True:
            now = time.monotonic()
            if now - t0 >= DURATION_S:
                break
            if tsf and now >= next_flush:
                snapshot(tsf, nodes, now - t0)
                next_flush += TS_INTERVAL_S
            try:
                data, anc, _, _ = sock.recvmsg(2048, socket.CMSG_SPACE(16))
            except socket.timeout:
                continue
            if len(data) < 16:
                continue
            rx_us = None
            for lvl, typ, cdata in anc:
                if lvl == socket.SOL_SOCKET and typ == SO_TIMESTAMPNS:
                    s, ns = struct.unpack("qq", cdata)
                    rx_us = s * 1_000_000 + ns // 1000
            key, seq, tx_us = struct.unpack_from("<IIQ", data, 0)
            n = nodes.setdefault(key, Node())
            n.observe(seq, len(data))
            # Schedule digest, bytes 16..27: the cycle the sender built a
            # schedule for and an FNV-1a over that schedule. Every node
            # transmitting in a cycle stamps the same pair, so agreement is
            # checked by grouping on the cycle -- no clock alignment needed,
            # which is what made `dem` useless once the member set varied.
            # Only the first arrival per (node, cycle) is kept: the rest of the
            # slot repeats it, and a two-hour run has 218k cycles.
            if len(data) >= 28:
                sd_cycle, sd_hash = struct.unpack_from("<QI", data, 16)
                if sd_cycle:
                    dc = digests.setdefault(sd_cycle, {})
                    dc.setdefault(key, (sd_hash, rx_us))
                    # schedule blob, if this firmware stamps one
                    if len(data) >= 30:
                        cnt = data[28]
                        if 0 < cnt <= 16 and len(data) >= 30 + 12 * cnt:
                            blob = bytes(data[28:30 + 12 * cnt])
                            store = (blob_kept if sd_cycle in blob_kept
                                     else blob_cache)
                            store.setdefault(sd_cycle, {}).setdefault(key, blob)
                    # a second distinct hash for this cycle: keep its blobs
                    if (sd_cycle not in blob_kept and
                            len({h for h, _ in dc.values()}) > 1):
                        blob_kept[sd_cycle] = blob_cache.pop(sd_cycle, {})
                    if len(blob_cache) > BLOB_WINDOW:
                        for old in sorted(blob_cache)[:len(blob_cache) - BLOB_WINDOW]:
                            del blob_cache[old]
            if rx_us is not None:
                d = rx_us - tx_us
                if abs(d) < LAT_SANE_US:
                    src = "Unix"
                elif abs(d + NTP_UNIX_OFFSET_US) < LAT_SANE_US:
                    d += NTP_UNIX_OFFSET_US
                    src = "NTP"
                else:
                    src = None
                if src is None:
                    n.rejected += 1
                    n.reject_eg = d
                else:
                    if src not in epochs:
                        epochs.add(src)
                        print(f"note: tx stamps are on the {src} epoch")
                        if len(epochs) > 1:
                            print("WARNING: both epochs present — the fleet is "
                                  "partially flashed. Per-packet latency is "
                                  "still correct, but the fleet is not uniform "
                                  "and its cycle grids are 15 ms apart.")
                    n.lat.append(d)
    except KeyboardInterrupt:
        pass

    elapsed = time.monotonic() - t0
    if tsf:
        snapshot(tsf, nodes, elapsed)  # final bin
        tsf.close()

    print(f"\nsink ran {elapsed:.1f}s, {len(nodes)} node(s)\n")
    # Say so loudly rather than emitting a column of -1: an empty latency
    # column reads as "the feature is off", but it is usually a clock-epoch or
    # firmware mismatch, and it costs a whole run to notice after the fact.
    rej = sum(n.rejected for n in nodes.values())
    if rej:
        eg = next(n.reject_eg for n in nodes.values() if n.rejected)
        print(f"WARNING: {rej} packet(s) carried an unusable tx stamp and have "
              f"no latency (example delta {eg} us).\n"
              f"         Cause is firmware without the tx stamp, a board that "
              f"has not synced yet, or a clock-epoch mismatch.\n")
    print(f"{'uid_key':>10}{'pkts':>10}{'MB':>10}{'Mbit/s':>9}"
          f"{'loss%':>8}{'resets':>8}")
    for key in sorted(nodes):
        n = nodes[key]
        seen = n.pkts + n.lost
        loss = 100 * n.lost / seen if seen else 0.0
        mb = n.bytes / 1e6
        mbit = n.bytes * 8 / 1e6 / elapsed if elapsed else 0.0
        print(f"{key:>10X}{n.pkts:>10}{mb:>10.1f}{mbit:>9.2f}"
              f"{loss:>8.2f}{n.resets:>8}")

    # Schedule agreement, if the firmware carries the digest. Written beside the
    # timeseries CSV when one was requested, so a run keeps its evidence
    # together.
    digest_report(digests,
                  os.path.join(os.path.dirname(sys.argv[2]), "digests.csv")
                  if len(sys.argv) > 2 and sys.argv[2] else None,
                  blob_kept)


if __name__ == "__main__":
    main()

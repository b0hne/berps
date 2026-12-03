#!/usr/bin/env python3
"""Per-packet send-path cost from the 9000 log's "dwt" lines.

The DWT-probe build (BERPS_DWT_PROBE=1) brackets every payload sendto() with
the CM7 cycle counter and, through a gate the driver checks, the leg inside
low_level_output() and the HAL transmit call within that. The board publishes
the accumulators cumulatively; this reads any span of the log and differences
last against first, so a lost log packet costs nothing and the capture window
does not need to be aligned with anything.

The split answers one question: where do the ~65 us of software per packet
live? Everything above the driver -- socket layer, netbuf, the 1.5 KB copy
into the stack's pbuf, udp/ip/etharp -- is "stack"; descriptor chaining in
low_level_output is "driver"; the HAL call that hands the frame to DMA plus
the eager release is "hal".

    stack = tot - llo        driver = llo - hal        hal

Sanity built in: the gated driver-entry count must move in step with the
packet count. If it does not, foreign frames crossed the gate (another thread
transmitting while the send loop ran) or sends failed mid-loop, and the
driver legs are polluted; the report says so instead of averaging it away.

Usage:
  scripts/dwt_report.py 9000.log [more.log ...]
  ... | scripts/dwt_report.py -
"""
import re
import sys

LINE = re.compile(
    r"(?:(\d{2}):(\d{2}):(\d{2}\.\d+)\s+)?\S*\s*ip=(\S+) k=([0-9A-F]{8}) dwt "
    r"pkts=(\d+) llo=(\d+) tot_us=(\d+) llo_us=(\d+) hal_us=(\d+)"
    r"(?: tx_us=(\d+))?")


def parse(stream):
    """Collect dwt samples per board key from one log stream.

    Returns {key: [(wall_s_or_None, ip, pkts, llo_calls, tot, llo, hal)]},
    in file order. The wall clock comes from the collector's line prefix when
    present and is only used to report the observation span.
    """
    out = {}
    for line in stream:
        m = LINE.search(line)
        if not m:
            continue
        h, mi, s, ip, key = m.group(1), m.group(2), m.group(3), m.group(4), m.group(5)
        wall = None
        if h is not None:
            wall = int(h) * 3600 + int(mi) * 60 + float(s)
        row = (wall, ip) + tuple(int(m.group(i)) for i in range(6, 11))
        row += (int(m.group(11)) if m.group(11) else -1,)
        out.setdefault(key, []).append(row)
    return out


def split_runs(rows):
    """Cut the sample list wherever a counter goes backwards.

    The accumulators are zeroed by a reset, so a log that spans a reflash holds
    two independent series. Differencing across the seam mixes them: the packet
    count comes from one run and the elapsed time from both, which is how a
    correct 183 us/pkt arrived alongside a rate three times too low.
    """
    runs, cur = [], []
    for r in rows:
        if cur and r[2] < cur[-1][2]:
            runs.append(cur)
            cur = []
        cur.append(r)
    if cur:
        runs.append(cur)
    return runs


def report(key, rows, run_no=0, n_runs=1):
    """Print the per-packet breakdown for one board from its first/last rows."""
    first, last = rows[0], rows[-1]
    d_pkts = last[2] - first[2]
    d_llo_calls = last[3] - first[3]
    d_tot = last[4] - first[4]
    d_llo = last[5] - first[5]
    d_hal = last[6] - first[6]
    d_tx = (last[7] - first[7]) if last[7] >= 0 and first[7] >= 0 else -1
    span = ""
    if first[0] is not None and last[0] is not None and last[0] > first[0]:
        span = f" over {last[0] - first[0]:.0f} s ({d_pkts / (last[0] - first[0]):.0f} pkts/s)"
    tag = f" run {run_no}/{n_runs}" if n_runs > 1 else ""
    print(f"\n=== {last[1]} (k={key}){tag}: {d_pkts:,} packets{span}, "
          f"{len(rows)} samples ===")
    if d_pkts <= 0:
        print("  no packets in this span — nothing to report")
        return
    if d_tot == 0:
        print("  !! CYCLE COUNTER DEAD: every accumulator read zero across "
              f"{d_pkts:,} packets.")
        print("     DWT->CYCCNT never advanced, so TRCENA or the DWT software")
        print("     lock did not take. Nothing here is a measurement.")
        return
    tot = d_tot / d_pkts
    llo = d_llo / d_pkts
    hal = d_hal / d_pkts
    print(f"  total sendto()      {tot:7.1f} us/pkt")
    print(f"    stack above drv   {tot - llo:7.1f} us/pkt   (socket+netbuf+copy+udp/ip)")
    print(f"    driver (llo-hal)  {llo - hal:7.1f} us/pkt   (descriptor chain, retries)")
    if d_tx >= 0:
        tx = d_tx / d_pkts
        print(f"    hal transmit      {tx:7.1f} us/pkt   (HAL_ETH_Transmit_IT: descriptors, doorbell)")
        print(f"    hal release       {hal - tx:7.1f} us/pkt   (HAL_ETH_ReleaseTxPacket -> pbuf_free -> mem_free)")
    else:
        print(f"    hal handoff       {hal:7.1f} us/pkt   (HAL_ETH_Transmit_IT + release)")
    if d_llo_calls != d_pkts:
        print(f"  !! GATE CHECK FAILED: {d_llo_calls:,} gated driver entries against "
              f"{d_pkts:,} packets ({d_llo_calls - d_pkts:+,}).")
        print(f"     Foreign frames crossed the gate or sends failed mid-loop;")
        print(f"     the driver and hal legs above are polluted by the difference.")
    else:
        print(f"  gate check: {d_llo_calls:,} driver entries == packets, clean")


def main():
    """Read every named log (or stdin for '-') and report each board found."""
    args = sys.argv[1:]
    if not args:
        raise SystemExit(__doc__)
    boards = {}
    for path in args:
        stream = sys.stdin if path == "-" else open(path)
        for key, rows in parse(stream).items():
            boards.setdefault(key, []).extend(rows)
        if stream is not sys.stdin:
            stream.close()
    if not boards:
        raise SystemExit("no 'dwt' lines found — is this a BERPS_DWT_PROBE=1 "
                         "build, and did the 9000 collector run?")
    for key in sorted(boards):
        runs = split_runs(boards[key])
        if len(runs) > 1:
            print(f"\n{key}: {len(runs)} runs in this log (counters reset "
                  f"between them) — reported separately, never differenced "
                  f"across the seam.")
        for i, run in enumerate(runs, 1):
            if len(run) < 2:
                print(f"\n=== (k={key}) run {i}/{len(runs)}: one sample only, "
                      f"nothing to difference ===")
                continue
            report(key, run, i, len(runs))


if __name__ == "__main__":
    main()

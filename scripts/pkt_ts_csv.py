#!/usr/bin/env python3
"""Convert a recording's pkt_ts.bin to pkt_ts.csv for clean documentation.

The binary log is written by the debugger's sink when PKT_LOG=1: one
24-byte little-endian record per received data frame,
    uid_key u32 | seq u32 | tx_us u64 | rx_ns u64
where tx_us is the sender's corrected-clock send stamp (from the payload)
and rx_ns is this host's kernel SO_TIMESTAMPNS receive time. The CSV keeps
the raw fields (uid_key rendered %08X like every other artefact) so any
derived quantity -- one-way delay, inter-arrival, grid phase -- stays a
reader-side computation with no rounding baked in.

Usage:
    python3 scripts/pkt_ts_csv.py <recording-dir> [more dirs ...]

Writes <dir>/pkt_ts.csv next to the .bin (~2.5x the size); the .bin is
left in place as the compact original.
"""
import os
import struct
import sys

REC = struct.Struct("<IIQQ")


def convert(d):
    """Write pkt_ts.csv next to pkt_ts.bin in recording directory d."""
    src = os.path.join(d, "pkt_ts.bin")
    dst = os.path.join(d, "pkt_ts.csv")
    if not os.path.isfile(src):
        print(f"!! {src}: not found", file=sys.stderr)
        return False
    n = 0
    with open(src, "rb") as f, open(dst, "w") as out:
        out.write("uid_key,seq,tx_us,rx_ns\n")
        while True:
            chunk = f.read(REC.size * 65536)
            if not chunk:
                break
            for key, seq, tx_us, rx_ns in REC.iter_unpack(chunk):
                out.write(f"{key:08X},{seq},{tx_us},{rx_ns}\n")
                n += 1
    print(f"{dst}: {n} rows")
    return True


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    ok = all(convert(d) for d in sys.argv[1:])
    sys.exit(0 if ok else 1)

#!/usr/bin/env python3
"""Decode the on-board schedule bench table read over SWD.

The bench (Core/Src/berps_bench.c, BERPS_BENCH=1) leaves its results in RAM so
they can be read with the debug probe, which every board has -- the firmware's
UART is USART2 on the Morpho header and only one board carries an adapter.

    STM32_Programmer_CLI -c port=SWD sn=<serial> mode=HOTPLUG \
        -r 0x20002830 0x900 bench.bin          # address from arm-none-eabi-nm
    python3 scripts/bench_readout.py bench.bin <count> <core MHz>

Usage: bench_readout.py <dump.bin> [records] [core_mhz]
"""
import struct
import sys

REC = 16 + 7 * 4


def main():
    """Print the bench table grouped by scenario."""
    path = sys.argv[1]
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 49
    mhz = float(sys.argv[3]) if len(sys.argv) > 3 else 96.0
    d = open(path, "rb").read()
    cur = None
    for i in range(count):
        b = d[i * REC:(i + 1) * REC]
        if len(b) < REC:
            break
        name = b[:16].split(b"\0")[0].decode()
        n, ticks, mixed, cold, mean, lo, hi = struct.unpack("<7I", b[16:REC])
        key = (n, ticks, mixed)
        if key != cur:
            cur = key
            print(f"\n--- n={n}, {ticks} ticks each, "
                  f"{'mixed periods' if mixed else 'every cycle'} ---")
            print(f"{'stage':<12}{'mean cy':>9}{'mean us':>9}{'min':>8}{'max':>8}{'cold':>8}")
        print(f"{name:<12}{mean:>9}{mean / mhz:>9.2f}{lo:>8}{hi:>8}{cold:>8}")


if __name__ == "__main__":
    main()

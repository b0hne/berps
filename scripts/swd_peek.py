#!/usr/bin/env python3
"""Live inner-state recorder over SWD: poll firmware globals without halting.

Reads named globals from running boards through their ST-LINK probes in
HOTPLUG mode -- the debug port arbitrates memory access on the bus, the core
never halts, no slot is missed. This is the tier-1 observer: state questions
("is g_my_slot_next_cycle ever true?", "what is est right now?") answered on
the tested firmware with zero code changes and zero reflashes. It would have
answered r011's silent-node question without the due= counter build.

Symbols resolve against the ELF the boards actually run (arm-none-eabi-nm),
so flashing a different build invalidates the addresses: pass the matching
ELF. Values are read as single 32-bit words; multi-word structs would tear
and are deliberately not supported. Sampling costs one CubeProgrammer
process per board per sample (~0.3 s), so the floor is about 0.5 s per
board; the tool nices itself so a recording sink keeps its CPU headroom.

Usage:
    scripts/swd_peek.py --symbols g_slot_open,g_my_slot_next_cycle \\
        --boards pri5,pri10 --period 2 --dur 60 [--elf Release/berps.elf] \\
        [--out peek.csv]

Output CSV: t_unix,board,symbol,hex,dec  (one row per symbol per sample).
"""
import argparse
import csv
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import board_ctl  # tool(), resolve(), cli() -- the probe plumbing


def nm_addresses(elf, symbols):
    """Map symbol names to addresses via the CubeIDE-bundled nm.

    @param elf      Path to the ELF the boards are running.
    @param symbols  Iterable of global names.
    @return dict name -> int address; exits naming any unresolved symbol.
    """
    nm = board_ctl.tool(
        "com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*"
        "/tools/bin/arm-none-eabi-nm")
    out = subprocess.run([nm, elf], capture_output=True, text=True).stdout
    table = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3:
            table[parts[2]] = int(parts[0], 16)
    missing = [s for s in symbols if s not in table]
    if missing:
        sys.exit(f"not in {elf}: {', '.join(missing)} "
                 "(static? wrong build? check arm-none-eabi-nm)")
    return {s: table[s] for s in symbols}


def peek(sn, addrs):
    """One HOTPLUG session reading every address once, core left running.

    @param sn     ST-LINK serial of the probe.
    @param addrs  dict symbol -> address.
    @return dict symbol -> int value (missing keys on parse/probe failure).
    """
    args = ["-c", "port=SWD", f"sn={sn}", "mode=HOTPLUG"]
    for a in addrs.values():
        args += ["-r32", f"0x{a:08X}", "1"]
    rc, out = board_ctl.cli(*args, timeout=30)
    vals = {}
    for m in re.finditer(r"0x([0-9A-Fa-f]{8})\s*:\s*([0-9A-Fa-f]{8})", out):
        vals[int(m.group(1), 16)] = int(m.group(2), 16)
    return {s: vals[a] for s, a in addrs.items() if a in vals}


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--elf", default=os.path.join(board_ctl.REPO, "Release/berps.elf"))
    ap.add_argument("--symbols", required=True, help="comma-separated globals")
    ap.add_argument("--boards", required=True,
                    help="comma-separated (pri3, .108, uid_key, serial)")
    ap.add_argument("--period", type=float, default=2.0, help="seconds per sweep")
    ap.add_argument("--dur", type=float, default=60.0, help="total seconds")
    ap.add_argument("--out", default="", help="CSV path (default: stdout table)")
    args = ap.parse_args()

    os.nice(15)  # the sink's RX headroom outranks us (t092's lesson)
    symbols = [s.strip() for s in args.symbols.split(",") if s.strip()]
    addrs = nm_addresses(args.elf, symbols)
    boards = [board_ctl.resolve(b.strip()) for b in args.boards.split(",")]

    writer = None
    fh = None
    if args.out:
        fh = open(args.out, "w", newline="")
        writer = csv.writer(fh)
        writer.writerow(["t_unix", "board", "symbol", "hex", "dec"])

    t_end = time.time() + args.dur
    while time.time() < t_end:
        t0 = time.time()
        for sn, e in boards:
            vals = peek(sn, addrs)
            now = time.time()
            for s in symbols:
                if s not in vals:
                    row = (f"{now:.3f}", f"pri{e['pri']}", s, "READFAIL", "")
                else:
                    row = (f"{now:.3f}", f"pri{e['pri']}", s,
                           f"0x{vals[s]:08X}", str(vals[s]))
                if writer:
                    writer.writerow(row)
                else:
                    print(" ".join(row), flush=True)
        if fh:
            fh.flush()
        time.sleep(max(0.0, args.period - (time.time() - t0)))
    if fh:
        fh.close()


if __name__ == "__main__":
    main()

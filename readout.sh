#!/usr/bin/env bash
# readout.sh — identify and inspect BERPS boards over ST-LINK, no CubeIDE.
#
# With no argument it enumerates every connected ST-LINK probe, reads each
# board's 96-bit hardware UID over SWD, and derives the IP and priority the
# firmware will assign to it — the definitive "which probe is which board" map.
# The IP/priority table is parsed live from Core/Src/berps_protocol.c, so a
# board swap (edit the table, reflash) is reflected here with no change to this
# script.
#
# With a serial it hot-plugs that board WITHOUT resetting it and reads the
# Cortex-M7 fault status, enough to triage a crash on the spot. For the full
# stacked-frame post-mortem (registers, backtrace) use dump_fault.sh.
#
# Usage:
#   ./readout.sh              board map: serial -> UID -> IP -> priority
#   ./readout.sh <serial>     fault peek of one board (no reset; corpse-safe)
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
PLUGINS=${PLUGINS:-$(ls -d "$HOME"/st/stm32cubeide_*/plugins /opt/st/stm32cubeide_*/plugins 2>/dev/null | sort -V | tail -1)}
[ -n "$PLUGINS" ] || { echo "!! no STM32CubeIDE install found — set PLUGINS=<cubeide>/plugins" >&2; exit 1; }
# newest *executable* programmer: an IDE update can leave a newer plugin dir whose
# binary is not runnable yet (2026-08-23: 2.2.500 appeared mid-chain, Permission denied)
CP=""; for c in $(ls -d "$PLUGINS"/com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.*/tools/bin/STM32_Programmer_CLI 2>/dev/null | sort -r); do
  if [ -x "$c" ]; then CP=$c; break; fi
done
if [ -z "$CP" ]; then echo "!! STM32_Programmer_CLI not found under $PLUGINS" >&2; exit 1; fi

CFG_SRC="$HERE/Core/Src/berps_protocol.c"
UID_BASE=0x1FF0F420

exec python3 - "$CP" "$CFG_SRC" "$UID_BASE" "${1:-}" <<'PYEOF'
import subprocess, sys, re

CP, CFG_SRC, UID_BASE, ARG = sys.argv[1], sys.argv[2], int(sys.argv[3], 16), sys.argv[4]
ANSI = re.compile(r'\x1b\[[0-9;]*m')

def cp(*args):
    return ANSI.sub('', subprocess.run([CP, *args], capture_output=True, text=True).stdout)

def list_serials():
    # --list prints the serials in two sections; dedupe, preserving order.
    return list(dict.fromkeys(re.findall(r'ST-LINK SN\s*:\s*(\S+)', cp("--list"))))

def read_uid_key(sn):
    """Read 3 UID words and reproduce the firmware's FNV-1a key.
    berps_get_uid() memcpys three little-endian words into a byte buffer and
    hashes those 12 bytes in order; we mirror that exactly."""
    out = cp("-c", "port=SWD", f"sn={sn}", "mode=Hotplug", "-r32", hex(UID_BASE), "0xC")
    m = re.search(rf'{UID_BASE:#010X}\s*:\s*([0-9A-Fa-f]{{8}})\s+([0-9A-Fa-f]{{8}})\s+([0-9A-Fa-f]{{8}})',
                  out, re.I)
    if not m:
        return None, None
    words = [int(m.group(i), 16) for i in (1, 2, 3)]
    b = b''.join(w.to_bytes(4, 'little') for w in words)
    h = 2166136261
    for x in b:
        h ^= x; h = (h * 16777619) & 0xffffffff
    return words, h

def load_cfg():
    """Parse { 0xKEY, octet, pri } rows out of berps_protocol.c so the map
    never drifts from the firmware."""
    txt = open(CFG_SRC).read()
    return {int(k, 16): (int(o), int(p))
            for k, o, p in re.findall(r'(?:\{|X\()\s*(0x[0-9A-Fa-f]+)\s*,\s*(\d+)\s*,\s*(\d+)\s*[\})]', txt)}

def peek_fault(sn):
    regs = {"CFSR": 0xE000ED28, "HFSR": 0xE000ED2C, "MMFAR": 0xE000ED34,
            "BFAR": 0xE000ED38, "ICSR": 0xE000ED04, "SHCSR": 0xE000ED24}
    print(f"== fault peek {sn} (hot-plug, no reset) ==")
    vals = {}
    for name, addr in regs.items():
        out = cp("-c", "port=SWD", f"sn={sn}", "mode=Hotplug", "-r32", hex(addr), "0x4")
        m = re.search(rf'{addr:#010X}\s*:\s*([0-9A-Fa-f]{{8}})', out, re.I)
        v = int(m.group(1), 16) if m else None
        vals[name] = v
        print(f"  {name:6} = " + ("0x%08X" % v if v is not None else "<read failed>"))
    cfsr = vals.get("CFSR") or 0
    hint = []
    if cfsr & 0x8000: hint.append(f"BFARVALID -> faulting addr 0x{vals.get('BFAR',0):08X}")
    if cfsr & 0x0200: hint.append("PRECISERR (precise data bus fault)")
    if cfsr & 0x0400: hint.append("IMPRECISERR")
    if cfsr & 0x0080: hint.append(f"MMARVALID -> 0x{vals.get('MMFAR',0):08X}")
    if (vals.get("HFSR") or 0) & 0x40000000: hint.append("HFSR.FORCED (escalated)")
    if cfsr == 0 and (vals.get("HFSR") or 0) == 0:
        hint.append("clean — no fault latched (board healthy or was reset)")
    if hint:
        print("  decode: " + "; ".join(hint))
    print("  (full stacked-frame post-mortem: ./dump_fault.sh)")

if ARG:
    peek_fault(ARG)
    sys.exit(0)

# --- identity map ---------------------------------------------------------
cfg = load_cfg()
serials = list_serials()
if not serials:
    print("!! no ST-LINK probes found", file=sys.stderr); sys.exit(1)

rows = []
for sn in serials:
    words, key = read_uid_key(sn)
    if key is None:
        rows.append((sn, "<UID read failed>", "", "", ""))
        continue
    octet, pri = cfg.get(key, (200, 255))
    uid = f"{words[0]:08X} {words[1]:08X} {words[2]:08X}"
    rows.append((sn, uid, f"0x{key:08X}", f".{octet}", str(pri)))

rows.sort(key=lambda r: (r[3] or "~"))   # by IP
print(f"{'ST-LINK serial':26} {'UID (3 LE words)':30} {'key':11} {'IP':7} pri")
print("-" * 84)
unmapped = 0
for sn, uid, key, ip, pri in rows:
    flag = "  <-- UNMAPPED" if pri == "255" else ""
    print(f"{sn:26} {uid:30} {key:11} {ip:7} {pri}{flag}")
    if pri == "255": unmapped += 1
print("-" * 84)
print(f"{len(rows)} probe(s); {unmapped} unmapped" +
      ("" if not unmapped else " (falls back to .200/pri255 — add its key to berps_protocol.c)"))
PYEOF

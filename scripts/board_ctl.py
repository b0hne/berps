#!/usr/bin/env python3
"""Take one board out of the fleet, and put it back, from the PC.

Membership experiments need a node to disappear and reappear on cue. Every
board hangs on its own ST-LINK, so this drives the probe rather than the
network: nothing here needs the board to cooperate, and the fleet sees exactly
what it would see from a crash, a reset, or a dead board.

  board_ctl.py list                          probes -> board (pri, ip, key, ST-LINK fw)
  board_ctl.py pri3 hold --for 60            halt the core for 60 s, then RESET it (clean rejoin)
  board_ctl.py pri3 hold --for 60 --release resume
                                             ... then RESUME it: it continues with its stale
                                             view of the fleet -- the meaner variant
  board_ctl.py .108 reset                    hardware reset now (reboots, rejoins in ~5-10 s)
  board_ctl.py 10.100.1.108 erase            mass erase: silent until flashed again
  board_ctl.py pri3 flash                    flash.sh this probe with the current ELF
  board_ctl.py pri3 upgrade-stlink           ST-LINK firmware upgrade (ST's own tool)

Boards are named by priority (`pri3`), IP (`.108`, `10.100.1.108`), uid_key
or probe serial; the map is scripts/stlink_map.json (from readout.sh).

Mechanisms, and what they need:
  hold      ST-LINK_gdbserver --attach + gdb keeps the core HALTED while it is
            attached; the board stops announcing and sending within a cycle.
            Release is `monitor reset` + detach (default) or plain detach
            (resume). Needs probe firmware >= V2J45: the gdbserver refuses older
            probes ("firmware upgrade required"); the CLI programmer's -halt is
            undone by its own disconnect (measured 2026-08-17), so it cannot
            hold.
  reset     STM32_Programmer_CLI -hardRst (NRST pulse). Any probe firmware.
  erase     STM32_Programmer_CLI -e all. Any probe firmware. flash.sh restores.
  upgrade-stlink
            java -jar STLinkUpgrade.jar -sn <serial>: upgrades immediately
            (there is no query mode; the target's firmware is untouched).

Every action prints one line `t_unix action board serial [detail]` on stdout,
which run_test.sh appends to the recording's events.txt.
"""
import argparse
import glob
import json
import os
import re
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
_plugin_roots = sorted(
    glob.glob(os.path.expanduser("~/st/stm32cubeide_*/plugins"))
    + glob.glob("/opt/st/stm32cubeide_*/plugins"))
PLUGINS = os.environ.get("PLUGINS") or (_plugin_roots[-1] if _plugin_roots else "")
MAP = os.path.join(HERE, "stlink_map.json")


def tool(pattern):
    """Newest plugin match that is actually usable.

    An IDE update can leave a newer plugin directory whose binaries are not
    executable yet (2026-08-23: cubeprogrammer 2.2.500 appeared mid-chain with
    Permission denied), so prefer the newest hit that passes an execute check:
    for a file hit the file itself, for a bin directory its STM32_Programmer_CLI.
    """
    hits = sorted(glob.glob(os.path.join(PLUGINS, pattern)))
    if not hits:
        raise SystemExit(f"tool not found under {PLUGINS}: {pattern}")
    for h in reversed(hits):
        probe = h if os.path.isfile(h) else os.path.join(h, "STM32_Programmer_CLI")
        if os.access(probe, os.X_OK) or (os.path.isdir(h) and not os.path.exists(probe)):
            return h
    return hits[-1]


def load_map():
    with open(MAP) as f:
        return json.load(f)["probes"]


def resolve(name):
    """'pri3' | '.108' | '10.100.1.108' | uid_key | serial -> (serial, entry)."""
    probes = load_map()
    n = name.strip()
    for sn, e in probes.items():
        if n == sn or n.upper() == e["uid_key"]:
            return sn, e
        if re.fullmatch(r"pri\s*\d+", n, re.I) and int(re.sub(r"\D", "", n)) == e["pri"]:
            return sn, e
        if n == e["ip"] or (n.startswith(".") and e["ip"].endswith(n)):
            return sn, e
    raise SystemExit(f"unknown board '{name}'; see `board_ctl.py list`")


def event(action, e, sn, detail=""):
    line = f"{time.time():.3f} {action} pri{e['pri']} {e['ip']} {sn} {detail}".rstrip()
    print(line, flush=True)
    return line


def cli(*args, timeout=90):
    cp = tool("com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.*/tools/bin/STM32_Programmer_CLI")
    r = subprocess.run([cp, *args], capture_output=True, text=True, timeout=timeout)
    out = re.sub(r"\x1b\[[0-9;]*m", "", r.stdout + r.stderr)
    return r.returncode, out


def cmd_list(_):
    probes = load_map()
    print(f"{'board':>6} {'ip':>13} {'uid_key':>9} {'ST-LINK serial':>26} {'probe fw':>9}")
    for sn, e in sorted(probes.items(), key=lambda kv: kv[1]["pri"]):
        print(f"pri{e['pri']:<3} {e['ip']:>13} {e['uid_key']:>9} {sn:>26} {e.get('stlink_fw', '?'):>9}")


def cmd_reset(sn, e, _):
    rc, out = cli("-c", "port=SWD", f"sn={sn}", "mode=HOTPLUG", "-hardRst")
    ok = "Hard reset is performed" in out or "reset is performed" in out
    event("reset", e, sn, "ok" if ok else f"FAILED rc={rc}")
    return 0 if ok else 1


def cmd_erase(sn, e, _):
    rc, out = cli("-c", "port=SWD", f"sn={sn}", "mode=UR", "-e", "all", timeout=180)
    ok = "Mass erase successfully achieved" in out or "successfully" in out.lower()
    event("erase", e, sn, "ok" if ok else f"FAILED rc={rc}")
    return 0 if ok else 1


def cmd_flash(sn, e, _):
    r = subprocess.run([os.path.join(REPO, "flash.sh"), sn], capture_output=True, text=True,
                       timeout=300, cwd=REPO)
    ok = re.search(r"done: 1 ok, 0 failed", r.stdout) is not None
    event("flash", e, sn, "ok" if ok else "FAILED")
    if not ok:
        sys.stderr.write(r.stdout[-800:])
    return 0 if ok else 1


def cmd_upgrade(sn, e, _):
    jar = tool("com.st.stm32cube.ide.mcu.externaltools.stlink-gdb-server.*/tools/bin/STLinkUpgrade.jar")
    r = subprocess.run(["java", "-jar", jar, "-sn", sn], capture_output=True, text=True, timeout=300)
    m = re.search(r"Version read:\s*([\d.]+)", r.stdout)
    ok = "Upgrade is successful" in r.stdout and m
    fw = f"V2J{m.group(1).split('.')[1]}M{m.group(1).split('.')[2]}" if m else "?"
    event("upgrade-stlink", e, sn, f"ok {fw}" if ok else "FAILED " + r.stdout.strip()[-120:])
    if ok:  # remember it in the map
        with open(MAP) as f:
            data = json.load(f)
        data["probes"][sn]["stlink_fw"] = fw
        with open(MAP, "w") as f:
            json.dump(data, f, indent=1)
    return 0 if ok else 1


def cmd_hold(sn, e, a):
    """Halt via gdbserver attach for --for seconds, then reset or resume."""
    gdbsrv = tool("com.st.stm32cube.ide.mcu.externaltools.stlink-gdb-server.linux64_*/tools/bin/ST-LINK_gdbserver")
    cubeprog = tool("com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.linux64_*/tools/bin")
    gdb = tool("com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*/tools/bin/arm-none-eabi-gdb")
    port = 61300 + 10 * (e["pri"] % 100)  # gdbserver also takes port+1 (SWV); neighbours must not collide

    log = open(f"/tmp/berps_gdbsrv_{sn}.log", "w")
    srv = subprocess.Popen([gdbsrv, "-g", "-d", "-p", str(port), "-i", sn, "-cp", cubeprog],
                           stdout=log, stderr=subprocess.STDOUT)
    try:
        for _ in range(80):
            with open(log.name) as f:
                txt = f.read()
            if "Waiting for debugger connection" in txt or "Listening at" in txt:
                break
            if "Error" in txt:
                event("hold", e, sn, "FAILED gdbserver: " + txt.strip().splitlines()[-1][:120])
                return 1
            time.sleep(0.25)
        else:
            event("hold", e, sn, "FAILED gdbserver did not come up")
            return 1
        release = ["monitor reset"] if a.release == "reset" else []
        cmds = ["set confirm off", f"target extended-remote localhost:{port}"]
        r = subprocess.Popen([gdb, "-batch"] + sum((["-ex", c] for c in cmds), []) +
                             ["-ex", f"shell sleep {a.for_s}"] +
                             sum((["-ex", c] for c in release), []) + ["-ex", "detach"],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        # attach is immediate; the board is silent from here
        t0 = time.time()
        event("hold", e, sn, f"for {a.for_s:g}s release={a.release}")
        out, _ = r.communicate(timeout=a.for_s + 60)
        ok = "detached" in out.lower() and "could not connect" not in out.lower()
        event("release", e, sn, f"{a.release} after {time.time() - t0:.1f}s " + ("ok" if ok else "FAILED"))
        if not ok:
            sys.stderr.write(out[-600:])
        return 0 if ok else 1
    finally:
        srv.send_signal(signal.SIGINT)
        try:
            srv.wait(5)
        except subprocess.TimeoutExpired:
            srv.kill()
        log.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("board", help="pri3 | .108 | 10.100.1.108 | uid_key | serial | 'list'")
    ap.add_argument("action", nargs="?", choices=("hold", "reset", "erase", "flash", "upgrade-stlink"))
    ap.add_argument("--for", dest="for_s", type=float, default=30.0, help="hold seconds")
    ap.add_argument("--release", choices=("reset", "resume"), default="reset",
                    help="after a hold: clean reset (default) or resume with stale state")
    a = ap.parse_args()
    if a.board == "list":
        return cmd_list(a)
    if not a.action:
        ap.error("action required")
    sn, e = resolve(a.board)
    return {"hold": cmd_hold, "reset": cmd_reset, "erase": cmd_erase,
            "flash": cmd_flash, "upgrade-stlink": cmd_upgrade}[a.action](sn, e, a)


if __name__ == "__main__":
    sys.exit(main() or 0)

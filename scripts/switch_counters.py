#!/usr/bin/env python3
"""Per-port counters of a managed switch over SNMP (IF-MIB), snapshot or diff.

The bottleneck of the testbed is one switch egress port (the PC's 100 Mbit
uplink); whether a lost packet died in that queue or somewhere else is a
question the switch can answer, if asked at the right two moments. This reads
the standard IF-MIB counters of every port (unicast in/out, discards in/out,
errors in/out, 64-bit octets) into JSON, and diffs two such snapshots into a
readable table. run_test.sh calls it at recording start and end, so the
numbers belong to exactly the recording window; no counter is ever cleared.

Works on anything with SNMP v2c and IF-MIB (Netgear GS110TP: community
`public` read-only by default; Zyxel GS1900: enable SNMP in the web UI).

Usage:
  switch_counters.py snapshot [--host 10.100.1.10] [--community public] > start.json
  switch_counters.py diff start.json end.json                # table on stdout
  switch_counters.py diff start.json end.json --json         # machine-readable
"""
import argparse
import asyncio
import json
import sys
import time

IFMIB = "1.3.6.1.2.1.2.2.1"
IFX = "1.3.6.1.2.1.31.1.1.1"
COLUMNS = {
    "descr": f"{IFMIB}.2",
    "speed": f"{IFMIB}.5",
    "oper": f"{IFMIB}.8",
    "in_ucast": f"{IFMIB}.11",
    "in_discards": f"{IFMIB}.13",
    "in_errors": f"{IFMIB}.14",
    "out_ucast": f"{IFMIB}.17",
    "out_discards": f"{IFMIB}.19",
    "out_errors": f"{IFMIB}.20",
    "in_octets": f"{IFX}.6",     # ifHCInOctets (64 bit)
    "out_octets": f"{IFX}.10",   # ifHCOutOctets
    "name": f"{IFX}.1",          # ifName, if the agent has it
}
COUNTERS = ("in_ucast", "in_discards", "in_errors", "out_ucast",
            "out_discards", "out_errors", "in_octets", "out_octets")


async def walk(host, community, oid, timeout=3):
    """All (index, value) pairs under a column OID."""
    from pysnmp.hlapi.v3arch.asyncio import (
        SnmpEngine, CommunityData, UdpTransportTarget, ContextData,
        ObjectType, ObjectIdentity, walk_cmd)
    eng = SnmpEngine()
    target = await UdpTransportTarget.create((host, 161), timeout=timeout, retries=1)
    out = {}
    async for err, stat, idx, vbs in walk_cmd(
            eng, CommunityData(community, mpModel=1), target, ContextData(),
            ObjectType(ObjectIdentity(oid)), lexicographicMode=False):
        if err:
            raise RuntimeError(str(err))
        if stat:
            raise RuntimeError(f"{stat.prettyPrint()} at {idx}")
        for vb in vbs:
            name, val = vb[0], vb[1]
            o = str(name)
            if not o.startswith(oid + "."):
                return out
            out[int(o[len(oid) + 1:])] = val
    return out


async def get_many(host, community, oids, timeout=3):
    """One GET PDU for many OIDs: the values are sampled together."""
    from pysnmp.hlapi.v3arch.asyncio import (
        SnmpEngine, CommunityData, UdpTransportTarget, ContextData,
        ObjectType, ObjectIdentity, get_cmd)
    eng = SnmpEngine()
    target = await UdpTransportTarget.create((host, 161), timeout=timeout, retries=1)
    err, stat, idx, vbs = await get_cmd(
        eng, CommunityData(community, mpModel=1), target, ContextData(),
        *[ObjectType(ObjectIdentity(o)) for o in oids])
    if err:
        raise RuntimeError(str(err))
    if stat:
        raise RuntimeError(f"{stat.prettyPrint()} at {idx}")
    return {str(vb[0]): vb[1] for vb in vbs}


def snapshot(host, community):
    """{'t_unix': ..., 'host': ..., 'ports': {ifIndex: {col: value}}}

    The unicast in/out counters of every port are read in ONE GET, so a
    port's ingress and another port's egress are sampled at the same instant
    (walking column by column put them ~0.3 s apart: thousands of frames at
    line rate, the same order as the losses being attributed). The static
    and slow columns are walked normally.
    """
    ports = {}
    for col in ("descr", "speed", "oper", "name"):
        try:
            vals = asyncio.run(walk(host, community, COLUMNS[col]))
        except Exception as e:  # noqa: BLE001
            if col == "name":
                continue
            raise SystemExit(f"snmp {col} failed on {host}: {e}")
        for i, v in vals.items():
            ports.setdefault(i, {})[col] = int(v) if col in ("speed", "oper") else str(v.prettyPrint())
    idxs = sorted(ports)
    # the fast counters, one PDU per group; in/out unicast together
    groups = (("in_ucast", "out_ucast"), ("in_octets", "out_octets"),
              ("in_discards", "out_discards", "in_errors", "out_errors"))
    for grp in groups:
        oids = [f"{COLUMNS[c]}.{i}" for c in grp for i in idxs]
        try:
            vals = asyncio.run(get_many(host, community, oids))
        except Exception as e:  # noqa: BLE001
            raise SystemExit(f"snmp {grp} failed on {host}: {e}")
        for c in grp:
            for i in idxs:
                v = vals.get(f"{COLUMNS[c]}.{i}")
                try:
                    ports[i][c] = int(v)
                except (TypeError, ValueError):
                    pass
    return {"t_unix": time.time(), "host": host, "ports": ports}


def diff(a, b):
    """Per-port counter deltas between two snapshots (b - a)."""
    out = {"t_start": a["t_unix"], "t_end": b["t_unix"],
           "seconds": b["t_unix"] - a["t_unix"], "host": b["host"], "ports": {}}
    for i, pb in b["ports"].items():
        pa = a["ports"].get(i, {})
        d = {"descr": pb.get("name") or pb.get("descr", str(i)),
             "speed": pb.get("speed"), "oper": pb.get("oper")}
        for c in COUNTERS:
            if c in pa and c in pb:
                d[c] = pb[c] - pa[c]
        out["ports"][i] = d
    return out


def table(d):
    lines = [f"switch {d['host']}: counters over {d['seconds']:.0f} s "
             f"(start {time.strftime('%F %T', time.localtime(d['t_start']))})",
             f"{'port':>5} {'link':>5} {'in_ucast':>12} {'out_ucast':>12} {'in_MB':>9} {'out_MB':>9} "
             f"{'in_disc':>8} {'out_disc':>8} {'in_err':>7} {'out_err':>7}"]
    for i in sorted(d["ports"], key=int):
        p = d["ports"][i]
        if not p.get("in_ucast") and not p.get("out_ucast"):
            continue  # idle port
        spd = p.get("speed") or 0
        link = f"{spd // 1_000_000}M" if spd else "-"
        lines.append(f"{str(p['descr'])[:5]:>5} {link:>5} {p.get('in_ucast', 0):12,d} {p.get('out_ucast', 0):12,d} "
                     f"{p.get('in_octets', 0) / 1e6:9.0f} {p.get('out_octets', 0) / 1e6:9.0f} "
                     f"{p.get('in_discards', 0):8,d} {p.get('out_discards', 0):8,d} "
                     f"{p.get('in_errors', 0):7,d} {p.get('out_errors', 0):7,d}")
    return "\n".join(lines)


def summary(d):
    """One line an experiment log can carry: did the switch drop anything?

    The PC port is the one with the largest unicast egress; everything else
    that received unicast is a board or the trunk. In a testbed where all
    unicast goes to the PC (load, sync requests, status replies), ingress on
    the board ports minus egress on the PC port is what the switch lost --
    within the ~100 frames the two samples' instants differ by.
    """
    ports = {i: p for i, p in d["ports"].items()
             if not str(p["descr"]).lower().startswith("cpu")}
    if not ports:
        return "switch: no ports"
    pc = max(ports, key=lambda i: ports[i].get("out_ucast", 0))
    egress = ports[pc].get("out_ucast", 0)
    ingress = sum(p.get("in_ucast", 0) for i, p in ports.items() if i != pc)
    disc = sum(p.get("out_discards", 0) for p in ports.values())
    err = sum(p.get("in_errors", 0) + p.get("out_errors", 0) for p in ports.values())
    return (f"switch {d['host']}: PC port {ports[pc]['descr']} egress {egress:,} unicast, "
            f"ingress from the other ports {ingress:,}, balance {ingress - egress:+,} "
            f"(frames that entered but did not leave towards the PC); "
            f"out_discards total {disc:,}, errors {err:,}; window {d['seconds']:.0f} s")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("snapshot")
    s.add_argument("--host", default="10.100.1.11")
    s.add_argument("--community", default="public")
    d = sub.add_parser("diff")
    d.add_argument("start")
    d.add_argument("end")
    d.add_argument("--json", action="store_true")
    d.add_argument("--summary", action="store_true", help="one line: drops and in/out balance")
    a = ap.parse_args()
    if a.cmd == "snapshot":
        json.dump(snapshot(a.host, a.community), sys.stdout, indent=1, sort_keys=True)
        print()
    else:
        with open(a.start) as f:
            sa = json.load(f)
        with open(a.end) as f:
            sb = json.load(f)
        # json keys are strings; normalise
        for snap in (sa, sb):
            snap["ports"] = {int(k): v for k, v in snap["ports"].items()}
        dd = diff(sa, sb)
        if a.json:
            json.dump(dd, sys.stdout, indent=1, sort_keys=True)
            print()
        elif a.summary:
            print(summary(dd))
        else:
            print(table(dd))
            print(summary(dd))


if __name__ == "__main__":
    main()

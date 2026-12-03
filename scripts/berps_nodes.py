"""The fleet's node table and its colours, shared by every PC-side tool.

Mirrors BERPS_NODE_LIST in Core/Src/berps_protocol.c: uid_key (32-bit FNV-1a
of the 96-bit UID) -> (last IP octet, priority). Priority 0 is the highest.
Add or retire a board there first, then here.

One colour per NODE, keyed by priority, identical across every figure and the
live debugger -- colour follows the entity, never the panel. The seven
categorical hues are the validated reference palette (adjacent-pair CVD
dE >= 8, normal-vision >= 15, checked with the palette validator on
2026-08-14); the four 11-fleet extras (pri 7-10) are muted greys because
every figure that shows them folds them into one "low priority" band anyway.

No matplotlib import here on purpose: fig_style.py forces the Agg backend and
the debugger needs TkAgg, so the shared part must stay backend-neutral.
"""
import struct

# uid_key -> (ip last octet, priority)
NODE_TABLE = {
    0x524D80A4: (101, 0),
    0x772DEDD5: (102, 1),
    0x5063650F: (103, 2),
    0x4E862DD5: (104, 3),
    0x549AD464: (105, 4),
    0xFB2B349C: (106, 5),
    0xE3152B2F: (107, 6),
    0x96FAD2A6: (108, 7),
    0x8E9265B4: (109, 8),
    0xC9F3DD9E: (110, 9),
    0xC1415974: (111, 10),
}

SUBNET = "10.100.1"

# string-keyed view for the CSV readers (sink_ts writes the key as %08X)
PRI_BY_UID = {f"{k:08X}": v[1] for k, v in NODE_TABLE.items()}

# validated categorical palette, fixed order = priority order
CAT = ["#2a78d6", "#eb6834", "#1baf7a", "#eda100",
       "#e87ba4", "#008300", "#4a3aa7"]
GRAYS = ["#8a8987", "#a3a29f", "#bcbbb8", "#d5d4d1"]  # pri 7-10, fold-fodder
UNKNOWN = "#c02020"  # a node that is not in the table at all


def color_for_pri(p):
    """The one colour a node wears in every figure."""
    if p is None or p < 0:
        return UNKNOWN
    if p < len(CAT):
        return CAT[p]
    return GRAYS[min(p - len(CAT), len(GRAYS) - 1)]


def pri_of(key):
    """Priority of a uid_key, or None for a board that is not in the table."""
    e = NODE_TABLE.get(key)
    return e[1] if e else None


def ip_of(key):
    """Dotted IP of a uid_key, or '?' for an unmapped board."""
    e = NODE_TABLE.get(key)
    return f"{SUBNET}.{e[0]}" if e else "?"


def uid_key(uid12):
    """32-bit FNV-1a over the 12-byte UID, exactly as berps_uid_key() folds it."""
    h = 2166136261
    for b in uid12:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


# --- wire formats -----------------------------------------------------------

ANNOUNCE_PORT = 3191
PAYLOAD_PORT = 9001
STATUS_PORT = 3192
CYCLE_US = 33000
NO_SLOT = 0xFFFFFFFF  # BERPS_SCHEDULE_NO_SLOT: a denied candidate's offset

# berps_announce_packet_t, packed: magic u32, version u8, uid[12], priority
# u8, est u32, epoch u64, valid_from u64, period u16 -> 40 bytes.
ANNOUNCE_FMT = "<IB12sBIQQH"            # wire v4 head, shared by v5
ANNOUNCE_LEN = struct.calcsize(ANNOUNCE_FMT)
ANNOUNCE_V5_TAIL = "<H"                 # tick_centi_us appended by v5
ANNOUNCE_V5_LEN = ANNOUNCE_LEN + struct.calcsize(ANNOUNCE_V5_TAIL)
ANNOUNCE_MAGIC = 0x42505253


def parse_announce(data):
    """Announce datagram -> dict, or None if it is not one (magic/length).

    Wire v5 appends tick_centi_us (u16) and, when that pitch is nonzero,
    carries estimated_duration as a GRID TICK COUNT. est_us is always the
    canonical microseconds (ceil, matching the firmware's BERPS_DUR_TO_US),
    so every consumer keeps its unit; est_ticks/tick_centi_us expose the
    raw contract for tick-conformance checks. v4 captures still parse.
    """
    if len(data) < ANNOUNCE_LEN:
        return None
    magic, ver, uid, pri, est, epoch, vfrom, per = struct.unpack_from(
        ANNOUNCE_FMT, data, 0)
    if magic != ANNOUNCE_MAGIC:
        return None
    centi = 0
    if ver >= 5 and len(data) >= ANNOUNCE_V5_LEN:
        (centi,) = struct.unpack_from(ANNOUNCE_V5_TAIL, data, ANNOUNCE_LEN)
    # v6 splits the four bytes of the width: width u16, time_server u8, reserved u8.
    # time_server: 0 none, 1 serves and follows the given time server, 2 serves and
    # follows a member, 3 serves on its own clock; +4 it claims to be the time server;
    # from v7 on +8 = the change flag (the node holds the step of a change of the fleet's
    # time, or has noticed a step of the given server's time).
    time_server = 0
    if ver >= 6:
        time_server = (est >> 16) & 0xFF
        est &= 0xFFFF
    est_us = (est * centi + 99) // 100 if centi else est
    return {"version": ver, "uid": uid, "key": uid_key(uid), "pri": pri,
            "est_us": est_us, "est_ticks": est if centi else None,
            "tick_centi_us": centi, "epoch": epoch, "valid_from": vfrom,
            "period": per if per else 1, "time_server": time_server}


def parse_payload(data):
    """Load datagram (bytes 0..) -> (key, seq, tx_us, sd_cycle, sd_hash, blob).

    Layout written by berps_test_payload_send(): uid_key u32, seq u32, tx_us
    u64, then (firmware with the digest) cycle u64 + FNV u32 at 16..27, then
    (firmware with the blob) count u8, pad u8, 12 bytes per candidate
    (uid_key u32, offset u32, est u32). Missing trailers come back as None.
    """
    if len(data) < 16:
        return None
    key, seq, tx_us = struct.unpack_from("<IIQ", data, 0)
    sd_cycle = sd_hash = blob = None
    if len(data) >= 28:
        sd_cycle, sd_hash = struct.unpack_from("<QI", data, 16)
        if len(data) >= 30:
            cnt = data[28]
            if 0 < cnt <= 16 and len(data) >= 30 + 12 * cnt:
                blob = []
                for i in range(cnt):
                    k, off, est = struct.unpack_from("<III", data, 30 + 12 * i)
                    blob.append((k, off, est))
    return key, seq, tx_us, sd_cycle, sd_hash, blob

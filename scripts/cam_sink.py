#!/usr/bin/env python3
"""cam_sink.py: receive the camera node's BERPS datagrams on :9001 and cut the JPEG frames
out of the continuous chunk stream.

Packet layout (the camera node, Core/Src/main.c + berps_camera.c):
    0..3   uid_key u32 LE        16..23 digest cycle u64     28     blob count = 0
    4..7   seq u32 LE            24..27 digest hash u32      29     'C' (0x43) camera marker
    8..15  tx_us u64 LE                                      30..31 VSYNC count u16
                                                             32..33 chunk u16: bits 0-12 running
                                                                    counter, bit 13 = gap before it
                                                             34..35 payload length u16
                                                             36..   JPEG stream bytes
The stream is continuous (the sensor's JPEG encoder trails VSYNC, so frames straddle the
sync edges): per key the chunks are concatenated in counter order and every SOI..EOI span is
one frame. A missing chunk (counter jump, a lost datagram) or the gap flag drops the span it
falls in; the scanner restarts at the next SOI.

BERPS_CAM_DUP_SEND (main.c) may resend a chunk's identical bytes under a fresh seq number,
a stand-in for a second stream, not a real one: its chunk counter does not advance between
the copies, so a repeat is dropped here by index alone, never counted as a gap.

Usage: python3 cam_sink.py [--port 9001] [--out DIR] [--max-files N]
Writes DIR/frame_<key>_<n>.jpg, keeps DIR/latest.jpg current, prints one stats line per second.
"""
import argparse
import os
import socket
import struct
import sys
import time

HDR = 36
GAP, IDX_MASK, IDX_MOD = 0x2000, 0x1FFF, 0x2000
SOI, EOI = b"\xff\xd8", b"\xff\xd9"
ACC_MAX = 2 << 20


class Stream:
    """The byte stream of one key: accumulate chunks, cut frames at the markers."""

    def __init__(self):
        self.acc = bytearray()
        self.last_idx = None
        self.n = 0        # frames emitted
        self.dropped = 0  # spans dropped at a gap
        self.dup = 0       # exact-duplicate chunks seen (BERPS_CAM_DUP_SEND repeats)
        self.in_frame = False

    def add(self, idx, flags, data):
        """Append one chunk; return the complete JPEG frames it closed."""
        if idx == self.last_idx:
            self.dup += 1
            return []  # the sender's duplicate-send stand-in: same bytes, already applied
        out = []
        if (flags & GAP) or (self.last_idx is not None and idx != (self.last_idx + 1) % IDX_MOD):
            if self.acc or self.in_frame:
                self.dropped += 1
            self.acc = bytearray()
            self.in_frame = False
        self.last_idx = idx
        self.acc += data
        while True:
            if not self.in_frame:
                p = self.acc.find(SOI)
                if p < 0:
                    if len(self.acc) > 2:
                        self.acc = self.acc[-1:]  # keep a possible leading 0xFF
                    break
                del self.acc[:p]
                self.in_frame = True
            q = self.acc.find(EOI, 2)
            if q < 0:
                if len(self.acc) > ACC_MAX:
                    self.acc = bytearray()
                    self.in_frame = False
                    self.dropped += 1
                break
            out.append(bytes(self.acc[:q + 2]))
            del self.acc[:q + 2]
            self.in_frame = False
            self.n += 1
        return out


def main():
    """Receive, cut, write, report."""
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=9001)
    ap.add_argument("--out", default="frames")
    ap.add_argument("--max-files", type=int, default=200, help="keep only the newest N frame files")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    s.bind(("", a.port))
    s.settimeout(1.0)
    streams = {}
    prev_seq = {}
    st = dict(pk=0, cam=0, other=0, frames=0, dropped=0, dup=0, bytes=0, gaps=0, lost=0, flagged=0, size=0)
    files = []
    t_rep = time.time()

    def write(key, data):
        """Write one frame file and refresh latest.jpg."""
        path = os.path.join(a.out, "frame_%08X_%06d.jpg" % (key, streams[key].n))
        with open(path, "wb") as fh:
            fh.write(data)
        files.append(path)
        tmp = os.path.join(a.out, "latest.jpg.tmp")
        with open(tmp, "wb") as fh:
            fh.write(data)
        os.replace(tmp, os.path.join(a.out, "latest.jpg"))
        while len(files) > a.max_files:
            old = files.pop(0)
            try:
                os.remove(old)
            except OSError:
                pass

    print("listening on :%d, frames -> %s" % (a.port, a.out), flush=True)
    while True:
        try:
            data, _ = s.recvfrom(2048)
        except socket.timeout:
            data = None
        if data and len(data) >= HDR:
            st["pk"] += 1
            key, seq = struct.unpack_from("<II", data, 0)
            p = prev_seq.get(key)
            if p is not None and seq > p + 1:
                st["gaps"] += 1
                st["lost"] += seq - p - 1
            prev_seq[key] = seq
            if data[29] == 0x43 and data[28] == 0:
                st["cam"] += 1
                vs, ci, ln = struct.unpack_from("<HHH", data, 30)
                idx, flags = ci & IDX_MASK, ci & ~IDX_MASK
                if flags & GAP:
                    st["flagged"] += 1
                ln = min(ln, len(data) - HDR)
                st["bytes"] += ln
                strm = streams.setdefault(key, Stream())
                for frame in strm.add(idx, flags, data[HDR:HDR + ln]):
                    st["frames"] += 1
                    st["size"] = len(frame)
                    write(key, frame)
                st["dropped"] = sum(x.dropped for x in streams.values())
                st["dup"] = sum(x.dup for x in streams.values())
            else:
                st["other"] += 1
        now = time.time()
        if now - t_rep >= 1.0:
            dt = now - t_rep
            print("%s pk %d cam %d (dup %d) other %d | frames %d (last %d B) dropped %d | %.2f Mbit/s | gap flags %d | seq gaps %d lost %d" % (
                time.strftime("%H:%M:%S"), st["pk"], st["cam"], st["dup"], st["other"], st["frames"], st["size"],
                st["dropped"], st["bytes"] * 8 / dt / 1e6, st["flagged"], st["gaps"], st["lost"]), flush=True)
            st["bytes"] = 0
            t_rep = now


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""BERPS debugger and recorder: one program, three modes, five sources.

  --mode show   a window on the running fleet, nothing written (default)
  --mode test   headless: the same sources record into --record DIR
  --mode both   the window AND the recording, one process

Watching and recording are the same process on purpose. The load is unicast
to this PC and two sockets on one UDP port do not both receive it, so a
separate viewer next to a separate collector was never possible; here every
source both feeds the window and writes its file.

Sources, selected with --views (a view is a source; a source may have a
panel):

  logic     the logic analyzers, live. One strip per fx2lafw device sigrok
            finds, eight channels each. Two modes: `trace` (raw levels over
            the last window, 1 us pulses padded to a visible line) and
            `phase` (every rising edge of the last 10 s as its offset to the
            nearest edge on a reference channel of the same device: the skew
            picture from analize_vcd.py, live). Idle channels are greyed.
            The two devices share no timebase; a board probed by both is the
            only bridge. Records la_A.vcd, la_B.vcd (A = the device with the
            most active channels), a byte-for-byte tee of the parsed stream.
  counters  the load sink (UDP :9001): per board packets, rate, throughput,
            loss from sequence gaps, resets and the frames missing at a
            restart, one-way latency, plus a Mbit/s bar chart by priority.
            Records sink_ts.csv (1 s bins, the berps_sink.py columns plus
            cum_restart_gap), digests.csv and sink.txt.
  schedule  the announces on :3191 (contract per node) and the schedule the
            nodes BUILT, decoded from the blob every load packet carries:
            one cycle as a Gantt bar, denied candidates flagged, live digest
            agreement. Records announces.csv; shares the :9001 socket with
            counters.
  status    the 5 s status poll (:3192 broadcast query), one table with the
            last line per board. Records status.log (status_poll_log.py's
            format).
  sync      the :9000 sync lines, one per published sync result. No panel;
            records 9000.log (berps_9000_log.py's format).

In `show` mode a view can be toggled at any time; its source starts and stops
with it. In a recording mode the set is fixed for the run (the toggles are
disabled) so a stray click cannot end a file half-way. --dur ends the run
and finalizes the files; so do SIGINT and SIGTERM.

Usage:
  scripts/berps_debugger.py                                # show, all views
  scripts/berps_debugger.py --views logic --la-mode phase
  scripts/berps_debugger.py --mode both --record DIR --dur 120 --tag t001
  scripts/berps_debugger.py --mode test --record DIR --dur 120 \\
      --views logic,counters,schedule,status,sync
  scripts/berps_debugger.py --la-labels scripts/la_channels.json
                                          # {"3.3": {"D0": "pri 0", ...}}
"""
import argparse
import bisect
import collections
import datetime
import json
import os
import re
import signal
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import berps_nodes as bn  # noqa: E402

SO_TIMESTAMPNS = getattr(socket, "SO_TIMESTAMPNS", 35)
LAT_SANE_US = 1_000_000
NTP_UNIX_OFFSET_US = 2_208_988_800_000_000
RESET_BACKSTEP = 16
SURFACE = "#fcfcfb"
TEXT2 = "#52514e"
GRIDC = "#d9d8d5"
IDLE = "#c9c8c5"
ALL_VIEWS = ("logic", "counters", "schedule", "status", "sync")


# =============================================================================
# recorder: the directory every source writes into
# =============================================================================

class Recorder:
    """One recording directory; hands out line-buffered files, keeps metadata.

    record.json is written at finalize with the arguments, the wall-clock
    start and end, and per-source facts (which analyzer became A, how many
    lines each log got), so a directory explains itself later.
    """

    def __init__(self, path, meta):
        self.path = path
        os.makedirs(path, exist_ok=True)
        self.meta = dict(meta)
        self.meta["start"] = datetime.datetime.now().isoformat(timespec="seconds")
        self.meta["start_unix"] = time.time()
        self.files = []
        self.lock = threading.Lock()

    def open(self, name, mode="w"):
        f = open(os.path.join(self.path, name), mode, buffering=1)
        with self.lock:
            self.files.append(f)
        return f

    def note(self, key, value):
        with self.lock:
            self.meta[key] = value

    def finalize(self):
        with self.lock:
            for f in self.files:
                try:
                    f.close()
                except OSError:
                    pass
            self.files = []
            self.meta["end"] = datetime.datetime.now().isoformat(timespec="seconds")
            self.meta["end_unix"] = time.time()
            with open(os.path.join(self.path, "record.json"), "w") as f:
                json.dump(self.meta, f, indent=2, sort_keys=True)


# =============================================================================
# sources: background threads that own a socket or a sigrok process
# =============================================================================

class LogicSource(threading.Thread):
    """One fx2lafw device streamed by sigrok-cli as VCD on stdout.

    sigrok's VCD writer flushes per data-feed packet, so the edges arrive
    within tens of milliseconds of the samples (measured 2026-08-15: a 3 s
    capture with no gap over 50 ms between arrivals). Per channel we keep the
    last levels (for the trace view), the rising-edge times and the high
    widths; all times are analyzer microseconds since acquisition start.

    When recording, every line of the stream is written unchanged to
    la_<conn>.vcd, so the file on disk is exactly what the window showed;
    Engine.finalize renames it la_A/la_B by activity.
    """

    def __init__(self, conn, samplerate, rec=None):
        super().__init__(daemon=True)
        self.conn = conn
        self.samplerate = samplerate
        self.rec = rec
        self.lock = threading.Lock()
        self.levels = {}   # ch -> deque[(t_us, level)]
        self.rising = {}   # ch -> deque[t_us]
        self.widths = {}   # ch -> deque[width_us]
        self.last_level = {}
        self.hi_since = {}
        self.edge_total = {}
        self.t_last = 0
        self.scale = 1.0
        self.error = None
        self.alive_at = 0.0
        self.lines = 0
        self.proc = None
        self.vcd_name = f"la_{conn}.vcd"
        self._stop = threading.Event()

    def run(self):
        # not --continuous: with it libsigrok's VCD writer never learns the
        # samplerate, prints "#-nan" and stalls (seen 2026-08-15). A long
        # --time bound streams incrementally, so bound it at 100 hours.
        cmd = ["sigrok-cli", "--driver", f"fx2lafw:conn={self.conn}",
               "--config", f"samplerate={self.samplerate}",
               "--time", str(100 * 3600 * 1000), "-O", "vcd"]
        try:
            self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE, text=True,
                                         bufsize=1)
        except OSError as e:
            self.error = str(e)
            return
        out = self.rec.open(self.vcd_name) if self.rec else None
        sym = {}
        in_defs = True
        for raw in self.proc.stdout:
            if self._stop.is_set():
                break
            if out:
                out.write(raw)
            self.lines += 1
            line = raw.strip()
            if not line:
                continue
            if in_defs:
                if line.startswith("$timescale"):
                    p = line.replace("$end", "").split()
                    self.scale = float(p[1]) * {"s": 1e6, "ms": 1e3,
                                                "us": 1.0, "ns": 1e-3}[p[2]]
                elif line.startswith("$var"):
                    p = line.split()
                    sym[p[3]] = p[4]
                    with self.lock:
                        self.levels[p[4]] = collections.deque(maxlen=20000)
                        self.rising[p[4]] = collections.deque(maxlen=6000)
                        self.widths[p[4]] = collections.deque(maxlen=600)
                        self.last_level[p[4]] = 0
                        self.edge_total[p[4]] = 0
                elif line.startswith("$enddefinitions"):
                    in_defs = False
                continue
            # sigrok packs a timestamp and every change at it onto one line:
            #   #19244 1#     or     #0 0! 0" 0# ...     (tokens may also
            # follow on their own lines)
            tok = line.split()
            if tok[0].startswith("#"):
                self.t_last = int(tok[0][1:]) * self.scale
                tok = tok[1:]
            elif tok[0].startswith("$"):
                continue
            t = self.t_last
            with self.lock:
                for tk_ in tok:
                    if len(tk_) < 2 or tk_[0] not in "01":
                        continue
                    ch = sym.get(tk_[1:])
                    if ch is None:
                        continue
                    v = 1 if tk_[0] == "1" else 0
                    if v == self.last_level[ch]:
                        continue
                    self.levels[ch].append((t, v))
                    if v:
                        self.rising[ch].append(t)
                        self.edge_total[ch] += 1
                        self.hi_since[ch] = t
                    elif ch in self.hi_since:
                        self.widths[ch].append(t - self.hi_since[ch])
                    self.last_level[ch] = v
                self.alive_at = time.monotonic()
        if out:
            out.close()
        rc = self.proc.poll()
        if rc not in (None, 0, -2, -15) and not self.error:
            self.error = (self.proc.stderr.read() or f"exit {rc}").strip()[-300:]

    def stop(self):
        """Ask sigrok-cli to stop (SIGINT lets it close the device cleanly)."""
        self._stop.set()
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGINT)
            try:
                self.proc.wait(2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.join(3)

    def active_channels(self, min_edges=100):
        with self.lock:
            return sorted(c for c, n in self.edge_total.items() if n >= min_edges)

    def snapshot(self):
        """Copies of the per-channel state, safe to draw from the GUI thread."""
        with self.lock:
            return (self.t_last,
                    {c: list(d) for c, d in self.levels.items()},
                    {c: list(d) for c, d in self.rising.items()},
                    {c: list(d) for c, d in self.widths.items()},
                    dict(self.last_level))


class NodeAcc:
    """Per-board accumulator, same rules as berps_sink.py's Node, plus restart_gap.

    lost counts the gaps between two received frames. restart_gap counts the
    frames a gap rule cannot see: those of a new boot below the first frame
    the sink received from it (see observe).
    """

    def __init__(self):
        self.pkts = 0
        self.bytes = 0
        self.lost = 0
        self.resets = 0
        self.restart_gap = 0
        self.rejected = 0
        self.reject_eg = 0
        self.prev_seq = None
        self.last_seq = None
        self.lat = collections.deque(maxlen=4000)  # for the window
        self.lat_bin = []                          # drained per recorded bin
        self.hist = collections.deque(maxlen=40)   # (t_mono, pkts, bytes) @0.5 s
        self.last_rx = 0.0

    def observe(self, seq, nbytes):
        """Count one received frame and, from its sequence number, the frames missing.

        A gap between two received frames is lost frames. A sequence that
        steps back by RESET_BACKSTEP or more is a reboot: the board restarted
        at 0, so the frames of the new boot below the first one seen here
        (0 .. seq-1) were sent and never arrived; they go into restart_gap,
        since the gap rule needs a received frame on both sides and has none
        on the left (the first frame after a reboot, seq 0, is dropped inside
        lwIP while ARP resolves, and the sink used to see nothing of it).

        The very first frame of a board is counted the same way only when its
        number is small (0 < seq < RESET_BACKSTEP): the board booted with the
        sink already listening and its first frames were lost. A sink started
        mid-run sees a large first sequence number from every board; those
        frames were sent before it listened and are not lost, so they must
        not count, whatever the number. Capping at RESET_BACKSTEP is the
        conservative choice: a wrong count is possible only if the sink
        starts within a board's first few frames (a few ms; the runner
        settles for 45 s before it starts the sink), and it stays below
        RESET_BACKSTEP frames for that board. The alternative, never counting
        a first frame, would hide the loss of every board that boots or is
        flashed while the recording runs.
        """
        self.pkts += 1
        self.bytes += nbytes
        self.last_seq = seq
        if self.prev_seq is None:
            if 0 < seq < RESET_BACKSTEP:
                self.restart_gap += seq      # booted under a listening sink: 0 .. seq-1 lost
            self.prev_seq = seq
            return
        delta = seq - self.prev_seq
        if delta <= 0:
            if self.prev_seq - seq >= RESET_BACKSTEP:
                self.resets += 1
                if seq > 0:
                    self.restart_gap += seq  # frames 0 .. seq-1 of the new boot never arrived
            self.prev_seq = seq
            return
        if delta > 1:
            self.lost += delta - 1
        self.prev_seq = seq


class PayloadSource(threading.Thread):
    """The :9001 load sink, live: counters per board plus the schedule blob.

    Recording writes berps_sink.py's three artefacts in its formats:
      sink_ts.csv   t_s,uid_key,cum_pkts,cum_lost,cum_bytes,lat_med_us,
                    lat_p99_us,lat_max_us,t_unix_us,cum_restart_gap
                    (one row per node per bin; cum_restart_gap = the frames
                    missing at a restart, NodeAcc.restart_gap, appended last
                    so readers by name and by position keep working)
      digests.csv   cycle,uid_key,digest,rx_us         (cycles with >= 2 reporters)
      sink.txt      the per-node table and the schedule-agreement report
    """

    WINDOW = 3000  # cycles kept before a cycle is judged and, if recording, written

    def __init__(self, port=bn.PAYLOAD_PORT, rec=None, ts_interval=1.0):
        super().__init__(daemon=True)
        self.port = port
        self.rec = rec
        self.ts_interval = ts_interval
        self.lock = threading.Lock()
        self.nodes = {}
        self.cycles = collections.OrderedDict()  # cycle -> {key: (hash, blob, rx_us)}
        self.comparable = 0
        self.divergent = 0
        self.last_divergent = None       # (cycle, {key: hash})
        self.first_div = []              # first 5 (cycle, {key: hash})
        self.div_kept = collections.OrderedDict()  # cycle -> rep, first 10 with blobs
        self.min_cycle = None
        self.max_cycle = None
        self.epochs = set()
        self.t0 = None
        self.elapsed = 0.0
        self.error = None
        self.tsf = None
        self.dgf = None
        self._stop = threading.Event()

    def reset(self):
        with self.lock:
            self.nodes.clear()
            self.comparable = self.divergent = 0
            self.last_divergent = None

    # ---- recording helpers (called with the lock held) ----
    def _judge(self, cycle, rep):
        if len(rep) < 2:
            return
        self.comparable += 1
        if self.dgf:
            for k in sorted(rep):
                h, _, rx = rep[k]
                self.dgf.write(f"{cycle},{k:08X},{h:08X},{rx if rx else ''}\n")
        if len({h for h, _, _ in rep.values()}) > 1:
            self.divergent += 1
            self.last_divergent = (cycle, {k: h for k, (h, _, _) in rep.items()})
            if len(self.first_div) < 5:
                self.first_div.append(self.last_divergent)
            if len(self.div_kept) < 10:
                self.div_kept[cycle] = dict(rep)

    def _snapshot_row(self, t_rel):
        now_us = int(time.time() * 1e6)
        for key in sorted(self.nodes):
            n = self.nodes[key]
            if n.lat_bin:
                s = sorted(n.lat_bin)
                med_, p99, mx = (s[len(s) // 2],
                                 s[min(len(s) - 1, int(len(s) * 0.99))], s[-1])
                n.lat_bin = []
            else:
                med_ = p99 = mx = -1
            self.tsf.write(f"{t_rel:.1f},{key:08X},{n.pkts},{n.lost},{n.bytes},"
                           f"{med_},{p99},{mx},{now_us},{n.restart_gap}\n")

    def run(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        s.setsockopt(socket.SOL_SOCKET, SO_TIMESTAMPNS, 1)
        try:
            s.bind(("", self.port))
        except OSError as e:
            self.error = f"bind :{self.port}: {e}"
            return
        s.settimeout(0.25)
        self.pktf = None
        if self.rec:
            if os.environ.get("PKT_LOG") == "1":
                # Per-packet timeline for jitter/queue forensics: one 24-byte
                # little-endian record per received frame,
                #   uid_key u32 | seq u32 | tx_us u64 (sender corrected clock)
                #   | rx_ns u64 (kernel SO_TIMESTAMPNS at this host).
                # ~1.3 GB per loaded 2 h run, hence opt-in by env.
                self.pktf = open(os.path.join(self.rec.path, "pkt_ts.bin"), "wb")
            self.tsf = self.rec.open("sink_ts.csv")
            self.tsf.write("t_s,uid_key,cum_pkts,cum_lost,cum_bytes,"
                           "lat_med_us,lat_p99_us,lat_max_us,t_unix_us,"
                           "cum_restart_gap\n")
            self.dgf = self.rec.open("digests.csv")
            self.dgf.write("cycle,uid_key,digest,rx_us\n")
        self.t0 = time.monotonic()
        next_hist = self.t0
        next_ts = self.t0 + self.ts_interval
        while not self._stop.is_set():
            now = time.monotonic()
            if now >= next_hist:
                with self.lock:
                    for n in self.nodes.values():
                        n.hist.append((now, n.pkts, n.bytes))
                next_hist = now + 0.5
            if self.tsf and now >= next_ts:
                with self.lock:
                    self._snapshot_row(now - self.t0)
                next_ts += self.ts_interval
            try:
                data, anc, _, _ = s.recvmsg(2048, socket.CMSG_SPACE(16))
            except socket.timeout:
                continue
            except OSError:
                break
            p = bn.parse_payload(data)
            if p is None:
                continue
            key, seq, tx_us, sd_cycle, sd_hash, blob = p
            rx_us = None
            rx_ns = None
            for lvl, typ, cdata in anc:
                if lvl == socket.SOL_SOCKET and typ == SO_TIMESTAMPNS:
                    sec, ns = struct.unpack("qq", cdata)
                    rx_ns = sec * 1_000_000_000 + ns
                    rx_us = sec * 1_000_000 + ns // 1000
            if self.pktf is not None and rx_ns is not None:
                self.pktf.write(struct.pack("<IIQQ", key, seq, tx_us, rx_ns))
            with self.lock:
                n = self.nodes.setdefault(key, NodeAcc())
                n.observe(seq, len(data))
                n.last_rx = now
                if rx_us is not None:
                    d = rx_us - tx_us
                    if abs(d) < LAT_SANE_US:
                        self.epochs.add("Unix")
                    elif abs(d + NTP_UNIX_OFFSET_US) < LAT_SANE_US:
                        d += NTP_UNIX_OFFSET_US
                        self.epochs.add("NTP")
                    else:
                        n.rejected += 1
                        n.reject_eg = d
                        d = None
                    if d is not None:
                        n.lat.append(d)
                        n.lat_bin.append(d)
                if sd_cycle:
                    if self.min_cycle is None or sd_cycle < self.min_cycle:
                        self.min_cycle = sd_cycle
                    if self.max_cycle is None or sd_cycle > self.max_cycle:
                        self.max_cycle = sd_cycle
                    c = self.cycles.setdefault(sd_cycle, {})
                    if key not in c:
                        c[key] = (sd_hash, blob, rx_us)
                    while len(self.cycles) > self.WINDOW:
                        old, rep = self.cycles.popitem(last=False)
                        self._judge(old, rep)
        self.elapsed = time.monotonic() - self.t0
        s.close()

    def stop(self):
        self._stop.set()
        self.join(3)

    def finalize(self):
        """Judge what is left in the window, close the CSVs, write sink.txt.

        Returns the report text so a headless run can print it too.
        """
        with self.lock:
            while self.cycles:
                old, rep = self.cycles.popitem(last=False)
                self._judge(old, rep)
            if self.tsf:
                self._snapshot_row(self.elapsed)
                self.tsf.close()
                self.tsf = None
            if self.dgf:
                self.dgf.close()
                self.dgf = None
            if getattr(self, "pktf", None):
                self.pktf.close()
                self.pktf = None
            text = self.report()
        if self.rec:
            with open(os.path.join(self.rec.path, "sink.txt"), "w") as f:
                f.write(text)
        return text

    def report(self):
        """The sink's end-of-run text: per-node table + schedule agreement.

        loss% is the sequence gaps alone; 'rst gap' next to resets is the
        frames missing at a restart (NodeAcc.restart_gap), listed apart.
        """
        out = [f"sink ran {self.elapsed:.1f}s, {len(self.nodes)} node(s)", ""]
        rej = sum(n.rejected for n in self.nodes.values())
        if rej:
            eg = next(n.reject_eg for n in self.nodes.values() if n.rejected)
            out += [f"WARNING: {rej} packet(s) carried an unusable tx stamp and "
                    f"have no latency (example delta {eg} us).", ""]
        if len(self.epochs) > 1:
            out += ["WARNING: both clock epochs present: the fleet is partially "
                    "flashed.", ""]
        out.append(f"{'uid_key':>10}{'pkts':>10}{'MB':>10}{'Mbit/s':>9}"
                   f"{'loss%':>8}{'resets':>8}{'rst gap':>9}")
        for key in sorted(self.nodes):
            n = self.nodes[key]
            seen = n.pkts + n.lost
            loss = 100 * n.lost / seen if seen else 0.0
            mbit = n.bytes * 8 / 1e6 / self.elapsed if self.elapsed else 0.0
            out.append(f"{key:>10X}{n.pkts:>10}{n.bytes / 1e6:>10.1f}{mbit:>9.2f}"
                       f"{loss:>8.2f}{n.resets:>8}{n.restart_gap:>9}")
        out.append("")
        if not self.comparable:
            out.append("schedule digest: no cycle seen by two or more nodes "
                       "(is the firmware built with the digest?)")
        else:
            span = (self.max_cycle - self.min_cycle + 1) if self.max_cycle else 0
            out.append("schedule agreement")
            out.append(f"  cycles with >= 2 reporters   {self.comparable:,} "
                       f"of {span:,} spanned")
            out.append(f"  cycles where digests differ  {self.divergent:,} "
                       f"({100.0 * self.divergent / self.comparable:.4f} %)")
            if self.first_div:
                out.append("  first divergences:")
                for c, seen in self.first_div:
                    out.append(f"    cycle {c}: "
                               f"{ {f'{k:08X}': f'{h:08X}' for k, h in seen.items()} }")
                out += self._blob_diffs()
            if self.rec:
                out.append(f"  per-cycle digests -> {os.path.join(self.rec.path, 'digests.csv')}")
        out += self._status_counters()
        return "\n".join(out) + "\n"

    def _status_counters(self):
        """Per-board membership rejection counters from the recorded status.log.

        The boards count announces they rejected as stale / future (sender
        epoch behind / ahead of the epoch the copy arrived in) and announces
        the arrival FIFO refused (qdrop). All are cumulative since boot, so a
        reset restarts them: whenever a value drops, the previous peak is
        banked, and the reported figure is the run's true total. Omitted when
        no status line carries the fields (older firmware).
        """
        if not self.rec:
            return []
        path = os.path.join(self.rec.path, "status.log")
        if not os.path.exists(path):
            return []
        keys = ("stale", "fut", "qdrop")
        per = {}  # ip -> [[banked, last], ...] per key
        with open(path) as f:
            for line in f:
                parts = line.split()
                if len(parts) < 3:
                    continue
                kv = dict(p.split("=", 1) for p in parts[2:] if "=" in p)
                if not all(k in kv for k in keys):
                    continue
                cur = per.setdefault(parts[1], [[0, 0] for _ in keys])
                for i, k in enumerate(keys):
                    try:
                        v = int(kv[k])
                    except ValueError:
                        continue
                    if v < cur[i][1]:
                        cur[i][0] += cur[i][1]  # counter restarted: bank the peak
                    cur[i][1] = v
        if not per:
            return []
        out = ["", "membership rejections (per board, run total, reset-aware)",
               f"  {'board':<14}{'stale':>7}{'fut':>6}{'qdrop':>7}"]
        tot = [0, 0, 0]
        for ip in sorted(per, key=lambda s: [int(x) for x in s.split(".")]):
            v = [b + l for b, l in per[ip]]
            out.append(f"  {ip:<14}{v[0]:>7}{v[1]:>6}{v[2]:>7}")
            tot = [a + b for a, b in zip(tot, v)]
        out.append(f"  fleet total: stale {tot[0]}, future {tot[1]}, "
                   f"queue drops {tot[2]}")
        return out

    def _blob_diffs(self):
        """Value-level diff for kept divergent cycles (berps_sink's report)."""
        out = []
        last = None
        for c, rep in self.div_kept.items():
            if last is not None and c == last + 1:
                last = c
                continue
            last = c
            tally = {}
            for k, (h, _, _) in rep.items():
                tally.setdefault(h, []).append(k)
            by_size = sorted(tally.values(), key=len, reverse=True)
            maj_keys, min_keys = by_size[0], by_size[-1]
            maj = next((rep[k][1] for k in maj_keys if rep[k][1]), None)
            mino = next((rep[k][1] for k in min_keys if rep[k][1]), None)
            if maj is None or mino is None or maj == mino:
                continue
            dm = {k: (o, e) for k, o, e in maj}
            dn = {k: (o, e) for k, o, e in mino}
            out.append(f"  schedule diff, cycle {c} "
                       f"(minority {', '.join(f'{k:08X}' for k in min_keys)}):")
            for k in sorted(set(dm) | set(dn)):
                a, b = dm.get(k), dn.get(k)
                if a == b:
                    continue
                fa = "absent" if a is None else f"off={a[0]} est={a[1]}"
                fb = "absent" if b is None else f"off={b[0]} est={b[1]}"
                out.append(f"    {k:08X}: majority {fa}  |  minority {fb}")
        return out

    def snapshot(self):
        """(nodes copy, latest settled cycle, its reporters, agreement stats)."""
        with self.lock:
            nodes = {}
            for k, n in self.nodes.items():
                lat = sorted(n.lat) if n.lat else []
                nodes[k] = {
                    "pkts": n.pkts, "bytes": n.bytes, "lost": n.lost,
                    "resets": n.resets, "last_seq": n.last_seq,
                    "hist": list(n.hist), "last_rx": n.last_rx,
                    "lat_med": lat[len(lat) // 2] if lat else None,
                    "lat_p99": lat[min(len(lat) - 1, int(len(lat) * 0.99))]
                    if lat else None,
                }
            # the schedule to draw: newest cycle old enough that every
            # transmitter in it has reported (3 cycles = 100 ms of slack)
            settled = None
            if self.cycles:
                newest = next(reversed(self.cycles))
                for c in reversed(self.cycles):
                    if c <= newest - 3:
                        settled = (c, {k: (h, b) for k, (h, b, _)
                                       in self.cycles[c].items()})
                        break
            # divergence inside the still-open window, so the count is live
            open_cmp = open_div = 0
            for rep in self.cycles.values():
                if len(rep) >= 2:
                    open_cmp += 1
                    if len({h for h, _, _ in rep.values()}) > 1:
                        open_div += 1
            return (nodes, settled,
                    self.comparable + open_cmp, self.divergent + open_div,
                    self.last_divergent)


class AnnounceSource(threading.Thread):
    """Announces on the broadcast port :3191: one contract per node, live.

    Records announces.csv, every announce heard:
      t_unix_us,ip,uid_key,pri,est_us,period,epoch,valid_from,time_server
    (time_server: 0 none, 1 serves and follows the given time server, 2 serves and
    follows a member, 3 serves on its own clock; +4 the claim; +8 the change flag)
    """

    def __init__(self, port=bn.ANNOUNCE_PORT, rec=None):
        super().__init__(daemon=True)
        self.port = port
        self.rec = rec
        self.lock = threading.Lock()
        self.nodes = {}  # key -> {fields, ip, count, arrivals deque, last}
        self.count = 0
        self.error = None
        self._stop = threading.Event()

    def run(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind(("", self.port))
        except OSError as e:
            self.error = f"bind :{self.port}: {e}"
            return
        s.settimeout(0.25)
        out = None
        if self.rec:
            out = self.rec.open("announces.csv")
            out.write("t_unix_us,ip,uid_key,pri,est_us,period,epoch,valid_from,time_server\n")
        while not self._stop.is_set():
            try:
                data, (ip, _) = s.recvfrom(256)
            except socket.timeout:
                continue
            except OSError:
                break
            a = bn.parse_announce(data)
            if a is None:
                continue
            now = time.monotonic()
            if out:
                out.write(f"{int(time.time() * 1e6)},{ip},{a['key']:08X},{a['pri']},"
                          f"{a['est_us']},{a['period']},{a['epoch']},"
                          f"{a['valid_from']},{a['time_server']}\n")
            with self.lock:
                self.count += 1
                e = self.nodes.setdefault(a["key"], {
                    "count": 0, "arrivals": collections.deque(maxlen=64)})
                e.update(a)
                e["ip"] = ip
                e["count"] += 1
                e["arrivals"].append(now)
                e["last"] = now
        if out:
            out.close()
        s.close()

    def stop(self):
        self._stop.set()
        self.join(3)

    def snapshot(self):
        with self.lock:
            return {k: dict(v, arrivals=list(v["arrivals"]))
                    for k, v in self.nodes.items()}


class StatusSource(threading.Thread):
    """The 5 s status poll: one broadcast query to :3192, every reply kept.

    Records status.log in status_poll_log.py's format:
      <unix-ts> <board-ip> <stat line>
    """

    def __init__(self, interval=5.0, rec=None):
        super().__init__(daemon=True)
        self.interval = interval
        self.rec = rec
        self.lock = threading.Lock()
        self.last = {}   # ip -> (t_mono, line, fields)
        self.rounds = 0
        self.error = None
        self._stop = threading.Event()

    @staticmethod
    def parse(line):
        return dict(kv.split("=", 1) for kv in line.split() if "=" in kv)

    def run(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        s.settimeout(0.25)
        out = self.rec.open("status.log", "a") if self.rec else None
        bcast = (f"{bn.SUBNET}.255", bn.STATUS_PORT)
        while not self._stop.is_set():
            t_round = time.time()
            try:
                s.sendto(b"s", bcast)
            except OSError as e:
                self.error = f"status query: {e}"
            deadline = time.monotonic() + 1.0
            while time.monotonic() < deadline and not self._stop.is_set():
                try:
                    data, (ip, _) = s.recvfrom(512)
                except socket.timeout:
                    continue
                line = data.decode("ascii", "replace").strip()
                if out:
                    out.write(f"{t_round:.3f} {ip} {line}\n")
                with self.lock:
                    self.last[ip] = (time.monotonic(), line, self.parse(line))
            self.rounds += 1
            self._stop.wait(max(0.0, self.interval - (time.time() - t_round)))
        if out:
            out.close()
        s.close()

    def stop(self):
        self._stop.set()
        self.join(3)

    def snapshot(self):
        with self.lock:
            return dict(self.last), self.rounds


class SyncLogSource(threading.Thread):
    """The :9000 sync lines, one per published sync result per board.

    Records 9000.log in berps_9000_log.py's format:
      HH:MM:SS.mmm <source-ip> <payload>
    """

    def __init__(self, port=9000, rec=None):
        super().__init__(daemon=True)
        self.port = port
        self.rec = rec
        self.lines = 0
        self.sources = set()
        self.error = None
        self._stop = threading.Event()

    def run(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind(("", self.port))
        except OSError as e:
            self.error = f"bind :{self.port}: {e}"
            return
        s.settimeout(0.25)
        out = None
        if self.rec:
            out = self.rec.open("9000.log", "a")
            out.write(f"# capture start "
                      f"{datetime.datetime.now().isoformat(timespec='seconds')}\n")
        while not self._stop.is_set():
            try:
                data, (ip, _) = s.recvfrom(2048)
            except socket.timeout:
                continue
            except OSError:
                break
            self.lines += 1
            self.sources.add(ip)
            if out:
                stamp = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
                out.write(f"{stamp} {ip} "
                          f"{data.decode('ascii', 'replace').rstrip()}\n")
        if out:
            out.write(f"# capture end, {self.lines} lines from "
                      f"{len(self.sources)} sources: {sorted(self.sources)}\n")
            out.close()
        s.close()

    def stop(self):
        self._stop.set()
        self.join(3)


def scan_analyzers():
    """conn ids of every fx2lafw device sigrok can see, e.g. ['3.29', '3.3']."""
    try:
        out = subprocess.run(["sigrok-cli", "--scan"], capture_output=True,
                             text=True, timeout=20).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    return re.findall(r"fx2lafw:conn=([\d.]+)", out)


# =============================================================================
# engine: which sources run, shared by the window and the headless run
# =============================================================================

class Engine:
    """Starts and stops sources for a set of views; finalizes the recording."""

    def __init__(self, args, rec=None):
        self.args = args
        self.rec = rec
        self.logic = []
        self.payload = None
        self.announce = None
        self.status = None
        self.synclog = None
        self.views = set()

    def set_views(self, views):
        views = set(views)
        # logic
        if "logic" in views and not self.logic:
            self.rescan_logic()
        elif "logic" not in views and self.logic:
            self.stop_logic()
        # payload is shared by counters + schedule
        need_pay = bool(views & {"counters", "schedule"})
        if need_pay and self.payload is None:
            self.payload = PayloadSource(rec=self.rec)
            self.payload.start()
        elif not need_pay and self.payload is not None:
            self.payload.stop()
            self.payload = None
        for name, cls, attr in (("schedule", AnnounceSource, "announce"),
                                ("status", StatusSource, "status"),
                                ("sync", SyncLogSource, "synclog")):
            cur = getattr(self, attr)
            if name in views and cur is None:
                src = cls(rec=self.rec)
                src.start()
                setattr(self, attr, src)
            elif name not in views and cur is not None:
                cur.stop()
                setattr(self, attr, None)
        self.views = views

    def rescan_logic(self):
        self.stop_logic()
        for c in scan_analyzers():
            src = LogicSource(c, self.args.la_rate, rec=self.rec)
            src.start()
            self.logic.append(src)

    def stop_logic(self):
        for s in self.logic:
            s.stop()
        self.logic = []

    def stop_all(self):
        self.stop_logic()
        for attr in ("payload", "announce", "status", "synclog"):
            src = getattr(self, attr)
            if src is not None:
                src.stop()

    def finalize(self):
        """Stop everything, write the end-of-run files, return the sink text.

        The analyzers are renamed by activity: the device with the most
        channels carrying edges becomes la_A.vcd, the next la_B.vcd. With
        the t-series wiring (pri 0-7 on one device, pri 0 again + 8-10 on
        the other) that is deterministic and independent of the conn ids.
        """
        logic = list(self.logic)
        payload, announce, status, synclog = (self.payload, self.announce,
                                              self.status, self.synclog)
        self.stop_all()
        text = ""
        if self.rec:
            ranked = sorted(logic, key=lambda s: (-len(s.active_channels()),
                                                  s.conn))
            la_meta = {}
            for letter, s in zip("ABCD", ranked):
                src = os.path.join(self.rec.path, s.vcd_name)
                dst = os.path.join(self.rec.path, f"la_{letter}.vcd")
                if os.path.exists(src):
                    os.replace(src, dst)
                la_meta[letter] = {"conn": s.conn, "samplerate": s.samplerate,
                                   "active_channels": s.active_channels(),
                                   "vcd_lines": s.lines, "error": s.error}
            self.rec.note("logic", la_meta)
            if payload:
                text = payload.finalize()
                self.rec.note("payload", {"nodes": len(payload.nodes),
                                          "comparable": payload.comparable,
                                          "divergent": payload.divergent})
            if announce:
                self.rec.note("announces", announce.count)
            if status:
                self.rec.note("status_rounds", status.rounds)
            if synclog:
                self.rec.note("sync_lines", synclog.lines)
            self.rec.finalize()
        elif payload:
            text = payload.report()
        return text


# =============================================================================
# panels (window only)
# =============================================================================

def med(xs):
    return statistics.median(xs) if xs else None


def fmt(v, f="{:.0f}", none="-"):
    return none if v is None else f.format(v)


def gui_imports():
    """Import Tk and the TkAgg canvas only when a window is wanted."""
    global tk, ttk, Figure, FigureCanvasTkAgg
    import tkinter as tk  # noqa: F811
    from tkinter import ttk  # noqa: F811
    import matplotlib
    matplotlib.use("TkAgg")
    from matplotlib.backends.backend_tkagg import FigureCanvasTkAgg  # noqa: F811
    from matplotlib.figure import Figure  # noqa: F811


def make_panels():
    """Define the panel classes (they subclass ttk.Frame, so after gui_imports)."""

    class LogicStrip(ttk.Frame):
        """One analyzer: figure (trace or phase) + per-channel table."""

        CH = [f"D{i}" for i in range(8)]

        def __init__(self, master, source, labels, mode_var, window_var):
            super().__init__(master)
            self.src = source
            self.labels = labels or {}
            self.mode_var = mode_var
            self.window_var = window_var
            self.ref_var = tk.StringVar(value="D0")

            head = ttk.Frame(self)
            head.pack(fill="x")
            ttk.Label(head, text=f"fx2lafw conn={source.conn}",
                      font=("TkDefaultFont", 10, "bold")).pack(side="left")
            ttk.Label(head, text="   reference:").pack(side="left")
            ttk.Combobox(head, textvariable=self.ref_var, values=self.CH,
                         width=4, state="readonly").pack(side="left")
            self.status = ttk.Label(head, text="", foreground=TEXT2)
            self.status.pack(side="right")

            body = ttk.Frame(self)
            body.pack(fill="both", expand=True)
            self.fig = Figure(figsize=(5.4, 2.6), dpi=100, facecolor=SURFACE)
            self.ax = self.fig.add_subplot(111)
            self.canvas = FigureCanvasTkAgg(self.fig, master=body)
            # the table is packed first so it keeps its width; the canvas
            # takes whatever is left
            cols = ("ch", "label", "edges", "period", "width", "skew")
            self.tree = ttk.Treeview(body, columns=cols, show="headings", height=8)
            for c, w, h in (("ch", 30, "ch"), ("label", 64, "board"),
                            ("edges", 54, "edges/s"), ("period", 66, "period µs"),
                            ("width", 56, "high µs"), ("skew", 66, "vs ref µs")):
                self.tree.heading(c, text=h)
                self.tree.column(c, width=w, anchor="e" if c not in ("ch", "label")
                                 else "w", stretch=False)
            self.tree.tag_configure("idle", foreground="#9a9996")
            self.tree.pack(side="right", fill="y", padx=(4, 0))
            self.canvas.get_tk_widget().pack(side="left", fill="both", expand=True)
            for ch in self.CH:
                self.tree.insert("", "end", iid=ch,
                                 values=(ch, self.labels.get(ch, ""), "", "", "", ""))

        def refresh(self):
            if self.src.error:
                self.status.config(text=f"sigrok: {self.src.error}", foreground="#c02020")
            elif not self.src.alive_at:
                self.status.config(text="starting…", foreground=TEXT2)
            elif time.monotonic() - self.src.alive_at > 2.0:
                self.status.config(text="no samples for 2 s", foreground="#c02020")
            else:
                self.status.config(text="streaming", foreground=TEXT2)
            t_last, levels, rising, widths, last_level = self.src.snapshot()
            if not levels:
                return
            ref = self.ref_var.get()
            ref_edges = rising.get(ref, [])
            stats = {}
            for ch in self.CH:
                r = rising.get(ch, [])
                recent = [x for x in r if x > t_last - 2e6]
                eps = len(recent) / 2.0
                idle = eps < 0.5
                per = wid = skew = None
                if not idle:
                    per = med([b - a for a, b in zip(r[-31:], r[-30:])]) if len(r) > 2 else None
                    wid = med(widths.get(ch, [])[-30:])
                    skew = med(offsets(r[-30:], ref_edges)) if ch != ref else 0.0
                stats[ch] = (eps, per, wid, skew)
                self.tree.item(ch, values=(ch, self.labels.get(ch, ""),
                                           fmt(eps, "{:.1f}"), fmt(per),
                                           fmt(wid, "{:.1f}"), fmt(skew, "{:+.0f}")),
                               tags=("idle",) if idle else ())
            ax = self.ax
            ax.clear()
            ax.set_facecolor(SURFACE)
            ax.grid(True, color=GRIDC, lw=0.6)
            for sp in ("top", "right"):
                ax.spines[sp].set_visible(False)
            if self.mode_var.get() == "trace":
                self._draw_trace(ax, t_last, levels, rising, last_level, stats)
            else:
                self._draw_phase(ax, t_last, rising, ref_edges, ref, stats)
            self.canvas.draw_idle()

        def _draw_trace(self, ax, t_last, levels, rising, last_level, stats):
            W = float(self.window_var.get()) * 1000.0  # ms -> us
            t0 = t_last - W
            for i, ch in enumerate(self.CH):
                base = (7 - i) * 1.4
                idle = stats[ch][0] < 0.5
                col = IDLE if idle else bn.CAT[i] if i < 7 else bn.GRAYS[0]
                lv = levels.get(ch, [])
                xs, ys = [t0], []
                j = len(lv) - 1
                while j >= 0 and lv[j][0] > t0:
                    j -= 1
                cur = lv[j][1] if j >= 0 else (last_level.get(ch, 0) if not lv else 0)
                ys.append(cur)
                for t, v in lv[j + 1:]:
                    xs.append(t)
                    ys.append(v)
                xs.append(t_last)
                ys.append(ys[-1])
                ax.step([(x - t_last) / 1000.0 for x in xs],
                        [base + 0.9 * y for y in ys], where="post", color=col, lw=1.0)
                # pad the narrow highs so 1 us pulses stay visible
                for t in rising.get(ch, []):
                    if t >= t0:
                        ax.plot([(t - t_last) / 1000.0] * 2, [base, base + 0.9],
                                color=col, lw=1.2, solid_capstyle="butt")
                ax.text(-W / 1000.0, base + 0.95, self.labels.get(ch, ch), fontsize=7,
                        color=TEXT2, va="bottom", ha="left")
            ax.set_xlim(-W / 1000.0, 0)
            ax.set_ylim(-0.3, 8 * 1.4)
            ax.set_yticks([])
            ax.set_xlabel("ms before latest sample", fontsize=8)
            ax.tick_params(labelsize=7)

        def _draw_phase(self, ax, t_last, rising, ref_edges, ref, stats):
            span = 10e6  # last 10 s
            for i, ch in enumerate(self.CH):
                if ch == ref or stats[ch][0] < 0.5:
                    continue
                r = [x for x in rising.get(ch, []) if x > t_last - span]
                offs = offsets(r, ref_edges)
                col = bn.CAT[i] if i < 7 else bn.GRAYS[0]
                ax.plot([(x - t_last) / 1e6 for x in r], offs, ".", ms=2.5, color=col,
                        label=self.labels.get(ch, ch))
            ax.axhline(0, color=TEXT2, lw=0.8)
            ax.set_xlim(-span / 1e6, 0)
            ax.set_xlabel("s before latest sample", fontsize=8)
            ax.set_ylabel(f"rising edge − nearest {ref} edge (µs)", fontsize=8)
            ax.tick_params(labelsize=7)
            if ax.get_legend_handles_labels()[0]:
                ax.legend(fontsize=6, ncol=4, frameon=False, loc="upper left")

    class CountersPanel(ttk.Frame):
        """Per-board counters from the load sink + Mbit/s bars."""

        def __init__(self, master, source):
            super().__init__(master)
            self.src = source
            head = ttk.Frame(self)
            head.pack(fill="x")
            ttk.Label(head, text="Board counters (UDP :9001)",
                      font=("TkDefaultFont", 10, "bold")).pack(side="left")
            ttk.Button(head, text="reset", command=lambda: self.src.reset()
                       ).pack(side="right")
            self.status = ttk.Label(head, text="", foreground=TEXT2)
            self.status.pack(side="right", padx=8)

            cols = ("pri", "key", "ip", "pkts", "pps", "mbps", "loss", "lost",
                    "resets", "latm", "latp", "seq", "age")
            heads = ("pri", "uid_key", "ip", "pkts", "pk/s", "Mbit/s", "loss %",
                     "lost", "rst", "lat med", "lat p99", "last seq", "age s")
            widths = (36, 80, 92, 80, 60, 64, 62, 64, 40, 62, 62, 80, 50)
            self.tree = ttk.Treeview(self, columns=cols, show="headings", height=12)
            for c, h, w in zip(cols, heads, widths):
                self.tree.heading(c, text=h)
                self.tree.column(c, width=w, anchor="e", stretch=False)
            self.tree.tag_configure("stale", foreground="#9a9996")
            self.tree.tag_configure("loss", foreground="#c02020")
            self.tree.pack(fill="x")

            self.fig = Figure(figsize=(6.4, 1.9), dpi=100, facecolor=SURFACE)
            self.ax = self.fig.add_subplot(111)
            self.canvas = FigureCanvasTkAgg(self.fig, master=self)
            self.canvas.get_tk_widget().pack(fill="both", expand=True)

        def refresh(self):
            if self.src.error:
                self.status.config(text=self.src.error, foreground="#c02020")
            nodes, *_ = self.src.snapshot()
            now = time.monotonic()
            order = sorted(nodes, key=lambda k: (bn.pri_of(k) is None,
                                                 bn.pri_of(k) or 0, k))
            seen = set()
            bars = []
            tot_pps = tot_mbps = 0.0
            for k in order:
                n = nodes[k]
                pps = mbps = 0.0
                h = n["hist"]
                if len(h) >= 2:
                    (ta, pa, ba), (tb, pb, bb) = h[max(0, len(h) - 5)], h[-1]
                    if tb > ta:
                        pps = (pb - pa) / (tb - ta)
                        mbps = (bb - ba) * 8 / (tb - ta) / 1e6
                seen_pk = n["pkts"] + n["lost"]
                loss = 100.0 * n["lost"] / seen_pk if seen_pk else 0.0
                age = now - n["last_rx"]
                pri = bn.pri_of(k)
                iid = f"{k:08X}"
                vals = (fmt(pri, "{}", "?"), iid, bn.ip_of(k), n["pkts"],
                        f"{pps:.0f}", f"{mbps:.2f}", f"{loss:.3f}", n["lost"],
                        n["resets"], fmt(n["lat_med"]), fmt(n["lat_p99"]),
                        n["last_seq"], f"{age:.1f}")
                tags = ()
                if age > 2.0:
                    tags = ("stale",)
                elif loss > 0.0:
                    tags = ("loss",)
                if self.tree.exists(iid):
                    self.tree.item(iid, values=vals, tags=tags)
                else:
                    self.tree.insert("", "end", iid=iid, values=vals, tags=tags)
                seen.add(iid)
                bars.append((f"p{pri}" if pri is not None else iid[-4:], mbps,
                             bn.color_for_pri(pri)))
                tot_pps += pps
                tot_mbps += mbps
            for iid in self.tree.get_children():
                if iid not in seen:
                    self.tree.delete(iid)
            for i, k in enumerate(order):
                self.tree.move(f"{k:08X}", "", i)
            self.status.config(text=f"{len(nodes)} boards   "
                                    f"{tot_pps:.0f} pk/s   {tot_mbps:.1f} Mbit/s")
            ax = self.ax
            ax.clear()
            ax.set_facecolor(SURFACE)
            for sp in ("top", "right"):
                ax.spines[sp].set_visible(False)
            if bars:
                ax.bar(range(len(bars)), [b[1] for b in bars],
                       color=[b[2] for b in bars])
                ax.set_xticks(range(len(bars)))
                ax.set_xticklabels([b[0] for b in bars], fontsize=7)
            ax.set_ylabel("Mbit/s", fontsize=8)
            ax.tick_params(labelsize=7)
            ax.grid(True, axis="y", color=GRIDC, lw=0.6)
            self.canvas.draw_idle()

    class SchedulePanel(ttk.Frame):
        """Announced contracts (:3191) and the built schedule (payload blob)."""

        def __init__(self, master, ann_source, payload_source):
            super().__init__(master)
            self.ann = ann_source
            self.pay = payload_source
            head = ttk.Frame(self)
            head.pack(fill="x")
            ttk.Label(head, text="Schedule", font=("TkDefaultFont", 10, "bold")
                      ).pack(side="left")
            self.status = ttk.Label(head, text="", foreground=TEXT2)
            self.status.pack(side="right", padx=8)

            cols = ("pri", "key", "ip", "est", "period", "epoch", "vfrom",
                    "rate", "age")
            heads = ("pri", "uid_key", "ip", "est µs", "period", "epoch",
                     "valid_from", "ann/s", "age s")
            widths = (36, 80, 92, 64, 52, 90, 90, 52, 50)
            self.tree = ttk.Treeview(self, columns=cols, show="headings", height=12)
            for c, h, w in zip(cols, heads, widths):
                self.tree.heading(c, text=h)
                self.tree.column(c, width=w, anchor="e", stretch=False)
            self.tree.tag_configure("stale", foreground="#9a9996")
            self.tree.pack(fill="x")

            self.fig = Figure(figsize=(6.4, 2.2), dpi=100, facecolor=SURFACE)
            self.ax = self.fig.add_subplot(111)
            self.canvas = FigureCanvasTkAgg(self.fig, master=self)
            self.canvas.get_tk_widget().pack(fill="both", expand=True)

        def refresh(self):
            errs = [e for e in (self.ann.error, self.pay.error) if e]
            now = time.monotonic()
            ann = self.ann.snapshot()
            order = sorted(ann, key=lambda k: (ann[k]["pri"], k))
            seen = set()
            for k in order:
                a = ann[k]
                arr = a["arrivals"]
                rate = ((len(arr) - 1) / (arr[-1] - arr[0])
                        if len(arr) > 2 and arr[-1] > arr[0] else 0.0)
                age = now - a["last"]
                iid = f"{k:08X}"
                vals = (a["pri"], iid, a["ip"], a["est_us"], a["period"],
                        a["epoch"], a["valid_from"], f"{rate:.1f}", f"{age:.1f}")
                tags = ("stale",) if age > 2.0 else ()
                if self.tree.exists(iid):
                    self.tree.item(iid, values=vals, tags=tags)
                else:
                    self.tree.insert("", "end", iid=iid, values=vals, tags=tags)
                seen.add(iid)
            for iid in self.tree.get_children():
                if iid not in seen:
                    self.tree.delete(iid)
            for i, k in enumerate(order):
                self.tree.move(f"{k:08X}", "", i)
            _, settled, comparable, divergent, last_div = self.pay.snapshot()
            ax = self.ax
            ax.clear()
            ax.set_facecolor(SURFACE)
            for sp in ("top", "right", "left"):
                ax.spines[sp].set_visible(False)
            ax.set_yticks([])
            ax.set_xlim(0, bn.CYCLE_US)
            ax.set_ylim(-1.2, 1.2)
            ax.axvline(bn.CYCLE_US, color=TEXT2, lw=0.8)
            ax.set_xlabel("µs into the cycle", fontsize=8)
            ax.tick_params(labelsize=7)
            title = "built schedule: no blob heard yet"
            if settled:
                cyc, rep = settled
                blob = next((b for _, b in rep.values() if b), None)
                hashes = {h for h, _ in rep.values()}
                title = (f"cycle {cyc}: {len(rep)} reporter(s), "
                         f"{len(hashes)} distinct digest(s)")
                if blob:
                    demand = 0
                    denied = []
                    for k, off, est in blob:
                        pri = bn.pri_of(k)
                        if off == bn.NO_SLOT:
                            denied.append((k, pri, est))
                            continue
                        demand += est
                        ax.barh(0.3, est, left=off, height=0.9,
                                color=bn.color_for_pri(pri), edgecolor=SURFACE, lw=0.5)
                        if est > 700:
                            ax.text(off + est / 2, 0.3, f"p{pri}" if pri is not None
                                    else "?", ha="center", va="center", fontsize=7,
                                    color="white")
                    for i, (k, pri, est) in enumerate(denied):
                        ax.barh(-0.7, est, left=i * 1200, height=0.5,
                                color=bn.color_for_pri(pri), hatch="///",
                                edgecolor="#c02020", lw=0.6)
                    if denied:
                        ax.text(0, -1.15,
                                f"denied: {', '.join(f'p{p}' for _, p, _ in denied)}",
                                fontsize=7, color="#c02020", va="bottom")
                    title += (f"   demand {demand} µs of {bn.CYCLE_US} "
                              f"({100.0 * demand / bn.CYCLE_US:.0f} %)")
            ax.set_title(title, fontsize=8, loc="left")
            pct = 100.0 * divergent / comparable if comparable else 0.0
            agree = (f"agreement: {divergent} of {comparable} comparable "
                     f"cycles differ ({pct:.4f} %)")
            if last_div:
                agree += f"   last: cycle {last_div[0]}"
            self.status.config(text="; ".join(errs) if errs else agree,
                               foreground="#c02020" if errs or divergent else TEXT2)
            self.canvas.draw_idle()

    class StatusPanel(ttk.Frame):
        """Last status line per board, a few fields parsed out."""

        FIELDS = ("pri", "n", "mem", "sync", "steady", "tsrc", "tsrv", "tsip",
                  "est", "used", "deny", "dem", "hdrm", "ovr", "bcnt", "esl",
                  "lts", "stale", "fut", "qdrop", "b")

        def __init__(self, master, source, synclog=None):
            super().__init__(master)
            self.src = source
            self.synclog = synclog
            head = ttk.Frame(self)
            head.pack(fill="x")
            ttk.Label(head, text="Status (:3192 poll, 5 s)",
                      font=("TkDefaultFont", 10, "bold")).pack(side="left")
            self.status = ttk.Label(head, text="", foreground=TEXT2)
            self.status.pack(side="right", padx=8)
            cols = ("ip",) + self.FIELDS + ("age",)
            self.tree = ttk.Treeview(self, columns=cols, show="headings", height=11)
            for c in cols:
                self.tree.heading(c, text=c)
                self.tree.column(c, width=90 if c == "ip" else 52, anchor="e",
                                 stretch=False)
            self.tree.tag_configure("stale", foreground="#9a9996")
            self.tree.tag_configure("bad", foreground="#c02020")
            self.tree.pack(fill="x")

        def refresh(self):
            last, rounds = self.src.snapshot()
            now = time.monotonic()
            seen = set()
            for ip in sorted(last, key=lambda s: tuple(int(x) for x in s.split("."))):
                t, line, f = last[ip]
                age = now - t
                vals = (ip,) + tuple(f.get(k, "") for k in self.FIELDS) + (f"{age:.0f}",)
                tags = ()
                if age > 12:
                    tags = ("stale",)
                elif ((f.get("tsrc") in ("0", "4")) if "tsrc" in f
                      else (f.get("sync") != "1")) or f.get("mem") != "1":
                    # no clock (tsrc 0 none yet, 4 given up; firmware without the key:
                    # sync=0), or not a member: needs a look. A node on its own clock
                    # (tsrc 3) reports sync=0 and is healthy.
                    tags = ("bad",)
                if self.tree.exists(ip):
                    self.tree.item(ip, values=vals, tags=tags)
                else:
                    self.tree.insert("", "end", iid=ip, values=vals, tags=tags)
                seen.add(ip)
            for iid in self.tree.get_children():
                if iid not in seen:
                    self.tree.delete(iid)
            txt = f"{len(last)} boards, {rounds} polls"
            if self.synclog is not None:
                txt += f"   sync lines: {self.synclog.lines}"
            if self.src.error:
                txt = self.src.error
            self.status.config(text=txt, foreground="#c02020" if self.src.error else TEXT2)

    return LogicStrip, CountersPanel, SchedulePanel, StatusPanel


def offsets(edges, ref_edges):
    """Offset of each edge to its nearest reference edge, folded to ±½ cycle."""
    if not ref_edges:
        return []
    out = []
    half = bn.CYCLE_US / 2
    for e in edges:
        i = bisect.bisect_left(ref_edges, e)
        cands = []
        if i < len(ref_edges):
            cands.append(ref_edges[i])
        if i > 0:
            cands.append(ref_edges[i - 1])
        d = e - min(cands, key=lambda x: abs(x - e))
        d = (d + half) % bn.CYCLE_US - half
        out.append(d)
    return out


# =============================================================================
# window
# =============================================================================

class App:
    """Window, menus, panels; the Engine underneath does the sources."""

    def __init__(self, root, args, engine, on_finish=None):
        self.root = root
        self.args = args
        self.engine = engine
        self.on_finish = on_finish
        self.recording = engine.rec is not None
        self.LogicStrip, self.CountersPanel, self.SchedulePanel, self.StatusPanel = \
            make_panels()
        root.title("BERPS debugger" + (f"  [recording -> {engine.rec.path}]"
                                       if self.recording else ""))
        root.protocol("WM_DELETE_WINDOW", self.quit)

        self.vars = {v: tk.BooleanVar(value=v in args.views) for v in ALL_VIEWS}
        self.la_mode = tk.StringVar(value=args.la_mode)
        self.la_window = tk.StringVar(value="100")
        self.la_labels = {}
        if args.la_labels and os.path.isfile(args.la_labels):
            with open(args.la_labels) as f:
                self.la_labels = json.load(f)

        self._menus()
        bar = ttk.Frame(root, padding=(6, 3))
        bar.pack(fill="x")
        for v, text in (("logic", "Logic analyzers"), ("counters", "Board counters"),
                        ("schedule", "Schedule"), ("status", "Status"),
                        ("sync", "Sync log")):
            cb = ttk.Checkbutton(bar, text=text, variable=self.vars[v],
                                 command=self.apply_views)
            cb.pack(side="left", padx=6)
            if self.recording:
                cb.state(["disabled"])
        ttk.Separator(bar, orient="vertical").pack(side="left", fill="y", padx=6)
        ttk.Label(bar, text="LA mode:").pack(side="left")
        for m in ("trace", "phase"):
            ttk.Radiobutton(bar, text=m, value=m, variable=self.la_mode
                            ).pack(side="left")
        ttk.Label(bar, text="  window ms:").pack(side="left")
        ttk.Combobox(bar, textvariable=self.la_window, width=5, state="readonly",
                     values=("33", "66", "100", "330", "1000")).pack(side="left")
        self.info = ttk.Label(bar, text="", foreground=TEXT2)
        self.info.pack(side="right")

        self.body = ttk.PanedWindow(root, orient="horizontal")
        self.body.pack(fill="both", expand=True)
        self.left = ttk.Frame(self.body)     # logic strips
        self.right = ttk.PanedWindow(self.body, orient="vertical")
        self.count_panel = None
        self.sched_panel = None
        self.status_panel = None
        self.strips = []
        self.t_start = time.monotonic()
        self.finished = False
        self.apply_views()
        root.after(400, lambda: self.body.panes() and len(self.body.panes()) > 1
                   and self.body.sashpos(0, int(root.winfo_width() * 0.55)))
        if args.dur:
            root.after(int(args.dur * 60 * 1000), self.finish)
        self.tick()

    def _menus(self):
        m = tk.Menu(self.root)
        f = tk.Menu(m, tearoff=0)
        f.add_command(label="Quit", command=self.quit, accelerator="Ctrl-Q")
        m.add_cascade(label="File", menu=f)
        v = tk.Menu(m, tearoff=0)
        for view, text in (("logic", "Logic analyzers"), ("counters", "Board counters"),
                           ("schedule", "Schedule"), ("status", "Status"),
                           ("sync", "Sync log (:9000, record only)")):
            v.add_checkbutton(label=text, variable=self.vars[view],
                              command=self.apply_views,
                              state="disabled" if self.recording else "normal")
        m.add_cascade(label="View", menu=v)
        la = tk.Menu(m, tearoff=0)
        la.add_radiobutton(label="trace", variable=self.la_mode, value="trace")
        la.add_radiobutton(label="phase (offset to reference)",
                           variable=self.la_mode, value="phase")
        la.add_separator()
        for w in ("33", "66", "100", "330", "1000"):
            la.add_radiobutton(label=f"window {w} ms", variable=self.la_window,
                               value=w)
        la.add_separator()
        la.add_command(label="rescan devices", command=self.rescan,
                       state="disabled" if self.recording else "normal")
        m.add_cascade(label="Logic", menu=la)
        self.root.config(menu=m)
        self.root.bind("<Control-q>", lambda e: self.quit())

    def current_views(self):
        return {v for v, var in self.vars.items() if var.get()}

    def apply_views(self):
        views = self.current_views()
        self.engine.set_views(views)
        # logic strips follow the engine's sources
        if "logic" in views:
            if [s.src for s in self.strips] != self.engine.logic:
                self._build_strips()
            if str(self.left) not in self.body.panes():
                if self.body.panes():
                    self.body.insert(0, self.left, weight=3)
                else:
                    self.body.add(self.left, weight=3)
        else:
            self._drop_strips()
            if str(self.left) in self.body.panes():
                self.body.forget(self.left)
        # right column panels
        self.count_panel = self._panel(self.count_panel, "counters" in views,
                                       lambda: self.CountersPanel(self.right, self.engine.payload),
                                       first=True)
        self.sched_panel = self._panel(self.sched_panel, "schedule" in views,
                                       lambda: self.SchedulePanel(self.right, self.engine.announce,
                                                                  self.engine.payload))
        self.status_panel = self._panel(self.status_panel, "status" in views,
                                        lambda: self.StatusPanel(self.right, self.engine.status,
                                                                 self.engine.synclog))
        # rebind sources (a source object may have been swapped)
        if self.count_panel:
            self.count_panel.src = self.engine.payload
        if self.sched_panel:
            self.sched_panel.ann, self.sched_panel.pay = self.engine.announce, self.engine.payload
        if self.status_panel:
            self.status_panel.src, self.status_panel.synclog = self.engine.status, self.engine.synclog
        if self.right.panes():
            if str(self.right) not in self.body.panes():
                self.body.add(self.right, weight=2)
        elif str(self.right) in self.body.panes():
            self.body.forget(self.right)

    def _panel(self, cur, want, make, first=False):
        if want and cur is None:
            p = make()
            if first and self.right.panes():
                self.right.insert(0, p, weight=1)
            else:
                self.right.add(p, weight=1)
            return p
        if not want and cur is not None:
            self.right.forget(cur)
            cur.destroy()
            return None
        return cur

    def rescan(self):
        self.engine.rescan_logic()
        self._build_strips()

    def _build_strips(self):
        self._drop_strips()
        self.info.config(text="analyzers: " + (", ".join(s.conn for s in self.engine.logic)
                                              or "none found"))
        for src in self.engine.logic:
            strip = self.LogicStrip(self.left, src, self.la_labels.get(src.conn),
                                    self.la_mode, self.la_window)
            strip.pack(fill="both", expand=True, pady=(0, 6))
            self.strips.append(strip)

    def _drop_strips(self):
        for st_ in self.strips:
            st_.destroy()
        self.strips = []

    def tick(self):
        if self.finished:
            return
        try:
            for s in self.strips:
                s.refresh()
            for p in (self.count_panel, self.sched_panel, self.status_panel):
                if p is not None:
                    p.refresh()
            if self.recording:
                left = ""
                if self.args.dur:
                    rem = self.args.dur * 60 - (time.monotonic() - self.t_start)
                    left = f"   {max(0, rem) / 60:.1f} min left"
                self.root.title(f"BERPS debugger  [recording -> {self.engine.rec.path}{left}]")
        except tk.TclError:
            return
        self.root.after(self.args.interval_ms, self.tick)

    def finish(self):
        """End of run: finalize the recording, then close the window."""
        if self.finished:
            return
        self.finished = True
        text = self.engine.finalize()
        if self.on_finish:
            self.on_finish(text)
        try:
            self.root.destroy()
        except tk.TclError:
            pass

    def quit(self):
        self.finish()


# =============================================================================
# main
# =============================================================================

def run_headless(args, engine):
    """test mode: run the sources for --dur minutes (or until a signal)."""
    done = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: done.set())
    engine.set_views(args.views)
    print(f"recording {sorted(args.views)} -> {engine.rec.path}"
          + (f" for {args.dur:g} min" if args.dur else " until SIGINT/SIGTERM"),
          flush=True)
    t_end = time.monotonic() + args.dur * 60 if args.dur else None
    last_beat = 0.0
    while not done.is_set():
        if t_end and time.monotonic() >= t_end:
            break
        done.wait(1.0)
        now = time.monotonic()
        if now - last_beat >= 60:
            last_beat = now
            bits = []
            for s in engine.logic:
                bits.append(f"la {s.conn}: {len(s.active_channels())} ch"
                            + (f" ERR {s.error}" if s.error else ""))
            if engine.payload:
                n, _, cmp_, div, _ = engine.payload.snapshot()
                bits.append(f"sink: {len(n)} boards, {div}/{cmp_} divergent")
            if engine.status:
                bits.append(f"status: {engine.status.rounds} polls")
            print(time.strftime("%H:%M:%S") + "  " + "; ".join(bits), flush=True)
    text = engine.finalize()
    print(text)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mode", default="show", choices=("show", "test", "both"),
                    help="show = window only; test = headless recording; both")
    ap.add_argument("--views", default="logic,counters,schedule",
                    help="comma list of " + ",".join(ALL_VIEWS))
    ap.add_argument("--record", metavar="DIR", help="recording directory (test/both)")
    ap.add_argument("--dur", type=float, default=0.0,
                    help="minutes; ends the run and finalizes files (0 = until closed)")
    ap.add_argument("--tag", default="", help="build tag, stored in record.json")
    ap.add_argument("--label", default="", help="free label, stored in record.json")
    ap.add_argument("--la-rate", default="1m", help="sigrok samplerate (1m, 2m, 4m)")
    ap.add_argument("--la-mode", default="trace", choices=("trace", "phase"),
                    help="initial logic view mode")
    ap.add_argument("--la-labels", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "la_channels.json"),
        help='JSON {"<conn>": {"D0": "label", ...}}; optional')
    ap.add_argument("--ts-interval", type=float, default=1.0,
                    help="sink_ts.csv bin seconds")
    ap.add_argument("--interval-ms", type=int, default=250, help="redraw period")
    ap.add_argument("--shot", metavar="PNG",
                    help="unattended: screenshot the window after --shot-after "
                         "seconds (ImageMagick import), then quit")
    ap.add_argument("--shot-after", type=float, default=12.0)
    args = ap.parse_args()
    args.views = {v.strip() for v in args.views.split(",") if v.strip()}
    bad = args.views - set(ALL_VIEWS)
    if bad:
        ap.error(f"unknown view(s): {', '.join(sorted(bad))}")

    rec = None
    if args.mode in ("test", "both"):
        if not args.record:
            ap.error("--record DIR is required in test/both mode")
        rec = Recorder(args.record, {"mode": args.mode, "views": sorted(args.views),
                                     "tag": args.tag, "label": args.label,
                                     "dur_min": args.dur, "la_rate": args.la_rate,
                                     "argv": sys.argv})
    engine = Engine(args, rec)
    if args.mode == "test":
        run_headless(args, engine)
        return

    gui_imports()
    root = tk.Tk()
    root.geometry("1900x1050")
    printed = []
    app = App(root, args, engine, on_finish=lambda t: printed.append(t))
    # signals reach Tk only between events; poll a flag from the loop
    stop_flag = {"v": False}
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stop_flag.__setitem__("v", True))

    def watch():
        if stop_flag["v"]:
            app.finish()
            return
        root.after(300, watch)
    root.after(300, watch)
    if args.shot:
        def shot():
            subprocess.run(["import", "-window", str(root.winfo_id()), args.shot])
            app.finish()
        root.after(int(args.shot_after * 1000), shot)
    root.mainloop()
    if printed and printed[0]:
        print(printed[0])


if __name__ == "__main__":
    main()

# Host-side tools

Everything in this folder runs on the PC that sits on the fleet's subnet
(`10.100.1.100`, the clock server). Nothing here touches `Core/`; the firmware
is configured through build knobs (`build.sh`), and these tools only listen,
record and draw.

This file documents the tools of the test era (the `t`-series, after `rc1`):
the debugger/recorder and `run_test.sh`. The debugging-era runners and
collectors are listed at the end for orientation; their docstrings are the
reference.

## `berps_debugger.py`: the live view and the recorder

One program, three modes, five sources. Watching and recording are the same
process on purpose: the load is unicast to this PC and two sockets on one UDP
port do not both receive it, so a viewer next to a collector was never
possible. Here every source feeds the window and writes its file.

```sh
python3 scripts/berps_debugger.py                        # show: window, nothing written
python3 scripts/berps_debugger.py --views logic --la-mode phase
python3 scripts/berps_debugger.py --mode both --record DIR --dur 120 --tag t001
python3 scripts/berps_debugger.py --mode test --record DIR --dur 120 \
        --views logic,counters,schedule,status,sync       # headless recording
```

| mode | window | files | toggles |
|---|---|---|---|
| `show` (default) | yes | none | free: a view off = its source stopped, socket closed |
| `test` | no | into `--record DIR` | fixed for the run |
| `both` | yes | into `--record DIR` | disabled, so a stray click cannot end a file half-way |

`--dur <min>` ends the run and finalizes the files; SIGINT/SIGTERM do the
same. `--views` names the sources; a view may have a panel. Other flags:
`--la-rate 1m|2m|4m` (sigrok samplerate), `--ts-interval 1.0` (sink bins),
`--interval-ms 250` (redraw), `--tag`, `--label` (stored in `record.json`).

What a recording directory contains, and which reader already understands it:

| file | source | format |
|---|---|---|
| `la_A.vcd`, `la_B.vcd` | logic | a byte-for-byte tee of each analyzer's stream; A is the device with the most active channels, B the next (`record.json` says which `conn=` became which). `analize_vcd.py`, `slot_overlap.py`, `slot_plot.py` read them. |
| `sink_ts.csv` | counters/schedule | `t_s,uid_key,cum_pkts,cum_lost,cum_bytes,lat_med_us,lat_p99_us,lat_max_us,t_unix_us`, one row per node per bin (`fig_style.load_sink_ts`) |
| `digests.csv` | counters/schedule | `cycle,uid_key,digest,rx_us` for every cycle with two or more reporters |
| `sink.txt` | counters/schedule | the per-node table and the schedule-agreement report, as `berps_sink.py` printed them |
| `announces.csv` | schedule | `t_unix_us,ip,uid_key,pri,est_us,period,epoch,valid_from`, every announce heard (new: announces were never recorded before) |
| `status.log` | status | `<unix-ts> <ip> <stat line>`, the 5 s poll (`status_poll_log.py`'s format) |
| `9000.log` | sync | `HH:MM:SS.mmm <ip> <line>` (`berps_9000_log.py`'s format) |
| `record.json` | | mode, views, tag, label, argv, start/end, per-source facts |

### Logic analyzers

One strip per `fx2lafw` device that `sigrok-cli --scan` reports (two since
2026-08-15; **Logic → rescan devices** after re-plugging). Eight channels each,
one board per channel on PB14.

| mode | what is drawn |
|---|---|
| `trace` | the raw levels over the last window (33, 66, 100, 330 or 1000 ms). A 1 µs boundary pulse is padded to at least one pixel so it stays visible. |
| `phase` | every rising edge of the last 10 s, plotted as its offset to the nearest edge on the strip's reference channel (combobox, default D0), folded to ±½ cycle. Boundary probes give one flat band per board; the sawtooth between bands is the inter-sync drift and its correction. Slot probes give each board's slot start within the cycle. |

The table beside each strip lists edges/s, median period, median high width
and the median offset to the reference. A channel with fewer than one edge per
two seconds is greyed out and its columns are blank.

Two facts to keep in mind when reading it:

- The two devices share no timebase. Offsets are only meaningful within one
  strip; nothing is compared across them.
- Channel-to-board mapping is not recorded anywhere. Under a boundary probe all
  channels look alike; under a slot probe the width identifies the board. If you
  know the wiring, write it into `scripts/la_channels.json` and the labels appear
  in the strip and its table:

  ```json
  {"3.3":  {"D0": "pri 0", "D1": "pri 1"},
   "3.29": {"D0": "pri 7"}}
  ```

  The keys are the `conn=` ids sigrok prints. Both devices report the same
  serial, so `conn=` is the only handle, and it changes when a device moves to
  another USB port.

sigrok is started with a long `--time` bound rather than `--continuous`: with
`--continuous` libsigrok's VCD writer never learns the samplerate, prints
`#-nan` and stalls. No sudo is needed; the udev rules on this PC give the user
access to the FX2 devices.

### Board counters

The load sink's view of UDP `:9001`, live. Per board (sorted by priority):
packets, packets/s, Mbit/s (both over the last two seconds), loss % and lost
count from sequence gaps, resets (a backward seq jump of 16 or more), one-way
latency median and p99 (kernel `SO_TIMESTAMPNS` minus the sender's tx stamp,
so it carries the fleet's sync error as an offset), last sequence number, and
seconds since the last packet. A row goes grey after 2 s of silence and red
while it has lost anything. Below the table, Mbit/s per board coloured by
priority; fleet totals in the header; **reset** zeroes the counters.

### Schedule

What the fleet is transmitting, from two sources:

- **Announced** contracts, from the broadcast announces on `:3191`: per node
  the est width, period, epoch, valid_from, announce rate and age. A stale row
  (no announce for 2 s) goes grey.
- **Built** schedule, decoded from the blob every load packet carries: one
  cycle drawn as a Gantt bar in priority colours, denied candidates hatched red
  below it, demand as µs and percent of the cycle. The cycle shown is the newest
  one at least three cycles old, so every transmitter in it has reported. The
  header line counts digest agreement: cycles with two or more reporters whose
  schedule digests differ, over the session, and the last such cycle.

### Status

The 5 s status poll (one broadcast query to `:3192`, every reply kept): the
last line per board with a few fields parsed out (`n`, `mem`, `sync`,
`steady`, `est`, `used`, `deny`, `dem`, `hdrm`, `ovr`, `bcnt`, `esl`, `lts`,
`b`). A row goes grey after 12 s without a reply and red when `sync` or `mem`
is not 1. The header counts polls and, if the sync source is on, `:9000`
lines. The sync source itself has no panel; it only records.

### Ports, and one rule

| port | who sends | source |
|---|---|---|
| `:3191` | every node, broadcast, once per sub-epoch | schedule |
| `:9001` | every node, unicast to the PC, its data slot | counters, schedule (blob) |
| `:3192` | every node, unicast reply to the poll | status |
| `:9000` | every node, broadcast, once per sync result | sync |

The load is unicast, and two sockets on one UDP port do not both receive it.
**Only one process may own `:9001` at a time.** A second debugger instance
next to a recording one is fine for `--views logic` (the analyzers are
read-only); for the counters, look at the recording instance's window
(`--mode both`) instead. The debugging-era `berps_sink.py` is the same kind
of neighbour and must not run alongside.

## `board_ctl.py`: take a board out, put it back

Membership experiments need a node to disappear and reappear on cue. Every
board hangs on its own ST-LINK, so this drives the probe, not the network:

```sh
python3 scripts/board_ctl.py list                         # probes -> pri, ip, key, probe fw
python3 scripts/board_ctl.py pri3 hold --for 60           # halt 60 s, then reset (clean rejoin)
python3 scripts/board_ctl.py pri3 hold --for 60 --release resume   # ...then resume with stale state
python3 scripts/board_ctl.py .108 reset                   # hardware reset now
python3 scripts/board_ctl.py .108 erase                   # silent until flashed again
python3 scripts/board_ctl.py .108 flash                   # flash.sh this probe
python3 scripts/board_ctl.py .108 upgrade-stlink          # ST-LINK firmware (ST's tool; immediate)
```

`hold` keeps the core halted through an attached ST-LINK gdbserver and needs
probe firmware >= V2J45 (the CLI programmer's `-halt` is undone by its own
disconnect); `reset`/`erase`/`flash` work with any probe firmware. Boards are
named by priority, IP, uid_key or probe serial (`scripts/stlink_map.json`,
regenerate with `readout.sh` after a board swap). Every action prints one
line `t_unix action board serial detail`.

In a run: `run_test.sh -event=MIN:ACTION:BOARD[:SEC[:reset|resume]]`
(repeatable) schedules these beside the recorder and appends the lines to the
recording's `events.txt`. Measured 2026-08-17: a halted board is dropped by
every other member within one 5 s status poll; after a 20 s hold and reset it
is back with `n=11` on all boards about 7 s later; a bare reset is faster than
the membership tolerance and the fleet does not notice it.

## `berps_nodes.py`: the one node table

The fleet as the PC knows it: `uid_key` (32-bit FNV-1a of the 96-bit UID) →
last IP octet and priority, mirroring `BERPS_NODE_LIST` in
`Core/Src/berps_protocol.c`. Also the validated colour palette (one colour per
priority, the same in every tool and figure), `pri_of()`, `ip_of()`, the FNV
fold `uid_key()`, and the parsers for the two wire formats the tools read
(`parse_announce`, `parse_payload`).

Adding or retiring a board: edit `BERPS_NODE_LIST` in the firmware first, then
the dict here. The module imports no matplotlib on purpose, so the headless
figure scripts (Agg) and the debugger (TkAgg) can both use it.

## `test_picture/`: figure drafts, parked

`fig_style.py` (house style, `sink_ts.csv` loader, PNG+PDF writer into
`thesis/figures/`) and three draft figures against debugging-era recordings.
They will be redone against `t`-series recordings when the evaluation chapter
needs them; run one with `python3 scripts/test_picture/fig_pair.py` from the
repo root (paths are repo-relative).

## `run_test.sh`: one t-series experiment

```sh
./run_test.sh -logic -counters -schedule -status -sync -dur=120 -tag=t001 -label=breathe11
BERPS_LOAD_MODE=BERPS_LOAD_BREATHE ./run_test.sh -all -dur=120 -tag=auto -label=breathe11
./run_test.sh -logic -dur=30 -tag=t007 -mode=both     # watch it while it records
./run_test.sh -all -dur=5 -tag=t007 -no-flash         # fleet already on t007
```

The blocks (`-logic -counters -schedule -status -sync`, or `-all`) are the
debugger's sources; `-dur=<min>` and `-tag=` are required. The script builds
with `BERPS_BUILD_TAG=<tag>`, proves the tag is in the ELF, flashes every
probe (three tries), settles (`-settle=45`), refuses unless every board
answers `b=<tag>` (`-fleet=11`), then starts the recorder into
`thesis/recordings/<date_time>_test_<tag>_<min>min_<label>/` and judges the
run by its artefacts, never by exit codes. `-mode=both` opens the window on
the recording; `-mode=test` (default) is headless and survives a closed
terminal under `setsid nohup`. `-tag=auto` takes the next free `tNNN` after
the highest one in the recordings and the registry. `-la-rate=2m` reaches
sigrok. Firmware knobs travel in the environment, as for `run_single.sh`, and
are copied into `env.txt` beside the data; a slot-probe build gets the
`PROBE_SLOT_OCCUPANCY.txt` marker. The chain log is
`thesis/recordings/test_<date>.log`.

The sink uplink is pinned to 100 Mbit/s full duplex by the NetworkManager
profile `berps-sink` (auto-negotiate yes, speed 100, duplex full; set
2026-08-15); `run_test.sh` refuses to start unless `/sys/class/net/enp7s0`
reports exactly that (`-bottleneck=any` overrides for runs that do not care).

Two chains sit on top of it, registered in `experiments.tsv` and run through
`run_suite.sh` (with `NO_SUDO=1`: nothing in the t-series needs a sudo prompt):

- `run_pair_t.sh` (`TAG_CO`, `TAG_UN`, `MIN`, `REUNIFY_MIN`): the coordinated /
  uncoordinated RAMP pair. Phase 2 stops chrony, reflashes (the staggered boots
  isolate the fleet; `isolation.txt` counts the boards that report `n=1`), and
  restarts chrony `REUNIFY_MIN` before the end (`chrony_start.txt`, unix
  seconds). The stop/start go through `/etc/sudoers.d/berps-chrony`
  (passwordless for exactly those two commands); an EXIT trap restores chrony.
  Note that the schedule-agreement lines in the uncoordinated phase's
  `sink.txt` are meaningless: each board counts cycles on its own clock.
- `run_guard_t.sh` (`TAGS`, `STAGE_MIN`, `GUARDS`, `CAP_US`): one BREATHE stage
  per guard, `guard.txt` beside each stage's data.

Tags: `e001`–`e244` are the debugging era; the test era counts from `t001`; `r`-tags are rehearsals and never evidence. The tag is a build knob and
every runner greps for it as `[a-z]+[0-9]+`, so the prefix costs nothing in
the firmware.

## Registry and board tools

| script | does |
|---|---|
| `run_suite.sh list \| show \| plan \| run <id>…` | (repo root) the registry: `experiments.tsv` rows composed into runner commands |
| `build.sh`, `flash.sh` | (repo root) headless build and ST-LINK flash (also used by `run_test.sh`) |

Environment switches: `NO_SIGROK=1` (no analyzer, no VCD gate), `NO_SUDO=1`
for `run_suite.sh`, `BUILD_CONFIG=Release`, and every firmware knob
(`BERPS_LOAD_MODE`, `BERPS_GUARD_US`, `BERPS_SLOT_PROBE`, …). A capture
directory name carries the time to the second, so a same-day re-run cannot
collide.

## Debugging-era collectors and analysers

Still used by the runners, all with docstrings:

- `berps_sink.py [s] [ts.csv] [interval]`: the recording sink on `:9001` (loss,
  throughput, latency, digest agreement, blob diffs)
- `berps_9000_log.py`, `status_poll_log.py`, `berps_status_query.py`: the
  `:9000` sync lines, the 5 s `:3192` status poll, a one-shot status query
- `analize_vcd.py`, `slot_overlap.py`, `slot_plot.py`, `skew_plot.py`,
  `sync_depth_plot.py`: VCD analysis (period, skew, slot occupancy, Gantt)
- `pi_timeserver/`: the time server of the thesis runs on a Raspberry Pi ([README](pi_timeserver/README.md))

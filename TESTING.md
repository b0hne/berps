# Running the testbed

How to go from a box of boards to a recorded experiment. The per-tool detail
lives in [`scripts/README.md`](scripts/README.md); the firmware knobs are
documented where they are defined (`Core/Inc/berps_protocol.h`).

## What you need

**Hardware**

- Two or more Nucleo-F767ZI boards, each on its own ST-LINK USB connection
  (the on-board probe; flashing, resets and board events all go over SWD).
- An Ethernet switch. Any switch works; a managed one that answers SNMP v2c
  (IF-MIB) additionally gives per-port counters bracketing every recording.
- A Linux PC on the same switch. It is the payload sink, the clock server and
  the recorder in one.
- Optional: a sigrok-compatible logic analyzer on the boards' probe pins
  (`NO_SIGROK=1` runs without it).

**Software on the PC**

- STM32CubeIDE, only for the bundled Arm toolchain and
  `STM32_Programmer_CLI`. `build.sh` and `flash.sh` find the newest install
  under `~/st` or `/opt/st`; `PLUGINS=<cubeide>/plugins` overrides.
- `python3` (the recorder is stdlib-only), `matplotlib` for the live window
  and the plot tools, `pysnmp` for the switch counters.
- `sigrok-cli` if a logic analyzer is attached;
  `chrony` (or any discipline for the PC's own clock).

## One-time setup

**Network.** The subnet is compiled into the firmware:
`10.100.1.0/24`, PC at `10.100.1.100`, boards at `.101`–`.199`
(`BERPS_IP_*` in `Core/Inc/berps_protocol.h`). Give the PC's wired NIC that
address and pin it to 100 Mbit/s full duplex: every capacity claim is "at one
100 Mbit bottleneck", and `run_test.sh` refuses to record unless
`/sys/class/net/<NIC>` reports exactly that (`SINK_NIC=<nic>` names the
interface, `-bottleneck=any` skips the check for runs that do not care).

**Clock server.** In the thesis runs, a Raspberry Pi at `.250` served the time
([how to set it up](scripts/pi_timeserver/README.md), `BERPS_IP_SYNC_HOST=250`). Without that setting, the boards are
NTP clients of the PC (`10.100.1.100:123`,
`SYNC_PORT` in `Core/Inc/udp_sync.h`). Run chrony islanded (the local clock
as its only reference, no internet pools), so upstream corrections cannot
step the fleet's shared time mid-capture. `scripts/toggle_chrony.sh` stops
and starts the daemon for A/B checks.

**Board identity.** One binary is flashed to every board; a board finds its
address and priority by hashing its factory UID and looking the hash up in
`BERPS_NODE_LIST` (`Core/Src/berps_protocol.c`). To enrol your boards:

1. Flash the image to all boards (`./build.sh && ./flash.sh`).
2. `./readout.sh` reads every probe's UID hash over SWD and writes
   `scripts/stlink_map.json` (probe serial → board; the shipped file shows the
   format with our eleven boards).
3. Add one `X(<uid_key>, <host octet 101–199>, <priority>)` line per board to
   `BERPS_NODE_LIST` and rebuild. Priority 0 is the highest and is kept under
   overload; an unmapped board comes up at `.200` with priority 255, visible
   but last.

**Ports**: 123 NTP clock sync, 3191 membership announces, 3192 status
queries, 9000 sync log lines, 9001 payload sink. The collectors bind theirs
on the PC.

## A first run

```sh
FLEET_N=<your board count> ./run_test.sh -all -dur=5 -tag=auto -label=smoke
```

`run_test.sh` builds with the tag compiled in, flashes every probe (three
tries), waits for the fleet to settle, refuses to record unless every board
reports the tag, then records into
`thesis/recordings/<date>_<time>_test_<tag>_<min>min_<label>/` and judges the
run by its artefacts, not exit codes. The directory holds:

| file | content |
|---|---|
| `run.log`, `record.json` | recorder output and run metadata |
| `sink.txt`, `sink_ts.csv` | the sink ledger: loss, throughput, digest agreement |
| `status.log` | each board's periodic status counters |
| `digests.csv`, `announces.csv` | per-cycle schedule digests, contract announcements |
| `9000.log` | the boards' sync lines |
| `env.txt` | every `BERPS_*` knob and the NIC state at launch |
| `switch_start/end.json`, `switch_diff.txt` | SNMP port counters bracketing the run |
| `la_*.vcd` | logic-analyzer capture, when attached |
| `events.txt` | board events (resets, holds) with timestamps |

## Experiments

Firmware knobs travel in the environment and are compiled in by `build.sh`
(`-D`), leaving the tree untouched; `env.txt` records them beside the data.
The exact settings of the thesis runs are in the registry, for example:

```sh
./run_suite.sh show t-final1-breathe
```

Board events during a run, for membership experiments without touching a cable:

```sh
./run_test.sh -all -dur=30 -tag=auto -event=10:reset:pri5 -event=20:hold:pri3:60
```

On top of the single-run script sit the sweep chains `run_guard_t.sh`,
`run_cap_t.sh` and the coordinated/uncoordinated pair `run_pair_t.sh` (this
one stops and restarts chrony and needs the passwordless sudoers drop-in its
header describes). `experiments.tsv` is the registry of the runs;
`run_suite.sh` composes registry rows into runner commands.

`run_thesis_suite.sh` plays the seven load profiles in one go. **It is older than the
final runs of the thesis** and uses the settings of the runs `t110` to `t119`; for the
final ones, use the registry rows `t-final1-*`.

```sh
./run_thesis_suite.sh                # rehearsal: all seven stages, 5 min each
./run_thesis_suite.sh -dur=120       # two hours each (about 15 h)
```

Everything lands in one fresh timestamped folder (`-out=<dir>` overrides).
`NO_SIGROK=1` runs without the logic analyzers; `PLAN=1` prints the stages and runs
nothing.

## Layout

| where | what |
|---|---|
| `run_test.sh` + `run_*_t.sh`, `run_suite.sh` | the current runner chain |
| `build.sh`, `flash.sh`, `reset.sh`, `readout.sh`, `uart.sh`, `dump_fault.sh` | board plumbing |
| `scripts/` | collectors, analyzers, the recorder ([README](scripts/README.md)) |
| `Core/` | the firmware |

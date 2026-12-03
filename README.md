> **This is the branch `statemachine`:** a member of the fleet can take over as time server (Section 6.3.1 of the
> Master's thesis). It is the last state of that branch; the run `t990` of the thesis used an earlier one, and the
> later runs `t991` to `t995` led to fixes. The firmware of all other runs is on the tag
> [`thesis`](https://github.com/b0hne/berps/tree/thesis).

# BERPS: Best-Effort Real-time Priority Scheduler

A decentralized transmission scheduler for commodity embedded Ethernet. Nodes
agree on *who sends when* without a coordinator, a master, a token, or
TSN-capable hardware: each node derives the schedule locally from a shared
clock and its peers' broadcast announcements.

On eleven STM32F767ZI boards behind ordinary switches, BERPS filled the
100 Mbit/s bottleneck (95.64 Mbit/s of payload) for two hours without losing a
frame, kept the send windows aligned to within **165 µs**, and turned overload
into ordered degradation, lowest priority first, instead of indiscriminate loss.

> **Status: alpha.** The protocol works and is measured on an eleven-board testbed,
> but this is research code supporting a Master's thesis, not a product. See
> [Limitations](#limitations) before using it for anything that matters.

---

## Why

Ethernet is cheap, fast, and everywhere, but it is not deterministic. When
several senders burst at once, they can overrun the bottleneck they share (a switch
egress port, an uplink, a media converter), and the loss can hit any stream: the video
feed as well as the actuator command.

The usual fixes each cost something:

| Approach | Cost |
|---|---|
| TSN (802.1Qbv/AS/Qcc) | every switch on the path must be TSN-capable, and the streams have to be set up |
| Master-based software TDMA (RTnet, FTT-Ethernet, POWERLINK) | runs on stock hardware, but the schedule depends on a master; where there are backups (RTnet), each one costs a time slot |
| Token passing (RETHER, RT-EP) | decentralized, but costs a token rotation per cycle and needs loss recovery |

BERPS aims at the gap: **software-only, without a master**, on unmodified commodity
hardware. One part stays outside the nodes: an ordinary NTP server (see
[Limitations](#limitations)). It is best-effort real time, not hard real time.

## How it works

**Identity comes from the chip.** Every STM32 has a factory-programmed 12-byte
unique ID. It is hashed (FNV-1a) into a 32-bit key that selects the board's
host octet and priority from a compiled-in table, and seeds its MAC address.
One binary flashes to every board; adding a node is one table entry.

**Time comes from a plain NTP server, or from a member.** Each node runs the NTPv4
four-timestamp exchange. The arrival timestamp `t4` is taken in the receive interrupt, so
waiting tasks cannot bias the offset. Each sync runs a burst of 8 exchanges and keeps the
offset of the one with the lowest round trip. Nodes can serve time themselves (NTP on port
123) and say so in their announces (`time_server`). A node asks, in this order:

1. a node that **claims to be the time server**; among several the lowest one (lowest
   priority, then the smaller UID). A board that is not in the node list claims: it has
   priority 255, sends no data and is the way to add a dedicated time server. While one
   claims, the given server is not asked;
2. the **given time server** (`BERPS_IP_SYNC_HOST`, an ordinary NTP server), while it answers;
3. after three unanswered attempts in a row, the **fallback**: the two lowest-priority
   members always serve, and the lowest one heard is asked;
4. nobody, if the first that applies is the node itself: its own clock is then the fleet's
   time.

While the given server stays silent and nobody claims, every node asks it again once per
`BERPS_TIME_SERVER_RETRY_S` (10 s), all at the same cycle, and takes its time over at the
next epoch boundary, so the fleet returns to it together.

**The grid is derived, not negotiated.** Cycle (33 ms) and epoch (500 ms) are
compile-time constants identical on every node, so the current index is just
`corrected_time / period`. Nodes that agree on the time agree on the grid, with
no election and no consensus round. Losing a node never forces the others to
rebuild it.

**Membership is soft state.** Each node broadcasts a contract (its priority, the
expected duration, and how often it needs to send) three times per epoch. Receivers
keep the majority copy, so one lost or corrupted copy leaves two good ones. A
contract announced in one epoch takes effect in the next, which gives everyone
time to converge on the same view. A node unheard from for an epoch is dropped;
it rejoins by announcing again. No recovery protocol, no master election.

**The schedule is a pure function.** Once per cycle every node runs the same
four steps over the same contracts, so all of them build an identical slot map
without exchanging it:

1. **Filter:** candidates due this cycle, plus anyone carrying a pending mark.
2. **Sort:** ascending priority (0 is highest), ties broken by UID.
3. **Place:** slots back to back from the cycle start, each a whole number of ticks.
   One tick is 123.05 µs, the wire time of one full-size frame. The first candidate
   that no longer fits closes the cycle.
4. **Evolve:** denied candidates are marked pending and compete again next
   cycle; marks are dropped at the epoch boundary so no backlog outlives it.

**Overload degrades in priority order.** Step 3's cut *is* the graceful
degradation: the schedule fills from the highest priority down, and everything
past the cut stops transmitting on its own, by the schedule it derived locally.
Announcements never stop, so membership and the shared schedule stay intact
while parts of the fleet fall silent. When demand fits again, denied nodes
regain slots the same deterministic way they lost them.

**No time server? Keep going.** A node whose server falls silent keeps its last offset
(*holdover*), keeps announcing and sending, and asks with single exchanges. If the given
server stays silent, the fleet moves to the lowest member's time server; that member runs
on its own clock, and the second-lowest stands by and takes over when the first one's
announces stop. A node that hears nobody at all runs alone on its own clock.

## Hardware

| | |
|---|---|
| MCU | STM32F767ZI (Cortex-M7 @ 216 MHz, 512 KB SRAM, 2 MB flash), Nucleo-144 |
| Ethernet | on-board LAN8742 PHY over RMII, 100 Mbit/s |
| Software | FreeRTOS (CMSIS-RTOS v1) + lwIP, generated by STM32CubeMX |
| Timing | TIM2, 32-bit free-running at 1 MHz, four output-compare channels |
| Testbed | 11 boards; a Zyxel GS1900-24E switch for the main runs, a Netgear GS110TP and a Netgear GS108v4 for comparison; a Raspberry Pi 4 as time server; two 8-channel logic analyzers; one 5 V supply |

TIM2 is the whole clock plane: its counter is the raw local time the sync offset
corrects, and its four compare channels wake the epoch plane, mark the slot start,
pace the frames inside the slot, and serve the cycle boundary. It has to be a 32-bit
timer: at a 1 µs tick a 16-bit counter wraps every 65.5 ms, below the epoch.

One generated default must be changed: lwIP takes each socket's receive mailbox
from the FreeRTOS heap, so `configTOTAL_HEAP_SIZE` is raised to 64 KB. At the
15 KB default only the first of four sockets comes up.

## Repository layout

```
Core/Inc/berps_protocol.h    wire format, grid constants, identity seam
Core/Src/udp_sync.c          clock plane: timebase, choice of the time server, NTP client and server
Core/Src/berps_task.c        cycle plane: slot wake, send window, schedule rebuild
Core/Src/berps_epoch_plane.c epoch plane: announces, sync admission, width estimate
Core/Src/berps_membership.c  peer table, contract sampling, epoch-boundary vote
Core/Src/berps_scheduler.c   filter / sort / place / evolve
Core/Src/berps_status.c      status endpoint (UDP :3192)
Core/Src/main.c              app + synthetic load generator (the test payload)
scripts/                     host-side collectors, analysis, live debugger
scripts/README.md            how to run them
run_test.sh                  one experiment: build, flash, prove, record
TESTING.md                   testbed setup from zero
experiments.tsv              the registry: the runs the thesis cites, and many others
run_suite.sh                 shows and starts rows of the registry
run_check.sh                 the seven load profiles at five minutes each
scripts/pi_timeserver/       sets up a Raspberry Pi as the time server
patches/random-start/        firmware change for the runs with random starts
patches/switch-remedies/     firmware change for the comparison with PAUSE and priorities
```

`Drivers/`, `Middlewares/` and `LWIP/` come from CubeMX (`berps.ioc`). `LWIP/` holds
changes made by hand, such as the arrival stamp and the fixes for the link start-up.
**Careful:** generating the code again has overwritten such changes before, so compare
with Git afterwards.

## Build and flash

1. Open the project in STM32CubeIDE and build the configurations Debug and Release
   once. This creates the makefiles in `Debug/` and `Release/`, which are not tracked.
2. From then on, the command line is enough:

```sh
BUILD_CONFIG=Release ./build.sh             # firmware settings come in as env vars
ELF=Release/berps.elf ./flash.sh            # flashes every attached ST-LINK
```

The same image goes to every board; nodes differ at runtime by their unique ID.

**A plain `./build.sh` does not give the firmware of the thesis.** Its defaults are a
Debug build, a guard of 500 µs, no tick lattice, 7 boards, and the PC as time server.
See [Repeat a thesis run](#repeat-a-thesis-run).

Every experiment build carries a tag (`BERPS_BUILD_TAG`, compiled in by
`run_test.sh -tag=…`). The recorder refuses to record a fleet whose reported
tag does not match, which is what stops a forgotten flash from silently
mislabeling an hour of data.

## Network setup

Static `10.100.1.0/24`: boards at `.101`–`.199`, time server at `.100`,
broadcast `.255`. The runs of the thesis used a Raspberry Pi at `.250` as the time
server (`BERPS_IP_SYNC_HOST=250`). The mapping lives in `BERPS_NODE_LIST` in
`Core/Src/berps_protocol.c`; an unknown board gets an address from `.200` to
`.249` (picked by its UID) at the lowest priority, sends no data and claims to be the time server.

| Port | Purpose |
|---|---|
| 123 | NTP clock sync (client → the given server, or → a member that serves time) |
| 3191 | membership announces (broadcast) |
| 3192 | status query endpoint (request/reply) |
| 9000 | telemetry log stream |
| 9001 | test payload sink (host collector) |

If the PC is the time server, its own chrony must be **islanded**, that is, without
its internet time sources. Otherwise chrony corrects the PC's clock during a run and
the fleet follows every correction. `scripts/toggle_chrony.sh` stops and starts it.
The Raspberry Pi of the thesis runs served from its own clock and followed no other
source during a run.

## Running an experiment

```sh
./run_test.sh -all -dur=60 -tag=auto -label=breathe11    # 60 min, next free tag
```

Builds with the tag compiled in, flashes the fleet, proves every board is on
the tag, then records the sigrok captures and the host collectors (sync log,
status, payload sink, switch counters) into
`thesis/recordings/<date>_<time>_test_<tag>_<min>min_<label>/`, created on
demand and not tracked in this repository: captures run to hundreds of
megabytes. [`TESTING.md`](TESTING.md) walks the whole setup from zero.

### Repeat a thesis run

The registry holds the exact settings of every run of the evaluation set. This prints
those of the capacity run `t1070`, and `run` starts it (it needs eleven boards):

```sh
./run_suite.sh show t-final1-fixed100
./run_suite.sh run  t-final1-fixed100
```

The load generator in `main.c` has five modes (`BERPS_LOAD_MODE`). The seven load
profiles of the thesis come from four of them:

| Profile | Run | Registry row | Mode and settings |
|---|---|---|---|
| Capacity | `t1070` | `t-final1-fixed100` | `FIXED`, 100 % of the fair share, `BERPS_TOPUP_N=4` |
| Multirate | `t1071` | `t-final1-multirate` | `GRADED` with `BERPS_MULTIRATE=1` |
| Ramp | `t1072` | `t-final1-ramp` | `RAMP`, period 7200 s |
| Double ramp | `t1073` | `t-final1-rampdouble` | `RAMP`, period 3600 s |
| Breathe | `t1074` | `t-final1-breathe` | `BREATHE` |
| Churn | `t1075` | `t-final1-churn` | `BREATHE` with 24 hardware resets |
| Staircase | `t1076` | `t-final1-staircase` | `FIXED` with `BERPS_STAGGER_S=600` |

The fifth mode, `QUIET`, only announces.

All loads follow the shared corrected clock, so the fleet ramps in step.

Analysis:

```sh
python3 scripts/analize_vcd.py <capture>.vcd     # per-board period + cross-board skew
python3 scripts/ramp_staircase.py <status>.log   # served-node staircase vs load
```

## Observability

Every node answers a broadcast status query with one line:

```
stat k=524D80A4 pri=0 rank=0 n=11 ep=… sync=1 steady=1 hold=0 scnt=… est=… used=…
     deny=… dem=… hdrm=… ovr=… bcnt=… esl=… lts=… stale=… fut=… qdrop=… mem=1 b=t118
```

| Field | Meaning |
|---|---|
| `n` / `mem` / `rank` | peers this node sees, whether it is a member, its announce rank |
| `sync` / `steady` / `hold` | clock comes from a time server (0 on the node's own clock, see `tsrc`) / ladder relaxed / the server asked last did not answer |
| `est` / `used` | announced contract width vs last measured slot runtime (µs) |
| `dem` / `hdrm` | last cycle's total demand including denied nodes, and worst headroom |
| `deny` / `fdeny` / `pkill` | denials for this node, fleet-wide, and pending marks killed at epoch end |
| `ovr` / `bcnt` | sends past the deadline, and sends grazing into the guard |
| `esl` / `lts` | slots taken but empty, and slots lost to an overlapping sync |
| `hookmiss` | sync replies the RX-arrival hook failed to stamp |
| `stale` / `fut` | announces rejected because the sender's epoch lay behind / ahead of the epoch the copy arrived in |
| `qdrop` | announces the arrival FIFO refused (ring full or oversize); expected 0 |
| `tsrc` | clock source: 0 none yet, 1 the given time server, 2 a member's time server, 3 the node's own clock, 4 a server clock that was given up |
| `tsrv` | what the node declares in its announces: 0 does not serve; 1, 2, 3 serves with its clock from the given server, a member, itself; plus 4 if it claims to be the time server |
| `tsip` | last octet of the server the node asks for the time, 0 = nobody |

A negative `hdrm` means that overload has happened. An application can read the fill of
the last cycle locally (`berps_get_fill_percent()`, above 100 = overload), without
sending anything.

## Measured

From the Master's thesis: eleven boards and 100 Mbit/s links. The load profiles ran for
two hours each; the costs and the loss of the time server come from shorter runs.

- **Loss.** None of 347,406,863 scheduled frames was lost over seven load profiles.
- **Alignment.** The windows disagreed by at most 165 µs. The smallest buffer of the
  testbed tolerates about 9 ms.
- **Switches.** No scheduled frame was lost on any of the three switches, one of them unmanaged.
- **Consistency.** No schedule disagreed in any of the 125 runs recorded with the
  current membership rule.
- **Cost.** 0.057 % of the bottleneck and at most 1.11 % of the processor of any node.
- **Time server lost.** Without the time server for about 20 minutes at full load, the
  fleet lost 0.14 % to 0.15 % of its frames until the server returned.

## Configuration

| Constant | Where | Default |
|---|---|---|
| `BERPS_CYCLE_US` | `berps_protocol.h` | 33 000 (33 ms) |
| `BERPS_EPOCH_US` | `berps_protocol.h` | 500 000 (500 ms) |
| `BERPS_SUBEPOCH_COUNT` | `berps_protocol.h` | 3 (keep odd for clean majorities) |
| `BERPS_GUARD_US` | `berps_protocol.h` | 500 (thesis runs: 0, the lattice replaces the guard) |
| `BERPS_TICK_CENTI_US` | `berps_protocol.h` | 0 = lattice off (thesis runs: 12 305 = 123.05 µs, one full frame per tick) |
| `BERPS_GRAZE_CAP_US` | `berps_protocol.h` | 250 |
| `BERPS_JOIN_WINDOW_US` | `berps_protocol.h` | 10 000 |
| `BERPS_TOPUP_N` | `main.c` | 0 (FIXED mode: the k highest priorities offer one packet above the fair share; 4 fills the cycle to its last whole tick at eleven nodes) |
| `BERPS_MAX_NODES` | `berps_protocol.h` | 16 |
| `SYNC_ROUNDTRIPS` | `udp_sync.h` | 8 |
| `BERPS_SELF_CLOCK_FAILS` | `berps_protocol.h` | 3 (failed attempts in a row before a node turns from the given time server to a member's, or to its own clock) |
| `BERPS_TIME_SERVER_RETRY_S` | `berps_protocol.h` | 10 (seconds between asking a silent given time server) |
| `BERPS_TIME_SERVER_COUNT` | `berps_protocol.h` | 2 (lowest-priority members that serve time) |

The geometry is coupled. Announce rank slots are
`(EPOCH/SUBEPOCH_COUNT − JOIN_WINDOW) / members`: 22.4 ms at 7 nodes, 14.2 ms
at the evaluated 11, 9.8 ms at 16. At eleven members, the longest sync burst
measured took 7.9 ms.

## Limitations

Known and deliberate:

- **Best-effort, not hard real time.** Deadlines are firm: a late sample is dropped, not retried.
- **One bottleneck.** The analysis and the measurements treat a single shared port.
- **Cooperative nodes assumed.** Every announce is taken at face value. A node
  that lies about its priority, its width, or the time can disturb the schedule
  at will. The fault model covers crash and silence, not Byzantine behaviour.
- **Coordinated traffic only.** BERPS schedules its own participants. A stray
  TCP flow or a node transmitting off-slot is undefended.
- **No anti-starvation aging.** A low-priority node under sustained overload
  can be squeezed out indefinitely.
- **Evaluated at 11 nodes**, not the 16-node design maximum. The testbed clock
  is ST-LINK-derived (~10 ppm).

## Licence

The BERPS sources (`Core/Src/berps_*`, `Core/Src/udp_sync.*`, `Core/Inc/berps_*`,
`Core/Inc/udp_sync.h`), the author's parts of `Core/Src/main.c`, the host scripts and the documents are licensed under the
[Apache License 2.0](LICENSE), Copyright 2026 Sebastian Wan-Benkel. Whoever passes the
code on, changed or not, must keep the [NOTICE](NOTICE) file.

The code under `Drivers/`, `Middlewares/` and `LWIP/` and the files generated by
STM32CubeMX keep the licences of their authors (STMicroelectronics, Arm, FreeRTOS,
lwIP), as stated in those files.

If you use BERPS or its ideas in your own work, please cite the thesis: see
[CITATION.cff](CITATION.cff).

## Context

BERPS is the practical part of the Master's thesis *BERPS: Decentralized Transmission
Scheduling on Commodity Embedded Ethernet* (University of Rostock, 2026).

Two variants that the thesis names have a branch of their own:

| Branch | What it holds |
|---|---|
| `statemachine` | a member takes over as time server (run `t990`) |
| `camera/ov5640-stream` | two real cameras (runs `t1093`, `t1094`, `t1099`) |

This repository starts with the state of the thesis. The development history before it
is not public, so commit numbers in comments and in `experiments.tsv` lead nowhere; the
firmware called `c1d9c32` there is the one on the tag `thesis`.

#ifndef BERPS_PROTOCOL_H
#define BERPS_PROTOCOL_H

#include <stdint.h>
#include <stdbool.h>

#define BERPS_ANNOUNCE_PORT 3191
#define BERPS_PACKET_MAGIC 0x42505253U /* bit pattern: U */
#define BERPS_PACKET_VERSION 5         /* count-like: plain */
#define BERPS_UID_LEN 12               /* count-like: plain */
#define BERPS_MAX_NODES 16             /* count-like: plain */
#define BERPS_MAX_REMOTE_NODES (BERPS_MAX_NODES - 1)

#define BERPS_CYCLE_US 33000U   /* time in us: U — lives in the \
                                   uint32/uint64 grid and wrap math */
#define BERPS_EPOCH_US 500000U  /* control epoch (wall-clock) */
#define BERPS_SUBEPOCH_COUNT 3U /* contract publishes per epoch (mode-vote redundancy). \
                                   Any value works code-wise; keep it ODD for clean     \
                                   majorities, and mind the geometry: rank slots =      \
                                   (EPOCH/COUNT - JOIN_WINDOW)/members must still fit   \
                                   a sync burst. */

#define BERPS_SUBEPOCH_US (BERPS_EPOCH_US / BERPS_SUBEPOCH_COUNT)
#define BERPS_EPOCH_CYCLES ((BERPS_EPOCH_US + BERPS_CYCLE_US - 1U) / BERPS_CYCLE_US) /* ceil: min sync interval = one epoch */
/* Inter-slot guard, with the graze allowance tied to it: the whole guard is
   graze, so the deny point sits on the next slot's nominal start. Overridable
   from the build (BERPS_GUARD_US=500U ./build.sh) so an experiment never
   rewrites this file. The value here is what ships. */
#ifndef BERPS_GUARD_US
#define BERPS_GUARD_US 500U
/* Slot-occupancy probe on PB0/LD1: high for the duration of the send, so two
   channels high at once on the analyzer is a slot overlap. Costs two BSRR
   stores (~10 ns) inside a region measured with a 1 us timer, so it cannot
   move slot_us. Takes PB0 away from the sync-mode LED while enabled. */
#ifndef BERPS_SLOT_PROBE
#define BERPS_SLOT_PROBE 0
#endif
#endif                                                      //  skew is 134 us (e41-e46), so 250 keeps ~1.9x */
#define BERPS_MAX_SLOT_US (BERPS_CYCLE_US - BERPS_GUARD_US) /* largest slot that fits a cycle; the announced width is capped here */

/* Universal send grid: one frame per tick, fleet-wide, derived from the
   shared clock like the schedule itself. Pitch in hundredths of a
   microsecond (12500 = 125.00 us); edges land on whole microseconds via
   Bresenham rounding, so fractional pitches average out exactly. The pitch
   above the frame's true wire time (123.04 us) is the drain headroom.
   Contracts quantize to whole ticks, slot borders land on tick edges, and
   the guard's queue-drain role moves into the pitch: grid builds run
   BERPS_GUARD_US=0U. Sweepable (BERPS_TICK_CENTI_US=12340U ./build.sh);
   0 disables the grid and leaves today's behaviour untouched. */
#ifndef BERPS_TICK_CENTI_US
#define BERPS_TICK_CENTI_US 0U
#endif
#ifndef BERPS_GRAZE_CAP_US
#define BERPS_GRAZE_CAP_US 250u /* zone 1 of the guard: graze allowance; the \
                                   send deadline sits at width + cap, the    \
                                   rest of the guard is the skew reserve */
#endif

/* Reserved remainder at the cycle's end, in ticks: admission stops at
   CYCLE - V_MIN instead of packing to the last tick. 0 = off; t095/t097
   measured zero loss at max capacity with 0, so the default stays 0 and
   the knob exists for degraded conditions. */
#ifndef BERPS_VMIN_TICKS
#define BERPS_VMIN_TICKS 0U
#endif

/* A node with nothing to send advertises nothing (2026-09-24). Its contract goes to
   width zero: the schedule lists it at the running offset and moves on, no board arms
   a slot for it, and it stays a member because it still announces. The way back in is
   berps_epoch_plane_store_demand(): a node whose contract is zero declares what it
   would send, and the next announce carries the request, at most the graze cap above
   zero (one epoch of growth, as for a served slot). Before this a node with nothing to
   send held a one-tick slot every cycle and its sender was woken to find nothing
   (t481, staircase: esl a perfect ladder, 181,818 empty windows on the last board).
   BERPS_IDLE_HOLD_EPOCHS is the hysteresis: how many announces in a row that find an
   all-zero demand history and no frame since the previous announce re-announce the
   last width before zero goes out, so a node that sends a frame now and then keeps
   its slot instead of taking and dropping it (an epoch that did carry frames, earlier
   than the five-deep history reaches back, announces what they asked for). The slot
   outlives the last frame by that many epochs plus the two of the announce pipeline
   (publish, then activate). 0 = zero at the first such announce. */
#ifndef BERPS_IDLE_HOLD_EPOCHS
#define BERPS_IDLE_HOLD_EPOCHS 2U
#endif

/* Bench build: main() times the schedule derivation before the RTOS starts and
   halts instead of joining (Core/Src/berps_bench.c). Never on in a run. */
#ifndef BERPS_BENCH
#define BERPS_BENCH 0
#endif

/* Hello-world build (2026-09-20): main() stops before the RTOS starts and blinks
   LD2, so lwIP, the Ethernet MAC and the PHY are never touched. It answers one
   question: does the PHY's link, which comes up on its hardware straps alone,
   survive the MCU merely RUNNING at the configured core clock? Never on in a run. */
#ifndef BERPS_HELLO
#define BERPS_HELLO 0
#endif

/* Wake-latency probe (2026-09-20). Stamps the DWT cycle counter in the TIM2
   compare interrupts and again at the first instruction of the task each one
   wakes, and publishes count / mean / max / histogram on the :9000 stream:
     isr   compare event -> first instruction of the handler (from TIM2 itself)
     snd   CH3 handler   -> sender running again (the lead wake)
     brp   CH2 handler   -> BERPS task running again (the slot start)
   1 = measure the firmware as it is (the sender waits at Normal, so its wake
       can queue behind another Normal task's time slice);
   2 = same, but the sender waits for its lead at AboveNormal, which is the
       planned design's condition: a blocked task above whatever is running. */
#ifndef BERPS_WAKE_PROBE
#define BERPS_WAKE_PROBE 0
#endif

/* Stand-in for user code (restructure step 1, 2026-09-21). A task at the lowest
   priority that only spins and books, with the DWT cycle counter, how much of
   the controller it gets and how long it is locked out at a time. It answers
   "what is left for the application next to BERPS", and is the yardstick every
   restructure step is measured against. Published as a 'user' line on the
   :9000 stream (scripts/user_report.py). */
#ifndef BERPS_USER_TASK
#define BERPS_USER_TASK 0
#endif

/* NVIC priority of the I/O interrupts, ETH and USART2 (restructure step 2,
   2026-09-21). TIM2, the protocol's clock and the source of every slot-start
   and lead wake, stays at 5, the highest level that may still call the RTOS
   (configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY). Until now all three shared
   level 5, so a compare event that fell into a running ETH or UART handler
   waited for it to return. One level lower, TIM2 preempts them. Still above
   the kernel (15), and still allowed to call the FromISR API. 5 restores the
   old arrangement for an A/B run. Applied in the USER CODE blocks of
   HAL_ETH_MspInit and HAL_UART_MspInit, so a CubeMX regeneration cannot move
   it; berps.ioc carries the same value. */
#ifndef BERPS_IRQ_PRIO_IO
#define BERPS_IRQ_PRIO_IO 6
#endif

/* Arrival stamp in the ETH interrupt (restructure step 3, 2026-09-21).
   0 = the stamp is taken in the EthIf thread when it reads the frame, as since
       the join-race fix: it includes the semaphore hand-over, the task wake and
       any wait behind the sender's slot, because EthIf runs at Normal.
   1 = the ETH handler reads TIM2 first thing and stamps every RX descriptor the
       DMA has completed; the EthIf thread picks the stamp up by descriptor when
       it reads the frame, and falls back to its own clock read if there is none.
   Frames completed within one interrupt share one stamp. With 1 the firmware
   also books how much earlier the interrupt stamp is than the thread's clock
   read ('rxs' line on the :9000 stream, scripts/rxstamp_report.py). */
/* When the cycle task does its once-per-cycle job (restructure step 6, 2026-09-21).
   0 = behind the node's own slot: the task wakes at its slot start, steps aside for the
       slot, then digests the sync result, drains the announces, builds the next cycle and
       arms its next slot. The moment differs from node to node, and a slot that fills the
       cycle leaves it no place: the ramp stall (t432), the late starts and the ignored lead
       wakes on the greedy node all came from there.
   N = N microseconds before every cycle boundary, on every node alike. TIM2 CH4, which
       already marks every boundary for the analyzer, fires once more N us earlier and
       wakes the task; the job builds the cycle about to start and arms CH2 for the node's
       slot in it. 500: the job takes 64-128 us and 256 us at worst, measured over 85,000
       jobs per profile (the worst on a node whose slot fills the cycle, where the job is
       interleaved with its own frame hand-overs); a wake behind a hand-over adds 55 us and
       a freshly applied clock value up to 90 us once per sync. A job that still overruns
       opens its slot late by the overrun, inside the graze allowance, and is counted
       ('jovr' on the pass line).
   The schedule is the same one: cycle c is built from the contracts valid at the start of
   cycle c-1, exactly as before, so both timings derive identical digests.
   BERPS_CYCLE_LEAD_MIXED=1 puts only the odd priorities on the lead: one image, a mixed
   fleet, and the sink's digest comparison as the test. */
#ifndef BERPS_CYCLE_LEAD_US
#define BERPS_CYCLE_LEAD_US 500U
#endif
#ifndef BERPS_CYCLE_LEAD_MIXED
#define BERPS_CYCLE_LEAD_MIXED 0
#endif

/* When a sync result becomes the clock (2026-09-21).
   0 = the instant the burst finishes, wherever in the cycle that is. Compares armed
       before that instant were computed with the old offset, everything after it
       uses the new one: with the sync hold the burst ends about 3.5 ms after the
       node's own slot, the cycle task has armed the next slot 1.5 ms earlier, so
       every sync produces one slot whose timer and clock disagree by the correction
       (typically +-50 us; t457 lost slots to exactly that disagreement).
   1 = the sync worker stores the result and the cycle task's pass makes it the clock,
       once per cycle, before it re-anchors the probe and arms anything. Inside a
       cycle the clock never steps; slot start, ticks and send stamps of one cycle
       come from one offset. The correction is delayed by at most one cycle, which at
       the boards' drift is a third of a microsecond. Applied at once, as before:
       the first result of a node without a clock, and a leap of more than one epoch
       (it resets the membership anyway). */
#ifndef BERPS_SYNC_APPLY_AT_PASS
#define BERPS_SYNC_APPLY_AT_PASS 1
#endif

/* How the sender places its frames inside the slot (restructure step 5, 2026-09-21).
   0 = polling. TIM2 CH3 wakes the sender a lead before the slot, it spins for the
       window and then busy-waits to every tick: 44 us of work in a 123 us tick, the
       rest spent spinning above every service task. User code is locked out for the
       whole slot in one piece (t454: 3.5 ms per cycle at fair share) and gets nothing
       from a node whose slot fills the cycle (t461: 51 % over a ramp, 0.89 s locked out).
   1 = timer-paced, on the lattice. The slot-start interrupt (TIM2 CH2) wakes the
       sender itself, so the lead wake and the spin before tick 0 are gone. After each
       frame the sender arms TIM2 CH3 for the next tick and sleeps; CH3 belongs to the
       sender alone. A wake that comes late hands its frame over late by that much and
       nothing more: the next tick has its own absolute compare, so lateness does not
       add up in the software; the wire carries it to the end of the slot, where the
       graze allowance takes it. A compare that would be armed behind the counter is
       not armed and the frame goes out at once. Because the sender now runs for one
       frame's work at a time it waits for and sends its slot at High, above the cycle
       task, and needs no priority changes inside the slot. */
#ifndef BERPS_SEND_TIMER_PACED
#define BERPS_SEND_TIMER_PACED 1
#endif

/* Does a sync burst in flight take the node's data slot? (2026-09-21)
   1 = as before: the slot-start handler leaves the window shut while a burst
       is in flight, so the node's own frames cannot queue ahead of an NTP
       request and delay it. Costs the whole slot ('lts').
   0 = the slot is always sent. The burst defends itself: eight round trips,
       the one with the smallest round-trip time wins, so an exchange whose
       request waited behind a data frame (at most one frame, 123 us, on the
       outbound leg only) is simply not the one selected. The sync hold
       (BERPS_SYNC_AFTER_SLOT) still moves a burst behind the own slot where a
       gap exists; what remains is start-up, where the hold is not active yet
       (t459: 10 slots in the first five minutes), and a slot too wide to leave
       a gap (t461: 131 slots on the ramp's greedy node). 'sovl' on the :9000
       line counts the slots that opened with a burst in flight, so the clock
       quality of exactly those bursts can be read off a recording.
   t474, ramp peak, the node holding 252 of 268 ticks: 14 bursts
   overlapped a slot, rtt median 128 against 126 us for its clean bursts, offset
   step 28 against 27 us, every burst 8/8, no slot given up (t461: 131). */
#ifndef BERPS_SYNC_TAKES_SLOT
#define BERPS_SYNC_TAKES_SLOT 0 /* 1 until t473/t474 (2026-09-21) */
#endif

/* The sender's wake-up (restructure step 4, 2026-09-21).
   BERPS_SENDER_LEAD_US: TIM2 CH3 wakes the sender this long before its slot;
   it then holds the CPU at High, polling for the window, until tick 0.
   BERPS_SENDER_WAIT_ABOVE: 1 = the sender waits for that wake at AboveNormal
   instead of Normal, so the wake preempts whatever service task is running
   instead of queueing for its time slice.
   The lead was 500 us to cover a wake at Normal, which t452 measured at 3 us
   mean but 26-105 us worst case per board. Waiting at AboveNormal the worst
   case over all eleven boards is 5-8 us (t453), so 50 us is a sixfold margin,
   and the 450 us saved per cycle were spent spinning at High.
   A lead this short only works because berps_lead_is_current() judges the wake
   against the armed slot-start compare: t457, with the old check on the
   corrected clock, lost one slot per sync on every board whose clock is
   corrected by more than the lead (berps_task.c). t458: every slot full, user
   share 88.57 -> 89.90 %, sender wake 8 us worst case. */
#ifndef BERPS_SENDER_LEAD_US
#define BERPS_SENDER_LEAD_US 50U /* 500U until t458 (2026-09-21) */
#endif
#ifndef BERPS_SENDER_WAIT_ABOVE
#define BERPS_SENDER_WAIT_ABOVE 1 /* 0 until t458 (2026-09-21) */
#endif

#ifndef BERPS_RX_ISR_STAMP
#define BERPS_RX_ISR_STAMP 1 /* on since t456 (2026-09-21): 0 fallbacks, stale rejections gone */
#endif
/* No time service at all: after BERPS_SELF_CLOCK_FAILS consecutive failed
   sync bursts, with no successful sync since boot, a node adopts its own raw
   clock as authoritative and starts scheduling on it. It keeps retrying, and
   snaps onto the shared grid on the first burst that succeeds.

   Nothing shields the fleet from such a node, by design: its clock is uptime
   and the fleet's is wall time, so the two epoch numbers differ by nine
   orders of magnitude and every announce is rejected in both directions.
   No membership can be corrupted. What is lost, for as long as a node is out
   of grid, is the priority ordering of loss, which the guarantee predicates
   on every node having a clock. Delivering uncoordinated data is the
   deliberate trade. Distinct from holdover, which covers a node that HAD a
   clock and lost the server, and which keeps a nearly-correct offset. */
#ifndef BERPS_SELF_CLOCK_FAILS
#define BERPS_SELF_CLOCK_FAILS 3U
#endif

/* Contract duration unit ("dur"): with the grid on, every contract-valued
   quantity -- demand samples, the history, announced widths, schedule
   offsets, the graze cap -- is a TICK COUNT; with the grid off it is
   microseconds, exactly as before the grid existed. ONE code path, one
   unit. Microseconds exist only at two boundaries: the TIM2 timer layer
   (BERPS_DUR_TO_US: canonical ceil, so every consumer derives the same
   value) and diagnostics, which convert at print. The announce's
   estimated_duration_ticks field carries the unit directly -- its tick_centi_us
   field names it, receivers require equality -- so no wire conversion
   exists and none can disagree. Knob-derived constants convert here, at
   compile time: caps and capacities floor (a bound must never round up),
   the bootstrap window ceils (a buffer must never round down). */
/* Effective pitch: with the grid off the tick is defined as 1.00 us, so
   "duration_ticks" is a true name in EVERY build and all conversions below
   are one formula (they collapse to the identity at pitch 100). */
#if BERPS_TICK_CENTI_US > 0U
#define BERPS_TICK_EFF_CENTI_US BERPS_TICK_CENTI_US
#define BERPS_GUARD_DUR 0U
_Static_assert(BERPS_GUARD_US == 0U,
               "grid builds run guard 0: the pitch is the drain, the void is the reserve");
#else
#define BERPS_TICK_EFF_CENTI_US 100U /* 1.00 us ticks: legacy us semantics */
#define BERPS_GUARD_DUR BERPS_GUARD_US
#endif
#define BERPS_DUR_TO_US(d) (((d) * BERPS_TICK_EFF_CENTI_US + 99U) / 100U)
#define BERPS_DUR_TO_CENTI_US(d) ((d) * BERPS_TICK_EFF_CENTI_US)
#define BERPS_US_TO_DUR_CEIL(us) \
    (((us) * 100U + BERPS_TICK_EFF_CENTI_US - 1U) / BERPS_TICK_EFF_CENTI_US)
#define BERPS_CYCLE_DUR ((BERPS_CYCLE_US * 100U) / BERPS_TICK_EFF_CENTI_US)
#define BERPS_MAX_SLOT_DUR ((BERPS_MAX_SLOT_US * 100U) / BERPS_TICK_EFF_CENTI_US)
#define BERPS_GRAZE_CAP_DUR ((BERPS_GRAZE_CAP_US * 100U) / BERPS_TICK_EFF_CENTI_US)
#define BERPS_VMIN_DUR BERPS_VMIN_TICKS

/* Fixed join window at the END of each sub-epoch: non-members announce here
   (UID-jittered) until their own valid_from epoch arrives; member rank slots
   divide the remainder. Sized from measured terms (2 ms jitter span headroom,
   ~1 ms dispatch, 0.25 ms skew, ~3 ms TX-queue under load; loaded placement
   p90 ~3 ms, see thesis recording 2026-07-10_2) ≈ one 16-node slot share of
    33ms. */
#define BERPS_JOIN_WINDOW_US 10000U

#define STM32_UID_BASE_ADDRESS 0x1FF0F420U
#define BERPS_EPOCH_ACCEPT_TOL 0U

/* Network identity. Subnet is fixed; the host octet is derived per board
   from the UID so the same firmware lands on a distinct address. */
#define BERPS_IP_0 10
#define BERPS_IP_1 100
#define BERPS_IP_2 1

#define BERPS_IP_SERVER_HOST 100 /* clock-sync server on this subnet      */

#define BERPS_STR2(x) #x
#define BERPS_STR(x) BERPS_STR2(x)
#define BERPS_SUBNET_STR BERPS_STR(BERPS_IP_0) "." BERPS_STR(BERPS_IP_1) "." BERPS_STR(BERPS_IP_2)
#define BERPS_SERVER_IP BERPS_SUBNET_STR "." BERPS_STR(BERPS_IP_SERVER_HOST) /* "10.100.1.100" */
#ifndef BERPS_IP_SYNC_HOST
#define BERPS_IP_SYNC_HOST BERPS_IP_SERVER_HOST /* NTP time server; defaults to the sink host */
#endif
#define BERPS_SYNC_SERVER_IP BERPS_SUBNET_STR "." BERPS_STR(BERPS_IP_SYNC_HOST)
#define BERPS_BCAST_IP BERPS_SUBNET_STR ".255"                               /* "10.100.1.255" */

typedef struct __attribute__((packed))
{
   uint32_t magic;
   uint8_t version;
   uint8_t node_id[BERPS_UID_LEN];
   uint8_t priority;

   uint32_t estimated_duration_ticks; /* in ticks of tick_centi_us (100 = 1.00 us) */

   uint64_t epoch_number;
   uint64_t valid_from_epoch;

   uint16_t period_cycles; /* contract rate: send every N cycles (0 -> 1) */
   uint16_t tick_centi_us; /* sender's grid pitch; receivers require equality */
} berps_announce_packet_t;

typedef struct
{
   uint8_t uid[BERPS_UID_LEN];
   uint8_t priority;
   uint32_t estimated_duration_ticks;
   uint16_t period_cycles;
} berps_node_snapshot_t;

/* One timestamp, every grid quantity. Filled by berps_grid_at(); see its
   docstring for which field answers which question and why `epoch` is
   anchored to the cycle's start rather than the instant sampled. */
typedef struct
{
   uint64_t cycle;             /* absolute cycle index, t / CYCLE_US          */
   uint64_t cycle_start_us;    /* cycle * CYCLE_US -- the shared anchor       */
   uint64_t epoch;             /* epoch owning cycle_start: SCHEDULING epoch  */
   uint64_t wall_epoch;        /* t / EPOCH_US: announce cadence only         */
   uint64_t subepoch;          /* absolute; exactly SUBEPOCH_COUNT per epoch  */
   uint64_t subepoch_start_us; /* this announce window's start                */
   uint64_t subepoch_end_us;   /* its end; the LAST one absorbs the division
                                  remainder and runs correspondingly longer   */
} berps_grid_t;

/**
 * @brief Stable, unique per-device identity (the porting seam).
 *
 * Fills BERPS_UID_LEN bytes with a value unique to this device and constant
 * across resets. This is the ONLY chip-specific identity function: everything
 * else (berps_uid_key, the IP table, scheduling order) treats the result as an
 * opaque byte array. To port to another MCU, reimplement only this — read the
 * vendor's unique ID and, if it isn't BERPS_UID_LEN bytes, fold it down to fit.
 */
void berps_get_uid(uint8_t uid[BERPS_UID_LEN]);
uint32_t berps_uid_key(void); /* 32-bit FNV-1a of the UID; table key */
void berps_get_ip(uint8_t ip[4]);
uint8_t berps_get_priority(void);          /* assigned priority (0 = highest, scheduled first) */
berps_grid_t berps_grid_at(uint64_t t_us); /* all grid indices for one instant */

#endif

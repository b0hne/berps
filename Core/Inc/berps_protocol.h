/**
 * @file berps_protocol.h
 * @brief What every BERPS node must agree on: the grids, the announce packet, the build knobs.
 *
 * Time base. All nodes share one clock (udp_sync.c). Three grids are derived from it by plain
 * division, so synchronised nodes agree on them by construction:
 *  - cycle (33 ms): the data plane. Each cycle every node derives the same schedule and sends
 *    its frames in its own slot.
 *  - tick (123.05 us): the send lattice inside a cycle. One frame per tick; contracts, slot
 *    offsets and slot widths are whole numbers of ticks.
 *  - epoch (500 ms, three sub-epochs): the control plane. Contracts are announced three times
 *    per epoch and change over at epoch boundaries.
 *
 * Where things are:
 *
 *   file                  plane / machine                         task          TIM2 channel
 *   udp_sync.c            clock source, time-server election,     sync worker   (the counter)
 *                         sync ladder, NTP client and server
 *   berps_epoch_plane.c   own contract and membership, announces  epoch task    CH1
 *   berps_membership.c    peer table                              cycle task    -
 *   berps_scheduler.c     schedule derivation                     cycle task    -
 *   berps_task.c          cycle job, slot timer, send window      cycle task    CH2, CH4
 *   main.c                sender, load profile, log stream        sender, log   CH3
 */
#ifndef BERPS_PROTOCOL_H
#define BERPS_PROTOCOL_H

#include <stdint.h>
#include <stdbool.h>

/* ------------------------------------------------------------------ wire constants */

#define BERPS_ANNOUNCE_PORT 3191
#define BERPS_PACKET_MAGIC 0x42505253U
#define BERPS_PACKET_VERSION 7
#define BERPS_UID_LEN 12
#define BERPS_MAX_NODES 16
#define BERPS_MAX_REMOTE_NODES (BERPS_MAX_NODES - 1)

#define BERPS_CYCLE_US 33000U
#define BERPS_EPOCH_US 500000U
#define BERPS_SUBEPOCH_COUNT 3U /* announces per epoch; odd, so the vote has a majority */
#define BERPS_SUBEPOCH_US (BERPS_EPOCH_US / BERPS_SUBEPOCH_COUNT)

/* The last part of every sub-epoch belongs to nodes that are not members yet. */
#define BERPS_JOIN_WINDOW_US 10000U

/* An announce is accepted only if its epoch number equals the epoch it arrived in. */
#define BERPS_EPOCH_ACCEPT_TOL 0U

/* ------------------------------------------------------------------ the tick lattice */

/* Tick pitch in hundredths of a microsecond. It must exceed the wire time of a full frame
   (123.04 us at 100 Mbit/s); the difference is what lets the bottleneck queue drain. */
#ifndef BERPS_TICK_CENTI_US
#define BERPS_TICK_CENTI_US 12305U
#endif

/* The graze cap: how far a contract may grow per epoch (a slot's demand is counted up to
   its width plus the cap). */
#ifndef BERPS_GRAZE_CAP_US
#define BERPS_GRAZE_CAP_US 250u
#endif

/* Ticks kept free at the end of every cycle. */
#ifndef BERPS_VMIN_TICKS
#define BERPS_VMIN_TICKS 0U
#endif

/* Slot widths and offsets are tick counts everywhere. They become microseconds, rounded up,
   at the timer, in the schedule digest and in diagnostics. */
#define BERPS_TICKS_TO_US(d) (((d) * BERPS_TICK_CENTI_US + 99U) / 100U)
#define BERPS_TICKS_TO_CENTI_US(d) ((d) * BERPS_TICK_CENTI_US)
#define BERPS_US_TO_TICKS_CEIL(us) (((us) * 100U + BERPS_TICK_CENTI_US - 1U) / BERPS_TICK_CENTI_US)
#define BERPS_CYCLE_TICKS ((BERPS_CYCLE_US * 100U) / BERPS_TICK_CENTI_US)
#define BERPS_GRAZE_CAP_TICKS ((BERPS_GRAZE_CAP_US * 100U) / BERPS_TICK_CENTI_US)

/* ------------------------------------------------------------------ tuning knobs */

/* The cycle job runs this long before every cycle boundary (TIM2 CH4). */
#ifndef BERPS_CYCLE_LEAD_US
#define BERPS_CYCLE_LEAD_US 500U
#endif

/* Announces in a row without demand before a node gives its slot up (contract width zero). */
#ifndef BERPS_IDLE_HOLD_EPOCHS
#define BERPS_IDLE_HOLD_EPOCHS 2U
#endif

/* Failed sync attempts in a row after which a node stops asking the given time server and
   turns to a member's time server, or to its own clock. */
#ifndef BERPS_SELF_CLOCK_FAILS
#define BERPS_SELF_CLOCK_FAILS 3U
#endif
#if BERPS_SELF_CLOCK_FAILS < 1
#error "BERPS_SELF_CLOCK_FAILS is a number of attempts, at least 1"
#endif

/* While the given time server does not answer, the node that leads the fleet's time asks it
   again once per this many seconds. Two answers in a row that agree start the return. The
   step a fleet takes at that return is its drift against the given server over the time away. */
#ifndef BERPS_TIME_SERVER_RETRY_S
#define BERPS_TIME_SERVER_RETRY_S 10U
#endif
#if BERPS_TIME_SERVER_RETRY_S < 1
#error "BERPS_TIME_SERVER_RETRY_S is a number of seconds, at least 1"
#endif

/* NVIC priority of the Ethernet and UART interrupts. TIM2 stays one level above (5), so a
   timer event preempts them. */
#ifndef BERPS_IRQ_PRIO_IO
#define BERPS_IRQ_PRIO_IO 6
#endif

/* ------------------------------------------------------------------ probes and special builds */

#ifndef BERPS_SLOT_PROBE
#define BERPS_SLOT_PROBE 0 /* 1: LD3 is high while the node sends its slot */
#endif
#ifndef BERPS_WAKE_PROBE
#define BERPS_WAKE_PROBE 0 /* 1: wake latencies and job durations on the :9000 stream */
#endif
#ifndef BERPS_USER_TASK
#define BERPS_USER_TASK 0 /* 1: an idle-priority task books the CPU time BERPS leaves over */
#endif
#ifndef BERPS_BENCH
#define BERPS_BENCH 0 /* 1: time the schedule derivation and halt (berps_bench.c) */
#endif
#ifndef BERPS_HELLO
#define BERPS_HELLO 0 /* 1..4: board bring-up builds (1, 4: no protocol at all; 2, 3: PHY variants) */
#endif

/* ------------------------------------------------------------------ fixed properties */

/* The arrival stamp of a received frame is taken in the Ethernet interrupt (ethernetif.c). */
#ifndef BERPS_RX_ISR_STAMP
#define BERPS_RX_ISR_STAMP 1
#endif

/* This firmware implements one protocol variant. A build that asks for another one through
   the knobs below stops here instead of silently building this one. */
#ifndef BERPS_GUARD_US
#define BERPS_GUARD_US 0U
#endif
#ifndef BERPS_CYCLE_LEAD_MIXED
#define BERPS_CYCLE_LEAD_MIXED 0
#endif
#ifndef BERPS_SEND_TIMER_PACED
#define BERPS_SEND_TIMER_PACED 1
#endif
#ifndef BERPS_SYNC_APPLY_AT_PASS
#define BERPS_SYNC_APPLY_AT_PASS 1
#endif
#ifndef BERPS_SYNC_TAKES_SLOT
#define BERPS_SYNC_TAKES_SLOT 0
#endif
#if (BERPS_TICK_CENTI_US == 0U) || (BERPS_GUARD_US != 0U)
#error "this firmware sends on the tick lattice without guards: BERPS_TICK_CENTI_US > 0, BERPS_GUARD_US == 0"
#endif
#if (BERPS_CYCLE_LEAD_US == 0U) || (BERPS_CYCLE_LEAD_US >= 2000U) || BERPS_CYCLE_LEAD_MIXED
#error "the cycle job runs on a fixed lead of 1..1999 us on every node"
#endif
#if !BERPS_SEND_TIMER_PACED
#error "removed variant requested: the sender is timer-paced (BERPS_SEND_TIMER_PACED == 1)"
#endif
#if !BERPS_SYNC_APPLY_AT_PASS
#error "removed variant requested: a sync result is applied by the cycle job (BERPS_SYNC_APPLY_AT_PASS == 1)"
#endif
#if BERPS_SYNC_TAKES_SLOT
#error "removed variant requested: a sync burst never takes the slot (BERPS_SYNC_TAKES_SLOT == 0)"
#endif
#if !BERPS_RX_ISR_STAMP
#error "removed variant requested: arrivals are stamped in the interrupt (BERPS_RX_ISR_STAMP == 1)"
#endif

/* ------------------------------------------------------------------ the members' time servers */

/* Whom a node asks for the time, in this order:
     1. a node that claims to be the time server; among several the lowest in the election order;
     2. the lowest member that serves time without the claim (the fallback), while that member
        declares that its clock does not follow the given time server;
     3. the given time server (BERPS_IP_SYNC_HOST), while it answers;
     4. the fallback;
   and nobody, if the first that applies is the node itself: its own timer is then the clock.
   A board that is not in the node list (priority 255) claims: it has nothing to send and is
   there to serve time. The BERPS_TIME_SERVER_COUNT lowest members serve as the fallback. */
#define BERPS_TIME_SERVER_COUNT 2U       /* members that serve time as the fallback */
#define BERPS_TIME_SERVER_HOLD_EPOCHS 2U /* a server not heard for this long is forgotten */

/* The time-server status a node declares in its announces: where its server's clock comes
   from, whether it claims to be the time server, and whether it takes part in a change of
   the fleet's time. */
#define BERPS_TIME_SERVER_NONE 0U     /* does not serve time */
#define BERPS_TIME_SERVER_GIVEN 1U    /* serves; its clock follows the given time server */
#define BERPS_TIME_SERVER_MEMBER 2U   /* serves; its clock follows another member's time server */
#define BERPS_TIME_SERVER_OWN 3U      /* serves on its own clock */
#define BERPS_TIME_SERVER_SOURCE 0x03U /* mask of the four values above */
#define BERPS_TIME_SERVER_CLAIM 0x04U /* added to them: the node claims to be the time server */
/* Added to them, also by a node that does not serve: the node holds the step of a change of
   the fleet's time. The node that leads the time sets it first; the step is added by all
   nodes at the first epoch boundary after an epoch in which every member announced with it. */
#define BERPS_TIME_SERVER_CHANGE 0x08U

/* ------------------------------------------------------------------ network identity */

#define STM32_UID_BASE_ADDRESS 0x1FF0F420U

#define BERPS_IP_0 10
#define BERPS_IP_1 100
#define BERPS_IP_2 1
#define BERPS_IP_SERVER_HOST 100 /* the data sink */
#ifndef BERPS_IP_SYNC_HOST
#define BERPS_IP_SYNC_HOST BERPS_IP_SERVER_HOST /* the time server */
#endif

#define BERPS_STR2(x) #x
#define BERPS_STR(x) BERPS_STR2(x)
#define BERPS_SUBNET_STR BERPS_STR(BERPS_IP_0) "." BERPS_STR(BERPS_IP_1) "." BERPS_STR(BERPS_IP_2)
#define BERPS_SERVER_IP BERPS_SUBNET_STR "." BERPS_STR(BERPS_IP_SERVER_HOST)
#define BERPS_SYNC_SERVER_IP BERPS_SUBNET_STR "." BERPS_STR(BERPS_IP_SYNC_HOST)
#define BERPS_BCAST_IP BERPS_SUBNET_STR ".255"

/* ------------------------------------------------------------------ types */

/** The announce: a node's contract for the next epoch, broadcast three times per epoch. */
typedef struct __attribute__((packed))
{
   uint32_t magic;
   uint8_t version;
   uint8_t node_id[BERPS_UID_LEN];
   uint8_t priority; /* 0 = highest */

   uint16_t width_ticks; /* slot width asked for; 0 = nothing to send */
   uint8_t time_server;  /* BERPS_TIME_SERVER_*: the sender's state now, not part of the contract */
   uint8_t reserved;     /* 0 */

   uint64_t epoch_number;     /* epoch the packet was sent in */
   uint64_t valid_from_epoch; /* first epoch the contract applies to */

   uint16_t period_cycles; /* send every N cycles (0 reads as 1) */
   uint16_t tick_centi_us; /* sender's tick pitch; receivers require their own */
} berps_announce_packet_t;

_Static_assert(sizeof(berps_announce_packet_t) == 42U, "the announce has 42 bytes");
_Static_assert(BERPS_CYCLE_TICKS <= 0xFFFFU, "a slot width must fit the announce's 16 bits");

/** One node as the scheduler sees it. */
typedef struct
{
   uint8_t uid[BERPS_UID_LEN];
   uint8_t priority;
   uint32_t width_ticks;
   uint16_t period_cycles;
} berps_node_snapshot_t;

/** Every grid index of one instant (berps_grid_at). */
typedef struct
{
   uint64_t cycle;             /* t / CYCLE_US */
   uint64_t cycle_start_us;
   uint64_t epoch;             /* epoch of the CYCLE START: the scheduling epoch, the only one
                                  compared between nodes */
   uint64_t wall_epoch;        /* t / EPOCH_US: times the announces, nothing else */
   uint64_t subepoch;          /* absolute; exactly SUBEPOCH_COUNT per wall epoch */
   uint64_t subepoch_start_us;
   uint64_t subepoch_end_us;   /* the last sub-epoch of an epoch takes the division remainder */
} berps_grid_t;

void berps_get_uid(uint8_t uid[BERPS_UID_LEN]);
uint32_t berps_uid_key(void);
void berps_get_ip(uint8_t ip[4]);
uint8_t berps_get_priority(void);
bool berps_election_is_lower(uint8_t priority_a, const uint8_t uid_a[BERPS_UID_LEN],
                             uint8_t priority_b, const uint8_t uid_b[BERPS_UID_LEN]);
berps_grid_t berps_grid_at(uint64_t t_us);

#endif

/**
 * @file berps_epoch_plane.c
 * @brief BERPS epoch plane module.
 *
 * This module is responsible for broadcasting the local node state
 * to other nodes in the network using UDP broadcast.
 *
 * Responsibilities:
 *  - maintain a runtime history for duration estimation
 *  - compute a conservative execution duration (duration + buffer)
 *  - periodically send announce packets via UDP broadcast (each slot)
 *  - provide a snapshot of the local node for scheduling
 *  - admit clock-sync bursts in this node's announce slot (rank rotation at steady state)
 *
 * Announce packet contents:
 *  - unique node identifier (UID)
 *  - node priority
 *  - estimated execution duration
 *  - valid-from epoch
 *  - epoch number
 *
 * Design notes:
 *  - uses a fixed-size circular buffer for runtime history
 *  - estimation is based on worst-case (max) execution time
 *  - broadcast is used for simple peer discovery (no central node)
 *  - local node is not stored in membership, but injected into
 *    scheduling via berps_epoch_plane_get_local_node()
 *  - a node with nothing to send announces width zero (2026-09-24): it keeps
 *    its membership and its announce slot, holds no data slot, and declares
 *    its demand (berps_epoch_plane_store_demand) to get one back
 */
#include "berps_epoch_plane.h"
#include "berps_protocol.h"
#include "berps_membership.h"
#include "berps_task.h"
#include "main.h" /* HAL timer macros for the TIM2-CC wake */
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <stdbool.h>
#include <string.h>
#include "udp_sync.h"
#include "cmsis_os.h"

#define BERPS_DURATION_HISTORY_LEN 5U
/* One full-size frame plus dispatch slack. Sized against BERPS_PKT_WIRE_US,
   which lives in the application (123 us at -Os, 190 at -O0), so this leaves
   77 us of slack in one build and 10 in the other. A link or MTU that pushes
   the per-packet cost past 200 us makes the floor sub-packet: a floored node
   would then announce a contract that does not cover a single frame and would
   depend on BERPS_GRAZE_CAP_US to send at all. Out of reach of a static assert
   across translation units, hence the note. */
#define BERPS_MIN_WINDOW_US 200U
#define BERPS_INITIAL_WINDOW_US BERPS_MIN_WINDOW_US

#define BERPS_DECAY_UNIT_EPOCH 0
#define BERPS_DECAY_UNIT_CYCLE 1
#define BERPS_DENIAL_DECAY_UNIT BERPS_DECAY_UNIT_EPOCH /* step per denied epoch (slow) vs per denied cycle (fast) */
#define BERPS_DENIAL_DECAY_PCT 50U                     /* estimate fraction retained per step (50 = halve, 75 = gentler) */

/* The estimate only ever comes back down through berps_epoch_plane_decay_estimate().
   Both constants above are invitations to tune ("50 = halve, 75 = gentler"), and
   either one can turn that descent off without any runtime symptom until a node is
   denied and never recovers. */
_Static_assert(BERPS_DENIAL_DECAY_PCT < 100U,
               "BERPS_DENIAL_DECAY_PCT >= 100 makes the denial decay a no-op or a "
               "growth step: a denied node never shrinks and stays denied forever");
_Static_assert(BERPS_INITIAL_WINDOW_US <= BERPS_MAX_SLOT_US,
               "the decay floor exceeds the largest schedulable slot: a denied node "
               "would decay to a width that still cannot fit and never recover");
/* The only way back from a contract of width zero is a declaration clamped to the
   graze cap above zero (berps_epoch_plane_store_demand). A cap below one tick would
   clamp every declaration to zero and leave an idle node idle for good. */
_Static_assert(BERPS_GRAZE_CAP_DUR >= 1U,
               "BERPS_GRAZE_CAP_US below one tick: a node at width zero could never "
               "declare its way back in");

extern TIM_HandleTypeDef htim2;

#define BERPS_EPOCH_WAKE_SIGNAL (1U << 0)
/* One published contract and the epoch it becomes valid in.
 *
 * Deliberately the same shape and the same activation rule as a remote node's
 * entry in the membership table: an announce made in epoch e carries
 * valid_from = e + 1, and every peer adopts it at the boundary into e + 1. The
 * local node used to be the one entry that did not work that way -- it rotated
 * at its own announce, which fires in its UID rank slot, so for part of every
 * epoch it scheduled itself with a contract the fleet had already retired.
 *
 * Seeded from the macro, never from g_initial_window_us: these hold what the
 * FLEET applies to this node, which during the join epoch is nothing at all.
 * The bootstrap hint reaches the contract through
 * berps_epoch_plane_get_estimated_duration(), which is where the first
 * announce reads it. */
typedef struct
{
    uint32_t duration_ticks; /* tick length = the pitch; 1.00 us with the grid off */
    uint16_t period_cycles;
    uint8_t priority;
    uint64_t valid_from_epoch;
} berps_contract_t;

static berps_contract_t g_contract_in_effect = {
    BERPS_US_TO_DUR_CEIL(BERPS_INITIAL_WINDOW_US), 1U, 255U, 0U};
static berps_contract_t g_contract_published = {
    BERPS_US_TO_DUR_CEIL(BERPS_INITIAL_WINDOW_US), 1U, 255U, 0U};
/* The generation published one epoch earlier. Kept because a low-rank
   announce can refresh BEFORE berps_task crosses into the epoch where the
   outgoing contract becomes valid; overwriting the only copy would lose that
   generation entirely -- the node would skip from contract E-1 to E+1 while
   its peers apply E. */
static berps_contract_t g_contract_prev = {
    BERPS_US_TO_DUR_CEIL(BERPS_INITIAL_WINDOW_US), 1U, 255U, 0U};

    

static osThreadId g_epoch_task_id = NULL; /* set once at task entry */

static uint32_t g_duration_history_us[BERPS_DURATION_HISTORY_LEN] = {0};
static uint32_t g_duration_index = 0;
static uint32_t g_duration_count = 0;

static volatile bool g_served_since_announce = false; /* a real slot measured since the last epoch announce */
static volatile bool g_denied_since_announce = false; /* due-but-denied at least once since the last announce */
/* The idle path (2026-09-24): the largest demand sample since the last epoch announce
   (0 = none), and how many announces in a row found none. When the history's five
   samples are all zero, the announce publishes that largest sample if there was one
   (the frames came earlier in the epoch than the history reaches back: a node sending
   one frame per epoch asks for one tick, not for the width it used to have), else it
   re-publishes the last width for BERPS_IDLE_HOLD_EPOCHS such announces before it
   publishes zero. The counter starts AT the hold, so a node that never had demand
   announces zero from its first announce. */
static volatile uint32_t g_demand_max_since_announce = 0U;
static uint32_t g_idle_announces = BERPS_IDLE_HOLD_EPOCHS;

static int g_sock = -1;
static struct sockaddr_in g_addr;

static uint32_t g_runtime_last_us = 0; /* most recent measured slot width */
static uint32_t g_overrun_count = 0;   /* slots where used > announced */
static uint32_t g_overrun_max_us = 0;  /* worst overrun in us */

static uint32_t g_buffer_graze_count = 0;  /* sends that used any of the duration buffer */
static uint32_t g_buffer_graze_max_us = 0; /* deepest graze into the buffer, us */

/* Self-membership: a node is a member from the valid_from epoch of its first
   announce after (re)joining, mirroring how peers admit it. Reverts when sync
   is lost: peers will have dropped us after a silent epoch, so we must rejoin
   through the join window, not reclaim a stale rank slot. */
static bool g_self_member = false;
static bool g_self_valid_set = false;
static uint64_t g_self_valid_from = 0;
/* Join discipline: a node that has just established its clock waits for the
   next epoch boundary and announces in all three join windows of that epoch,
   so it is a member from the epoch after (valid_from = epoch + 1, as always).
   Before this rule a node announced in whatever join window came next and
   could become a member 10 ms after establishing, knowing only the peers
   whose windows happened to follow that instant (suite 2026-09-06 s005: four
   private divergent epochs with 6 of 10 peers known; t114's first burst: 0 of
   10). Waiting also makes the join independent of any single copy: three
   copies reach every peer before the membership boundary, so a lost
   last-window copy can no longer split the fleet. */
static uint64_t g_join_epoch = 0; /* first epoch this node announces in */
static bool g_join_epoch_set = false;
static uint32_t g_initial_window_us = BERPS_US_TO_DUR_CEIL(BERPS_INITIAL_WINDOW_US);

static volatile uint8_t g_announce_index = 0;
static volatile uint8_t g_announce_count = 1; /* member count, set at epoch boundaries */

#define BERPS_DEBUG 0
#define BERPS_DEBUG_GLOBAL 1

#if BERPS_DEBUG
#include <stdio.h>
extern UART_HandleTypeDef huart2;

#define DBG_PRINT(fmt, ...)                                       \
    do                                                            \
    {                                                             \
        char buf[128];                                            \
        int len = snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
        if (len > 0)                                              \
        {                                                         \
            HAL_UART_Transmit(&huart2, (uint8_t *)buf, len, 20);  \
        }                                                         \
    } while (0)
#endif

static uint16_t g_period_cycles = 1U; /* 1 = every cycle (single-rate default) */

/**
 * @brief ISR-side half of the epoch wake: one-shot disarm, then signal.
 *
 * Called from HAL_TIM_OC_DelayElapsedCallback on a TIM2 CC1 match. Disables
 * the compare interrupt (one-shot semantics: without this the same CCR value
 * would fire again after the 71.6 min counter wrap) and wakes the epoch task.
 * ISR context: no work beyond the signal.
 */
void berps_epoch_plane_wake_isr(void)
{
    __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC1);
    if (g_epoch_task_id != NULL)
    {
        osSignalSet(g_epoch_task_id, BERPS_EPOCH_WAKE_SIGNAL);
    }
}

/**
 * @brief Arm the TIM2 compare to fire at a corrected-time target.
 *
 * Converts the target to raw time by subtracting the current sync offset;
 * a sync step between arm and fire shifts the wake by that step, bounded by
 * the ladder's 250 us at steady state — accepted against the ms-scale slot
 * tolerance. All timing math is wrap-safe uint32 deltas (the 32-bit 1 MHz
 * counter wraps every ~71.6 min; targets are <= one sub-epoch away).
 *
 * The register sequence runs in a critical section: TIM2's DIER is now
 * shared with the cycle plane (CH2 wake, CH4 probe) and the HAL IT macros
 * are read-modify-write.
 *
 * Guards the set-and-missed race: a compare fires on equality only, so a
 * target the counter passed while we were arming would otherwise wait a
 * full wrap. In that case the arm is rolled back and the caller proceeds
 * immediately.
 *
 * @param target_corrected_us Absolute corrected-time target.
 * @return true if armed (caller should wait), false if the target already
 *         passed (caller proceeds without waiting).
 */
static bool berps_epoch_wake_arm(uint64_t target_corrected_us)
{
    int64_t off = udp_sync_get_offset_us();
    uint32_t raw_target = (uint32_t)((int64_t)target_corrected_us - off);
    bool armed = true;

    taskENTER_CRITICAL();
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_1, raw_target);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC1);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC1);

    if ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) >= 0)
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC1);
        armed = false;
    }
    taskEXIT_CRITICAL();
    return armed;
}

/**
 * @brief Append one sample to the circular duration history.
 *
 * The raw ring write shared by the measured-runtime path and the denial decay.
 * Neither the graze/overrun accounting nor the served flag belongs here.
 */
static void berps_epoch_plane_push_sample(uint32_t sample_us)
{
    /* Two writers reach this ring: the sender task (measured slots) and the
       epoch plane (denial decay), both osPriorityNormal, so tick round-robin
       can interleave them mid-update. The unguarded version could double-
       increment g_duration_count past the array length at count==4 -- a
       window that only exists in the first five samples after boot, but the
       out-of-bounds max-scan it caused was benign purely by memory layout. */
    taskENTER_CRITICAL();
    g_duration_history_us[g_duration_index] = sample_us;
    g_duration_index = (g_duration_index + 1U) % BERPS_DURATION_HISTORY_LEN;
    if (g_duration_count < BERPS_DURATION_HISTORY_LEN)
    {
        g_duration_count++;
    }
    if (sample_us > g_demand_max_since_announce)
    {
        g_demand_max_since_announce = sample_us; /* the idle hold counts from here */
    }
    taskEXIT_CRITICAL();
}
static void berps_epoch_plane_decay_estimate(void)
{
    uint32_t estimate = berps_epoch_plane_get_estimated_duration();
    if (estimate == 0U)
    {
        /* A contract of width zero asks for nothing and is never denied
           (berps_schedule_build); should the call arrive anyway, the floor
           below would hand the node a two-tick slot it did not ask for. */
        return;
    }
    uint32_t decayed = (estimate * BERPS_DENIAL_DECAY_PCT) / 100U;
/* berps_epoch_plane.c:245-248 — the floor is a us knob; convert it into
   contract units (2 ticks on the grid, 200 us otherwise). Unconverted it
   read as 200 TICKS: the first denial GREW a 2-tick contract to 24.6 ms
   and starved the tail permanently (t100). */
    if (decayed < BERPS_US_TO_DUR_CEIL(BERPS_MIN_WINDOW_US))
    {
        decayed = BERPS_US_TO_DUR_CEIL(BERPS_MIN_WINDOW_US);
    }
    berps_epoch_plane_push_sample(decayed);
}

void berps_epoch_plane_note_denied(void)
{
    g_denied_since_announce = true;
#if BERPS_DENIAL_DECAY_UNIT == BERPS_DECAY_UNIT_CYCLE
    berps_epoch_plane_decay_estimate(); /* per-cycle: step on each denial */
#endif
}

/**
 * @brief Declare the demand of a node that holds no slot: the idle path, in and out.
 *
 * The measured path (berps_epoch_plane_store_runtime_for) needs a served slot; a node
 * whose contract is zero has none, so it cannot measure its way back in. The application
 * calls this from wherever it learns what it would send while no slot comes. The value
 * goes into the same history as a measurement and is clamped like one, to at most the
 * graze cap above the width in effect: re-entry from zero starts at the cap and climbs by
 * the cap per epoch, exactly as a served slot climbs.
 *
 * Taken only while the node holds no slot for LACK OF DEMAND: the contract in effect or
 * the one published is zero, or nothing has been measured yet and the declaration is zero
 * (a node that boots idle then announces zero from its first announce instead of the
 * bootstrap width; a node that boots with demand keeps the bootstrap, so nothing changes
 * for it). Dropped otherwise, and that is the point: a node that is DENIED has demand and
 * no slot too, and its way back is the denial decay, which a fresh demand sample every
 * hundred milliseconds would outvote in the history for as long as the overload lasts.
 * Dropped as well while a request larger than the width in effect is already published:
 * the history that produced it must not be replaced by a smaller sample (see inside).
 *
 * @param demand_ticks What the node would send now, in contract units (ticks on the grid).
 */
void berps_epoch_plane_store_demand(uint32_t demand_ticks)
{
    uint32_t width = g_contract_in_effect.duration_ticks;
    bool idle = (width == 0U) || (g_contract_published.duration_ticks == 0U);
    bool idle_boot = (g_duration_count == 0U) && (demand_ticks == 0U);

    if (!idle && !idle_boot)
    {
        return;
    }
    if (g_contract_published.duration_ticks > width)
    {
        /* A larger request is already out, published and not yet in effect. The
           history that produced it stays as it is: clamped against the width in
           effect, a declaration would replace it with the cap, and the next
           announce would fall back to the cap, one generation behind the one
           just published (found in review: two contract generations then run as
           independent chains for seconds). The first slot of that generation
           reports its demand instead. */
        return;
    }
    if (demand_ticks > width + BERPS_GRAZE_CAP_DUR)
    {
        demand_ticks = width + BERPS_GRAZE_CAP_DUR; /* the request regulator, as for a served slot */
    }
    berps_epoch_plane_push_sample(demand_ticks);
}

/**
 * @brief Adopt whichever published generation the given epoch has reached.
 *
 * The local counterpart of the peers' epoch-boundary promotion: called once
 * per scheduling epoch from berps_task's boundary block, with the same latch
 * epoch that just promoted every remote contract. Checks the newest
 * generation first, then the one before it -- valid_from values rise by one
 * per epoch, so the pair covers every ordering of the announce refresh and
 * this call, including a refresh that fired before the boundary was crossed.
 * Idempotent and monotone; nothing else may write g_contract_in_effect.
 * Promotes self-membership at the same latch (see inside).
 *
 * @param epoch Scheduling epoch being entered (the membership latch).
 */
void berps_epoch_plane_activate_contract(uint64_t epoch)
{
    /* Self-membership, at the same latch the peers use. Peers promote this
       node's contract at the boundary into its valid_from epoch and schedule
       it from the cycle after; the cycle task calls this function at that
       latch (berps_task.c, the boundary block), before it computes the
       announce rank and before it builds the candidate list, which admits
       self only as a member. Until 2026-09-22 only the epoch task promoted
       the node, at the top of its loop, which a joiner reaches at its next
       join window, ~157 ms after the boundary: four to five cycles in which
       the fleet held a slot for the node and the node sent nothing (churn
       recordings). The epoch task's own promotion stays; it is idempotent. */
    if (!g_self_member && g_self_valid_set && (epoch >= g_self_valid_from))
    {
        g_self_member = true;
    }
    if (epoch >= g_contract_published.valid_from_epoch)
    {
        g_contract_in_effect = g_contract_published;
    }
    else if (epoch >= g_contract_prev.valid_from_epoch)
    {
        g_contract_in_effect = g_contract_prev;
    }
}

/**
 * @brief Priority the fleet is sorting this node by right now.
 * @return Priority in effect; 0 = highest, 255 = unmapped.
 */
uint8_t berps_epoch_plane_get_node_priority_in_effect(void)
{
    return g_contract_in_effect.priority;
}

/**
 * @brief Seed the priority before the first announce. Init only.
 *
 * After the first publish the epoch rotation owns the value; seeding both
 * copies here keeps the node from sorting itself differently than its peers do
 * during the join epoch.
 *
 * @param priority Priority to seed; 0 = highest.
 */
void berps_epoch_plane_set_node_priority_in_effect(uint8_t priority)
{
    g_contract_in_effect.priority = priority;
    g_contract_published.priority = priority;
    g_contract_prev.priority = priority;

}

/**
 * @brief Contract width the fleet is reserving for this node right now.
 *
 * The send deadline derives from this, never from the live estimate, so a node
 * cannot authorize itself past the slot its neighbours laid out.
 *
 * @return Width in contract units, valid_from lag included.
 */
uint32_t berps_epoch_plane_get_duration_in_effect(void)
{
    return g_contract_in_effect.duration_ticks;
}

/**
 * @brief Period the fleet is scheduling this node on right now.
 * @return Period in cycles (>= 1), valid_from lag included.
 */
uint16_t berps_epoch_plane_get_period_cycles_in_effect(void)
{
    return g_contract_in_effect.period_cycles;
}

/**
 * @brief Width most recently published; what peers apply from the next epoch.
 *
 * Reported as est on the :3192 status, so a query shows the in-flight value
 * against what berps_epoch_plane_get_duration_in_effect() reports as applied.
 *
 * @return Announced width in microseconds.
 */
uint32_t berps_epoch_plane_get_duration_announced(void)
{
    return g_contract_published.duration_ticks;
}


/**
 * @brief Set the bootstrap slot width announced before the first send.
 *
 * Oversizing is cheap (one real send corrects it within an epoch), so the value
 * is clamped only at both ends of what is schedulable: above BERPS_MAX_SLOT_US a
 * contract admission would skip permanently, below BERPS_MIN_WINDOW_US it is
 * narrower than the floor the decay would restore anyway.
 *
 * @param window_us Expected first-send duration in microseconds.
 * @return Value actually set, after clamping.
 */
uint32_t berps_epoch_plane_set_initial_window_us(uint32_t window_us)
{
    if (window_us > BERPS_MAX_SLOT_US)
    {
        window_us = BERPS_MAX_SLOT_US;
    }
    if (window_us < BERPS_MIN_WINDOW_US)
    {
        window_us = BERPS_MIN_WINDOW_US;
    }
    g_initial_window_us = BERPS_US_TO_DUR_CEIL(window_us);
    return g_initial_window_us;
}
/**
 * @brief Is this node currently a member of the announce grid?
 * @return true from the node's own valid_from epoch until sync is lost.
 */
bool berps_epoch_plane_is_member(void)
{
    return g_self_member;
}

/**
 * @brief Drop membership so it rebuilds on a newly-stepped clock.
 *
 * Called when a sync leap (offset step > one epoch) discontinuously changes
 * the epoch number, which invalidates the valid_from lead latched on the old
 * timeline. Clearing these two flags makes the epoch-plane task re-latch
 * valid_from and rejoin through the normal one-epoch path on the new clock.
 */
void berps_epoch_plane_reset_membership(void)
{
    g_self_member = false;
    g_self_valid_set = false;
}

/**
 * @brief Set the local node's transmission period in cycles.
 *
 * The contract semantic is "at least this rate": the application converts its
 * desired rate to cycles with floor(period_us / BERPS_CYCLE_US). A value of 0
 * is clamped to 1. Like a priority change, the new period is published with
 * the next epoch's contract and takes effect at that epoch boundary.
 *
 * @param period_cycles Send every N cycles; 1 = every cycle.
 */
uint16_t berps_epoch_plane_set_period_cycles(uint16_t period_cycles)
{
    if (period_cycles == 0U)
    {
        period_cycles = 1U;
    }
    g_period_cycles = period_cycles;
    return g_period_cycles;
}


/**
 * @brief Get the local node's configured transmission period in cycles.
 *
 * @return Period in cycles (>= 1).
 */
uint16_t berps_epoch_plane_get_period_cycles(void)
{
    return g_period_cycles;
}

void berps_epoch_plane_set_slot(uint8_t index, uint8_t count)
{
    g_announce_index = index;
    g_announce_count = count;
}

/**
 * @brief Announce target inside a sub-epoch, member and joiner alike.
 *
 * Members divide the sub-epoch's leading portion into UID-ranked slots of
 * (nominal SUBEPOCH_US - JOIN_WINDOW_US) / members each; non-members announce
 * UID-jittered inside the trailing join window (2 ms tail headroom keeps a
 * late dispatch in-window). The join window anchors on subepoch_end_us, not
 * on start + nominal length: in the last sub-epoch of an epoch, which
 * absorbs the division remainder, only the end names where the window lies.
 * Member geometry stays nominal in every sub-epoch, so the remainder widens
 * the gap ahead of the join window instead of moving any rank slot.
 *
 * @param grid    Grid of the sub-epoch the target lies in.
 * @param member  true for a rank-slot target, false for the join window.
 * @param rank    This node's announce rank (member only).
 * @param members Member count, >= 1 when member is true.
 * @return Absolute corrected-time target in microseconds.
 */
static uint64_t berps_announce_target(const berps_grid_t *grid, bool member,
                                      uint8_t rank, uint8_t members)
{
    if (member)
    {
        uint32_t slot_w =
            ((uint32_t)BERPS_SUBEPOCH_US - BERPS_JOIN_WINDOW_US) / members;
        return grid->subepoch_start_us + (uint64_t)rank * (uint64_t)slot_w;
    }
    return grid->subepoch_end_us - (uint64_t)BERPS_JOIN_WINDOW_US +
           (uint64_t)(berps_uid_key() % (BERPS_JOIN_WINDOW_US - 2000U));
}


/* BERPS_SYNC_AFTER_SLOT: start a due sync burst right behind the node's own
   data slot instead of wherever the epoch grid puts it.

   A burst and the node's own slot share one TX ring and, until the send loop
   stops polling, one CPU. Since 2026-09-21 a burst in flight no longer takes
   the slot (BERPS_SYNC_TAKES_SLOT 0): the slot is sent, and the burst defends
   itself by picking the round trip with the smallest delay. Before that the
   slot-start handler gave the whole slot up, and the incommensurate epoch and
   cycle grids put a burst on a slot start about one time in seven (t188: 1,198
   of 8,662 bursts). Either way the clean place for a burst is the gap behind
   the own slot, so that is where it goes:

   - Only once a schedule is established (this node is a member and holds a
     slot). Before that there is nothing to get out of the way of, and the clock
     is wanted as soon as possible: acquisition is never held.
   - Not in holdover and not on a self-set clock: there the server is not
     answering, a burst is 50 ms timeouts, and no gap would hold it anyway.
   - The burst starts the moment the sender has handed over its last frame
     (berps_epoch_plane_slot_done(), called by the sender). A node whose slot
     fills nearly the whole cycle leaves only a millisecond or two before its
     next slot; starting at once puts the first round trips into that gap, and
     the ones that straddle the next slot are simply not the minimum.
   - A cycle without a slot (not due, denied, no load) sends no such signal:
     the wait then ends by the clock at the slot's deadline.
   Default off, so every capture recorded without it stays valid. */
#ifndef BERPS_SYNC_AFTER_SLOT
#define BERPS_SYNC_AFTER_SLOT 0
#endif

#if BERPS_SYNC_AFTER_SLOT
#define BERPS_SYNC_BURST_BUDGET_US 20000U /* longest clean burst seen: 19 ms (t188 sdur max) */
#define BERPS_EPOCH_SLOT_DONE_SIGNAL (1U << 1)

static volatile bool g_sync_hold_waiting = false; /* the epoch task is parked in the hold */

/**
 * @brief Sender -> epoch plane: the last frame of this cycle's slot has been handed over.
 *
 * Releases a sync burst that is being held behind the slot. Signals only while
 * the hold is actually waiting: the epoch task's other waits return on any
 * notification, so a signal sent at any other time would cost its next CH1
 * wake its precision. The sender runs above the epoch task, so the flag cannot
 * change between the test and the signal.
 */
void berps_epoch_plane_slot_done(void)
{
    if (g_sync_hold_waiting && (g_epoch_task_id != NULL))
    {
        osSignalSet(g_epoch_task_id, BERPS_EPOCH_SLOT_DONE_SIGNAL);
    }
}

/**
 * @brief Hold a due sync burst until this node's own data slot is over.
 *
 * Finds the node's next slot on the corrected-time cycle grid (cycle start
 * plus this node's offset) that has not yet closed. If that slot opens later
 * than a whole burst could take, returns at once and the burst keeps its
 * original timing. Otherwise waits for the sender's slot-done signal, or, in a
 * cycle that carries no slot, for the slot's deadline by the clock. Every cycle
 * is treated as carrying a slot: for a node that is not due this cycle the hold
 * is at most one cycle and costs nothing but that delay.
 *
 * @return true if the burst was held (the caller's announce has long left the
 *         wire by then), false if it may go at once.
 */
static bool berps_sync_wait_past_own_slot(void)
{
    uint64_t now = udp_sync_get_corrected_time_us();
    uint32_t width =
        BERPS_DUR_TO_US(berps_epoch_plane_get_duration_in_effect());
    uint64_t start =
        (now / (uint64_t)BERPS_CYCLE_US) * (uint64_t)BERPS_CYCLE_US +
        (uint64_t)berps_get_slot_start_us();
    uint64_t release = start + (uint64_t)width;

    if (release <= now)
    {
        /* this cycle's slot is already behind us: look at the next one */
        start += BERPS_CYCLE_US;
        release += BERPS_CYCLE_US;
    }
    if (start > now + BERPS_SYNC_BURST_BUDGET_US)
    {
        return false; /* the burst finishes before the slot opens */
    }

    osSignalWait(BERPS_EPOCH_SLOT_DONE_SIGNAL, 0); /* drop a stale one */
    g_sync_hold_waiting = true;
    for (now = udp_sync_get_corrected_time_us(); now < release;
         now = udp_sync_get_corrected_time_us())
    {
        osEvent ev = osSignalWait(BERPS_EPOCH_SLOT_DONE_SIGNAL,
                                  (uint32_t)((release - now) / 1000U) + 1U);
        if ((ev.status == osEventSignal) &&
            ((ev.value.signals & (int32_t)BERPS_EPOCH_SLOT_DONE_SIGNAL) != 0))
        {
            break; /* the sender is through: go now */
        }
    }
    g_sync_hold_waiting = false;
    osSignalWait(BERPS_EPOCH_SLOT_DONE_SIGNAL, 0); /* and one that raced the deadline */
    return true;
}
#else
/**
 * @brief Sender -> epoch plane: slot done. Nothing to release without BERPS_SYNC_AFTER_SLOT.
 */
void berps_epoch_plane_slot_done(void)
{
}
#endif

/**
 * @brief Epoch-plane task: contract announcements and sync admission.
 *
 * Owns the epoch plane. Once per sub-epoch, in this node's UID-ranked slot:
 * broadcast the contract (liveness signal, never gated), then fire a clock
 * sync if one is due and admitted (rank slot always; at steady state only in
 * subepochs where subepoch % N == rank). Clock-timed via the corrected
 * clock; fully decoupled from the cycle-plane data schedule.
 */
void berps_epoch_plane_task(void const *arg)
{
    (void)arg;
    g_epoch_task_id = osThreadGetId();
    // berps_epoch_plane_set_node_priority_tmp(berps_get_priority());
    berps_epoch_plane_set_node_priority_in_effect(berps_get_priority());
    for (;;)
    {
        // do nothing untill setup is done. clock is decided
        if (!udp_sync_clock_established())
        {
            /* peers drop us after one silent epoch; mirror that locally:
               on return we rejoin through the join window */
            g_self_member = false;
            g_self_valid_set = false;
            g_join_epoch_set = false; /* re-establishing: rejoin from a fresh boundary */
            osDelay(20);
            continue;
        }

        uint8_t members = g_announce_count; /* member count (atomic byte reads) */
        uint8_t rank = g_announce_index;
        uint64_t now = udp_sync_get_corrected_time_us();
        berps_grid_t grid = berps_grid_at(now);
        if (!g_join_epoch_set)
        {
            g_join_epoch = grid.epoch + 1U; /* announce from the next boundary on */
            g_join_epoch_set = true;
        }

        /* promote self at the valid_from epoch our first announce carried --
           gated on the scheduling epoch, the same grid peers admit us on */
        if (!g_self_member && g_self_valid_set &&
            grid.epoch >= g_self_valid_from)
        {
            g_self_member = true;
        }

        bool is_member = (g_self_member && members > 0U);
        uint64_t target = berps_announce_target(&grid, is_member, rank, members);
        if (target <= now)
        {
            /* slot already passed: same slot in the NEXT sub-epoch. Re-derive
               the grid there rather than adding the nominal length -- the last
               sub-epoch of an epoch is longer by the division remainder, and
               only the grid knows by how much. */
            grid = berps_grid_at(grid.subepoch_end_us);
            target = berps_announce_target(&grid, is_member, rank, members);
        }
        /* Join discipline (see g_join_epoch): until the first announce has
           gone out, no target before the first join window of g_join_epoch.
           Compared on the wall clock: every window of the establishment
           epoch ends before that boundary, and the first window after it
           lies 156 ms in, safely inside the new scheduling epoch whatever
           the straddling cycle does -- so valid_from comes out epoch + 2 on
           every peer. Members and nodes already announcing are unaffected. */
        if (!g_self_valid_set)
        {
            uint64_t join_t = g_join_epoch * (uint64_t)BERPS_EPOCH_US;
            if (target < join_t)
            {
                grid = berps_grid_at(join_t);
                target = berps_announce_target(&grid, is_member, rank, members);
            }
        }
        /* drain a stale wake signal (ISR fired after a timeout wait ended)
           so it cannot truncate the wait we are about to start */
        osSignalWait(BERPS_EPOCH_WAKE_SIGNAL, 0);

        if (berps_epoch_wake_arm(target))
        {
            /* timeout = lost-interrupt fallback: degrades to the old
               tick-timed behavior instead of hanging the plane */
            uint32_t wait_ms = (uint32_t)((target - now) / 1000U) + 2U;
            osSignalWait(BERPS_EPOCH_WAKE_SIGNAL, wait_ms);
        }

        /* verify: spurious/early wakes re-wait until the target is real */
        while (udp_sync_get_corrected_time_us() < target)
        {
            osSignalWait(BERPS_EPOCH_WAKE_SIGNAL, 1);
        }

        /* fresh sample: the wait above can run up to one sub-epoch, and
           this task's own subepoch value must reflect the instant it
           actually woke at, not the one it decided to wait FROM */
        grid = berps_grid_at(udp_sync_get_corrected_time_us());

        berps_epoch_plane_announce(&grid); /* liveness first: never gated */

        /* Epoch-plane sync admission, members only: burst inside our rank
           slot; at steady state additionally only in subepochs where
           subepoch % members == our rank — a clean rotation, identical on
           every node. Non-members defer bursts: the join window cannot hold
           one, and a joiner's clock is freshly acquired anyway. */
        if (is_member && /* the loop-top value: promoted meanwhile by the cycle task,
                            this wake still announced in the join window, which
                            cannot hold a burst */
            !udp_sync_is_busy() && udp_sync_is_due() &&
            (udp_sync_is_steady() && members > 0U
                 ? (grid.subepoch % (uint64_t)members ==
                    (uint64_t)rank)
                 : true))

        {
            bool held = false;
#if BERPS_SYNC_AFTER_SLOT
            /* Schedule established (we are a member, checked above, and hold a
               slot), a server that answers, and a clock that came from it:
               put the burst behind our own slot. Acquisition is not held. */
            if (udp_sync_is_synced() &&
                (berps_epoch_plane_get_duration_in_effect() > 0U) &&
                !udp_sync_in_holdover() && !udp_sync_clock_self_set())
            {
                held = berps_sync_wait_past_own_slot();
            }
#endif
            if (!held)
            {
                osDelay(1); /* guard: let our announce clear the wire */
            }
            udp_sync_request();
        }
    }
}

/**
 * @brief Populate a snapshot of the local node state.
 *
 * Fills a berps_node_snapshot_t structure with the current node's
 * identity and scheduling-relevant parameters. This is used by the
 * scheduler to treat the local node the same as remote nodes.
 *
 * The function:
 *  - reads the hardware UID
 *  - sets the configured node priority
 *
 * @param[out] node Pointer to snapshot structure to fill.
 */
void berps_epoch_plane_get_local_node(berps_node_snapshot_t *node)
{
    memset(node, 0, sizeof(*node));

    berps_get_uid(node->uid);

    node->priority = berps_epoch_plane_get_node_priority_in_effect();
    node->estimated_duration_ticks = berps_epoch_plane_get_duration_in_effect();
    node->period_cycles = berps_epoch_plane_get_period_cycles_in_effect();

}

/**
 * @brief Most recently measured slot runtime (what 'used' reports).
 * @return Last stored duration in microseconds, 0 before the first slot.
 */
uint32_t berps_epoch_plane_get_runtime_last_us(void)
{
    return BERPS_DUR_TO_US(g_runtime_last_us);
}

/**
 * @brief Store the demanded duration for estimation; track demand pressure.
 *
 * The caller passes the demanded duration: measured elapsed time plus the
 * wire cost of whatever it had to shed when the window closed. Zero is a
 * value: a slot in which nothing was offered (2026-09-24). Exceeding
 * the width in effect therefore means unmet demand, not a physical
 * overrun -- transmission is bounded by the deny point regardless. The
 * sample pushed to the history is clamped to width + BERPS_GRAZE_CAP_US,
 * so the announced contract can grow by at most the cap per epoch: the
 * cap regulates the request, never the transmission. Shrinking is
 * unchanged (history aging, denial decay). The first sample is exempt
 * from the counters: an empty history announces only the buffer, which
 * is not a real contract yet.
 *
 * @param duration_ticks Demanded duration in ticks (tick length = the
 *                       pitch; 1.00 us ticks with the grid off).
 */
void berps_epoch_plane_store_runtime(uint32_t duration_ticks)
{
    berps_epoch_plane_store_runtime_for(duration_ticks,
                                        berps_epoch_plane_get_duration_in_effect());
}

/**
 * @brief Store the demanded duration of a slot that was served under a given width.
 *
 * Same as berps_epoch_plane_store_runtime(), but the caller names the width the slot was
 * opened with instead of having the contract in effect read here. The two differ when the
 * next contract has been activated while the slot was still being sent, which the fixed-lead
 * cycle job does for slots at the end of a cycle; the regulator below has to measure the
 * demand against the width it was served under.
 *
 * @param duration_ticks Demanded duration in contract units.
 * @param width          Width the slot was served under, in contract units.
 */
void berps_epoch_plane_store_runtime_for(uint32_t duration_ticks, uint32_t width)
{
    g_runtime_last_us = duration_ticks;
    g_served_since_announce = true; /* a real slot landed: no denial decay this epoch */

// #if BERPS_DEBUG_GLOBAL
    if (g_duration_count > 0U)
    {
        /* zone 1, above width: demand outgrew the contract this epoch --
           expected while the contract catches up */
        if (duration_ticks > width)
        {
            g_buffer_graze_count++;
            uint32_t graze = duration_ticks - width;
            if (graze > g_buffer_graze_max_us)
            {
                g_buffer_graze_max_us = graze;
            }
        }

        /* zone 2, past width + cap: more demand than one epoch may
           request -- the growth below is rate-limited by the clamp */
        if (duration_ticks > width + BERPS_GRAZE_CAP_DUR)
        {
            g_overrun_count++;
            uint32_t over = duration_ticks - (width + BERPS_GRAZE_CAP_DUR);
            if (over > g_overrun_max_us)
            {
                g_overrun_max_us = over;
            }
        }
    }
// #endif

    /* the request regulator: one epoch may ask for at most cap more
       than the contract in effect */
    uint32_t sample = duration_ticks;
    if (sample > width + BERPS_GRAZE_CAP_DUR)
    {
        sample = width + BERPS_GRAZE_CAP_DUR;
    }
    berps_epoch_plane_push_sample(sample);
}

// #if BERPS_DEBUG_GLOBAL
/**
 * @brief Number of slots whose measured runtime exceeded the announced width.
 * @return Monotonic count since boot.
 */
uint32_t berps_epoch_plane_get_overrun_count(void)
{
    return g_overrun_count;
}

/**
 * @brief Worst observed overrun beyond the announced width.
 *
 * Against BERPS_GUARD_US this classifies severity: below the guard every
 * overrun was absorbed; at or above it the node may have reached into its
 * neighbour's slot.
 *
 * @return Maximum excess in microseconds, 0 if none.
 */
uint32_t berps_epoch_plane_get_overrun_max_us(void)
{
    return BERPS_DUR_TO_US(g_overrun_max_us);
}

/**
 * @brief Sends that grazed into the guard (zone 1 or deeper).
 *
 * A graze is a measured runtime above the width in effect, i.e. the
 * send ran past its scheduled slot into the guard. Expected while the
 * contract catches up with growth. Monotonic since boot.
 */
uint32_t berps_epoch_plane_get_buffer_graze_count(void)
{
    return g_buffer_graze_count;
}

/**
 * @brief Deepest graze into the guard, in microseconds.
 *
 * Values up to BERPS_GRAZE_CAP_US stayed inside the graze allowance;
 * anything larger entered the skew reserve and also registered as a
 * zone-2 alarm (ovr/ovrmax).
 */
uint32_t berps_epoch_plane_get_buffer_graze_max_us(void)
{
    return BERPS_DUR_TO_US(g_buffer_graze_max_us);
}
// #endif

/**
 * @brief Announced slot width: the bare history maximum.
 *
 * Before the first measurement the width is the bootstrap value: one full-size
 * UDP frame plus stack time, or whatever an application set through
 * berps_epoch_plane_set_initial_window_us() at init.
 *
 * @return Announced duration in contract units. Zero when every sample in the
 *         history is zero: the node has had nothing to send for the last
 *         BERPS_DURATION_HISTORY_LEN slots (or declared so before its first),
 *         and the announce turns that into a contract of width zero after the
 *         idle hold.
 */
uint32_t berps_epoch_plane_get_estimated_duration(void)
{
    if (g_duration_count == 0U)
    {
        return g_initial_window_us;
    }

    uint32_t max_dur = 0;

    for (uint32_t i = 0; i < g_duration_count; i++)
    {
        if (g_duration_history_us[i] > max_dur)
        {
            max_dur = g_duration_history_us[i];
        }
    }
    /* Cap at the largest schedulable slot. A wider contract can never fit a
       cycle, so admission would skip it -- and a skipped node stops sending,
       which freezes its estimate above the cycle for good (the runaway seen
       under the loaded ramp). Clamping keeps even the highest-priority node
       schedulable: it owns the cycle under overload, graceful degradation's
       extreme, instead of dropping out and desyncing membership. */
    if (max_dur > BERPS_MAX_SLOT_DUR)
    {
        max_dur = BERPS_MAX_SLOT_DUR;
    }
    /* history entries are already contract units (whole ticks on the grid):
       the old us->tick->us quantizer is gone, and the double-ceil bug class
       died with it */
    return max_dur;
}

/**
 * @brief Initialize BERPS announce socket.
 *
 * Creates a UDP socket configured for broadcast transmission and
 * prepares the destination address for BERPS announce packets.
 *
 * The function is idempotent and will not recreate the socket if it
 * is already initialized.
 */
void berps_epoch_plane_init(void)
{
    if (g_sock >= 0)
    {
#if BERPS_DEBUG
        DBG_PRINT("announce: already initialized\n");
#endif
        return;
    }

    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0)
    {
#if BERPS_DEBUG
        DBG_PRINT("announce: socket failed\n");
#endif
        return;
    }
#if BERPS_DEBUG
    DBG_PRINT("announce: socket created\n");
#endif
    int broadcast = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_BROADCAST,
               &broadcast, sizeof(broadcast));

    memset(&g_addr, 0, sizeof(g_addr));
    g_addr.sin_family = AF_INET;
    g_addr.sin_port = htons(BERPS_ANNOUNCE_PORT);
    g_addr.sin_addr.s_addr = inet_addr(BERPS_BCAST_IP);
}

/**
 * @brief Send the current BERPS announce packet.
 *
 * Builds and broadcasts a BERPS announce packet containing:
 *  - node identity (UID)
 *  - node priority
 *  - estimated execution duration
 *  - transmission period in cycles (the rate contract)
 *  - current epoch number and valid-from epoch
 *
 * Static node information is initialized once. The contract is snapshotted
 * once per epoch so all sub-epoch copies are identical; only the epoch number
 * is refreshed on every send (per-send freshness cross-check).
 */
void berps_epoch_plane_announce(const berps_grid_t *g)
{
    static berps_announce_packet_t p_announce;
    static bool initialized = false;
    static uint64_t last_announced_epoch = UINT64_MAX;

    if (g_sock < 0)
    {
        return;
    }

    if (!initialized)
    {
        memset(&p_announce, 0, sizeof(p_announce));
        p_announce.magic = BERPS_PACKET_MAGIC;
        p_announce.version = BERPS_PACKET_VERSION;
        berps_get_uid(p_announce.node_id);
        initialized = true;
    }
    /* Snapshot the contract once per SCHEDULING epoch -- the same grid.epoch
       the receiver's buffer reset (advance_cycle -> epoch_update) runs on.
       Gating this on wall_epoch instead (the previous version) let a low-rank
       sub-epoch-0 announce refresh the contract -- wall_epoch had already
       ticked -- while grid.epoch, and therefore the epoch_number stamped
       below, was still the OLD value: the owning cycle of the wall boundary
       hasn't rolled over yet (up to one cycle-width's delay, e.g. 28,000 us
       of a 33,000 us cycle at the boundary this was found on). The packet
       that left the wire carried the NEW contract under the OLD label. Any
       receiver still in that old epoch accepted it (TOL=0 matches), and if
       it had already lost two of that peer's three genuine old-epoch copies,
       this one landed as a tie-break and won on recency -- promoting next
       epoch's contract, mislabeled, for one epoch. Matches every corruption
       event measured this week: single receiver, one epoch, self-heals at
       the next flush, invisible on the wire.

       Cost of the fix: a low rank whose sub-epoch-0 send falls in that same
       lag window refreshes one send-slot late, publishing an extra
       redundant copy of the OLD value and only two genuine copies of the
       new one instead of three -- a real but harmless drop in redundancy.
       A value that can never disagree with its own label is worth more than
       a third copy that can. */
    if (g->epoch != last_announced_epoch)
    {
        last_announced_epoch = g->epoch;
#if BERPS_DENIAL_DECAY_UNIT == BERPS_DECAY_UNIT_EPOCH
        /* denial decay: due-denied and never served since the last announce → step down once */
        if (g_denied_since_announce && !g_served_since_announce)
        {
            berps_epoch_plane_decay_estimate();
        }
#endif
        g_denied_since_announce = false;
        g_served_since_announce = false;

        /* Publish for the NEXT epoch; keep the outgoing generation adoptable.
           Nothing takes effect here -- activation is berps_task's boundary
           block, off the membership latch, so this node and its peers hand
           over at the same cycle whatever this announce's phase.

           Build the next generation COMPLETE, then swap it in under a
           critical section. The field-by-field update this replaces left a
           window between writing the new width and moving valid_from in
           which berps_task -- higher priority, preempting anywhere -- could
           run its boundary activate_contract() against a half-written
           contract: new width, old gate. epoch >= valid_from passed and the
           node adopted next generation's width one epoch early, while the
           fleet applied the old one. The e231-e235 schedule blobs read that
           out directly: nine of nine events were the minority's OWN width,
           one generation off (deltas -28..+54 us, both signs, sub-step),
           healed at the next boundary. The window is a few instructions
           wide, and the announce-slot / boundary-wake alignment sweeps
           deterministically with the breathing offsets -- the 60 s
           phase-locked event pattern three chains could count but not read. */
        berps_contract_t next;
        next.duration_ticks = berps_epoch_plane_get_estimated_duration();
        /* Idle hysteresis (2026-09-24). The history is at zero within five slots
           of the last frame, so at this announce it may hold nothing of an epoch
           that did carry frames; and announcing zero at once would take the slot
           from a node that sends a frame now and then and hand it back one epoch
           later, every time. So a history at zero announces the largest sample
           since the previous announce if there was one (a node sending one frame
           per epoch asks for one tick; a camera that paused mid-epoch, for what it
           sent), and with none the last width is re-announced for
           BERPS_IDLE_HOLD_EPOCHS announces in a row; zero goes out after that.
           Local to this node: what it announces is what every board schedules, so
           the digests cannot part over it. */
        {
            uint32_t seen; /* largest sample since the previous announce, 0 = none */
            taskENTER_CRITICAL();
            seen = g_demand_max_since_announce;
            g_demand_max_since_announce = 0U;
            taskEXIT_CRITICAL();
            if (seen > BERPS_MAX_SLOT_DUR)
            {
                seen = BERPS_MAX_SLOT_DUR; /* the cap the history maximum gets too */
            }
            if (seen > 0U)
            {
                g_idle_announces = 0U;
            }
            else if (g_idle_announces < BERPS_IDLE_HOLD_EPOCHS)
            {
                g_idle_announces++;
            }
            if (next.duration_ticks == 0U)
            {
                if (seen > 0U)
                {
                    next.duration_ticks = seen; /* frames this epoch, before the history's window */
                }
                else if (g_idle_announces < BERPS_IDLE_HOLD_EPOCHS)
                {
                    next.duration_ticks = g_contract_published.duration_ticks; /* keep the slot */
                }
            }
        }
        next.priority = berps_get_priority();
        next.period_cycles = g_period_cycles;
        /* Same grid the receiver compares valid_from against (get_nodes,
           member_rank): the scheduling epoch, not wall_epoch. */
        next.valid_from_epoch = g->epoch + 1U;

        taskENTER_CRITICAL();
        g_contract_prev = g_contract_published;
        g_contract_published = next;
        taskEXIT_CRITICAL();

        p_announce.priority = g_contract_published.priority;
        /* the wire unit IS the contract unit; tick_centi_us names it and
           receivers require equality, so no conversion can disagree */
        p_announce.estimated_duration_ticks = g_contract_published.duration_ticks;
        p_announce.tick_centi_us = (uint16_t)BERPS_TICK_EFF_CENTI_US;
        p_announce.period_cycles = g_contract_published.period_cycles;
        p_announce.valid_from_epoch = g_contract_published.valid_from_epoch;
        /* Constant for the rest of this epoch's sends now -- refresh and
           label move together because they're gated on the same grid. */
        p_announce.epoch_number = g->epoch;

        /* Self-membership latches from the first announce actually SENT --
           the same event peers latch it from (their table insert). Latching
           in the task loop risked promoting on an announce nobody received
           (socket not yet up) and used a pre-sleep timestamp that could
           carry last epoch's number across the boundary. */
        if (!g_self_valid_set)
        {
            /* read together by the cycle task's promotion: no flag before the value */
            taskENTER_CRITICAL();
            g_self_valid_from = g_contract_published.valid_from_epoch;
            g_self_valid_set = true;
            taskEXIT_CRITICAL();
        }
    }

    sendto(g_sock, &p_announce, sizeof(p_announce), 0,
           (struct sockaddr *)&g_addr, sizeof(g_addr));
}

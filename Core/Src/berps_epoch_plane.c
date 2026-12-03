/**
 * @file berps_epoch_plane.c
 * @brief The epoch plane: this node's contract, its membership, its announces, sync admission.
 *
 * A contract is what a node asks the fleet for: a slot width in ticks, a period in cycles
 * and a priority. It is announced three times per epoch (once per sub-epoch) and takes
 * effect on every node at the boundary into the next epoch.
 *
 * OWN MEMBERSHIP, the state machine of this file:
 *
 *   state    event                                      next
 *   NONE     the clock is established                   WAITING  (join epoch = the next epoch)
 *   WAITING  announces carry the change flag, or the    WAITING  (join epoch = the next epoch)
 *            clock is not the fleet's
 *   WAITING  the first announce is built                JOINING  (valid_from = its epoch + 1)
 *   JOINING  an epoch >= valid_from begins              MEMBER
 *   JOINING  the clock leaps (more than a sub-epoch)    WAITING  (the join epoch is kept,
 *   MEMBER   the clock leaps (more than a sub-epoch)    WAITING   unless it now lies ahead)
 *
 *   NONE     no clock yet: silent.
 *   WAITING  waits for the first join window of the next epoch, so that all three copies of
 *            its first announce reach every peer before the boundary; while the fleet
 *            changes its time (udp_sync_change_seen), so that the members who count each
 *            other's change flags stay the same; and while its clock is the given server's
 *            and the fleet runs on a member's (udp_sync_clock_is_foreign).
 *   JOINING  announces in the join window at the end of each sub-epoch. Peers admit the node
 *            at the valid_from epoch of its first announce; so does the node itself.
 *   MEMBER   announces in its rank slot (members ordered by UID share the sub-epoch) and may
 *            request sync bursts there.
 *
 * The transitions are made by two tasks: the epoch task below, and the cycle task through
 * berps_epoch_plane_on_epoch_boundary and berps_epoch_plane_reset_membership. The cycle task
 * has the higher priority and can cut in anywhere, so the epoch task tests and changes the
 * state inside critical sections; the cycle task needs none.
 *
 * THE EPOCH TASK is a sequence, once per sub-epoch:
 *   find the next announce instant -> sleep (TIM2 CH1) -> announce -> if a sync burst is due
 *   and admitted: wait until the node's own data slot is over (and that of the member whose
 *   time server is asked), then request it.
 *
 * Every announce also carries the node's time-server status as it is at that instant
 * (udp_sync.c decides it); it is no part of the contract.
 */
#include "berps_epoch_plane.h"
#include "berps_protocol.h"
#include "berps_task.h"
#include "udp_sync.h"
#include "main.h"
#include "cmsis_os.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <stdbool.h>
#include <string.h>

extern TIM_HandleTypeDef htim2;

/* ------------------------------------------------------------------ configuration */

#define BERPS_DEMAND_HISTORY_LEN 5U
#define BERPS_MIN_WIDTH_US 200U                     /* smallest width a denied node decays to */
#define BERPS_INITIAL_WIDTH_US BERPS_MIN_WIDTH_US  /* width asked for before the first slot */
#define BERPS_DENIAL_DECAY_PCT 50U                   /* share of the estimate kept per denied epoch */

/* 1: a due sync burst waits until the node's own data slot is over. */
#ifndef BERPS_SYNC_AFTER_SLOT
#define BERPS_SYNC_AFTER_SLOT 0
#endif
#define BERPS_SYNC_BURST_BUDGET_US 20000U /* a burst that starts this long before the slot is not held */
#define BERPS_SYNC_BURST_SPAN_US 8000U    /* what a burst takes at most when its server answers */

#define BERPS_EPOCH_WAKE_SIGNAL (1U << 0)
#define BERPS_EPOCH_SLOT_DONE_SIGNAL (1U << 1)

_Static_assert(BERPS_DENIAL_DECAY_PCT < 100U, "a denied node must shrink");
_Static_assert(BERPS_INITIAL_WIDTH_US <= BERPS_CYCLE_US, "the bootstrap width must fit a cycle");
_Static_assert(BERPS_GRAZE_CAP_TICKS >= 1U, "a node at width zero must be able to ask for one tick");

/* ------------------------------------------------------------------ state */

typedef enum
{
    MEMBERSHIP_NONE = 0,
    MEMBERSHIP_WAITING,
    MEMBERSHIP_JOINING,
    MEMBERSHIP_MEMBER,
} membership_state_t;

static volatile membership_state_t g_membership = MEMBERSHIP_NONE;
static uint64_t g_join_epoch = 0; /* WAITING: no announce before this epoch */
static uint64_t g_valid_from = 0; /* JOINING: member from this epoch on */

/**
 * @brief Membership transition JOINING -> MEMBER, once the valid_from epoch has come.
 *
 * Called by the cycle job at every epoch boundary and by the epoch task (inside its critical
 * section), whichever sees the epoch first.
 *
 * @param epoch scheduling epoch now.
 */
static void membership_promote_if_due(uint64_t epoch);

/* announce layout, set by the cycle job at every epoch boundary */
static volatile uint8_t g_announce_rank = 0;
static volatile uint8_t g_announce_members = 1;

typedef struct
{
    uint32_t duration_ticks;
    uint16_t period_cycles;
    uint8_t priority;
    uint64_t valid_from_epoch;
} berps_contract_t;

#define BERPS_BOOTSTRAP_CONTRACT {BERPS_US_TO_TICKS_CEIL(BERPS_INITIAL_WIDTH_US), 1U, 255U, 0U}

/* Three generations: what the fleet applies now, what was announced for the next epoch, and
   the one before that (the announce of a new epoch can precede the cycle job's hand-over). */
static berps_contract_t g_contract_in_effect = BERPS_BOOTSTRAP_CONTRACT;
static berps_contract_t g_contract_published = BERPS_BOOTSTRAP_CONTRACT;
static berps_contract_t g_contract_prev = BERPS_BOOTSTRAP_CONTRACT;

/* demand estimate: the last slots' demand in ticks; the contract asks for their maximum */
static uint32_t g_demand_history[BERPS_DEMAND_HISTORY_LEN] = {0};
static uint32_t g_demand_index = 0;
static uint32_t g_demand_count = 0;
static uint32_t g_initial_width_ticks = BERPS_US_TO_TICKS_CEIL(BERPS_INITIAL_WIDTH_US);
static uint16_t g_period_cycles = 1U;

/* since the last per-epoch publish */
static volatile bool g_served_since_publish = false;
static volatile bool g_denied_since_publish = false;
static volatile uint32_t g_demand_max_since_publish = 0U;
static uint32_t g_idle_publishes = BERPS_IDLE_HOLD_EPOCHS; /* publishes in a row without demand */

static osThreadId g_epoch_task_id = NULL;
static int g_sock = -1;
static struct sockaddr_in g_addr;
static berps_announce_packet_t g_announce;
static uint64_t g_published_epoch = UINT64_MAX; /* epoch the announce packet was built in */
static volatile bool g_replan = false;          /* the time line moved: the announce instant in the timer is of the old one */

/* diagnostics */
static uint32_t g_served_demand_last = 0;
static uint32_t g_overrun_count = 0;
static uint32_t g_overrun_max = 0;
static uint32_t g_graze_count = 0;
static uint32_t g_graze_max = 0;
static uint32_t g_held_for_server = 0; /* sync bursts held behind the slot of the member asked */

/* ------------------------------------------------------------------ demand estimate */

/**
 * @brief Append one demand sample (ticks) to the history.
 *
 * Two tasks write here (sender and epoch task), hence the critical section.
 *
 * @param sample demand in ticks.
 */
static void demand_push(uint32_t sample)
{
    taskENTER_CRITICAL();
    g_demand_history[g_demand_index] = sample;
    g_demand_index = (g_demand_index + 1U) % BERPS_DEMAND_HISTORY_LEN;
    if (g_demand_count < BERPS_DEMAND_HISTORY_LEN)
    {
        g_demand_count++;
    }
    if (sample > g_demand_max_since_publish)
    {
        g_demand_max_since_publish = sample;
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief The width the node would ask for now: the maximum of the demand history.
 *
 * @return ticks, at most a whole cycle; the bootstrap width before the first sample; zero
 *         when every sample is zero.
 */
static uint32_t demand_estimate(void)
{
    if (g_demand_count == 0U)
    {
        return g_initial_width_ticks;
    }
    uint32_t max_dur = 0;
    for (uint32_t i = 0; i < g_demand_count; i++)
    {
        if (g_demand_history[i] > max_dur)
        {
            max_dur = g_demand_history[i];
        }
    }
    return (max_dur > BERPS_CYCLE_TICKS) ? BERPS_CYCLE_TICKS : max_dur;
}

/**
 * @brief Shrink the estimate after an epoch in which the node was denied and never served.
 *
 * Pushes a sample of BERPS_DENIAL_DECAY_PCT percent of the estimate, not below the minimum
 * width. A node that asks for nothing is not denied and does not decay.
 */
static void demand_decay(void)
{
    uint32_t estimate = demand_estimate();
    if (estimate == 0U)
    {
        return;
    }
    uint32_t decayed = (estimate * BERPS_DENIAL_DECAY_PCT) / 100U;
    if (decayed < BERPS_US_TO_TICKS_CEIL(BERPS_MIN_WIDTH_US))
    {
        decayed = BERPS_US_TO_TICKS_CEIL(BERPS_MIN_WIDTH_US);
    }
    demand_push(decayed);
}

/**
 * @brief Sender: report the demand of a slot that was served.
 *
 * The sample is limited to the served width plus the graze cap, so a contract grows by at
 * most the cap per epoch. Zero is a value: a slot in which nothing was offered.
 *
 * @param duration_ticks demand of the slot: frames sent plus frames shed, in ticks.
 * @param width          width the slot was opened with, in ticks.
 */
void berps_epoch_plane_report_served(uint32_t duration_ticks, uint32_t width)
{
    g_served_demand_last = duration_ticks;
    g_served_since_publish = true;

    if (g_demand_count > 0U)
    {
        if (duration_ticks > width)
        {
            g_graze_count++;
            if ((duration_ticks - width) > g_graze_max)
            {
                g_graze_max = duration_ticks - width;
            }
        }
        if (duration_ticks > width + BERPS_GRAZE_CAP_TICKS)
        {
            g_overrun_count++;
            uint32_t over = duration_ticks - (width + BERPS_GRAZE_CAP_TICKS);
            if (over > g_overrun_max)
            {
                g_overrun_max = over;
            }
        }
    }

    uint32_t sample = duration_ticks;
    if (sample > width + BERPS_GRAZE_CAP_TICKS)
    {
        sample = width + BERPS_GRAZE_CAP_TICKS;
    }
    demand_push(sample);
}

/**
 * @brief Sender: declare the demand of a node that holds no slot for lack of demand.
 *
 * The way back from a contract of width zero, and the way to announce zero from the start
 * for a node that boots without load. Taken only while the contract in effect or the
 * published one is zero, or before the first sample when the declaration is zero. Dropped
 * for a denied node (its way back is the decay) and while a larger request is already
 * published.
 *
 * @param demand_ticks what the node would send now, in ticks.
 */
void berps_epoch_plane_declare_demand(uint32_t demand_ticks)
{
    uint32_t width = g_contract_in_effect.duration_ticks;
    bool idle = (width == 0U) || (g_contract_published.duration_ticks == 0U);
    bool idle_boot = (g_demand_count == 0U) && (demand_ticks == 0U);

    if (!idle && !idle_boot)
    {
        return;
    }
    if (g_contract_published.duration_ticks > width)
    {
        return;
    }
    if (demand_ticks > width + BERPS_GRAZE_CAP_TICKS)
    {
        demand_ticks = width + BERPS_GRAZE_CAP_TICKS;
    }
    demand_push(demand_ticks);
}

/** @brief Cycle job: this node was due in the built cycle and got no slot. */
void berps_epoch_plane_note_denied(void)
{
    g_denied_since_publish = true;
}

/**
 * @brief Set the width asked for before the first slot.
 *
 * @param window_us expected duration of the first send, microseconds.
 * @return the value set, in ticks.
 */
uint32_t berps_epoch_plane_set_initial_width_us(uint32_t window_us)
{
    if (window_us > BERPS_CYCLE_US)
    {
        window_us = BERPS_CYCLE_US;
    }
    if (window_us < BERPS_MIN_WIDTH_US)
    {
        window_us = BERPS_MIN_WIDTH_US;
    }
    g_initial_width_ticks = BERPS_US_TO_TICKS_CEIL(window_us);
    return g_initial_width_ticks;
}

/**
 * @brief Set the node's period: it asks for a slot every N cycles.
 *
 * @param period_cycles N; 0 reads as 1.
 * @return the value set.
 */
uint16_t berps_epoch_plane_set_period_cycles(uint16_t period_cycles)
{
    g_period_cycles = (period_cycles == 0U) ? 1U : period_cycles;
    return g_period_cycles;
}

/* ------------------------------------------------------------------ contract generations */

/**
 * @brief Build next epoch's contract and make it the published generation.
 *
 * Once per epoch, at the first announce in it. The width is the estimate, with the idle
 * rule: an estimate of zero publishes the largest sample of the past epoch if there was
 * one, else repeats the last width for BERPS_IDLE_HOLD_EPOCHS publishes before zero goes out.
 *
 * @param epoch scheduling epoch of the announce; the contract is valid from epoch + 1.
 */
static void contract_publish_next(uint64_t epoch)
{
    if (g_denied_since_publish && !g_served_since_publish)
    {
        demand_decay();
    }
    g_denied_since_publish = false;
    g_served_since_publish = false;

    berps_contract_t next;
    next.duration_ticks = demand_estimate();

    uint32_t seen;
    taskENTER_CRITICAL();
    seen = g_demand_max_since_publish;
    g_demand_max_since_publish = 0U;
    taskEXIT_CRITICAL();
    if (seen > BERPS_CYCLE_TICKS)
    {
        seen = BERPS_CYCLE_TICKS;
    }
    if (seen > 0U)
    {
        g_idle_publishes = 0U;
    }
    else if (g_idle_publishes < BERPS_IDLE_HOLD_EPOCHS)
    {
        g_idle_publishes++;
    }
    if (next.duration_ticks == 0U)
    {
        if (seen > 0U)
        {
            next.duration_ticks = seen;
        }
        else if (g_idle_publishes < BERPS_IDLE_HOLD_EPOCHS)
        {
            next.duration_ticks = g_contract_published.duration_ticks;
        }
    }
    next.priority = berps_get_priority();
    next.period_cycles = g_period_cycles;
    next.valid_from_epoch = epoch + 1U;

    /* swapped in whole: the cycle job may hand over at any instant */
    taskENTER_CRITICAL();
    g_contract_prev = g_contract_published;
    g_contract_published = next;
    taskEXIT_CRITICAL();
}

/**
 * @brief Cycle job, at every epoch boundary: hand over to the contract valid in this epoch.
 *
 * Runs at the same boundary at which the peers' contracts change, so the node and the
 * fleet apply the same generation. Also promotes a joining node whose valid_from epoch has
 * come.
 *
 * @param epoch scheduling epoch being entered.
 */
void berps_epoch_plane_on_epoch_boundary(uint64_t epoch)
{
    membership_promote_if_due(epoch);

    if (epoch >= g_contract_published.valid_from_epoch)
    {
        g_contract_in_effect = g_contract_published;
    }
    else if (epoch >= g_contract_prev.valid_from_epoch)
    {
        g_contract_in_effect = g_contract_prev;
    }
}

/** @brief Width the fleet reserves for this node now, in ticks. */
uint32_t berps_epoch_plane_get_duration_in_effect(void)
{
    return g_contract_in_effect.duration_ticks;
}

/** @brief Priority the fleet sorts this node by now; 0 = highest. */
uint8_t berps_epoch_plane_get_node_priority_in_effect(void)
{
    return g_contract_in_effect.priority;
}

/**
 * @brief This node as a schedule candidate, with the contract in effect.
 *
 * @param node receives UID, priority, width and period.
 */
void berps_epoch_plane_get_local_node(berps_node_snapshot_t *node)
{
    memset(node, 0, sizeof(*node));
    berps_get_uid(node->uid);
    node->priority = g_contract_in_effect.priority;
    node->width_ticks = g_contract_in_effect.duration_ticks;
    node->period_cycles = g_contract_in_effect.period_cycles;
}

/* ------------------------------------------------------------------ own membership */

static void membership_promote_if_due(uint64_t epoch)
{
    if ((g_membership == MEMBERSHIP_JOINING) && (epoch >= g_valid_from))
    {
        g_membership = MEMBERSHIP_MEMBER;
    }
}

/** @brief Is this node a member (rank slot, schedule candidate)? */
bool berps_epoch_plane_is_member(void)
{
    return g_membership == MEMBERSHIP_MEMBER;
}

/**
 * @brief Cycle job: the clock leaped by more than a sub-epoch; join again on the new time line.
 *
 * The join epoch latched before the leap is kept (membership_step replaces one that lies
 * ahead after a leap back); a node that has none yet (NONE) gets its own when the epoch task
 * first sees the clock.
 */
void berps_epoch_plane_reset_membership(void)
{
    if (g_membership != MEMBERSHIP_NONE)
    {
        g_membership = MEMBERSHIP_WAITING;
    }
}

/**
 * @brief Cycle job: the fleet has moved to another time line as one; move this node's epochs with it.
 *
 * The node keeps its membership and its contracts. Every epoch they name moves by the same
 * number of epochs, the announce packet included, and the epoch task plans its next announce
 * anew: the instant it sleeps towards belongs to the line the fleet has left.
 *
 * @param delta epochs the time line moved by.
 */
void berps_epoch_plane_move_epochs(int64_t delta)
{
    taskENTER_CRITICAL();
    g_join_epoch = (uint64_t)((int64_t)g_join_epoch + delta);
    g_valid_from = (uint64_t)((int64_t)g_valid_from + delta);
    g_contract_in_effect.valid_from_epoch = (uint64_t)((int64_t)g_contract_in_effect.valid_from_epoch + delta);
    g_contract_published.valid_from_epoch = (uint64_t)((int64_t)g_contract_published.valid_from_epoch + delta);
    g_contract_prev.valid_from_epoch = (uint64_t)((int64_t)g_contract_prev.valid_from_epoch + delta);
    if (g_published_epoch != UINT64_MAX)
    {
        g_published_epoch = (uint64_t)((int64_t)g_published_epoch + delta);
        g_announce.epoch_number = g_published_epoch;
        g_announce.valid_from_epoch = g_contract_published.valid_from_epoch;
    }
    g_replan = true;
    taskEXIT_CRITICAL();
    if (g_epoch_task_id != NULL)
    {
        osSignalSet(g_epoch_task_id, BERPS_EPOCH_WAKE_SIGNAL);
    }
}

/**
 * @brief Epoch task: membership transitions that depend on the clock and the epoch.
 *
 * NONE -> WAITING when the clock is established (join epoch = the next one);
 * JOINING -> MEMBER when the valid_from epoch has come. A join epoch that lies more than
 * one epoch ahead was latched on a time line the clock has leaped back from: the node
 * waits for the next epoch instead.
 *
 * @param epoch scheduling epoch now.
 */
static void membership_step(uint64_t epoch)
{
    taskENTER_CRITICAL();
    if (g_membership == MEMBERSHIP_NONE)
    {
        g_join_epoch = epoch + 1U;
        g_membership = MEMBERSHIP_WAITING;
    }
    else
    {
        if ((g_membership == MEMBERSHIP_WAITING) && (g_join_epoch > epoch + 1U))
        {
            g_join_epoch = epoch + 1U;
        }
        membership_promote_if_due(epoch);
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Epoch task: does a node that has not announced yet put its first announce off?
 *
 * It does while announces carry the change flag: the fleet is about to step its time. And
 * while its own clock is not the fleet's (udp_sync_clock_is_foreign). The join epoch moves
 * to the next epoch, where the question is asked again.
 *
 * @param epoch scheduling epoch now.
 * @return true if the announce is put off.
 */
static bool membership_waits_for_change(uint64_t epoch)
{
    bool change_seen = udp_sync_change_seen() || udp_sync_clock_is_foreign();
    bool waits = false;

    taskENTER_CRITICAL();
    if ((g_membership == MEMBERSHIP_WAITING) && change_seen)
    {
        g_join_epoch = epoch + 1U;
        waits = true;
    }
    taskEXIT_CRITICAL();
    return waits;
}

/**
 * @brief Epoch task: the first announce of a (re)join has been built: WAITING -> JOINING.
 *
 * @param valid_from the valid_from epoch that announce carries.
 */
static void membership_on_first_announce(uint64_t valid_from)
{
    taskENTER_CRITICAL();
    if (g_membership == MEMBERSHIP_WAITING)
    {
        g_valid_from = valid_from;
        g_membership = MEMBERSHIP_JOINING;
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Cycle job, at every epoch boundary: this node's announce rank and the member count.
 *
 * @param index rank among the members, by UID.
 * @param count members, this node included if it is one.
 */
void berps_epoch_plane_set_announce_rank(uint8_t index, uint8_t count)
{
    g_announce_rank = index;
    g_announce_members = count;
}

/* ------------------------------------------------------------------ announce */

/**
 * @brief Prepare the announce packet and open the broadcast socket. Called once by the cycle task.
 *
 * The socket is published last: the epoch task announces as soon as it sees one.
 */
void berps_epoch_plane_init(void)
{
    if (g_sock >= 0)
    {
        return;
    }
    memset(&g_addr, 0, sizeof(g_addr));
    g_addr.sin_family = AF_INET;
    g_addr.sin_port = htons(BERPS_ANNOUNCE_PORT);
    g_addr.sin_addr.s_addr = inet_addr(BERPS_BCAST_IP);

    memset(&g_announce, 0, sizeof(g_announce));
    g_announce.magic = BERPS_PACKET_MAGIC;
    g_announce.version = BERPS_PACKET_VERSION;
    berps_get_uid(g_announce.node_id);

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
    {
        return;
    }
    int broadcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
    g_sock = sock;
}

/**
 * @brief Broadcast the announce; at the first one of an epoch, publish the next contract.
 *
 * All announces of one epoch carry the same contract: the one for the next epoch, labelled
 * with the epoch it was built in. The time-server status is the node's state at each send;
 * its change flag goes up only with the first announce of an epoch (udp_sync_announce_status).
 *
 * @param g grid of the send instant.
 */
static void announce_send(const berps_grid_t *g)
{
    if (g_sock < 0)
    {
        return;
    }
    bool first_of_epoch = (g->epoch != g_published_epoch);
    if (first_of_epoch)
    {
        g_published_epoch = g->epoch;
        contract_publish_next(g->epoch);

        g_announce.priority = g_contract_published.priority;
        g_announce.width_ticks = (uint16_t)g_contract_published.duration_ticks;
        g_announce.tick_centi_us = (uint16_t)BERPS_TICK_CENTI_US;
        g_announce.period_cycles = g_contract_published.period_cycles;
        g_announce.valid_from_epoch = g_contract_published.valid_from_epoch;
        g_announce.epoch_number = g->epoch;

        membership_on_first_announce(g_contract_published.valid_from_epoch);
    }
    g_announce.time_server = udp_sync_announce_status(g->epoch, first_of_epoch, g_announce_members);
    sendto(g_sock, &g_announce, sizeof(g_announce), 0, (struct sockaddr *)&g_addr, sizeof(g_addr));
}

/**
 * @brief The announce instant inside a sub-epoch.
 *
 * Members share the sub-epoch's leading part by rank; everyone else announces in the join
 * window at its end, at a UID-derived position.
 *
 * @param grid    grid of the sub-epoch.
 * @param member  rank slot (true) or join window (false).
 * @param rank    this node's rank.
 * @param members member count, >= 1 when member is true.
 * @return corrected time of the announce.
 */
static uint64_t announce_target(const berps_grid_t *grid, bool member, uint8_t rank, uint8_t members)
{
    if (member)
    {
        uint32_t slot_w = ((uint32_t)BERPS_SUBEPOCH_US - BERPS_JOIN_WINDOW_US) / members;
        return grid->subepoch_start_us + (uint64_t)rank * (uint64_t)slot_w;
    }
    return grid->subepoch_end_us - (uint64_t)BERPS_JOIN_WINDOW_US +
           (uint64_t)(berps_uid_key() % (BERPS_JOIN_WINDOW_US - 2000U));
}

/**
 * @brief The node's next announce instant.
 *
 * The slot of the current sub-epoch, or of the next one if it has passed. A node that has
 * not announced yet (WAITING) starts in the first sub-epoch of its join epoch.
 *
 * @param now     corrected time.
 * @param grid    its grid.
 * @param member  announce as a member.
 * @param rank    this node's rank.
 * @param members member count.
 * @return corrected time of the next announce.
 */
static uint64_t announce_next_target(uint64_t now, berps_grid_t grid, bool member, uint8_t rank,
                                     uint8_t members)
{
    uint64_t target = announce_target(&grid, member, rank, members);
    if (target <= now)
    {
        grid = berps_grid_at(grid.subepoch_end_us);
        target = announce_target(&grid, member, rank, members);
    }
    if (g_membership == MEMBERSHIP_WAITING)
    {
        uint64_t join_t = g_join_epoch * (uint64_t)BERPS_EPOCH_US;
        if (target < join_t)
        {
            grid = berps_grid_at(join_t);
            target = announce_target(&grid, member, rank, members);
        }
    }
    return target;
}

/* ------------------------------------------------------------------ TIM2 CH1: the epoch task's wake */

/** @brief TIM2 CH1 compare interrupt: one-shot, wakes the epoch task. */
void berps_epoch_plane_wake_isr(void)
{
    __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC1);
    if (g_epoch_task_id != NULL)
    {
        osSignalSet(g_epoch_task_id, BERPS_EPOCH_WAKE_SIGNAL);
    }
}

/**
 * @brief Arm TIM2 CH1 for a corrected-time instant.
 *
 * @param target_corrected_us the instant.
 * @return false if the instant has passed already (the compare is not armed).
 */
static bool epoch_wake_arm(uint64_t target_corrected_us)
{
    uint32_t raw_target = (uint32_t)((int64_t)target_corrected_us - udp_sync_get_offset_us());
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
 * @brief Sleep until a corrected-time instant.
 *
 * The compare interrupt wakes the task; the clock decides. After a wake that comes early (a
 * stray signal, an offset that changed after arming) the compare is armed again for the rest;
 * the timeout covers a lost interrupt.
 *
 * @param target corrected time to sleep until.
 * @param now    corrected time now.
 * @return false if the instant belongs to a time line the clock has left: it has moved more
 *         than two epochs ahead (the clock leaped back), or the fleet has moved its time
 *         line (berps_epoch_plane_move_epochs).
 */
static bool epoch_sleep_until(uint64_t target, uint64_t now)
{
    osSignalWait(BERPS_EPOCH_WAKE_SIGNAL, 0); /* drop a stale wake */
    g_replan = false;
    for (;;)
    {
        if (epoch_wake_arm(target))
        {
            osSignalWait(BERPS_EPOCH_WAKE_SIGNAL, (uint32_t)((target - now) / 1000U) + 2U);
        }
        if (g_replan)
        {
            return false;
        }
        now = udp_sync_get_corrected_time_us();
        if (now >= target)
        {
            return true;
        }
        if ((target - now) > 2U * (uint64_t)BERPS_EPOCH_US)
        {
            return false;
        }
    }
}

/* ------------------------------------------------------------------ sync admission */

#if BERPS_SYNC_AFTER_SLOT
static volatile bool g_sync_hold_waiting = false; /* the epoch task waits for the slot to end */

/** @brief Sender: the last frame of this cycle's slot is handed over; release a held burst. */
void berps_epoch_plane_slot_done(void)
{
    if (g_sync_hold_waiting && (g_epoch_task_id != NULL))
    {
        osSignalSet(g_epoch_task_id, BERPS_EPOCH_SLOT_DONE_SIGNAL);
    }
}

/**
 * @brief Start of the next occurrence of a slot that has not ended yet.
 *
 * @param now       corrected time now.
 * @param offset_us the slot's offset in the cycle.
 * @param width_us  its width.
 * @return corrected time of that start; it lies in the past while the slot is in progress.
 */
static uint64_t slot_next_start(uint64_t now, uint32_t offset_us, uint32_t width_us)
{
    uint64_t start = (now / (uint64_t)BERPS_CYCLE_US) * (uint64_t)BERPS_CYCLE_US + (uint64_t)offset_us;

    if ((start + (uint64_t)width_us) <= now)
    {
        start += BERPS_CYCLE_US;
    }
    return start;
}

/**
 * @brief Hold a due sync burst until the node's own data slot is over.
 *
 * Looks at the node's next slot that has not ended. If it opens later than a burst takes,
 * nothing is held. Otherwise waits for the sender's slot-done signal, or for the slot's end
 * by the clock in a cycle without a slot.
 *
 * @return true if the burst was held.
 */
static bool sync_hold_behind_own_slot(void)
{
    uint64_t now = udp_sync_get_corrected_time_us();
    uint32_t width = BERPS_TICKS_TO_US(berps_epoch_plane_get_duration_in_effect());
    uint64_t start = slot_next_start(now, berps_own_slot_offset_us(), width);
    uint64_t release = start + (uint64_t)width;

    if (start > now + BERPS_SYNC_BURST_BUDGET_US)
    {
        return false;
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
            break;
        }
    }
    g_sync_hold_waiting = false;
    osSignalWait(BERPS_EPOCH_SLOT_DONE_SIGNAL, 0); /* and one that raced the deadline */
    return true;
}

/**
 * @brief Hold a due sync burst that would run into the data slot of the member it asks.
 *
 * A member answers late while it sends its own slot. If that slot is in progress or starts
 * within the span of a burst, the burst waits for the slot's end; unless this node's own
 * next slot would start within the span after that end: the own slot comes first.
 *
 * @return true if the burst was held.
 */
static bool sync_hold_behind_server_slot(void)
{
    uint32_t offset_us;
    uint32_t width_us;
    if (!berps_time_server_slot_us(&offset_us, &width_us))
    {
        return false; /* the server asked is no member with a slot */
    }

    uint64_t now = udp_sync_get_corrected_time_us();
    uint64_t start = slot_next_start(now, offset_us, width_us);
    uint64_t release = start + (uint64_t)width_us;

    if (start > now + BERPS_SYNC_BURST_SPAN_US)
    {
        return false; /* the burst is over before the slot starts */
    }
    if (berps_epoch_plane_get_duration_in_effect() > 0U)
    {
        /* from the release to the node's own next slot start, 0 if they meet */
        uint32_t release_in_cycle = (uint32_t)(release % (uint64_t)BERPS_CYCLE_US);
        uint32_t until_own = (berps_own_slot_offset_us() + BERPS_CYCLE_US - release_in_cycle) % BERPS_CYCLE_US;
        if (until_own < BERPS_SYNC_BURST_SPAN_US)
        {
            return false; /* the own slot comes first */
        }
    }
    g_held_for_server++;
    osDelay((uint32_t)((release - now) / 1000U) + 2U);
    return true;
}
#else
/** @brief Sender: slot done. Nothing is held in this build. */
void berps_epoch_plane_slot_done(void)
{
}
#endif

/**
 * @brief Is a sync burst admitted at this announce?
 *
 * Members only, one burst at a time, when the clock plane says one is due. A steady node
 * additionally waits for its turn: the sub-epoch whose number modulo the member count is
 * its rank.
 *
 * @param is_member the node announced as a member.
 * @param grid      grid of the announce.
 * @param rank      this node's rank.
 * @param members   member count.
 * @return true if the node may request a burst now.
 */
static bool sync_admitted(bool is_member, const berps_grid_t *grid, uint8_t rank, uint8_t members)
{
    if (!is_member || udp_sync_is_busy() || !udp_sync_is_due())
    {
        return false;
    }
    if (udp_sync_is_steady() && (members > 0U))
    {
        return (grid->subepoch % (uint64_t)members) == (uint64_t)rank;
    }
    return true;
}

/**
 * @brief Request a sync burst, behind the data slots it must not run into.
 *
 * A node that is synced and has an answering server lets its own slot pass first, and
 * then the slot of the member whose time server it asks (BERPS_SYNC_AFTER_SLOT).
 * Otherwise the burst follows the announce after 1 ms.
 */
static void sync_request_burst(void)
{
    bool held = false;
#if BERPS_SYNC_AFTER_SLOT
    if (udp_sync_is_synced() && !udp_sync_is_probing())
    {
        if (berps_epoch_plane_get_duration_in_effect() > 0U)
        {
            held = sync_hold_behind_own_slot();
        }
        if (sync_hold_behind_server_slot())
        {
            held = true;
        }
    }
#endif
    if (!held)
    {
        osDelay(1); /* let the announce leave first */
    }
    if (udp_sync_is_busy())
    {
        return; /* the cycle job asked for an attempt meanwhile */
    }
    udp_sync_request();
}

/* ------------------------------------------------------------------ the epoch task */

/**
 * @brief Epoch task: announce once per sub-epoch, then admit a sync burst.
 *
 * @param arg unused.
 */
void berps_epoch_plane_task(void const *arg)
{
    (void)arg;
    g_epoch_task_id = osThreadGetId();

    uint8_t priority = berps_get_priority();
    g_contract_in_effect.priority = priority;
    g_contract_published.priority = priority;
    g_contract_prev.priority = priority;

    for (;;)
    {
        if (!udp_sync_startup_done())
        {
            osDelay(20); /* start-up: no clock yet, the membership is NONE */
            continue;
        }

        uint8_t members = g_announce_members;
        uint8_t rank = g_announce_rank;
        uint64_t now = udp_sync_get_corrected_time_us();

        berps_grid_t grid = berps_grid_at(now);

        membership_step(grid.epoch);
        bool is_member = berps_epoch_plane_is_member() && (members > 0U);

        if (!epoch_sleep_until(announce_next_target(now, grid, is_member, rank, members), now))
        {
            continue; /* the clock is on another time line meanwhile: plan the announce anew */
        }

        grid = berps_grid_at(udp_sync_get_corrected_time_us());
        if (membership_waits_for_change(grid.epoch))
        {
            continue; /* the fleet changes its time: join after that */
        }
        announce_send(&grid);

        if (sync_admitted(is_member, &grid, rank, members))
        {
            sync_request_burst();
        }
    }
}

/* ------------------------------------------------------------------ diagnostics */

/** @brief Demand of the last served slot, microseconds. */
uint32_t berps_epoch_plane_get_runtime_last_us(void)
{
    return BERPS_TICKS_TO_US(g_served_demand_last);
}

/** @brief Slots whose demand exceeded the width by more than the graze cap. */
uint32_t berps_epoch_plane_get_overrun_count(void)
{
    return g_overrun_count;
}

/** @brief Largest such excess, microseconds. */
uint32_t berps_epoch_plane_get_overrun_max_us(void)
{
    return BERPS_TICKS_TO_US(g_overrun_max);
}

/** @brief Slots whose demand exceeded the width. */
uint32_t berps_epoch_plane_get_graze_count(void)
{
    return g_graze_count;
}

/** @brief Largest such excess, microseconds. */
uint32_t berps_epoch_plane_get_graze_max_us(void)
{
    return BERPS_TICKS_TO_US(g_graze_max);
}

/** @brief Sync bursts held behind the data slot of the member whose time server was asked. */
uint32_t berps_epoch_plane_get_held_for_server(void)
{
    return g_held_for_server;
}

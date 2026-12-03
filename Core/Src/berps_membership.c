/**
 * @file berps_membership.c
 * @brief BERPS membership management module.
 *
 * This module maintains a list of remote BERPS nodes discovered via
 * UDP announce packets.
 *
 * Responsibilities:
 *  - receive and validate BERPS announce packets
 *  - maintain a fixed-size table of active remote nodes
 *  - update node state (priority, duration, period)
 *  - provide a snapshot of active nodes for scheduling
 *
 * Design notes:
 *  - only remote nodes are stored (local node is handled separately)
 *  - fixed-size array avoids dynamic memory usage
 *  - node lifetime is tracked using the synced clock
 *  - stale nodes are removed at epoch boundaries
 *  - only one packet is processed per poll call (non-blocking)
 *
 * node liveness:
 *  - last_seen_epoch vs the current epoch, checked at boundaries
 *
 * Interaction:
 *  - receives announce packets from peer nodes over UDP
 *  - provides data to berps_scheduler (for slot computation)
 */
#include "berps_membership.h"
#include "berps_protocol.h"
#include "berps_announce_fifo.h"

#include "lwip/sockets.h"
#include "lwip/inet.h"

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>

#define BERPS_DEBUG 0

#if BERPS_DEBUG
#include <stdio.h>
extern void berps_uart_write(const uint8_t *buf, int len);

#define DBG_PRINT(fmt, ...)                                       \
    do                                                            \
    {                                                             \
        char buf[128];                                            \
        int len = snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
        if (len > 0)                                              \
        {                                                         \
            berps_uart_write((uint8_t *)buf, len);                \
        }                                                         \
    } while (0)
#endif

// could be stored in polling function, saves one compare per call
static uint8_t g_my_uid[BERPS_UID_LEN];
static void berps_membership_epoch_update(void);

typedef struct
{
    uint8_t priority;
    uint32_t estimated_duration_ticks;
    uint16_t period_cycles;
} berps_epoch_sample_t;

/**
 * @brief Runtime state for one known BERPS node.
 */
typedef struct
{
    uint8_t uid[BERPS_UID_LEN];
    uint8_t priority;
    uint32_t estimated_duration_ticks;
    uint64_t last_seen_epoch;
    uint64_t valid_from_epoch;
    bool active;
    berps_epoch_sample_t samples[BERPS_SUBEPOCH_COUNT];
    uint16_t period_cycles;
    uint8_t sample_count;
} berps_node_t;

static uint64_t g_epoch_in_use = 0;
static uint64_t g_current_cycle = 0;

static berps_node_t g_nodes[BERPS_MAX_REMOTE_NODES] = {0};
static int g_sock = -1;
static uint32_t g_stale_count = 0;  /* announces rejected: epoch behind the arrival epoch */
static uint32_t g_future_count = 0; /* announces rejected: epoch ahead of the arrival epoch */

/**
 * @brief Check whether two epoch samples describe the same node state.
 *
 * This comparison only covers scheduling-relevant fields. It intentionally
 * ignores packet metadata such as receive order, sender address, or local
 * bookkeeping fields.
 *
 * Two samples are considered equal if they would lead to the same scheduling
 * decision for the node.
 *
 * @param a First sample.
 * @param b Second sample.
 *
 * @return true if both samples contain the same scheduling-relevant values.
 * @return false otherwise.
 */
static inline bool berps_sample_eq(const berps_epoch_sample_t *a,
                                   const berps_epoch_sample_t *b)
{
    return a->priority == b->priority &&
           a->estimated_duration_ticks == b->estimated_duration_ticks &&
           a->period_cycles == b->period_cycles;
}

/**
 * @brief Pick the most frequently received sample (the mode).
 *
 * Counts how many samples agree with each candidate and returns the value with
 * the most agreement; a strict majority (votes * 2 > count) wins immediately.
 * Each distinct value is tallied once: `used` marks every copy as that value is
 * counted, so a repeat is skipped instead of rescanned, and the inner loop can
 * start at i because any earlier equal would already have marked this index.
 * Worst case is n(n+1)/2 comparisons rather than n^2.
 *
 * The tie-break is deterministic: `votes >= best_votes` lets a later distinct
 * value displace an earlier equal, so among tied values the one introduced last
 * wins. At BERPS_SUBEPOCH_COUNT = 3 this is identical to the older rescanning
 * form, because the only tie reachable at 3 is three distinct samples, where a
 * value's first and last copy are the same packet. From 5 upward the two rules
 * can part: A B B A C ties A and B, and this picks B, introduced at index 1,
 * where a newest-copy rule picks A, whose second copy sits at index 3.
 *
 * Degradation ladder as copies are lost:
 *   3 or more copies -> true majority, one corrupt packet is outvoted;
 *   2 copies disagreeing -> newest wins (recency tie-break);
 *   1 copy  -> wins unopposed;
 *   0 copies -> moot, the node is age-dropped at this boundary anyway.
 *
 * Count-generic: works unchanged for any BERPS_SUBEPOCH_COUNT. Odd counts give
 * clean majorities; even counts can tie and fall to the recency rule.
 *
 * @param samples Array of received epoch samples.
 * @param count   Number of valid samples (0..BERPS_SUBEPOCH_COUNT); `used` is
 *                sized for the buffer, so a longer count would overrun it.
 * @return The winning sample (zeroed sample if count == 0).
 */
static berps_epoch_sample_t berps_pick_best_sample(
    const berps_epoch_sample_t *samples, uint8_t count)
{
    if (count == 0)
    {
        berps_epoch_sample_t empty = {0};
        return empty;
    }

    bool used[BERPS_SUBEPOCH_COUNT] = {false};

    uint8_t best_idx = 0;
    uint8_t best_votes = 0;

    for (uint8_t i = 0; i < count; i++)
    {
        if (used[i]) /* an earlier copy already tallied this value */
        {
            continue;
        }

        uint8_t votes = 0;

        for (uint8_t j = i; j < count; j++)
        {
            if (berps_sample_eq(&samples[i], &samples[j]))
            {
                used[j] = true;
                votes++;

                if (votes * 2U > count) /* strict majority -> unbeatable, done */
                {
                    return samples[i];
                }
            }
        }

        if (votes >= best_votes) /* else keep the mode (newest value wins ties) */
        {
            best_votes = votes;
            best_idx = i;
        }
    }

    return samples[best_idx];
}
/**
 * @brief Current global BERPS cycle number, derived from the synced clock.
 *
 * cycle = corrected_time_us / BERPS_CYCLE_US. Every node synced to the same
 * server computes the same value, so the cycle grid is globally aligned by
 * construction — no per-node counter and no phase tolerance required.
 */
uint64_t berps_membership_get_current_cycle(void)
{
    // return time_us / (uint64_t)BERPS_CYCLE_US;
    return g_current_cycle;
}

/** @brief Absolute control-epoch index (corrected_time / BERPS_EPOCH_US). */
uint64_t berps_membership_get_epoch_in_use(void)
{
    return g_epoch_in_use;
}


/**
 * @brief Latch the grid this schedule pass runs on; run epoch maintenance.
 *
 * Stores the passed grid's cycle and epoch as this module's authority and
 * runs the boundary update once when the epoch index changes. Comparing
 * epoch indices (rather than cycle % EPOCH) keeps it correct even if a wake
 * is missed or the clock steps by several cycles. The grid's epoch is
 * cycle-anchored, so every node crosses on the same cycle whatever its slot
 * offset -- sampling the wake instant instead cost 3.17 % digest divergence
 * on e213, all of it at epoch boundaries, always a clean two-way split.
 *
 * @warning Call from the BERPS task only: drives epoch maintenance
 *
 * @param g Grid sampled once at the top of the task iteration.
 * @return Current global cycle number.
 */
uint64_t berps_membership_advance_cycle(const berps_grid_t *g)
{
    g_current_cycle = g->cycle;

    if (g->epoch != g_epoch_in_use)
    {
        g_epoch_in_use = g->epoch;
        berps_membership_epoch_update();
    }
    return g_current_cycle;
}

/**
 * @brief Epoch boundary update: remove stale nodes and promote next-epoch state.
 *
 * Called once per epoch boundary after g_epoch_in_use has been refreshed from
 * the clock.
 *
 * For each active node:
 *  - If no announce was received during the entire previous epoch, the node
 *    is deactivated and removed from the schedule.
 *  - Otherwise the mode-voted sample (best of the epoch's sub-epoch copies)
 *    is promoted to the active fields used by the scheduler.
 *
 * On first promotion, the node becomes visible to berps_membership_get_nodes()
 * once current_epoch >= valid_from_epoch.
 */
static void berps_membership_epoch_update(void)
{
    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (!g_nodes[i].active)
        {
            continue;
        }
        uint64_t age = (g_epoch_in_use >= g_nodes[i].last_seen_epoch)
                           ? (g_epoch_in_use - g_nodes[i].last_seen_epoch)
                           : 0U; /* clock stepped backward -> not stale */

        if (age > 1U) /* no update for an entire epoch -> drop */
        {
            g_nodes[i].active = false;
#if BERPS_DEBUG
            DBG_PRINT("node %d removed: missed epoch age=%lu\r\n",
                      i, (unsigned long)age);
#endif
            continue;
        }
        if (g_nodes[i].sample_count > 0)
        {
            berps_epoch_sample_t best = berps_pick_best_sample(
                g_nodes[i].samples, g_nodes[i].sample_count);

            g_nodes[i].priority = best.priority;
            g_nodes[i].estimated_duration_ticks = best.estimated_duration_ticks;
            g_nodes[i].period_cycles = best.period_cycles;
            g_nodes[i].sample_count = 0;
        }
        /* a silent epoch keeps the last promoted contract: promoting the
           zeroed empty-buffer sample would give a dying node priority 0 and
           width 0 for its final epoch. The age check above owns removal. */

        // berps_epoch_sample_t best = berps_pick_best_sample(
        //     g_nodes[i].samples, g_nodes[i].sample_count);

        // g_nodes[i].priority = best.priority;
        // g_nodes[i].estimated_duration_ticks = best.estimated_duration_ticks;
        // g_nodes[i].period_cycles = best.period_cycles;
        // g_nodes[i].sample_count = 0;
    }
}

/**
 * @brief Initialize the UDP membership listener.
 *
 * Creates a non-connected UDP socket and binds it to the BERPS announce port.
 * Incoming announce packets are read later by berps_membership_poll().
 */
void berps_membership_init(void)
{
    berps_get_uid(g_my_uid);

    if (g_sock >= 0)
    {
        return;
    }
    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0)
    {
#if BERPS_DEBUG
        DBG_PRINT("membership: socket failed\r\n");
#endif
        return;
    }
#if BERPS_DEBUG
    DBG_PRINT("membership: socket created\r\n");
#endif
    int reuse = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(BERPS_ANNOUNCE_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

#if BERPS_DEBUG
    DBG_PRINT("membership: port=%u\r\n", BERPS_ANNOUNCE_PORT);
#endif
    int ret = bind(g_sock, (struct sockaddr *)&addr, sizeof(addr));

    if (ret < 0)
    {
#if BERPS_DEBUG

        DBG_PRINT("membership: bind failed ret=%d errno=%d\r\n", ret, errno);
#endif
    }
#if BERPS_DEBUG

    else
    {
        DBG_PRINT("membership: bind ok\r\n");
    }
#endif
}

/**
 * @brief Get a snapshot of all currently active BERPS nodes.
 *
 * Copies the current membership table into a user-provided buffer.
 * Only active nodes whose valid_from_epoch has been reached are included.
 * Internal fields (such as timing or housekeeping data) are not exposed.
 *
 * The function performs a shallow copy of relevant fields for each
 * node (UID, priority, estimated duration, etc.) into a separate
 * snapshot structure. This decouples the scheduler from the internal
 * membership representation.
 *
 * @param[out] out_nodes   Buffer to store node snapshots.
 * @param[in]  max_nodes   Maximum number of entries the buffer can hold.
 *
 * @return Number of nodes written to out_nodes.
 *
 * @note The order of nodes in the output is not guaranteed.
 * @note The caller must provide a buffer large enough for the expected nodes.
 */
uint32_t berps_membership_get_nodes(
    berps_node_snapshot_t *out_nodes,
    const berps_grid_t *g,
    uint32_t max_nodes)
{
    uint32_t count = 0;

    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (!g_nodes[i].active)
        {
            continue;
        }
         if (g_nodes[i].valid_from_epoch > g->epoch)
       {
            continue;
        }
        if (count >= max_nodes)
        {
            break;
        }
        memcpy(out_nodes[count].uid, g_nodes[i].uid, BERPS_UID_LEN);
        out_nodes[count].priority = g_nodes[i].priority;
        out_nodes[count].estimated_duration_ticks = g_nodes[i].estimated_duration_ticks;
        out_nodes[count].period_cycles = g_nodes[i].period_cycles;
        count++;
    }

    return count;
}

/**
 * @brief Compare a new node candidate against an existing node.
 *
 * Lower priority value wins (0 = highest priority). On a tie the smaller UID
 * wins, so all nodes make the same replacement decision from the same set.
 *
 * @param new_priority Priority of the candidate node.
 * @param new_uid UID of the candidate node.
 * @param old_node Existing node to compare against.
 *
 * @return true if the candidate should be preferred over old_node.
 * @return false otherwise.
 */
static bool berps_node_is_better(
    uint8_t new_priority,
    const uint8_t new_uid[BERPS_UID_LEN],
    const berps_node_t *old_node)
{
    if (new_priority < old_node->priority)
    {
        return true;
    }

    if (new_priority > old_node->priority)
    {
        return false;
    }

    return memcmp(new_uid, old_node->uid, BERPS_UID_LEN) < 0;
}

/**
 * @brief Rank among members and the member count, for the announce layout.
 *
 * A member is an active node whose valid_from epoch has been reached — the
 * same gate berps_membership_get_nodes applies — plus the caller itself iff
 * it reports being a member (the epoch plane tracks that; a node's own
 * membership starts at the valid_from it first announced, not at boot).
 *
 * @param my_uid       This node's UID.
 * @param self_member  Whether the caller currently counts as a member.
 * @param[out] out_members Member count (including self when self_member).
 * @return 0-based rank of my_uid among members; meaningless if !self_member.
 */
uint8_t berps_membership_member_rank(const uint8_t my_uid[BERPS_UID_LEN],
                                     bool self_member,
                                     const berps_grid_t *g,
                                     uint8_t *out_members)
{
    uint64_t epoch = g->epoch;
    uint8_t rank = 0;
    uint8_t n = self_member ? 1U : 0U;

    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (!g_nodes[i].active)
        {
            continue;
        }
        if (g_nodes[i].valid_from_epoch > epoch)
        {
            continue; /* announced but not yet activated: not a member */
        }
        n++;
        if (memcmp(g_nodes[i].uid, my_uid, BERPS_UID_LEN) < 0)
        {
            rank++;
        }
    }
    if (out_members != NULL)
    {
        *out_members = n;
    }
    return rank;
}

/**
 * @brief Find a slot for a new remote node.
 *
 * If an inactive slot exists, it is returned immediately.
 * If the table is full, the function selects the weakest active node
 * according to the membership ordering rule:
 *
 *  - higher priority value is weaker (0 = highest, so larger value = weaker)
 *  - for equal priority, larger UID is weaker

 *
 * The candidate packet is only accepted if it is better than the weakest
 * current node. Otherwise, -1 is returned and the packet should be dropped.
 *
 * @param p Incoming announce packet from the candidate node.
 *
 * @return Index of the slot to use, or -1 if the candidate should be dropped.
 */
static int berps_find_replace_candidate(
    const berps_announce_packet_t *p)
{
    int worst_index = -1;

    for (int i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (!g_nodes[i].active)
        {
            return i;
        }

        if (worst_index < 0)
        {
            worst_index = i;
            continue;
        }

        if (berps_node_is_better(
                g_nodes[worst_index].priority,
                g_nodes[worst_index].uid,
                &g_nodes[i]))
        {
            worst_index = i;
        }
    }

    if (worst_index >= 0 &&
        berps_node_is_better(p->priority, p->node_id, &g_nodes[worst_index]))
    {
        return worst_index;
    }

    return -1;
}
/**
 * @brief Store or update a remote node entry from an accepted announce.
 *
 * Two paths share this function:
 *  - Insert/replace (slot empty or held by a different UID): claim the slot —
 *    copy the UID, reset the sample buffer, latch valid_from_epoch as the
 *    node's activation time, and take the packet's contract as the slot's
 *    promoted state (the comment in the body says why that matters).
 *  - Update (same UID): the identity fields are left untouched; in particular
 *    valid_from_epoch is deliberately NOT overwritten. The sender refreshes
 *    valid_from to "next epoch" in every announce, so taking it on updates
 *    pushed established nodes back into the future for the rest of each
 *    epoch — a visibility flicker that emptied the schedule and the member
 *    count between each peer's first announce and the epoch boundary
 *    (found via the e17 rapid-poll sawtooth, 2026-07-11).
 *
 * Both paths refresh last_seen_epoch (liveness) from the ARRIVAL grid g and
 * append the contract fields (priority, duration, period) to the per-epoch
 * sample buffer -- up to BERPS_SUBEPOCH_COUNT copies, and only while the
 * arrival epoch is the epoch in use; the epoch-boundary mode vote promotes
 * the majority sample, so one garbled packet cannot poison the schedule.
 *
 * @param index Index in the membership table to store into.
 * @param p     Accepted announce packet containing the node state.
 * @param g     Grid at the packet's ARRIVAL instant (not the wake grid).
 */
static void berps_store_node(int index, const berps_announce_packet_t *p, const berps_grid_t *g)
{
    /* valid_from is an activation time: latch it when the node is inserted
       (or replaced by a different UID), but never let the sender's rolling
       per-epoch refresh push an already-active node back into the future --
       that gate-flicker made every peer invisible for most of each epoch. */
    if (!g_nodes[index].active || memcmp(g_nodes[index].uid, p->node_id, BERPS_UID_LEN) != 0)
    {
        memcpy(g_nodes[index].uid, p->node_id, BERPS_UID_LEN);
        g_nodes[index].sample_count = 0;
        g_nodes[index].valid_from_epoch = p->valid_from_epoch;
        /* The claiming packet's contract is the slot's promoted state right
           away. Normally the boundary vote overwrites it before the node
           turns visible (valid_from gates it until the next epoch), but a
           copy drained AFTER its epoch's boundary vote -- the late-join case
           the announce FIFO exists for -- turns visible at this very wake,
           and without this it would enter the schedule with zeroed fields
           (priority 0 = highest, width 0). */
        g_nodes[index].priority = p->priority;
        g_nodes[index].estimated_duration_ticks = p->estimated_duration_ticks;
        g_nodes[index].period_cycles = p->period_cycles;
    }

    /* Liveness credited to the epoch the copy ARRIVED in (g is the arrival
       grid): epoch_update ages this against g_epoch_in_use, and a
       boundary-crossing copy earns its sender exactly its arrival epoch,
       not the later epoch of the wake that drained it. */
    g_nodes[index].last_seen_epoch = g->epoch;

    /* Vote only in the epoch the copy arrived in: once g_epoch_in_use has
       moved on, that epoch's vote is already promoted, and smuggling the
       sample into the NEXT epoch's buffer would let one late copy skew a
       vote it never belonged to. */
    if (g->epoch == g_epoch_in_use &&
        g_nodes[index].sample_count < BERPS_SUBEPOCH_COUNT)
    {
        berps_epoch_sample_t *s = &g_nodes[index].samples[g_nodes[index].sample_count++];
        s->priority = p->priority;
        s->estimated_duration_ticks = p->estimated_duration_ticks;
        s->period_cycles = p->period_cycles;
    }

    g_nodes[index].active = true;
}

/**
 * @brief Process one queued BERPS announce packet (non-blocking).
 *
 * Pops at most one stamped announce from the arrival FIFO (filled by the
 * Ethernet receive hook) and books it against the epoch it ARRIVED in:
 * the raw arrival stamp is corrected with the current clock offset and
 * mapped through berps_grid_at(). A copy that sat queued across a cycle
 * wake or an epoch boundary -- the sender's own slot spin can starve the
 * network threads for a full slot width -- is judged exactly as if it had
 * been processed on arrival, which closes the join-window race (every
 * rejoin burst in t114/t119/t131 traced to wake-grid booking).
 *
 *  - rejects packets with bad length, magic, or version
 *  - ignores this node's own announce
 *  - rejects packets whose epoch number differs from the ARRIVAL epoch
 *    by more than BERPS_EPOCH_ACCEPT_TOL (stale / future)
 *  - updates an existing node, or inserts/replaces one (priority, then UID)
 *
 * When the FIFO is empty, the still-bound announce socket is drained to
 * scratch and the copies discarded (the FIFO is the data path; the bound
 * socket only keeps lwIP accepting the port quietly), then NO_PACKET is
 * returned.
 *
 * @param g Wake grid of the calling task. Unused: the arrival stamp is
 *          the epoch authority now; kept so no caller changes.
 * @return Result code describing the poll outcome.
 */
berps_membership_result_t berps_membership_poll(const berps_grid_t *g)
{
    (void)g;

    /* Single caller (the BERPS task), so the staging buffer is static: the
       task runs on a 2 KB stack and this keeps the poll's frame small. */
    static uint8_t buf[BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX];
    uint64_t t_raw;
    uint16_t plen;

    if (!berps_announce_fifo_pop(&t_raw, buf, &plen))
    {
        if (g_sock < 0)
        {
            return BERPS_MEMBERSHIP_SOCKET_ERROR;
        }
        /* FIFO empty: throw away the socket-layer copies so the recvmbox
           never grows. The hook already queued everything that matters. */
        while (recvfrom(g_sock, buf, sizeof(buf), MSG_DONTWAIT, NULL, NULL) >= 0)
        {
        }
        return BERPS_MEMBERSHIP_NO_PACKET;
    }

    if (plen != sizeof(berps_announce_packet_t))
    {
        return BERPS_MEMBERSHIP_INVALID_PACKET;
    }

    berps_announce_packet_t p;
    memcpy(&p, buf, sizeof(p));

    if (p.magic != BERPS_PACKET_MAGIC)
    {
        return BERPS_MEMBERSHIP_INVALID_PACKET;
    }

    if (p.version != BERPS_PACKET_VERSION)
    {
        return BERPS_MEMBERSHIP_INVALID_VERSION;
    }

    if (p.tick_centi_us != (uint16_t)BERPS_TICK_EFF_CENTI_US)
    {
        return BERPS_MEMBERSHIP_INVALID_VERSION; /* mixed pitch or mixed build */
    }

    if (memcmp(p.node_id, g_my_uid, BERPS_UID_LEN) == 0)
    {
        return BERPS_MEMBERSHIP_IS_SELF;
    }

    /* The epoch this copy is judged against is the one it ARRIVED in. The
       raw stamp is corrected at drain (not at capture), so a sync step
       between arrival and drain lands both sides on the current fleet
       clock. Sender and receiver both live on the scheduling grid: the
       sender stamps the epoch of the cycle its announce goes out in, we
       compute the epoch of the cycle it ARRIVED in. Same cycle -> equal,
       so zero tolerance only drops a copy whose wire crossing straddled
       an epoch boundary -- the mode vote absorbs that single lost copy. */
    berps_grid_t ag =
        berps_grid_at((uint64_t)((int64_t)t_raw + udp_sync_get_offset_us()));

    uint64_t local_epoch = ag.epoch;
    uint64_t remote_epoch = p.epoch_number;
    uint64_t diff = (remote_epoch > local_epoch) ? (remote_epoch - local_epoch)
                                                 : (local_epoch - remote_epoch);
    if (diff > BERPS_EPOCH_ACCEPT_TOL)
    {
        if (remote_epoch < local_epoch)
        {
            g_stale_count++;
            return BERPS_STALE_NODE;
        }
        g_future_count++;
        return BERPS_FUTURE_NODE;
    }
    /* sanity: a contract that cannot fit alone in one cycle is invalid and
     * would wrap the scheduler's 32-bit slot arithmetic. Zero is valid: the
     * node has nothing to send and holds no slot, but it announces, so it
     * stays a member (2026-09-24). */
    if (p.estimated_duration_ticks > BERPS_CYCLE_DUR)
    {
        return BERPS_MEMBERSHIP_INVALID_PACKET;
    }
    for (int i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (g_nodes[i].active)
        {
            if (memcmp(g_nodes[i].uid, p.node_id, BERPS_UID_LEN) == 0)
            {
                berps_store_node(i, &p, &ag);
#if BERPS_DEBUG
                DBG_PRINT("update node %d epoch=%lu\r\n",
                          i,
                          (unsigned long)p.epoch_number);
#endif
                return BERPS_MEMBERSHIP_OK;
            }
        }
    }
    // else store new node
    int index_replace = berps_find_replace_candidate(&p);

    if (index_replace < 0)
    {
#if BERPS_DEBUG
        DBG_PRINT("membership: node table full, drop prio=%u\r\n", p.priority);
#endif
        // not accepted, all is fine
        return BERPS_MEMBERSHIP_OK;
    }

#if BERPS_DEBUG
    if (g_nodes[index_replace].active)
    {
        DBG_PRINT("replace node %d prio=%u\r\n", index_replace, p.priority);
    }
    else
    {
        DBG_PRINT("new node %d prio=%u\r\n", index_replace, p.priority);
    }
#endif

    berps_store_node(index_replace, &p, &ag);

    return BERPS_MEMBERSHIP_OK;
}

/**
 * @brief Announces rejected as stale since boot (sender epoch behind arrival).
 *
 * One count per copy whose sender-stamped epoch lies before the epoch of the
 * cycle it ARRIVED in. Expected sources: a wire crossing that straddled an
 * epoch boundary, or the EthIf stamp slipping into the next cycle behind
 * this node's own tail slot (the residual join-race corner). Cumulative;
 * read across tasks as one aligned 32-bit word.
 */
uint32_t berps_membership_stale_count(void)
{
    return g_stale_count;
}

/** @brief Announces rejected as future since boot (sender epoch ahead of arrival). */
uint32_t berps_membership_future_count(void)
{
    return g_future_count;
}

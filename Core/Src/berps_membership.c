/**
 * @file berps_membership.c
 * @brief The peer table: what this node knows about the other nodes.
 *
 * One entry per peer, filled from the peers' announces. An entry is a small state machine
 * whose state follows from its fields and the epoch:
 *
 *   FREE ----first accepted announce----> JOINING ----epoch >= valid_from----> MEMBER
 *     ^                                      |                                    |
 *     +----------no announce for a whole epoch (checked at each boundary)--------+
 *
 * With a full table a newcomer that ranks above the lowest-ranking entry (priority, then
 * UID) takes that entry over.
 *
 *   FREE     unused.
 *   JOINING  known, but its contract is not valid yet: not scheduled, not ranked.
 *   MEMBER   in the schedule and in the announce ranking.
 *
 * A peer announces its next contract up to three times per epoch. The copies are collected
 * and, at the epoch boundary, the value most of them agree on becomes the peer's contract.
 * An announce counts for the epoch it ARRIVED in (its arrival is stamped in the driver),
 * and is accepted only if it also says so itself.
 *
 * An announce also carries the sender's time-server status. That is no part of the contract:
 * it goes to the clock plane on arrival, before the epoch is looked at, so a node finds the
 * time server of a fleet whose time line it does not share yet. One bit of it, the change
 * flag, is counted here per peer and epoch: the nodes add the step of a change of the fleet's
 * time after an epoch in which every member announced with the flag.
 *
 * The table is written by the cycle job only. The status task reads the rank and the two
 * rejection counters, the log task the counters.
 */
#include "berps_membership.h"
#include "berps_protocol.h"
#include "berps_announce_fifo.h"

#include "lwip/sockets.h"
#include "lwip/inet.h"

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/** One received copy of a peer's contract. */
typedef struct
{
    uint8_t priority;
    uint32_t width_ticks;
    uint16_t period_cycles;
} berps_epoch_sample_t;

/** One peer. */
typedef struct
{
    uint8_t uid[BERPS_UID_LEN];
    uint8_t priority;                  /* the contract in effect ... */
    uint32_t width_ticks;
    uint64_t last_seen_epoch;          /* epoch of the last accepted announce */
    uint64_t valid_from_epoch;         /* MEMBER from this epoch on; set when the entry is claimed */
    bool active;                       /* false: FREE */
    berps_epoch_sample_t samples[BERPS_SUBEPOCH_COUNT]; /* this epoch's copies of the next contract */
    uint16_t period_cycles;            /* ... its third field */
    uint8_t sample_count;
    uint8_t heard_count;               /* announces booked in this epoch ... */
    uint8_t flag_count;                /* ... and how many of them carried the change flag */
    bool flagged;                      /* the closed epoch: heard, and every announce carried the flag */
} berps_node_t;

static berps_node_t g_nodes[BERPS_MAX_REMOTE_NODES] = {0};
static uint8_t g_my_uid[BERPS_UID_LEN];
static uint64_t g_epoch_in_use = 0; /* the epoch the table's contracts belong to */
static uint64_t g_closed_epoch = 0; /* the epoch before it: the last one the table has closed */
static int g_sock = -1;
static uint32_t g_stale_count = 0;
static uint32_t g_future_count = 0;

/* ------------------------------------------------------------------ entry state */

/**
 * @brief Is this entry a member in the given epoch?
 *
 * @param node  table entry.
 * @param epoch scheduling epoch.
 */
static inline bool peer_is_member(const berps_node_t *node, uint64_t epoch)
{
    return node->active && (node->valid_from_epoch <= epoch);
}

/* ------------------------------------------------------------------ the vote */

/**
 * @brief Do two copies carry the same contract?
 */
static inline bool berps_sample_eq(const berps_epoch_sample_t *a, const berps_epoch_sample_t *b)
{
    return a->priority == b->priority &&
           a->width_ticks == b->width_ticks &&
           a->period_cycles == b->period_cycles;
}

/**
 * @brief The contract most copies agree on.
 *
 * A strict majority wins at once. Without one, the value with the most copies wins, and
 * among equals the one that appeared last. Every node applies the same rule to the same
 * copies, which is what keeps the schedules identical.
 *
 * @param samples the copies.
 * @param count   their number, 0..BERPS_SUBEPOCH_COUNT.
 * @return the winning contract (all zero for count 0).
 */
static berps_epoch_sample_t berps_pick_best_sample(const berps_epoch_sample_t *samples, uint8_t count)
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
        if (used[i])
        {
            continue; /* counted with an earlier copy of the same value */
        }
        uint8_t votes = 0;
        for (uint8_t j = i; j < count; j++)
        {
            if (berps_sample_eq(&samples[i], &samples[j]))
            {
                used[j] = true;
                votes++;
                if (votes * 2U > count)
                {
                    return samples[i];
                }
            }
        }
        if (votes >= best_votes)
        {
            best_votes = votes;
            best_idx = i;
        }
    }
    return samples[best_idx];
}

/* ------------------------------------------------------------------ the epoch boundary */

/**
 * @brief Epoch boundary: free the silent peers, give the others their voted contract.
 *
 * A peer not heard for a whole epoch is freed. A peer with copies gets the voted contract;
 * one heard without a usable copy keeps the contract it has. What the peer's announces of
 * the closed epoch said about the change flag is kept for berps_membership_change_view.
 */
static void berps_membership_epoch_update(void)
{
    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        berps_node_t *node = &g_nodes[i];
        if (!node->active)
        {
            continue;
        }
        uint64_t age = (g_epoch_in_use >= node->last_seen_epoch)
                           ? (g_epoch_in_use - node->last_seen_epoch)
                           : 0U; /* the clock stepped back: not silent */
        if (age > 1U)
        {
            node->active = false;
            continue;
        }
        node->flagged = (node->heard_count > 0U) && (node->flag_count == node->heard_count);
        node->heard_count = 0U;
        node->flag_count = 0U;
        if (node->sample_count > 0)
        {
            berps_epoch_sample_t best = berps_pick_best_sample(node->samples, node->sample_count);
            node->priority = best.priority;
            node->width_ticks = best.width_ticks;
            node->period_cycles = best.period_cycles;
            node->sample_count = 0;
        }
    }
}

/**
 * @brief Cycle job, every cycle: follow the epoch; at a boundary run the update above.
 *
 * @param g grid of the cycle the job runs for. Its epoch is the epoch of the cycle's start,
 *          so every node crosses the boundary with the same cycle.
 */
void berps_membership_advance_cycle(const berps_grid_t *g)
{
    if (g->epoch != g_epoch_in_use)
    {
        g_closed_epoch = g_epoch_in_use;
        g_epoch_in_use = g->epoch;
        berps_membership_epoch_update();
    }
}

/* ------------------------------------------------------------------ announces in */

/** @brief Open the announce queue and the socket bound to the announce port. Called once by the cycle task. */
void berps_membership_init(void)
{
    berps_get_uid(g_my_uid);

    if (g_sock >= 0)
    {
        return;
    }
    berps_announce_fifo_open(); /* from here on the cycle job drains the queue every cycle */

    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sock < 0)
    {
        return;
    }
    int reuse = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(BERPS_ANNOUNCE_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    (void)bind(g_sock, (struct sockaddr *)&addr, sizeof(addr));
}

/**
 * @brief Does a candidate rank above a table entry? Lower priority value first, then lower UID.
 */
static bool berps_node_is_better(uint8_t new_priority, const uint8_t new_uid[BERPS_UID_LEN],
                                 const berps_node_t *old_node)
{
    if (new_priority != old_node->priority)
    {
        return new_priority < old_node->priority;
    }
    return memcmp(new_uid, old_node->uid, BERPS_UID_LEN) < 0;
}

/**
 * @brief Where to put a peer that is not in the table yet.
 *
 * @param p its announce.
 * @return a free entry; with a full table the lowest-ranking entry if the newcomer ranks
 *         above it; else -1.
 */
static int berps_find_replace_candidate(const berps_announce_packet_t *p)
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
        if (berps_node_is_better(g_nodes[worst_index].priority, g_nodes[worst_index].uid, &g_nodes[i]))
        {
            worst_index = i;
        }
    }
    if (worst_index >= 0 && berps_node_is_better(p->priority, p->node_id, &g_nodes[worst_index]))
    {
        return worst_index;
    }
    return -1;
}

/**
 * @brief Book an accepted announce into a table entry.
 *
 * Claiming an entry (FREE, or held by another peer) sets the peer's valid_from epoch and
 * takes the announce's contract as the contract in effect. Later announces of the same peer
 * never move valid_from. Every announce refreshes the peer's last-seen epoch; it joins the
 * vote only if it arrived in the epoch the table is in.
 *
 * @param index entry.
 * @param p     the announce.
 * @param g     grid of its arrival.
 */
static void berps_store_node(int index, const berps_announce_packet_t *p, const berps_grid_t *g)
{
    berps_node_t *node = &g_nodes[index];

    if (!node->active || memcmp(node->uid, p->node_id, BERPS_UID_LEN) != 0)
    {
        memcpy(node->uid, p->node_id, BERPS_UID_LEN);
        node->sample_count = 0;
        node->valid_from_epoch = p->valid_from_epoch;
        node->priority = p->priority;
        node->width_ticks = p->width_ticks;
        node->period_cycles = p->period_cycles;
        node->heard_count = 0U;
        node->flag_count = 0U;
        node->flagged = false;
    }

    node->last_seen_epoch = g->epoch;

    if (g->epoch == g_epoch_in_use)
    {
        if (node->sample_count < BERPS_SUBEPOCH_COUNT)
        {
            berps_epoch_sample_t *s = &node->samples[node->sample_count++];
            s->priority = p->priority;
            s->width_ticks = p->width_ticks;
            s->period_cycles = p->period_cycles;
        }
        if (node->heard_count < UINT8_MAX)
        {
            node->heard_count++;
            if ((p->time_server & BERPS_TIME_SERVER_CHANGE) != 0U)
            {
                node->flag_count++;
            }
        }
    }

    node->active = true;
}

/**
 * @brief Cycle job: take one announce from the arrival queue and book it.
 *
 * Rejected: wrong size, magic, version, tick pitch or time-server status; the node's own
 * announce; an epoch number that differs from the epoch the announce arrived in; a width
 * above one cycle. The time-server status of every well-formed announce goes to the clock
 * plane first; a node that has no clock yet does nothing more with the announce.
 * With an empty queue the copies the IP stack delivered to the bound socket are discarded.
 *
 * @return what happened; BERPS_MEMBERSHIP_NO_PACKET when the queue is empty.
 */
berps_membership_result_t berps_membership_poll(void)
{
    static uint8_t buf[BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX];
    uint64_t t_raw;
    uint32_t source;
    uint16_t plen;

    if (!berps_announce_fifo_pop(&t_raw, &source, buf, &plen))
    {
        if (g_sock < 0)
        {
            return BERPS_MEMBERSHIP_SOCKET_ERROR;
        }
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
    if (p.version != BERPS_PACKET_VERSION || p.tick_centi_us != (uint16_t)BERPS_TICK_CENTI_US)
    {
        return BERPS_MEMBERSHIP_INVALID_VERSION;
    }
    const uint8_t known_status = BERPS_TIME_SERVER_SOURCE | BERPS_TIME_SERVER_CLAIM | BERPS_TIME_SERVER_CHANGE;
    if (((p.time_server & (uint8_t)~known_status) != 0U) ||
        ((p.time_server & (BERPS_TIME_SERVER_SOURCE | BERPS_TIME_SERVER_CLAIM)) == BERPS_TIME_SERVER_CLAIM))
    {
        return BERPS_MEMBERSHIP_INVALID_PACKET; /* unknown status, or a claim without a server */
    }
    if (memcmp(p.node_id, g_my_uid, BERPS_UID_LEN) == 0)
    {
        return BERPS_MEMBERSHIP_IS_SELF;
    }

    if (p.width_ticks > BERPS_CYCLE_TICKS)
    {
        return BERPS_MEMBERSHIP_INVALID_PACKET;
    }
    udp_sync_time_server_heard(p.node_id, p.priority, source, p.time_server, t_raw);
    if (!udp_sync_startup_done())
    {
        return BERPS_MEMBERSHIP_NO_CLOCK; /* no clock to judge the epoch by */
    }

    /* the arrival time on the shared clock, with the offset in force now */
    berps_grid_t arrival = berps_grid_at((uint64_t)((int64_t)t_raw + udp_sync_get_offset_us()));
    uint64_t diff = (p.epoch_number > arrival.epoch) ? (p.epoch_number - arrival.epoch)
                                                     : (arrival.epoch - p.epoch_number);
    if (diff > BERPS_EPOCH_ACCEPT_TOL)
    {
        if (p.epoch_number < arrival.epoch)
        {
            g_stale_count++;
            return BERPS_STALE_NODE;
        }
        g_future_count++;
        return BERPS_FUTURE_NODE;
    }
    for (int i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (g_nodes[i].active && memcmp(g_nodes[i].uid, p.node_id, BERPS_UID_LEN) == 0)
        {
            berps_store_node(i, &p, &arrival);
            return BERPS_MEMBERSHIP_OK;
        }
    }
    int index = berps_find_replace_candidate(&p);
    if (index >= 0)
    {
        berps_store_node(index, &p, &arrival);
    }
    return BERPS_MEMBERSHIP_OK;
}

/* ------------------------------------------------------------------ the table's readers */

/**
 * @brief Cycle job: the peers that are members in the grid's epoch, as schedule candidates.
 *
 * @param[out] out_nodes receives the members.
 * @param g              grid whose epoch decides membership.
 * @param max_nodes      room in out_nodes.
 * @return number written.
 */
uint32_t berps_membership_get_nodes(berps_node_snapshot_t *out_nodes, const berps_grid_t *g,
                                    uint32_t max_nodes)
{
    uint32_t count = 0;

    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (!peer_is_member(&g_nodes[i], g->epoch))
        {
            continue;
        }
        if (count >= max_nodes)
        {
            break;
        }
        memcpy(out_nodes[count].uid, g_nodes[i].uid, BERPS_UID_LEN);
        out_nodes[count].priority = g_nodes[i].priority;
        out_nodes[count].width_ticks = g_nodes[i].width_ticks;
        out_nodes[count].period_cycles = g_nodes[i].period_cycles;
        count++;
    }
    return count;
}

/**
 * @brief This node's announce rank and the member count.
 *
 * Members are ordered by UID; the rank is the number of member peers with a smaller UID.
 *
 * @param my_uid           this node's UID.
 * @param self_member      whether this node is a member itself (it is then counted).
 * @param g                grid whose epoch decides membership.
 * @param[out] out_members member count (may be NULL).
 * @return the rank; meaningful only if self_member.
 */
uint8_t berps_membership_member_rank(const uint8_t my_uid[BERPS_UID_LEN], bool self_member,
                                     const berps_grid_t *g, uint8_t *out_members)
{
    uint8_t rank = 0;
    uint8_t n = self_member ? 1U : 0U;

    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (!peer_is_member(&g_nodes[i], g->epoch))
        {
            continue;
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
 * @brief Is this node one of the lowest members in the election order of the time servers?
 *
 * @param my_uid      this node's UID.
 * @param my_priority this node's priority.
 * @param g           grid whose epoch decides membership.
 * @param count       how many of the lowest members to look at.
 * @return true if fewer than `count` member peers are lower than this node.
 */
bool berps_membership_is_among_lowest(const uint8_t my_uid[BERPS_UID_LEN], uint8_t my_priority,
                                      const berps_grid_t *g, uint32_t count)
{
    uint32_t lower = 0;

    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        if (peer_is_member(&g_nodes[i], g->epoch) &&
            berps_election_is_lower(g_nodes[i].priority, g_nodes[i].uid, my_priority, my_uid))
        {
            lower++;
        }
    }
    return lower < count;
}

/**
 * @brief Cycle job, first job of an epoch: what the members' announces of the closed epoch
 *        said about a change of the fleet's time.
 *
 * A member peer counts as flagged in an epoch if it was heard in it and every announce heard
 * carried the change flag. A peer that was not heard in it at all is a member for one more
 * epoch and counts as not flagged.
 *
 * @param[out] closed_epoch the epoch that ended.
 * @param[out] peers        member peers in that epoch.
 * @param[out] flagged      how many of them were flagged in it.
 */
void berps_membership_change_view(uint64_t *closed_epoch, uint32_t *peers, uint32_t *flagged)
{
    *closed_epoch = g_closed_epoch;
    *peers = 0U;
    *flagged = 0U;
    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        const berps_node_t *node = &g_nodes[i];
        if (!peer_is_member(node, g_closed_epoch))
        {
            continue;
        }
        (*peers)++;
        if (node->flagged)
        {
            (*flagged)++;
        }
    }
}

/**
 * @brief Cycle job: the fleet has moved to another time line as one; move the table with it.
 *
 * Every stored epoch moves by the same number of epochs. Every peer counts as heard in the
 * epoch the table is in now: that epoch is cut short by the move, and a peer whose announce
 * instants fell into the part that is gone must not look silent at the next boundary.
 *
 * @param delta epochs the time line moved by.
 */
void berps_membership_move_epochs(int64_t delta)
{
    g_epoch_in_use = (uint64_t)((int64_t)g_epoch_in_use + delta);
    g_closed_epoch = (uint64_t)((int64_t)g_closed_epoch + delta);
    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        berps_node_t *node = &g_nodes[i];
        if (node->active)
        {
            node->valid_from_epoch = (uint64_t)((int64_t)node->valid_from_epoch + delta);
            node->last_seen_epoch = g_epoch_in_use;
        }
    }
}

/**
 * @brief Cycle job: the clock has leaped to another time line; forget every peer.
 *
 * What the table holds was heard on the time line the node left. The peers that are on the
 * new one announce again within a sub-epoch.
 */
void berps_membership_forget_peers(void)
{
    for (size_t i = 0; i < BERPS_MAX_REMOTE_NODES; i++)
    {
        g_nodes[i].active = false;
    }
}

/** @brief Announces rejected because their epoch number lay before their arrival epoch. */
uint32_t berps_membership_stale_count(void)
{
    return g_stale_count;
}

/** @brief Announces rejected because their epoch number lay after their arrival epoch. */
uint32_t berps_membership_future_count(void)
{
    return g_future_count;
}

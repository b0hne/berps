/**
 * @file berps_scheduler.c
 * @brief The schedule derivation: from the contracts to the slot offsets of one cycle.
 *
 * Nothing is negotiated per cycle. Every node runs the same pure derivation on the same
 * contracts and gets the same schedule:
 *
 *   1. candidates: the nodes due in the cycle (cycle modulo period), plus the nodes that
 *      were due earlier in this epoch and found the cycle full ("deferred");
 *   2. order: by priority (0 first), then by UID;
 *   3. placement: back to back from the cycle start, in ticks. The first candidate that
 *      does not fit is denied, and so is every one after it: no back-filling.
 *
 * The deferred marks are part of the derivation's state. They are derived from the computed
 * schedule (never from what was really sent) and cleared at every epoch boundary, so all
 * nodes hold the same marks.
 */
#include "berps_scheduler.h"

#include "berps_protocol.h"

#include <stdlib.h>
#include <string.h>

static uint8_t g_deferred_uids[BERPS_MAX_NODES][BERPS_UID_LEN];
static uint32_t g_deferred_count = 0;
static uint32_t g_denied_total = 0;   /* candidates denied, all nodes */
static uint32_t g_deferred_killed = 0; /* deferred marks cleared unserved at an epoch boundary */

/* ------------------------------------------------------------------ order */

/**
 * @brief Schedule order: ascending priority value, then ascending UID.
 */
static int berps_node_cmp(const void *a, const void *b)
{
    const berps_node_snapshot_t *na = a;
    const berps_node_snapshot_t *nb = b;

    if (na->priority != nb->priority)
    {
        return (int)na->priority - (int)nb->priority;
    }
    return memcmp(na->uid, nb->uid, BERPS_UID_LEN);
}

/**
 * @brief Sort candidates into schedule order.
 *
 * @param nodes candidates.
 * @param count their number.
 */
void berps_schedule_sort_nodes(berps_node_snapshot_t *nodes, uint32_t count)
{
    qsort(nodes, count, sizeof(nodes[0]), berps_node_cmp);
}

/* ------------------------------------------------------------------ deferred marks */

/**
 * @brief Index of a UID in the deferred list, or -1.
 */
static int berps_deferred_find(const uint8_t uid[BERPS_UID_LEN])
{
    for (uint32_t i = 0; i < g_deferred_count; i++)
    {
        if (memcmp(g_deferred_uids[i], uid, BERPS_UID_LEN) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

/**
 * @brief Mark a node deferred. A node is deferred or not; marks do not add up.
 */
static void berps_deferred_add(const uint8_t uid[BERPS_UID_LEN])
{
    if (berps_deferred_find(uid) >= 0 || g_deferred_count >= BERPS_MAX_NODES)
    {
        return;
    }
    memcpy(g_deferred_uids[g_deferred_count], uid, BERPS_UID_LEN);
    g_deferred_count++;
}

/**
 * @brief Clear a node's deferred mark.
 */
static void berps_deferred_remove(const uint8_t uid[BERPS_UID_LEN])
{
    int idx = berps_deferred_find(uid);
    if (idx < 0)
    {
        return;
    }
    g_deferred_count--;
    if ((uint32_t)idx != g_deferred_count)
    {
        memcpy(g_deferred_uids[idx], g_deferred_uids[g_deferred_count], BERPS_UID_LEN);
    }
}

/** @brief Epoch boundary: all deferred marks are dropped. */
void berps_schedule_reset_deferred(void)
{
    g_deferred_killed += g_deferred_count;
    g_deferred_count = 0;
}

/**
 * @brief After a build: denied candidates become deferred, placed ones are cleared.
 *
 * @param candidates candidates as given to berps_schedule_build.
 * @param count      their number.
 * @param offsets    the offsets it produced.
 */
void berps_schedule_update_deferred(const berps_node_snapshot_t *candidates, uint32_t count,
                                   const uint32_t *offsets)
{
    for (uint32_t i = 0; i < count; i++)
    {
        if (offsets[i] == BERPS_SCHEDULE_NO_SLOT)
        {
            g_denied_total++;
            berps_deferred_add(candidates[i].uid);
        }
        else
        {
            berps_deferred_remove(candidates[i].uid);
        }
    }
}

/* ------------------------------------------------------------------ candidates */

/**
 * @brief A node's phase within its period.
 *
 * 0 for every node, or with BERPS_HASH_PHASE the FNV-1a hash of its UID modulo the period,
 * which spreads the due cycles of nodes with the same period.
 */
static uint32_t berps_phase(const uint8_t uid[BERPS_UID_LEN], uint16_t period_cycles)
{
#if BERPS_HASH_PHASE
    uint32_t h = 2166136261U;
    for (uint32_t i = 0; i < BERPS_UID_LEN; i++)
    {
        h ^= uid[i];
        h *= 16777619U;
    }
    return h % period_cycles;
#else
    (void)uid;
    (void)period_cycles;
    return 0U;
#endif
}

/**
 * @brief Is a node due in a cycle? Every cycle for period 0 or 1, else when cycle modulo
 *        period equals its phase.
 *
 * @param node  the node.
 * @param cycle the cycle.
 */
static bool berps_schedule_is_due(const berps_node_snapshot_t *node, uint64_t cycle)
{
    if (node->period_cycles <= 1U)
    {
        return true;
    }
    return (cycle % node->period_cycles) == berps_phase(node->uid, node->period_cycles);
}

/**
 * @brief Select a cycle's candidates: the nodes due in it and the deferred ones.
 *
 * @param nodes               all members.
 * @param count               their number.
 * @param cycle               the cycle.
 * @param[out] out_candidates receives the candidates (room for BERPS_MAX_NODES).
 * @return number of candidates.
 */
uint32_t berps_schedule_filter_candidates(const berps_node_snapshot_t *nodes, uint32_t count,
                                          uint64_t cycle, berps_node_snapshot_t *out_candidates)
{
    uint32_t out = 0;

    for (uint32_t i = 0; i < count; i++)
    {
        if (berps_schedule_is_due(&nodes[i], cycle) || berps_deferred_find(nodes[i].uid) >= 0)
        {
            out_candidates[out++] = nodes[i];
        }
    }
    return out;
}

/* ------------------------------------------------------------------ placement */

/**
 * @brief Place the sorted candidates in the cycle.
 *
 * Slots follow each other without gaps and must end BERPS_VMIN_TICKS ticks before the cycle
 * does. From the first candidate that does not fit on, all are denied. A contract of width
 * zero is listed at the running offset, takes no room and is never denied.
 *
 * @param nodes            candidates in schedule order.
 * @param count            their number.
 * @param[out] out_offsets slot offset of each in ticks, or BERPS_SCHEDULE_NO_SLOT.
 * @return the demand of all candidates in ticks, denied ones included; above the cycle
 *         length under overload.
 */
uint32_t berps_schedule_build(berps_node_snapshot_t *nodes, uint32_t count, uint32_t *out_offsets)
{
    uint32_t t = 0;
    uint32_t total = 0;
    bool full = false;

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t width = nodes[i].width_ticks;
        if (width > BERPS_CYCLE_TICKS)
        {
            out_offsets[i] = BERPS_SCHEDULE_NO_SLOT; /* cannot occur: announces this wide are rejected */
        }
        else if (width == 0U)
        {
            out_offsets[i] = t;
            continue;
        }
        else if (!full && (t + width <= BERPS_CYCLE_TICKS - BERPS_VMIN_TICKS))
        {
            out_offsets[i] = t;
            t += width;
        }
        else
        {
            full = true;
            out_offsets[i] = BERPS_SCHEDULE_NO_SLOT;
        }
        total += width;
    }
    return total;
}

/**
 * @brief Find a node's offset in a built schedule.
 *
 * @param nodes           candidates in schedule order.
 * @param count           their number.
 * @param offsets         their offsets.
 * @param my_uid          the node looked for.
 * @param[out] out_offset its offset, or BERPS_SCHEDULE_NO_SLOT if it was denied.
 * @return 0 if the node is a candidate, -1 if not.
 */
int berps_schedule_get_my_offset(berps_node_snapshot_t *nodes, uint32_t count, uint32_t *offsets,
                                 const uint8_t my_uid[BERPS_UID_LEN], uint32_t *out_offset)
{
    for (uint32_t i = 0; i < count; i++)
    {
        if (memcmp(nodes[i].uid, my_uid, BERPS_UID_LEN) == 0)
        {
            *out_offset = offsets[i];
            return 0;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ diagnostics */

/** @brief Candidates denied since boot, all nodes; the same number on every node. */
uint32_t berps_schedule_get_denied_total(void)
{
    return g_denied_total;
}

/** @brief Deferred marks dropped unserved at epoch boundaries. */
uint32_t berps_schedule_get_deferred_killed(void)
{
    return g_deferred_killed;
}

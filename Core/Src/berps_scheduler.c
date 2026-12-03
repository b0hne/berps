
#include "berps_scheduler.h"

#include "berps_membership.h"
#include "berps_protocol.h"

#include <stdlib.h>
#include <string.h>

/**
 * @brief Compare two BERPS nodes for deterministic schedule ordering.
 *
 * Nodes are ordered by:
 *  1. ascending priority(0 highest, 255 lowest)
 *  2. ascending UID as deterministic tie-breaker
 *
 * This guarantees that all BERPS participants reconstruct the same
 * schedule from the same node set without requiring explicit schedule
 * distribution.
 *
 * @param a Pointer to first berps_node_snapshot_t.
 * @param b Pointer to second berps_node_snapshot_t.
 *
 * @return Negative if a should come before b.
 * @return Positive if b should come before a.
 * @return Zero if both nodes are equivalent.
 */
static int berps_node_cmp(const void *a, const void *b)
{
    const berps_node_snapshot_t *na = a;
    const berps_node_snapshot_t *nb = b;

    if (na->priority != nb->priority)
    {
        return (int)na->priority - (int)nb->priority;
    }
    // compare uid alphanumerically
    return memcmp(na->uid, nb->uid, BERPS_UID_LEN);
}

/**
 * @brief Sort BERPS nodes into deterministic schedule order.
 *
 * Nodes are sorted by priority and UID using berps_node_cmp().
 * All participants are expected to perform the same sort operation
 * locally to reconstruct an identical transmission schedule.
 *
 * @param nodes Array of node snapshots to sort.
 * @param count Number of valid entries in the array.
 */
void berps_schedule_sort_nodes(berps_node_snapshot_t *nodes, uint32_t count)
{
    qsort(nodes, count, sizeof(nodes[0]), berps_node_cmp);
}

/* ---- multi-rate: due filter + pending carry-over ------------------------ */

static uint8_t g_pending_uids[BERPS_MAX_NODES][BERPS_UID_LEN];
static uint32_t g_pending_count = 0;
static uint32_t g_denied_total = 0;   /* candidates denied a slot, fleet-wide */
static uint32_t g_pending_killed = 0; /* pendings discarded at epoch boundaries */

/**
 * @brief Find a UID in the pending table.
 *
 * @param uid Node UID to look up.
 * @return Table index, or -1 if not pending.
 */
static int berps_pending_find(const uint8_t uid[BERPS_UID_LEN])
{
    for (uint32_t i = 0; i < g_pending_count; i++)
    {
        if (memcmp(g_pending_uids[i], uid, BERPS_UID_LEN) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

/**
 * @brief Mark a node pending (denied while due; carries to the next cycle).
 *
 * Pending does not stack: a node is either pending or not, so a node denied
 * for longer than its whole period gets no extra credit (late == lost). If
 * the table is full the add is dropped — the node simply retries at its next
 * due cycle, which is the same graceful degradation as a denied slot.
 *
 * @param uid Node UID to mark pending.
 */
static void berps_pending_add(const uint8_t uid[BERPS_UID_LEN])
{
    // already in
    if (berps_pending_find(uid) >= 0)
    {
        return;
    }
    // should never happen
    if (g_pending_count >= BERPS_MAX_NODES)
    {
        return;
    }
    memcpy(g_pending_uids[g_pending_count], uid, BERPS_UID_LEN);
    g_pending_count++;
}

/**
 * @brief Clear a node's pending mark (it received a slot in the schedule).
 *
 * @param uid Node UID to clear.
 */
static void berps_pending_remove(const uint8_t uid[BERPS_UID_LEN])
{
    int idx = berps_pending_find(uid);
    // not found
    if (idx < 0)
    {
        return;
    }
    // overwrite with last element to reduce list size, if not already there
    // skip the copy when removing the last element
    g_pending_count--;
    if ((uint32_t)idx != g_pending_count)
    {
        memcpy(g_pending_uids[idx], g_pending_uids[g_pending_count],
               BERPS_UID_LEN);
    }
}

/**
 * @brief Reset all pending state.
 *
 * Called at every epoch boundary, before the first cycle of the new epoch is
 * scheduled. This bounds the scheduler's history to one epoch: a joining node
 * can reconstruct the exact pending state by replaying the deterministic
 * schedule from the epoch start. The cost is that carry-over does not survive
 * the boundary (a node denied in the last cycle of an epoch waits for its
 * next due cycle) — accepted as bounded, overload-only degradation.
 */
void berps_schedule_reset_pending(void)
{
    g_pending_killed += g_pending_count;
    g_pending_count = 0;
}

/**
 * @brief Fleet-wide slot denials counted from the locally built schedule.
 *
 * Every node computes the same schedule, so this is global admission state
 * observed locally: how many candidate slots (any node) did not fit their
 * cycle. Monotonic since boot.
 */
uint32_t berps_schedule_get_denied_total(void)
{
    return g_denied_total;
}

/**
 * @brief Pending carry-overs discarded at epoch boundaries (late == lost).
 *
 * Each count is a denied node whose retry never happened because the epoch
 * ended first. Monotonic since boot.
 */
uint32_t berps_schedule_get_pending_killed(void)
{
    return g_pending_killed;
}

/**
 * @brief Deterministic announce phase of a node within its period.
 *
 * With BERPS_HASH_PHASE enabled, folds the UID with FNV-1a and reduces it
 * modulo the period, decorrelating due-points of same-period nodes.
 * Consecutive STM32 UIDs differ in few bytes (lot/wafer/x-y coordinates), so
 * a whole-UID hash is used rather than a byte pick. With BERPS_HASH_PHASE
 * disabled all phases are 0 (worst-case alignment: every node's due-points
 * anchor at cycle numbers divisible by its period).
 *
 * @param uid           Node hardware UID.
 * @param period_cycles Node period; must be >= 2 (period 1 has no phase).
 * @return Phase in [0, period_cycles).
 */
// alternative needs testing
static uint32_t berps_phase(const uint8_t uid[BERPS_UID_LEN],
                            uint16_t period_cycles)
{
#if BERPS_HASH_PHASE
    uint32_t h = 2166136261U; /* FNV-1a offset basis */
    for (uint32_t i = 0; i < BERPS_UID_LEN; i++)
    {
        h ^= uid[i];
        h *= 16777619U; /* FNV prime */
    }
    return h % period_cycles;
#else
    (void)uid;
    (void)period_cycles;
    // default for comparison in berps_schedule_is_due
    return 0U;
#endif
}

/**
 * @brief Is this node due to transmit in the given cycle?
 *
 * A node is due when the cycle lands on its period grid
 * (cycle % period == phase). Period <= 1 means every cycle (0 is clamped,
 * guarding against malformed contracts). Since packet v4 the cycle plane
 * carries data only; clock-sync admission lives on the epoch plane.
 *
 * @param node  Node snapshot (period, UID).
 * @param cycle Cycle number the schedule is being built for.
 * @return true if the node must be considered for this cycle's schedule.
 */
bool berps_schedule_is_due(const berps_node_snapshot_t *node, uint64_t cycle)
{
    if (node->period_cycles <= 1U)
    {
        return true;
    }
    return (cycle % node->period_cycles) ==
           berps_phase(node->uid, node->period_cycles);
}

/**
 * @brief Select this cycle's schedule candidates: due nodes plus pending ones.
 *
 * Copies every node that is due in @p cycle or carries a pending mark from an
 * earlier denial into @p out_candidates. The result feeds the existing
 * sort/build pipeline unchanged. Pure function of the shared contract set,
 * the cycle number, and the (epoch-bounded, deterministic) pending state —
 * every node computes the identical candidate list.
 *
 * @param nodes          All active nodes including self.
 * @param count          Number of entries in @p nodes.
 * @param cycle          Cycle number the schedule is being built for.
 * @param[out] out_candidates Buffer of at least BERPS_MAX_NODES entries.
 * @return Number of candidates written.
 */
 uint32_t berps_schedule_filter_candidates(
    const berps_node_snapshot_t *nodes,
    uint32_t count,
    uint64_t cycle,
    berps_node_snapshot_t *out_candidates)
{
    uint32_t out = 0;

    for (uint32_t i = 0; i < count; i++)
    {
        if (berps_schedule_is_due(&nodes[i], cycle) ||
            berps_pending_find(nodes[i].uid) >= 0)
        {
            out_candidates[out++] = nodes[i];
        }
    }
    return out;
}

/**
 * @brief Evolve pending state from a freshly built schedule.
 *
 * Candidates that were denied (BERPS_SCHEDULE_NO_SLOT) become pending and are
 * retried next cycle; candidates that received a slot are cleared. Clearing
 * is based on the computed schedule, not on observed transmissions, so all
 * nodes evolve identical pending state without extra communication.
 *
 * @param candidates Candidate array as passed to berps_schedule_build.
 * @param count      Number of candidates.
 * @param offsets_us Slot offsets produced by berps_schedule_build.
 */
void berps_schedule_update_pending(
    const berps_node_snapshot_t *candidates,
    uint32_t count,
    const uint32_t *offsets_us)
{
    for (uint32_t i = 0; i < count; i++)
    {
        if (offsets_us[i] == BERPS_SCHEDULE_NO_SLOT)
        {
            g_denied_total++;
            berps_pending_add(candidates[i].uid);
        }
        else
        {
            berps_pending_remove(candidates[i].uid);
        }
    }
}

/* The oversized branch in berps_schedule_build() is defensive and currently unreachable. Two
   independent bounds keep it that way: get_estimated_duration() clamps the
   local contract to BERPS_MAX_SLOT_US, and berps_membership_poll rejects a remote
   announce wider than a cycle. Raise the clamp above the cycle and the branch goes
   live, feeding total a claim larger than the schedule it is measured against. */
_Static_assert(BERPS_MAX_SLOT_DUR <= BERPS_CYCLE_DUR,
               "BERPS_MAX_SLOT_US above the cycle makes the oversized branch in "
               "berps_schedule_build reachable");

               /**
 * @brief Build transmission slot offsets for the given cycle
 *          (the cycle in which the schedule executes).
 *
 * The scheduler computes a deterministic transmission timeline from the
 * ordered node list.
 *
 * Slot durations are composed of the node's estimated transmission duration
 * plus a fixed inter-slot guard (BERPS_GUARD_US). The fit check includes the
 * trailing guard, so the guard invariant also holds across the cycle boundary.
 *
 * @param nodes Array of sorted BERPS node snapshots.
 * @param count Number of valid nodes.
 * @param cycle Current BERPS cycle number.
 * @param[out] out_offsets_us Output array receiving slot offsets in microseconds.
 * @return Theoretical total demand in microseconds: every candidate's claim
 *         plus its guard, whether the slot was placed, refused for overflow, or
 *         rejected as oversized; a contract of width zero adds nothing, it
 *         claims nothing. Exceeds BERPS_CYCLE_US when overloaded, and
 *         the gap against the placed total is what makes headroom negative --
 *         dropping denied nodes here would collapse it onto the placed sum and
 *         remove the overload signal entirely.
 */
uint32_t berps_schedule_build(
    berps_node_snapshot_t *nodes,
    uint32_t count,
    uint32_t *out_offsets_us)
{
    uint32_t t = 0;     /* running offset of placed slots */
    uint32_t total = 0; /* theoretical total incl. denied nodes (for reporting) */
    bool full = false;

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t estimated_duration_ticks = nodes[i].estimated_duration_ticks;
        // branch should not be reached
        if (estimated_duration_ticks > BERPS_CYCLE_DUR)
        {
            out_offsets_us[i] = BERPS_SCHEDULE_NO_SLOT;
        }
        /* Width zero: the node has nothing to send and said so (2026-09-24,
           berps_epoch_plane.c, the idle path). It is listed at the running
           offset, takes no time and no guard, adds nothing to the demand, and
           is never denied, full cycle or not: it asks for nothing, and a
           refusal would make it pending and hand it the denial decay's floor,
           a slot it did not ask for. Every board applies this to the same
           announced value, so the digests agree; the node's own cycle task
           arms no slot for it (berps_task.c). */
        else if (estimated_duration_ticks == 0U)
        {
            out_offsets_us[i] = t;
            continue;
        }
        /* fit includes the trailing guard so the final slot keeps a guard
         * gap to the NEXT cycle's first slot — guards hold across the
         * cycle boundary, not just between slots within it */
        else if (!full && (t + estimated_duration_ticks + BERPS_GUARD_DUR <=
                           BERPS_CYCLE_DUR - BERPS_VMIN_DUR))
        {
            out_offsets_us[i] = t;
            t += estimated_duration_ticks + BERPS_GUARD_DUR;
        }
        else
        {
            /* Once one node overflows, all  lower-priority (higher-value) nodes
             * after it are denied too — strict priority, no back-filling into
             *  the gap. */
            full = true;
            out_offsets_us[i] = BERPS_SCHEDULE_NO_SLOT;
        }

        total += estimated_duration_ticks + BERPS_GUARD_DUR;
    }
    return total;
}

/**
 * @brief Find the transmission offset of the local node.
 *
 * Searches the computed schedule for the provided UID and returns
 * the corresponding slot offset.
 *
 * @param nodes Sorted BERPS node snapshot array.
 * @param count Number of valid nodes.
 * @param offsets Computed slot offsets.
 * @param my_uid UID of the local node.
 * @param[out] out_offset Receives the transmission offset in microseconds.
 *
 * @return 0 if the node was found.
 * @return -1 if the UID does not exist in the schedule.
 */
int berps_schedule_get_my_offset(
    berps_node_snapshot_t *nodes,
    uint32_t count,
    uint32_t *offsets,
    const uint8_t my_uid[BERPS_UID_LEN],
    uint32_t *out_offset)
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

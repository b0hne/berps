#include <string.h>
#include <stdbool.h>

#include "berps_protocol.h"

static uint8_t g_uid[BERPS_UID_LEN];
static bool g_uid_ready = false;

/**
 * @brief Read this node's 96-bit hardware UID (cached after first read).
 *
 * Copies the STM32 unique device ID (wafer X/Y, wafer number, lot) from
 * STM32_UID_BASE_ADDRESS into a static cache on first call, then serves all
 * callers from the cache. The UID is BERPS's node identity: ordering
 * tie-breaker, announce-slot rank, and phase hash all derive from it.
 *
 * @param[out] uid Buffer receiving BERPS_UID_LEN bytes.
 */
void berps_get_uid(uint8_t uid[BERPS_UID_LEN])
{
    if (!g_uid_ready)
    {
        const uint32_t *base = (const uint32_t *)STM32_UID_BASE_ADDRESS;

        memcpy(g_uid + 0, &base[0], sizeof(uint32_t));
        memcpy(g_uid + 4, &base[1], sizeof(uint32_t));
        memcpy(g_uid + 8, &base[2], sizeof(uint32_t));

        g_uid_ready = true;
    }

    memcpy(uid, g_uid, BERPS_UID_LEN);
}

uint32_t berps_uid_key(void)
{
    uint8_t uid[BERPS_UID_LEN];
    berps_get_uid(uid);
    uint32_t h = 2166136261u;            /* FNV-1a offset basis */
    for (uint32_t i = 0; i < BERPS_UID_LEN; i++)
    {
        h ^= uid[i];
        h *= 16777619u;                  /* FNV prime */
    }
    return h;
}

/* Per-board config, keyed by the UID hash (berps_uid_key).
   priority: 0 = highest (earliest slot, kept under overload); larger = lower.
   Board 5 (RMA) absent; an unmapped board -> .200, priority 255 (lowest).

   One list, three uses: the table, the range assertions, and the uniqueness
   check below. Add or retire a board here and nowhere else. */
#define BERPS_NODE_LIST     \
    X(0x524D80A4, 101, 0)   \
    X(0x772DEDD5, 102, 1)   \
    X(0x5063650F, 103, 2)   \
    X(0x4E862DD5, 104, 3)   \
    X(0x549AD464, 105, 4)   \
    X(0xFB2B349C, 106, 5)   \
    X(0xE3152B2F, 107, 6)   \
    X(0x96FAD2A6, 108, 7)   \
    X(0x8E9265B4, 109, 8)   \
    X(0xC9F3DD9E, 110, 9)   \
    X(0xC1415974, 111, 10)

typedef struct { uint32_t key; uint8_t octet; uint8_t priority; } berps_node_cfg_t;
static const berps_node_cfg_t g_node_cfg[] = {
#define X(k, o, p) { (k), (o), (p) },
    BERPS_NODE_LIST
#undef X
};

_Static_assert(sizeof(g_node_cfg) / sizeof(g_node_cfg[0]) <= BERPS_MAX_NODES,
               "more mapped boards than the epoch geometry admits");

/* Each entry must stay inside the mappable host range: .100 is the server and
   .200 is the unmapped marker, so a board claiming either would be invisible
   as a fault. Priority 255 is likewise reserved for unmapped. */
#define X(k, o, p)                                                        \
    _Static_assert((o) > 100 && (o) < 200, "host octet outside .101-.199"); \
    _Static_assert((p) < 255, "priority 255 is reserved for unmapped boards");
BERPS_NODE_LIST
#undef X

/* Uniqueness, enforced by the compiler: a switch may not carry two identical
   case labels (C11 6.8.4.2p3), so a duplicated UID key or host octet fails the
   build instead of surfacing as two boards answering to one address. Never
   called; static inline keeps it out of the image and out of -Wunused. */
static inline void berps_cfg_is_unique(uint32_t key, uint8_t octet)
{
    switch (key)
    {
#define X(k, o, p) case (k):
        BERPS_NODE_LIST
#undef X
    default:
        break;
    }
    switch (octet)
    {
#define X(k, o, p) case (o):
        BERPS_NODE_LIST
#undef X
    default:
        break;
    }
}

static const berps_node_cfg_t *berps_find_cfg(void)
{
    uint32_t k = berps_uid_key();
    for (uint32_t i = 0; i < sizeof(g_node_cfg) / sizeof(g_node_cfg[0]); i++)
    {
        if (g_node_cfg[i].key == k)
        {
            return &g_node_cfg[i];
        }
    }
    return NULL;
}

/**
 * @brief Per-board IPv4 address, derived from the hardware UID.
 *
 * Subnet is fixed (BERPS_IP_0..2); the host octet is BERPS_IP_HOST_BASE plus a
 * UID-derived offset, so identical firmware on every board takes a distinct
 * address. Range is .101..200 (avoids the server .100 and broadcast .255).
 * Collision risk over a handful of boards is low but not zero -- verify via
 * the status listener's source-IP column.
 *
 * @param[out] ip Receives the four address octets.
 */
void berps_get_ip(uint8_t ip[4])
{
    const berps_node_cfg_t *c = berps_find_cfg();
    ip[0] = BERPS_IP_0;
    ip[1] = BERPS_IP_1;
    ip[2] = BERPS_IP_2;
    ip[3] = (c != NULL) ? c->octet : 200u;   /* unmapped -> stands out */
}

/* Camera take of 12-01 15:40 (BERPS_SQUEEZE_CUT_CAM2 = 1, set for every image of
   that run): the boards with table priority 1 and 2 swap, so the breathing
   board is the second highest and the second camera the third. 0 = the table. */
#ifndef BERPS_SQUEEZE_CUT_CAM2
#define BERPS_SQUEEZE_CUT_CAM2 0
#endif
uint8_t berps_get_priority(void)
{
    const berps_node_cfg_t *c = berps_find_cfg();
#if BERPS_SQUEEZE_CUT_CAM2
    uint8_t p = (c != NULL) ? c->priority : 255u;
    if (p == 1u)
    {
        p = 2u;
    }
    else if (p == 2u)
    {
        p = 1u;
    }
    return p;
#else
    return (c != NULL) ? c->priority : 255u;    /* unmapped -> lowest */
#endif
}

/**
 * @brief Every grid quantity BERPS derives from one timestamp, in one place.
 *
 * Two grids share the corrected clock, and they answer different questions:
 *
 *   SCHEDULING (cycle-anchored). `epoch` is the epoch owning the CYCLE's
 *   start, not the instant t: a cycle straddling an epoch boundary belongs
 *   wholly to the epoch its start lies in. Every node computes the same
 *   cycle for any instant inside it, so every node computes the same epoch,
 *   whatever its slot offset. Everything compared across nodes or across
 *   tasks lives here: contract activation, membership promotion and
 *   liveness, valid_from gates, the announce staleness check. Deriving
 *   these from t itself cost 3.17 % digest divergence on e213 -- one cycle
 *   per epoch boundary, the fleet split two ways by wake phase.
 *
 *   ANNOUNCE CADENCE (wall-clock). `wall_epoch` and the sub-epoch fields
 *   partition each wall-clock epoch into SUBEPOCH_COUNT announce windows.
 *   They time the epoch plane's sends and nothing else; they are never
 *   compared against `epoch` and never sent to a peer as an epoch number.
 *
 * The sub-epochs nest exactly: the remainder of EPOCH_US / SUBEPOCH_COUNT
 * goes to the LAST sub-epoch of each epoch (2 us today; the scheme tolerates
 * arbitrary remainders), so the last one ends exactly at the epoch's end and
 * the absolute `subepoch` index advances by exactly SUBEPOCH_COUNT per
 * epoch. The old free-running t / SUBEPOCH_US grid gained 2 us on the epoch
 * grid every epoch and wrapped their relative phase every 11.6 hours.
 *
 * @param t_us Corrected-clock timestamp in microseconds.
 * @return All grid indices and bounds for the instant t_us.
 */
berps_grid_t berps_grid_at(uint64_t t_us)
{
    berps_grid_t g;

    g.cycle = t_us / (uint64_t)BERPS_CYCLE_US;
    g.cycle_start_us = g.cycle * (uint64_t)BERPS_CYCLE_US;
    g.epoch = g.cycle_start_us / (uint64_t)BERPS_EPOCH_US;

    g.wall_epoch = t_us / (uint64_t)BERPS_EPOCH_US;
    uint64_t wall_start = g.wall_epoch * (uint64_t)BERPS_EPOCH_US;
    uint64_t s = (t_us - wall_start) / (uint64_t)BERPS_SUBEPOCH_US;
    if (s >= BERPS_SUBEPOCH_COUNT) /* remainder tail -> still the last one's */
    {
        s = BERPS_SUBEPOCH_COUNT - 1U;
    }
    g.subepoch = g.wall_epoch * (uint64_t)BERPS_SUBEPOCH_COUNT + s;
    g.subepoch_start_us = wall_start + s * (uint64_t)BERPS_SUBEPOCH_US;
    g.subepoch_end_us = (s == BERPS_SUBEPOCH_COUNT - 1U)
                            ? wall_start + (uint64_t)BERPS_EPOCH_US
                            : g.subepoch_start_us + (uint64_t)BERPS_SUBEPOCH_US;
    return g;
}

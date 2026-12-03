#include <string.h>
#include <stdbool.h>

#include "berps_protocol.h"

static uint8_t g_uid[BERPS_UID_LEN];
static bool g_uid_ready = false;

/**
 * @brief This node's identity: the chip's 96-bit unique ID. The only chip-specific identity code.
 *
 * @param[out] uid receives BERPS_UID_LEN bytes.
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

/** @brief 32-bit FNV-1a hash of the UID: the short name of a node in tables and logs. */
uint32_t berps_uid_key(void)
{
    uint8_t uid[BERPS_UID_LEN];
    berps_get_uid(uid);
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < BERPS_UID_LEN; i++)
    {
        h ^= uid[i];
        h *= 16777619u;
    }
    return h;
}

/* The boards of the fleet: UID key, host octet of the IP address, priority (0 = highest).
   A board that is not listed gets priority 255 and an address from .200 to .249, picked by
   its UID key. */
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

/* .100 is the sink; .200 to .249 and priority 255 mark an unlisted board. */
#define X(k, o, p)                                                        \
    _Static_assert((o) > 100 && (o) < 200, "host octet outside .101-.199"); \
    _Static_assert((p) < 255, "priority 255 is reserved for unmapped boards");
BERPS_NODE_LIST
#undef X

/* Never called: a duplicated key or octet in the list makes two equal case labels, which
   does not compile. */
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

/** @brief This board's entry in the list, or NULL. */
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
 * @brief This board's IPv4 address: the fixed subnet plus the host octet of its list entry.
 *
 * @param[out] ip receives the four octets.
 */
void berps_get_ip(uint8_t ip[4])
{
    const berps_node_cfg_t *c = berps_find_cfg();
    ip[0] = BERPS_IP_0;
    ip[1] = BERPS_IP_1;
    ip[2] = BERPS_IP_2;
    ip[3] = (c != NULL) ? c->octet : (uint8_t)(200u + (berps_uid_key() % 50u));
}

/** @brief This board's priority from the list; 0 = highest, 255 = not listed. */
uint8_t berps_get_priority(void)
{
    const berps_node_cfg_t *c = berps_find_cfg();
    return (c != NULL) ? c->priority : 255u;
}

/**
 * @brief The election order of the time servers: is node A lower than node B?
 *
 * The lowest node wins an election. Lower means the lower priority, which is the larger
 * priority value; among equal priorities the smaller UID.
 *
 * @param priority_a priority of A.
 * @param uid_a      UID of A.
 * @param priority_b priority of B.
 * @param uid_b      UID of B.
 * @return true if A is lower than B.
 */
bool berps_election_is_lower(uint8_t priority_a, const uint8_t uid_a[BERPS_UID_LEN],
                             uint8_t priority_b, const uint8_t uid_b[BERPS_UID_LEN])
{
    if (priority_a != priority_b)
    {
        return priority_a > priority_b;
    }
    return memcmp(uid_a, uid_b, BERPS_UID_LEN) < 0;
}

/**
 * @brief Every grid index of one instant.
 *
 * Two grids share the clock and answer different questions:
 *
 *  - Scheduling: `cycle`, and `epoch` = the epoch the CYCLE STARTS in. A cycle that straddles
 *    an epoch boundary belongs wholly to the epoch of its start, so every node gets the same
 *    epoch for the same cycle. Everything compared between nodes uses this epoch: contract
 *    hand-over, membership, the epoch number in an announce.
 *  - Announce timing: `wall_epoch` and the sub-epoch fields divide each wall-clock epoch into
 *    BERPS_SUBEPOCH_COUNT announce windows. The last one takes the division remainder, so
 *    the windows nest exactly into epochs.
 *
 * @param t_us corrected time in microseconds.
 * @return the indices and bounds for t_us.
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
    if (s >= BERPS_SUBEPOCH_COUNT) /* the remainder belongs to the last sub-epoch */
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

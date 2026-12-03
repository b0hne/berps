#ifndef BERPS_MEMBERSHIP_H
#define BERPS_MEMBERSHIP_H

#include <stdint.h>
#include <stdbool.h>

#include "berps_protocol.h"
#include "udp_sync.h"

typedef enum
{
    BERPS_MEMBERSHIP_OK = 0,
    BERPS_MEMBERSHIP_NO_PACKET,
    BERPS_MEMBERSHIP_IS_SELF,
    BERPS_STALE_NODE,
    BERPS_FUTURE_NODE,
    BERPS_MEMBERSHIP_INVALID_PACKET,
    BERPS_MEMBERSHIP_INVALID_VERSION,
    BERPS_MEMBERSHIP_SOCKET_ERROR,

} berps_membership_result_t;

/**
 * @brief Initialize BERPS membership handling.
 */
void berps_membership_init(void);

/**
 * @brief Advance the local membership cycle.
 *
 * @warning Call from the BERPS task only: drives epoch maintenance
 * 
 * Samples the clock-derived cycle and runs epoch maintenance when
 * the epoch index changes. Called once per task wake. */
uint64_t berps_membership_advance_cycle(const berps_grid_t *g);


/**
 * @brief Process one queued BERPS announce packet (non-blocking).
 *
 * Announces are stamped on arrival by the Ethernet receive hook and popped
 * here one per call; each is booked against the epoch it ARRIVED in, so
 * drain latency (slot spin, missed wakes) can no longer stale a live copy.
 *
 * @param g Wake grid (unused; kept so callers are unchanged).
 * @return Result code describing the poll outcome.
 */
berps_membership_result_t berps_membership_poll(const berps_grid_t *g);


/**
 * @brief Copy active membership entries into a snapshot buffer.
 *
 * @param[out] out_nodes Destination buffer.
 * @param[in] max_nodes Maximum number of entries to copy.
 *
 * @return Number of copied node snapshots.
 */
uint32_t berps_membership_get_nodes(
    berps_node_snapshot_t *out_nodes,
    const berps_grid_t *g,
    uint32_t max_nodes);


uint8_t berps_membership_member_rank(const uint8_t my_uid[BERPS_UID_LEN],
                                     bool self_member,
                                     const berps_grid_t *g,
                                     uint8_t *out_members);

 /* The epoch the promoted peer contracts belong to, and the cycle the schedule
   is being built for. Use the epoch latch, not a fresh clock read, wherever
   something has to change over at the same instant the peer contracts do. */
uint64_t berps_membership_get_epoch_in_use(void);
uint64_t berps_membership_get_current_cycle(void);

/* Rejection counters for the info channels (status line, :9000 line): copies
   whose sender epoch lay behind / ahead of the epoch they arrived in. */
uint32_t berps_membership_stale_count(void);
uint32_t berps_membership_future_count(void);

#endif

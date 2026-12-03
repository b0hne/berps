/**
 * @file berps_membership.h
 * @brief The peer table (berps_membership.c). Written by the cycle job; the status task reads it.
 */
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
    BERPS_MEMBERSHIP_NO_CLOCK,
} berps_membership_result_t;

void berps_membership_init(void);
void berps_membership_advance_cycle(const berps_grid_t *g);
berps_membership_result_t berps_membership_poll(void);

uint32_t berps_membership_get_nodes(berps_node_snapshot_t *out_nodes, const berps_grid_t *g,
                                    uint32_t max_nodes);
uint8_t berps_membership_member_rank(const uint8_t my_uid[BERPS_UID_LEN], bool self_member,
                                     const berps_grid_t *g, uint8_t *out_members);
bool berps_membership_is_among_lowest(const uint8_t my_uid[BERPS_UID_LEN], uint8_t my_priority,
                                      const berps_grid_t *g, uint32_t count);
void berps_membership_forget_peers(void);
void berps_membership_move_epochs(int64_t delta);
void berps_membership_change_view(uint64_t *closed_epoch, uint32_t *peers, uint32_t *flagged);

uint32_t berps_membership_stale_count(void);
uint32_t berps_membership_future_count(void);

#endif

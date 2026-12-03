/**
 * @file berps_scheduler.h
 * @brief The schedule derivation (berps_scheduler.c). Called from the cycle job only.
 */
#ifndef BERPS_SCHEDULER_H
#define BERPS_SCHEDULER_H

#include <stdint.h>
#include <stdbool.h>

#include "berps_protocol.h"

#define BERPS_SCHEDULE_NO_SLOT 0xFFFFFFFFU
/* 0: every node's phase is 0; 1: the phase is a hash of the UID */
#ifndef BERPS_HASH_PHASE
#define BERPS_HASH_PHASE 0
#endif
uint32_t berps_schedule_filter_candidates(
    const berps_node_snapshot_t *nodes,
    uint32_t count,
    uint64_t cycle,
    berps_node_snapshot_t *out_candidates);

void berps_schedule_update_deferred(
    const berps_node_snapshot_t *candidates,
    uint32_t count,
    const uint32_t *offsets);

void berps_schedule_sort_nodes(
    berps_node_snapshot_t *nodes,
    uint32_t count);

uint32_t berps_schedule_build(
    berps_node_snapshot_t *nodes,
    uint32_t count,
    uint32_t *out_offsets);

int berps_schedule_get_my_offset(
    berps_node_snapshot_t *nodes,
    uint32_t count,
    uint32_t *offsets,
    const uint8_t my_uid[BERPS_UID_LEN],
    uint32_t *out_offset);

void berps_schedule_reset_deferred(void);

uint32_t berps_schedule_get_denied_total(void);
uint32_t berps_schedule_get_deferred_killed(void);

#endif
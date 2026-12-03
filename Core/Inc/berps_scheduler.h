#ifndef BERPS_SCHEDULER_H
#define BERPS_SCHEDULER_H

#include <stdint.h>
#include <stdbool.h>

#include "berps_membership.h"
#include "berps_protocol.h"

#define BERPS_SCHEDULE_NO_SLOT 0xFFFFFFFFU
/* 0: all phases 0 (worst-case alignment, deterministic baseline)
 * 1: FNV-hashed per-UID phases (spreads multi-rate due-points) */
#ifndef BERPS_HASH_PHASE
#define BERPS_HASH_PHASE 0
#endif
bool berps_schedule_is_due(const berps_node_snapshot_t *node, uint64_t cycle);

uint32_t berps_schedule_filter_candidates(
    const berps_node_snapshot_t *nodes,
    uint32_t count,
    uint64_t cycle,
    berps_node_snapshot_t *out_candidates);

void berps_schedule_update_pending(
    const berps_node_snapshot_t *candidates,
    uint32_t count,
    const uint32_t *offsets_us);

void berps_schedule_sort_nodes(
    berps_node_snapshot_t *nodes,
    uint32_t count);

uint32_t berps_schedule_build(
    berps_node_snapshot_t *nodes,
    uint32_t count,
    uint32_t *out_offsets_us);

int berps_schedule_get_my_offset(
    berps_node_snapshot_t *nodes,
    uint32_t count,
    uint32_t *offsets,
    const uint8_t my_uid[BERPS_UID_LEN],
    uint32_t *out_offset);

void berps_schedule_reset_pending(void);

uint32_t berps_schedule_get_denied_total(void);
uint32_t berps_schedule_get_pending_killed(void);

#endif
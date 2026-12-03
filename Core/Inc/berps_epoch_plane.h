/**
 * @file berps_epoch_plane.h
 * @brief The epoch plane: contract, own membership, announces, sync admission (berps_epoch_plane.c).
 */
#ifndef BERPS_EPOCH_PLANE_H
#define BERPS_EPOCH_PLANE_H

#include "berps_protocol.h"
#include <stdint.h>
#include <stdbool.h>

/* tasks and interrupt */
void berps_epoch_plane_init(void);
void berps_epoch_plane_task(void const *arg);
void berps_epoch_plane_wake_isr(void); /* TIM2 CH1 */

/* own membership */
bool berps_epoch_plane_is_member(void);
void berps_epoch_plane_reset_membership(void);
void berps_epoch_plane_move_epochs(int64_t delta);
void berps_epoch_plane_set_announce_rank(uint8_t index, uint8_t count);

/* contract: the cycle job hands over at epoch boundaries and reads the generation in effect */
void berps_epoch_plane_on_epoch_boundary(uint64_t epoch);
void berps_epoch_plane_get_local_node(berps_node_snapshot_t *node);
uint32_t berps_epoch_plane_get_duration_in_effect(void);
uint8_t berps_epoch_plane_get_node_priority_in_effect(void);
void berps_epoch_plane_note_denied(void);

/* demand: the sender reports it, the application sets period and bootstrap width */
void berps_epoch_plane_report_served(uint32_t duration_ticks, uint32_t width);
void berps_epoch_plane_declare_demand(uint32_t demand_ticks);
void berps_epoch_plane_slot_done(void);
uint16_t berps_epoch_plane_set_period_cycles(uint16_t period_cycles);
uint32_t berps_epoch_plane_set_initial_width_us(uint32_t window_us);

/* diagnostics */
uint32_t berps_epoch_plane_get_runtime_last_us(void);
uint32_t berps_epoch_plane_get_overrun_count(void);
uint32_t berps_epoch_plane_get_overrun_max_us(void);
uint32_t berps_epoch_plane_get_graze_count(void);
uint32_t berps_epoch_plane_get_graze_max_us(void);
uint32_t berps_epoch_plane_get_held_for_server(void);

#endif

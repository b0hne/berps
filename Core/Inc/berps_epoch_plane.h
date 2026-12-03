#ifndef BERPS_EPOCH_PLANE_H
#define BERPS_EPOCH_PLANE_H

#include "berps_protocol.h"
#include <stdint.h>

uint8_t berps_epoch_plane_get_node_priority_in_effect(void);
void berps_epoch_plane_set_node_priority_in_effect(uint8_t node_priority);

uint32_t berps_epoch_plane_get_duration_announced(void);

uint16_t berps_epoch_plane_set_period_cycles(uint16_t period_cycles);

uint16_t berps_epoch_plane_get_period_cycles(void);

void berps_epoch_plane_init(void);

// void berps_epoch_plane_announce(void);
void berps_epoch_plane_announce(const berps_grid_t *g);

void berps_epoch_plane_store_runtime(uint32_t duration_ticks);
void berps_epoch_plane_store_runtime_for(uint32_t duration_ticks, uint32_t width);
void berps_epoch_plane_note_denied(void);
void berps_epoch_plane_store_demand(uint32_t demand_ticks); /* no slot: declare what would be sent (the idle path) */

uint32_t berps_epoch_plane_get_estimated_duration(void);

void berps_epoch_plane_get_local_node(berps_node_snapshot_t *node);

void berps_epoch_plane_set_slot(uint8_t index, uint8_t count);

void berps_epoch_plane_task(void const *arg);

uint32_t berps_epoch_plane_get_runtime_last_us(void);

uint32_t berps_epoch_plane_get_overrun_count(void);

uint32_t berps_epoch_plane_get_overrun_max_us(void);

uint32_t berps_epoch_plane_get_buffer_graze_count(void);  /* sends that grazed into the guard */
uint32_t berps_epoch_plane_get_buffer_graze_max_us(void); /* deepest graze into the guard, us */
uint32_t berps_epoch_plane_set_initial_window_us(uint32_t window_us); /* bootstrap width hint */
void berps_epoch_plane_reset_membership();

void berps_epoch_plane_wake_isr(void); /* TIM2 CC1 match -> wake the epoch task */

bool berps_epoch_plane_is_member(void); /* rank-slot holder vs join-window announcer */

uint32_t berps_epoch_plane_get_duration_in_effect(void);
void berps_epoch_plane_slot_done(void);
uint16_t berps_epoch_plane_get_period_cycles_in_effect(void);
void berps_epoch_plane_activate_contract(uint64_t epoch);

#endif
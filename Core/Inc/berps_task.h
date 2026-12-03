/**
 * @file berps_task.h
 * @brief The cycle plane: cycle job, slot timer, send window (berps_task.c).
 */
#ifndef BERPS_TASK_H
#define BERPS_TASK_H

#include <stdint.h>
#include <stdbool.h>
#include "cmsis_os.h"
#include "berps_protocol.h"

/* count u8, pad u8, then per candidate: UID key u32, offset u32, width u32 */
#define BERPS_SCHED_BLOB_MAX (2U + 16U * 12U)

void berps_task(void const *argument);

/* the sender's side of the send window */
void berps_set_sender_task(osThreadId sender);
bool berps_wait_slot_open(uint32_t *remaining_us, uint32_t timeout_ms);
bool berps_can_send(uint32_t *remaining_us);
uint32_t berps_slot_start_lo32(void);
uint32_t berps_slot_open_width_ticks(void);
void berps_sender_tick_wait(uint32_t raw_target);
void berps_note_slot_send(int packets_sent);
void berps_get_schedule_digest(uint64_t *cycle, uint32_t *digest, uint8_t *blob, uint16_t *blob_len);

/* for the epoch task: where sync bursts must not fall */
uint32_t berps_own_slot_offset_us(void);
bool berps_time_server_slot_us(uint32_t *offset_us, uint32_t *width_us);

/* diagnostics */
uint32_t berps_get_denied_count(void);
uint32_t berps_get_granted_count(void);
uint32_t berps_get_zero_width_count(void);
uint32_t berps_get_demand_last_us(void);
int32_t berps_get_headroom_min_us(void);
uint32_t berps_slots_empty(void);
uint32_t berps_slots_missed_closed(void);
uint32_t berps_slots_over_sync(void);
#if BERPS_WAKE_PROBE
int berps_wake_probe_format(char *buf, int len);
int berps_pass_probe_format(char *buf, int len);
#endif

#endif

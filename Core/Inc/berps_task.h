#ifndef BERPS_TASK_H
#define BERPS_TASK_H

#include <stdint.h>
#include <stdbool.h>
#include "cmsis_os.h"

uint32_t berps_get_cycle_us(void);
uint32_t berps_get_slot_start_us(void);
/* Schedule digest + full schedule blob for the cycle last built. The blob is
   the digest made readable: count u8, pad u8, then per candidate uid_key u32,
   offset u32, est u32 -- what the sink diffs when digests disagree, naming
   the disputed entry and both values instead of two opaque hashes. */
#define BERPS_SCHED_BLOB_MAX (2U + 16U * 12U)

#if BERPS_WAKE_PROBE
int berps_wake_probe_format(char *buf, int len);
int berps_pass_probe_format(char *buf, int len);
#endif
void berps_set_schedule_digest(uint64_t cycle, uint32_t digest,
                               const uint8_t *blob, uint16_t blob_len);
void berps_get_schedule_digest(uint64_t *cycle, uint32_t *digest,
                               uint8_t *blob, uint16_t *blob_len);


void berps_task(void const *argument);
void berps_set_slot_start_us(uint32_t slot_start_us);

/* non-blocking: may the app transmit now? writes remaining slot time (us). */
bool berps_can_send(uint32_t *remaining_us);
uint32_t berps_slot_start_lo32(void); /* grid origin: window-open instant, raw lo32 */
uint32_t berps_slot_open_width_dur(void); /* width the open window was opened with, contract units */
uint32_t berps_slots_lost_to_sync(void);
void berps_note_slot_send(int packets_sent);
uint32_t berps_slots_empty(void);
uint32_t berps_lead_ignored_count(void);
uint32_t berps_slots_missed_closed(void); /* timer-paced: slots found closed again on arrival */
uint32_t berps_slots_over_sync(void);

/* blocking: wait until the slot opens (or timeout). lead_us reserved for
 * just-in-time capture (0 today). returns false on timeout. */
bool berps_wait_slot(uint32_t lead_us, uint32_t *remaining_us, uint32_t timeout_ms);
/* timer-paced sender (BERPS_SEND_TIMER_PACED); defined only in such a build */
bool berps_wait_slot_open(uint32_t *remaining_us, uint32_t timeout_ms);
void berps_sender_tick_wait(uint32_t raw_target);

uint32_t berps_get_denied_count(void);   /* cycles due-but-denied, since boot */
uint32_t berps_get_demand_last_us(void); /* last built cycle's demand */
uint32_t berps_get_due_builds(void);     /* builds that granted this node a slot */
int32_t berps_get_headroom_min_us(void); /* worst headroom; negative = overload */
uint32_t berps_get_fill_percent(void);   /* last cycle's demand as % of the cycle; >100 = overload */
uint32_t berps_get_zero_width_count(void); /* builds that listed this node with a contract of width zero */

/* register the sender task so BERPS can wake it when the slot opens. */
void berps_set_sender_task(osThreadId sender);

#endif

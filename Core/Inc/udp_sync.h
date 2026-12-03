/**
 * @file udp_sync.h
 * @brief The clock plane: time base, clock source, time-server election, NTP client and server
 *        (udp_sync.c).
 */
#ifndef UDP_SYNC_H
#define UDP_SYNC_H

#include <stdint.h>
#include <stdbool.h>

#define SYNC_PORT 123 /* NTP */
#ifndef SYNC_ROUNDTRIPS
#define SYNC_ROUNDTRIPS 8 /* exchanges per burst */
#endif
#ifndef BERPS_BUILD_TAG
#define BERPS_BUILD_TAG "e69"
#endif

typedef enum
{
    UDP_SYNC_OK = 0,
    UDP_SYNC_SOCKET_INIT_FAIL,
    UDP_SYNC_SOCKET_SET_FAIL,
    UDP_SYNC_SEND_FAIL,
    UDP_SYNC_RECV_FAIL,
    UDP_SYNC_RESET,
    UDP_SYNC_NO_SERVER /* there was nobody to ask: the node runs on its own clock */
} udp_sync_status_t;

/** What adding the step of a change did to the clock (udp_sync_change_apply). */
typedef enum
{
    UDP_SYNC_CHANGE_NONE = 0, /* no step was added */
    UDP_SYNC_CHANGE_STEPPED,  /* the clock stepped; the epochs the node has stored stay valid */
    UDP_SYNC_CHANGE_MOVED     /* the fleet moved to another time line: the stored epochs move with it */
} udp_sync_change_t;

/* time base */
uint64_t udp_sync_get_raw_time_us(void);
uint32_t udp_sync_get_raw_time_lo32(void);
uint64_t udp_sync_get_corrected_time_us(void);
int64_t udp_sync_get_offset_us(void);
int64_t udp_sync_get_published_offset_us(void);
bool udp_sync_apply_pending_offset(uint64_t epoch);

/* clock source */
bool udp_sync_is_synced(void);
bool udp_sync_clock_is_foreign(void);
bool udp_sync_has_clock(void);
bool udp_sync_is_probing(void);
bool udp_sync_startup_done(void);
bool udp_sync_any_frame_received(void);
bool udp_sync_take_leap(void);

/* time-server election: the cycle job feeds and runs it */
void udp_sync_time_server_heard(const uint8_t uid[12], uint8_t priority, uint32_t address,
                                uint8_t status, uint64_t heard_raw_us);
void udp_sync_elect(bool lowest_member);
uint8_t udp_sync_time_server_status(void);
bool udp_sync_member_server(uint8_t uid[12]);
bool udp_sync_wants_attempt(void);
bool udp_sync_given_retry_due(void);
bool udp_sync_probe_due(void);

/* the change of the fleet's time: one step that all nodes add in the same job */
uint8_t udp_sync_announce_status(uint64_t epoch, bool first_of_epoch, uint8_t members);
void udp_sync_change_on_epoch(uint64_t closed_epoch, uint64_t epoch, uint32_t peers, uint32_t flagged);
udp_sync_change_t udp_sync_change_apply(int64_t *step_us);
bool udp_sync_change_seen(void);

/* this node's time server */
void udp_sync_time_server_init(void);

/* sync ladder */
void udp_sync_ladder_update(void);
bool udp_sync_is_due(void);
bool udp_sync_is_steady(void);

/* sync worker */
void udp_sync_worker(void const *arg);
void udp_sync_request(void);
bool udp_sync_is_busy(void);
bool udp_sync_burst_in_flight(void);
uint32_t udp_sync_result_seq(void);
udp_sync_status_t udp_sync_last_status(void);

/* called by the Ethernet driver for every received frame */
void udp_sync_rx_arrival_hook(const uint8_t *frame, uint16_t len, const uint32_t *isr_stamp_lo32);

/* diagnostics */
uint8_t udp_sync_clock_source(void);
uint8_t udp_sync_server_host(void);
uint8_t udp_sync_change_state(void);
int64_t udp_sync_change_step_us(void);
uint32_t udp_sync_changes_done(void);
uint32_t udp_sync_changes_dropped(void);
uint32_t udp_sync_requests_served(void);
uint32_t udp_sync_request_stamp_miss_count(void);
uint32_t udp_sync_get_sync_count(void);
uint32_t udp_sync_hook_miss_count(void);
uint32_t udp_sync_last_burst_duration_us(void);
int32_t udp_sync_last_rtt_us(void);
int32_t udp_sync_last_rtt_margin_us(void);
int udp_sync_last_n(void);
int32_t udp_sync_last_rtt5_us(void);
int32_t udp_sync_last_doff_us(void);
int udp_sync_rx_stamp_format(char *buf, int len);

#endif

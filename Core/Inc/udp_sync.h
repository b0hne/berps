#ifndef UDP_SYNC_H
#define UDP_SYNC_H

#include <stdint.h>
#include <stdbool.h>

#define SYNC_PORT 123       /* standard NTP */
#ifndef SYNC_ROUNDTRIPS
#define SYNC_ROUNDTRIPS 8     /* min-RTT exchanges per full sync burst */
#endif
#define SYNC_PROBE_FAILS 1 /* one failed burst -> retry with 1-RTT probes */

/* Standard 48-byte NTPv4 packet (RFC 5905), big-endian on the wire.
   Field offsets within the packet: */
#define NTP_PKT_LEN 48U
#define NTP_OFF_ORIGINATE 24U /* server echoes our Transmit field here */
#define NTP_OFF_RECEIVE 32U   /* t2: server receive timestamp */
#define NTP_OFF_TRANSMIT 40U  /* t3: server transmit; carries our t1 in the request */

#ifndef BERPS_BUILD_TAG
#define BERPS_BUILD_TAG "e69" /* bump on every flashed experiment config */
#endif


typedef enum
{
    UDP_SYNC_OK = 0,
    UDP_SYNC_SOCKET_INIT_FAIL,
    UDP_SYNC_SOCKET_SET_FAIL,
    UDP_SYNC_SEND_FAIL,
    UDP_SYNC_RECV_FAIL,
    UDP_SYNC_RESET
} udp_sync_status_t;

udp_sync_status_t udp_sync_run_once(void);

uint64_t udp_sync_get_raw_time_us(void);
uint64_t udp_sync_get_corrected_time_us(void);
int64_t udp_sync_get_offset_us(void);
int64_t udp_sync_get_published_offset_us(void);
bool udp_sync_apply_pending_offset(void);
uint32_t udp_sync_get_sync_count(void);
void udp_sync_worker(void const *arg);
void udp_sync_request(void);
bool udp_sync_is_busy(void);
bool udp_sync_clock_self_set(void); /* no server: running on the local clock */

bool udp_sync_in_holdover(void); /* settled on local clock, probing for a server */
uint32_t udp_sync_result_seq(void);
udp_sync_status_t udp_sync_last_status(void);
uint32_t udp_sync_get_raw_time_lo32(void);
const char *udp_sync_status_str(udp_sync_status_t s);
uint32_t udp_sync_get_estimated_clock_sync_duration_us(void);
bool udp_sync_is_due(void);
bool udp_sync_is_steady(void);
void udp_sync_ladder_update(void);
bool udp_sync_is_synced(void);
bool udp_sync_any_frame_received(void); /* sticky: RX proven alive since boot */
bool udp_sync_clock_established(void);  /* link proven + first burst resolved */
bool udp_sync_last_step_leaped(void);   /* last offset step > one epoch */

// uint64_t berps_first_cycle_of_epoch(uint64_t epoch);
void udp_sync_rx_arrival_hook(const uint8_t *frame, uint16_t len, const uint32_t *isr_stamp_lo32);
int udp_sync_rx_stamp_format(char *buf, int len);
uint32_t udp_sync_hook_miss_count(void);
int32_t udp_sync_last_rtt_us(void);
int32_t udp_sync_last_rtt_margin_us(void);
int udp_sync_last_n(void);
int32_t udp_sync_last_rtt5_us(void);
int32_t udp_sync_last_doff_us(void);
#endif

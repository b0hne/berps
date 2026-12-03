/**
 * @file berps_status.c
 * @brief BERPS operator introspection endpoint (the "late-game debugger").
 *
 * Serves one summary line describing the running node: identity, membership view, clock
 * state, admission statistics. Pull-based: it costs the medium nothing until queried.
 *
 * Transports:
 *  - UDP :3192 — any datagram requests the line; the reply goes unicast to
 *    the requester. Works for a single node (unicast) or the whole fleet
 *    (broadcast to .255): every node answers with its own line, staggered
 *    by announce rank x 2 ms to avoid an all-at-once burst.
 *  - UART — the byte 's' requests the same line on the debug serial port,
 *    for bench access with zero network interference.
 * A request is only ever answered on the transport it arrived on.
 *
 * Design notes:
 *  - The status reply is an unscheduled transmission, a stated exception to
 *    "transmit only in your slot": tiny, rare, best-effort — like the sync
 *    exchange itself.
 *  - The line is append-only key=value text; new keys never break old tools.
 *  - The UART reply can interleave with debug prints (two writers, no lock);
 *    with debug off, the poll is the only UART user.
 */
#include "berps_status.h"
#include "berps_protocol.h"
#include "berps_membership.h"
#include "berps_announce_fifo.h"
#include "berps_epoch_plane.h"
#include "udp_sync.h"
#include "berps_task.h"
#include "berps_scheduler.h"

#include "main.h"
#include "cmsis_os.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include <stdio.h>
#include <string.h>

extern UART_HandleTypeDef huart2;
extern void berps_uart_write(const uint8_t *buf, int len);

#define BERPS_STATUS_RECV_TIMEOUT_MS 100 /* UDP wait per loop pass; bounds UART latency */
#define BERPS_STATUS_STAGGER_MS 2        /* per-rank reply delay on UDP */

static volatile bool g_uart_req = false; /* set in IRQ context, cleared by the task */
static uint8_t g_uart_rx_byte;

void berps_status_uart_rx_init(void)
{
    HAL_UART_Receive_IT(&huart2, &g_uart_rx_byte, 1);
}

/**
 * @brief UART RX complete: latch a status request, re-arm reception.
 *
 * Runs in interrupt context: only sets a flag (no RTOS calls, no I/O).
 * Any byte other than the request character is discarded.
 */
void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART2)
    {
        if (g_uart_rx_byte == BERPS_STATUS_UART_REQ)
        {
            g_uart_req = true;
        }
        HAL_UART_Receive_IT(&huart2, &g_uart_rx_byte, 1);
    }
}

/**
 * @brief UART error: clear and re-arm so reception survives line noise.
 *
 * Without this, a single framing/overrun error (e.g. a floating RX line
 * during cable swaps) would silently stop interrupt reception for good.
 */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART2)
    {
        HAL_UART_Receive_IT(&huart2, &g_uart_rx_byte, 1);
    }
}

/**
 * @brief Serialize the status summary into one key=value text line.
 *
 * The single serializer behind both transports. Keys are append-only:
 * new fields go at the end (before b=), old tools keep parsing.
 *
 * Fields:
 *   stat      line type marker (distinguishes from :9000 sync lines)
 *   k         FNV-1a hash of the 96-bit UID; join key across all logs
 *   pri       configured priority (0 = highest .. 255 = lowest/unmapped)
 *   rank      announce rank among members; for a non-member the reply
 *             stagger falls back to a UID-derived value
 *   n         member count, including self when mem=1
 *   ep        current epoch number
 *   mem       1 = holds a rank slot; 0 = announcing in the join window
 *   sync      1 = the clock comes from a time server, the given one or a member's;
 *             0 on the node's own clock (see tsrc)
 *   steady    1 = sync interval relaxed past one epoch (acquisition done)
 *   hold      1 = the server asked last did not answer; stays 1 on a node that then
 *             runs on its own clock
 *   scnt      successful sync bursts since boot
 *   est       announced data-slot width us (max measured + buffer);
 *             what the fleet reserves for this node
 *   hookmiss  sync replies the ISR hook failed to stamp (fallback t4);
 *             nonzero means degraded timestamping
 *   nberr     lwIP netbuf pool allocation failures; 0 expected
 *   stale     announces rejected: sender epoch behind the arrival epoch
 *   fut       announces rejected: sender epoch ahead of the arrival epoch
 *   qdrop     announces the arrival FIFO refused (full/oversize); 0 expected
 *   deny      cycles this node was a candidate but got no slot
 *   fdeny     fleet-wide denials, from the locally built schedule
 *   pkill     deferred marks dropped unserved at epoch boundaries (late == lost)
 *   dem       last built cycle's demand us (> cycle length = overload)
 *   hdrm      worst headroom since boot us (negative = overload happened)
 *   due       cycles this node was a candidate and got a slot
 *   used      last measured slot runtime us
 *   ovr/ovrmax  zone-2 alarms: sends past width + graze cap / worst excess us
 *   bcnt/bmax   sends past the slot width within the graze cap / deepest graze us
 *   esl       slots taken but 0 packets sent (payload-path stall)
 *   lts       reserved key of the line format, always 0
 *   tsrc      clock source: 0 none yet, 1 the given time server, 2 a member's time
 *             server, 3 the node's own timer, 4 a server clock that was given up
 *   tsrv      time-server status the node declares in its announces: 0 does not serve;
 *             1, 2, 3 serves with its clock from the given server, a member, itself;
 *             plus 4 if it claims to be the time server (the change flag of the announce is
 *             not part of it, see tchg)
 *   tsip      last octet of the server the node asks for the time, 0 = nobody
 *   tchg      the node's part in a change of the fleet's time: 0 none, 1 it leads (2 with its
 *             flag up), 3 it follows (4 with its flag up), 5 it has noticed a step of the
 *             given server's time
 *   tcn       steps of such a change the node has added to its clock
 *   b         build tag
 *
 * Note: the membership rank/count read crosses tasks without a lock — for
 * a debugger a momentarily stale view is acceptable.
 *
 * @param buf  Output buffer.
 * @param len  Buffer size.
 * @param[out] out_rank This node's announce rank (for the reply stagger).
 * @return Line length in bytes (excluding the NUL), or 0 on error.
 */
static int berps_status_fill(char *buf, size_t len, uint8_t *out_rank)
{
    berps_grid_t grid = berps_grid_at(udp_sync_get_corrected_time_us());
    uint8_t my_uid[BERPS_UID_LEN];
    berps_get_uid(my_uid);
    bool mem = berps_epoch_plane_is_member();
    uint8_t members = 0;
    uint8_t rank = berps_membership_member_rank(my_uid, mem, &grid, &members);
    if (out_rank != NULL)
    {
        *out_rank = mem ? rank : (uint8_t)(berps_uid_key() % 8U);
    }

    int n = snprintf(buf, len,
                     "stat k=%08lX pri=%u rank=%u n=%u ep=%lu "
                     "sync=%d steady=%d hold=%d scnt=%lu est=%lu hookmiss=%lu nberr=%lu stale=%lu fut=%lu qdrop=%lu "
                     "deny=%lu fdeny=%lu pkill=%lu dem=%lu hdrm=%ld due=%lu "
                     "used=%lu ovr=%lu ovrmax=%lu bcnt=%lu bmax=%lu esl=%lu lts=%lu mem=%d "
                     "tsrc=%u tsrv=%u tsip=%u tchg=%u tcn=%lu b=%s\r\n",
                     (unsigned long)berps_uid_key(),
                     (unsigned)berps_epoch_plane_get_node_priority_in_effect(),
                     (unsigned)rank,
                     (unsigned)members,
                     (unsigned long)grid.epoch,
                     (int)udp_sync_is_synced(),
                     (int)udp_sync_is_steady(),
                     (int)udp_sync_is_probing(),
                     (unsigned long)udp_sync_get_sync_count(),
                     (unsigned long)BERPS_TICKS_TO_US(
                         berps_epoch_plane_get_duration_in_effect()),
                     (unsigned long)udp_sync_hook_miss_count(),
                     (unsigned long)lwip_stats.memp[MEMP_NETBUF]->err,
                     (unsigned long)berps_membership_stale_count(),
                     (unsigned long)berps_membership_future_count(),
                     (unsigned long)berps_announce_fifo_drop_count(),
                     (unsigned long)berps_get_denied_count(),
                     (unsigned long)berps_schedule_get_denied_total(),
                     (unsigned long)berps_schedule_get_deferred_killed(),
                     (unsigned long)berps_get_demand_last_us(),
                     (long)berps_get_headroom_min_us(),
                     (unsigned long)berps_get_granted_count(),
                     (unsigned long)berps_epoch_plane_get_runtime_last_us(),
                     (unsigned long)berps_epoch_plane_get_overrun_count(),
                     (unsigned long)berps_epoch_plane_get_overrun_max_us(),
                     (unsigned long)berps_epoch_plane_get_graze_count(),
                     (unsigned long)berps_epoch_plane_get_graze_max_us(),
                     (unsigned long)berps_slots_empty(),
                     0UL,
                     (int)mem,
                     (unsigned)udp_sync_clock_source(),
                     (unsigned)udp_sync_time_server_status(),
                     (unsigned)udp_sync_server_host(),
                     (unsigned)udp_sync_change_state(),
                     (unsigned long)udp_sync_changes_done(),
                     BERPS_BUILD_TAG);

    return (n > 0 && n < (int)len) ? n : 0;
}

void berps_status_task(void const *argument)
{
    (void)argument;
    int sock = -1;
    char line[384]; /* full line with grown counters ~270 B; fill mutes on overflow */

    for (;;)
    {
        /* (re)create the socket; retry instead of dying so the endpoint
           survives early-boot races with the network stack */
        if (sock < 0)
        {
            sock = socket(AF_INET, SOCK_DGRAM, 0);
            if (sock < 0)
            {
                osDelay(1000);
                continue;
            }
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = BERPS_STATUS_RECV_TIMEOUT_MS * 1000;
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons(STATUS_PORT);
            addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
            {
                closesocket(sock);
                sock = -1;
                osDelay(1000);
                continue;
            }
        }

        /* UDP: any datagram = request; reply unicast to its source */
        uint8_t req[16];
        struct sockaddr_in client;
        socklen_t client_len = sizeof(client);
        int n = recvfrom(sock, req, sizeof(req), 0,
                         (struct sockaddr *)&client, &client_len);
        if (n > 0)
        {
            uint8_t rank = 0;
            int len = berps_status_fill(line, sizeof(line), &rank);
            if (len > 0)
            {
                osDelay((uint32_t)rank * BERPS_STATUS_STAGGER_MS);
                sendto(sock, line, len, 0,
                       (struct sockaddr *)&client, client_len);
            }
        }

        /* UART: flag set by the RX interrupt; reply on the wire it came in */
        if (g_uart_req)
        {
            g_uart_req = false;
            int len = berps_status_fill(line, sizeof(line), NULL);
            if (len > 0)
            {
                berps_uart_write((uint8_t *)line, len);
            }
        }
    }
}

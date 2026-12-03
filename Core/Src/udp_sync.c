/**
 * @file udp_sync.c
 * @brief BERPS clock plane: timebase, NTP sync client, and grid derivation.
 *
 * Everything time lives here; no other module reads a hardware timer.
 *
 * Responsibilities:
 *  - raw timebase: TIM2 free-running 1 MHz counter, extended to 64 bit
 *  - corrected time: raw + offset, the fleet-shared clock
 *  - grid indices: cycle / epoch / sub-epoch, derived as corrected_time
 *    divided by the period, so synced nodes agree by construction
 *  - NTP client: burst of SYNC_ROUNDTRIPS exchanges per sync, minimum-RTT
 *    sample selected (udp_sync_run_once)
 *  - RX arrival hook: t4 latched in the driver's receive path, ahead of the
 *    socket layer, so worker scheduling latency cannot bias the offset
 *  - interval ladder: adaptive sync cadence in raw microseconds
 *    (udp_sync_ladder_update / udp_sync_is_due)
 *
 * Threading:
 *  - udp_sync_worker runs the blocking burst; woken by udp_sync_request()
 *    (epoch-plane task at steady state, berps_task during acquisition)
 *  - udp_sync_rx_arrival_hook runs in the EthIf thread per received frame
 *  - getters are called from several tasks; 64-bit state is read under
 *    critical sections (64-bit reads are not atomic on this core)
 */
#include "udp_sync.h"
#include "berps_protocol.h"
#include "berps_announce_fifo.h"

#include "cmsis_os.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "lwip/netif.h"
#include "lwip/etharp.h"
#include "lwip/stats.h"
#include <errno.h>

extern struct netif gnetif;

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BERPS_DEBUG 0
#define SYNC_MAX_MISSES 3
#define SYNC_RECV_TIMEOUT_US 50000 /* 50 ms receive timeout: bounds one failed exchange's wait; dominates degraded-burst duration */

extern TIM_HandleTypeDef htim2;
extern ETH_HandleTypeDef heth;

#if BERPS_DEBUG
extern void berps_uart_write(const uint8_t *buf, int len);

#define DBG_PRINT(fmt, ...)                             \
    do                                                  \
    {                                                   \
        char buf[128] = {0};                            \
        snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
        int len = (int)strlen(buf);                     \
        berps_uart_write((uint8_t *)buf, len);          \
    } while (0)
#else
#define DBG_PRINT(...)
#endif

#if BERPS_DEBUG
/**
 * @brief One-line snapshot of the lower network layers, for sync debugging.
 *
 * Localises a stuck sync without depending on the Ethernet RX path itself:
 *  - link: is the PHY link up
 *  - arp:  ARP-table index of the server MAC (>=0 resolved, -1 not) — a
 *          unicast request cannot leave until this resolves
 *  - rx:   link-layer frames received since boot — separates a dead RX path
 *          (never increases) from a merely-unreachable server (keeps rising)
 *
 * Printed over UART, which is independent of the link under test.
 *
 * @param server_ip Server IPv4 address in network byte order.
 */
static void udp_sync_dbg_probe(void)
{
    char ipbuf[16];

    ip4addr_ntoa_r(netif_ip4_addr(&gnetif), ipbuf, sizeof(ipbuf));
    DBG_PRINT("dbg: ip=%s link=%d up=%d dmasr=%08lX synced=%d rxstate=%lu missed=%lu crcerr=%lu alignerr=%lu spd=%lu dup=%lu rxuni=%lu nberr=%lu\r\n",

              ipbuf,
              netif_is_link_up(&gnetif),
              netif_is_up(&gnetif),
              (unsigned long)heth.Instance->DMASR,
              udp_sync_is_synced(),
              (unsigned long)((heth.Instance->DMASR >> 17) & 0x7U),
              (unsigned long)(heth.Instance->DMAMFBOCR & 0xFFFF),
              (unsigned long)heth.Instance->MMCRFCECR,
              heth.Instance->MMCRFAECR,
              (unsigned long)((heth.Instance->MACCR >> 14) & 1U), /* 1=100M, 0=10M */
              (unsigned long)((heth.Instance->MACCR >> 11) & 1U), /* 1=full, 0=half */
              (unsigned long)heth.Instance->MMCRGUFCR,            /* good unicast frames at MAC */
              (unsigned long)lwip_stats.memp[MEMP_NETBUF]->err);  /* netbuf alloc failures */
}
#endif

static volatile uint32_t g_last_sync_duration_us = 0;
static volatile bool g_have_sync = false;
static volatile bool g_any_frame_received = false; /* sticky: first inbound frame, ever */
static volatile bool g_first_burst_done = false;   /* worker has completed >=1 burst */
static volatile bool g_last_step_leaped = false;   /* last applied offset moved the clock > one epoch */

static volatile int32_t g_last_rtt_us = 0;
static volatile int32_t g_last_rtt_margin_us = 0;
static volatile int g_last_n = 0;

static volatile int32_t g_last_rtt5_us = 0; /* best RTT among the first 5 exchanges */
static volatile int32_t g_last_doff_us = 0; /* offset(min of 8) - offset(min of 5) */

/* ---- Adaptive sync-interval ladder (due/steady policy) ----
   Denominated in microseconds of raw local time: the right interval is set
   by drift physics (ppm x seconds vs the guard budget), not by cycle or
   epoch geometry. Raw, not corrected, so offset steps at sync can never
   perturb due-ness. */
#define SYNC_LADDER_MIN_US BERPS_EPOCH_US             /* fast rung: ~1 epoch  */
#define SYNC_LADDER_MAX_US (16U * SYNC_LADDER_MIN_US) /* 0.5s .. 8s doubling  */
#define SYNC_LADDER_LOW_US 250                        /* |dOff| below: stable */
#define SYNC_LADDER_HIGH_US 500                       /* |dOff| above: reset  */
#define SYNC_LADDER_STABLE_N 5                        /* stable results/rung  */

static uint32_t g_sync_interval_us = SYNC_LADDER_MIN_US;
static volatile uint64_t g_last_result_raw_us = 0;
static int g_sync_stable_count = 0;
static int64_t g_sync_last_off = 0;
static bool g_sync_have_last_off = false;
static volatile bool g_sync_steady = false;
/* holdover reachability probe; defined below, next to the burst it escalates to */
static bool udp_sync_probe(void);

/**
 * @brief Best RTT among the burst's first five exchanges.
 *
 * @return RTT in microseconds, or -1 if none of the first five succeeded.
 */
int32_t udp_sync_last_rtt5_us(void)
{
    return g_last_rtt5_us;
}

/**
 * @brief Offset disagreement between the 8- and 5-exchange minimum filters.
 *
 * Near zero means five exchanges suffice; the magnitude is what the extra
 * three exchanges changed the applied offset by.
 *
 * @return Difference in microseconds (offset8 - offset5).
 */
int32_t udp_sync_last_doff_us(void)
{
    return g_last_doff_us;
}
int udp_sync_last_n(void)
{
    return g_last_n;
}

/**
 * @brief Whether at least one successful clock sync has completed.
 *
 * Until this is true the corrected clock (and therefore the global cycle
 * number) is meaningless, so the node must not announce or claim a slot.
 *
 * @return true once a sync has succeeded, false otherwise.
 */
bool udp_sync_is_synced(void)
{
    return g_have_sync;
}

/**
 * @brief Measured duration of the last clean sync burst (local telemetry).
 *
 * Published on the status log (sdur=) and used to sanity-check the epoch-
 * plane fit bound: a burst must fit the node's announce rank slot,
 * EPOCH/(3*N). Not announced to peers since packet v4.
 *
 * @return Duration in microseconds, 0 until the first full burst.
 */
uint32_t udp_sync_get_estimated_clock_sync_duration_us(void)
{
    return g_last_sync_duration_us;
}

/* offset added to raw TIM2 time; written by udp_sync_run_once, and with
   BERPS_SYNC_APPLY_AT_PASS by udp_sync_apply_pending_offset (the cycle task) */
static int64_t g_time_offset_us = 0;
#if BERPS_SYNC_APPLY_AT_PASS
static int64_t g_time_offset_pending_us = 0; /* a burst's result, waiting for the pass */
static bool g_time_offset_is_pending = false;
#endif

/**
 * @brief Number of successful synchronization updates.
 */
static uint32_t g_sync_count = 0;

/* RX-arrival stamp for the sync reply, latched in the EthIf thread the moment
   the reply comes off the DMA ring. Decouples t4 from the worker's low-prio,
   flood-delayed recvfrom, which was biasing the offset by tens of ms. */
static volatile bool g_sync_rx_pending = false;
static volatile uint64_t g_sync_rx_arrival_us = 0;
static volatile uint64_t g_sync_expect_t1 = 0; /* t1 the hook must match */
static volatile uint32_t g_sync_rx_hook_miss = 0;

/* Arrival stamps taken in the ETH interrupt (BERPS_RX_ISR_STAMP): how old the
   interrupt stamp was when the EthIf thread read the frame, i.e. the delay the
   thread stamp used to include. Written only in the EthIf thread. */
#define UDP_SYNC_RXS_BINS 10U
typedef struct
{
    uint32_t n;
    uint32_t sum_us;
    uint32_t max_us;
    uint32_t bin[UDP_SYNC_RXS_BINS];
} udp_sync_rxs_t;
static const uint32_t k_rxs_edge_us[UDP_SYNC_RXS_BINS - 1U] = {
    8U, 16U, 32U, 64U, 128U, 256U, 512U, 1024U, 4096U};
static udp_sync_rxs_t g_rxs_all;  /* every frame that carried an interrupt stamp */
static udp_sync_rxs_t g_rxs_sync; /* matched sync replies only */
static volatile uint32_t g_rxs_isr = 0;      /* frames with an interrupt stamp */
static volatile uint32_t g_rxs_fallback = 0; /* frames stamped by the thread instead */

/**
 * @brief Book one interrupt-stamp age into a statistic.
 *
 * @param st     statistic to update.
 * @param age_us age of the interrupt stamp at the thread's clock read, microseconds.
 */
static void udp_sync_rxs_add(udp_sync_rxs_t *st, uint32_t age_us)
{
    uint32_t b = 0U;
    st->n++;
    st->sum_us += age_us;
    if (age_us > st->max_us)
    {
        st->max_us = age_us;
    }
    while ((b < (UDP_SYNC_RXS_BINS - 1U)) && (age_us >= k_rxs_edge_us[b]))
    {
        b++;
    }
    st->bin[b]++;
}

/**
 * @brief Number of consecutive failed receive attempts.
 */
static uint32_t g_sync_miss_count = 0;

#include "FreeRTOS.h"
#include "task.h" /* taskENTER_CRITICAL */

#define UDP_SYNC_GO_SIGNAL (1U << 0)

static osThreadId g_sync_worker = NULL;
static volatile bool g_sync_busy = false;
static volatile uint32_t g_sync_result_seq = 0;

/* Probe mode ("holdover"): one failed attempt and the worker stops spending
   eight exchanges on a server that is not answering, dropping to a single
   1-RTT reachability probe per try. A probe that answers ends probe mode and
   re-acquires in the same wake. Written only by the worker; volatile for the
   cross-task readers. */
static volatile bool g_sync_holdover = false;
static uint32_t g_sync_fail_count = 0; /* consecutive non-OK attempts */

/* Set once the node has given up on a time service and adopted its own raw
   clock (see BERPS_SELF_CLOCK_FAILS). Written by the worker, read by both
   planes, so volatile. g_ever_synced is sticky where g_have_sync is not:
   udp_sync_reset_state() clears g_have_sync, and the adoption rule must fire
   only for a node that never had a clock, not for one that lost it. */
static volatile bool g_clock_self_set = false;
static volatile bool g_ever_synced = false;

/* NTP client socket, shared by the full burst and the holdover probe
   (both run only on the worker thread) */
static int g_sync_sock = -1;
static struct sockaddr_in g_sync_server_addr;
static volatile udp_sync_status_t g_sync_last_status = UDP_SYNC_RECV_FAIL;

/**
 * @brief Advance the adaptive sync-interval ladder after a published result.
 *
 * Reads the last burst status and offset internally. Grid targets derive
 * directly from the corrected clock (aligned by construction since the
 * TIM2 consolidation), so there is no phase-alignment input any more.
 *
 * Policy: stable offsets double the interval up to SYNC_LADDER_MAX_US; a
 * large offset step or a failed burst resets it to SYNC_LADDER_MIN_US,
 * which also drops g_sync_steady and thereby opens the epoch-plane
 * rotation gate for rapid re-acquisition.
 */
void udp_sync_ladder_update(void)
{
    if (g_sync_last_status == UDP_SYNC_OK)
    {
        int64_t off = udp_sync_get_offset_us();
        if (!g_sync_have_last_off)
        {
            g_sync_last_off = off;
            g_sync_have_last_off = true;
        }
        else
        {
            int64_t d_off = off - g_sync_last_off;
            g_sync_last_off = off;
            if (llabs(d_off) < SYNC_LADDER_LOW_US)
            {
                if (++g_sync_stable_count >= SYNC_LADDER_STABLE_N)
                {
                    g_sync_interval_us =
                        (g_sync_interval_us * 2U > SYNC_LADDER_MAX_US)
                            ? SYNC_LADDER_MAX_US
                            : g_sync_interval_us * 2U;
                    g_sync_stable_count = 0;
                }
            }
            else if (llabs(d_off) > SYNC_LADDER_HIGH_US)
            {
                g_sync_interval_us = SYNC_LADDER_MIN_US;
                g_sync_stable_count = 0;
            }
            else
            {
                g_sync_stable_count = 0;
            }
        }
    }
    else
    {
        /* server unreachable -> back off to the fast retry rung */
        g_sync_interval_us = SYNC_LADDER_MIN_US;
        g_sync_stable_count = 0;
    }

    g_sync_steady = (g_sync_interval_us > BERPS_EPOCH_US);

    taskENTER_CRITICAL();
    g_last_result_raw_us = udp_sync_get_raw_time_us();
    taskEXIT_CRITICAL();
}

/**
 * @brief Has the sync ladder's due time been reached?
 *
 * Due-ness is a time threshold ("interval elapsed since the last published
 * result, measured on raw local time"), not an admission
 * slot: where and when a burst may actually fire is the epoch-plane task's
 * decision (rank slot, subepoch rotation). Unit is internal to the ladder.
 */
bool udp_sync_is_due(void)
{
    taskENTER_CRITICAL();
    uint64_t last = g_last_result_raw_us;
    uint32_t interval = g_sync_interval_us;
    taskEXIT_CRITICAL();
    return (udp_sync_get_raw_time_us() - last) >= (uint64_t)interval;
}

/**
 * @brief Has the sync interval relaxed past one epoch?
 *
 * False during acquisition and after any reset or failed burst, so the
 * epoch-plane rotation gate never throttles a node that needs rapid syncs.
 */
bool udp_sync_is_steady(void)
{
    return g_sync_steady;
}
// /**
//  * @brief First cycle whose start lies at or after the given epoch's start.
//  *
//  * Maps the epoch grid onto the cycle grid (the ratio is deliberately not an
//  * integer, so epoch boundaries sweep across cycle phases).
//  *
//  * @param epoch Epoch index.
//  * @return First cycle number belonging to that epoch.
//  */

// uint64_t berps_first_cycle_of_epoch(uint64_t epoch)
// {
//     uint64_t t = epoch * (uint64_t)BERPS_EPOCH_US;
//     return (t + (uint64_t)BERPS_CYCLE_US - 1U) / (uint64_t)BERPS_CYCLE_US;
// }

/**
 * @brief Clock-sync worker thread.
 *
 * Sleeps until udp_sync_request() signals it (epoch-plane task at steady
 * state; berps_task during cold-start acquisition), runs the blocking
 * timestamp exchange off the scheduler's critical path, publishes the offset
 * (inside udp_sync_run_once) and the result status, and bumps a sequence
 * counter so berps_task can detect completion. Never touches the cycle plane.
 *
 * Holdover: SYNC_HOLDOVER_FAILS consecutive failed bursts while the RX path
 * is proven alive mean "network up, time server gone". The node settles on
 * its local clock (raw time plus whatever offset it last had) and keeps
 * running; each subsequent wake sends only a 1-RTT reachability probe, which
 * writes no sync state. A probe that gets a reply ends holdover and chains a
 * full burst in the same wake; that burst steps from the stale holdover
 * offset, so the leap flag and the membership reset in berps_task follow the
 * normal recovery path. A dead RX path (no frame ever received) never enters
 * holdover: that case belongs to the boot-order link watchdog in berps_task.
 */
void udp_sync_worker(void const *arg)
{
    (void)arg;
    g_sync_worker = osThreadGetId();

    for (;;)
    {
        osSignalWait(UDP_SYNC_GO_SIGNAL, osWaitForever);
        udp_sync_status_t status;
        uint32_t t0 = udp_sync_get_raw_time_lo32();

        if (g_sync_holdover)
        {
            if (udp_sync_probe())
            {
                /* server is back: end holdover and re-acquire in this wake */
                g_sync_fail_count = 0;
                g_sync_holdover = false;
                t0 = udp_sync_get_raw_time_lo32();
                status = udp_sync_run_once();
            }
            else
            {
                /* publish the miss as a result so the ladder restarts the
                   0.5 s due clock; sync state itself is untouched */
                status = UDP_SYNC_RECV_FAIL;
            }
        }
        else
        {
            status = udp_sync_run_once();
        }

        uint32_t dur = udp_sync_get_raw_time_lo32() - t0;

        /* Record burst duration only from clean full bursts: a degraded burst
           (got < SYNC_ROUNDTRIPS) is dominated by 50 ms receive timeouts,
           i.e. waiting, not transmitting. */
        if (status == UDP_SYNC_OK && g_last_n == SYNC_ROUNDTRIPS)
        {
            g_last_sync_duration_us = dur;
        }

        /* One accounting for every failed attempt, burst or probe. The first
           failure drops to probes; BERPS_SELF_CLOCK_FAILS failures on a node
           that has never synced adopt the local clock. Probe failures must
           count, because the adoption test keys off this counter. */
        if (status == UDP_SYNC_OK)
        {
            g_sync_fail_count = 0;
            g_sync_holdover = false;
        }
        else
        {
            if (g_sync_fail_count < UINT32_MAX)
            {
                g_sync_fail_count++; /* saturate rather than wrap */
            }
            if (g_sync_fail_count >= SYNC_PROBE_FAILS)
            {
                g_sync_holdover = true;
            }
            if (g_sync_fail_count >= BERPS_SELF_CLOCK_FAILS && !g_ever_synced)
            {
                g_clock_self_set = true;
            }
        }

        g_sync_last_status = status;
        g_first_burst_done = true; /* at least one attempt has resolved */
        g_sync_result_seq++;       /* publish: a new result is ready */
        g_sync_busy = false;
    }
}

void udp_sync_request(void)
{
    if (g_sync_worker == NULL)
    {
        return;
    }
#if BERPS_DEBUG
    udp_sync_dbg_probe();
#endif

    g_sync_busy = true; /* set by the single requester (berps_task) */
    osSignalSet(g_sync_worker, UDP_SYNC_GO_SIGNAL);
}

bool udp_sync_is_busy(void)
{
    return g_sync_busy;
}

/**
 * @brief True once the node has adopted its own raw clock for want of a server.
 *
 * Set after BERPS_SELF_CLOCK_FAILS consecutive failed attempts when no sync
 * has succeeded since boot; cleared by the first successful burst. While true
 * the node schedules and sends on its local clock, on a grid unrelated to any
 * fleet's, and keeps probing for a server.
 *
 * @return true while the node runs on its self-adopted clock.
 */
bool udp_sync_clock_self_set(void)
{
    return g_clock_self_set;
}

/**
 * @brief Is the node in holdover (settled on its local clock)?
 *
 * True after SYNC_HOLDOVER_FAILS consecutive failed sync bursts with a live
 * RX path: the time server is treated as absent, the node runs on raw time
 * plus its last-known offset, and the worker sends only 1-RTT reachability
 * probes. Cleared by the first successful burst. While true, the data plane
 * opens its send window regardless of sync-worker activity, and the
 * cold-start retry path in berps_task stays quiet.
 *
 * @return true while the node is in holdover.
 */
bool udp_sync_in_holdover(void)
{
    return g_sync_holdover;
}

uint32_t udp_sync_result_seq(void)
{
    return g_sync_result_seq;
}

udp_sync_status_t udp_sync_last_status(void)
{
    return g_sync_last_status;
}

/**
 * @brief Get raw local time in microseconds.
 *
 * TIM2 is configured as a free-running 32-bit counter with a 1 MHz tick.
 * This function extends the 32-bit counter to 64 bits by detecting
 * counter wrap-around.
 *
 * @return Monotonic local time in microseconds.
 */
uint64_t udp_sync_get_raw_time_us(void)
{
    static uint32_t last_cnt = 0;
    static uint64_t high = 0;

    taskENTER_CRITICAL();
    uint32_t cnt = (uint32_t)__HAL_TIM_GET_COUNTER(&htim2);
    if (cnt < last_cnt)
    {
        high += (1ULL << 32);
    }
    last_cnt = cnt;
    uint64_t now = high | cnt;
    taskEXIT_CRITICAL();

    return now;
}

/**
 * @brief Per-frame receive hook: stamp sync replies and queue announces.
 *
 * Runs in the EthIf thread for every received frame, ahead of the socket
 * layer. One shared Eth/IPv4/UDP parse feeds two independent consumers:
 *
 *  - announces (destination port BERPS_ANNOUNCE_PORT, exact datagram
 *    size): pushed with the raw arrival stamp into the announce FIFO.
 *    The membership poll later judges each packet's epoch by this
 *    ARRIVAL time, so a copy that waited out a slot spin or crossed a
 *    cycle wake is no longer mistaken for stale (the join-race fix).
 *  - sync replies (source port SYNC_PORT, armed exchange, t1 nonce
 *    match): latch t4, exactly as before -- worker scheduling latency
 *    cannot bias the offset. This path is unchanged.
 *
 * The timestamp is taken ahead of the parse so neither consumer pays
 * the parse latency; the sync stamp keeps its pipeline position.
 */
void udp_sync_rx_arrival_hook(const uint8_t *frame, uint16_t len, const uint32_t *isr_stamp_lo32)
{
    if (frame == NULL)
    {
        return;
    }
    g_any_frame_received = true; /* any inbound frame proves RX is alive */

    uint64_t now = udp_sync_get_raw_time_us();
    uint32_t stamp_age_us = 0U; /* how much earlier the interrupt stamp is */
    if (isr_stamp_lo32 != NULL)
    {
        /* The ETH handler stamped this frame's descriptor with the low 32 bits
           of the raw clock. Its age is a modulo-2^32 difference (the counter
           wraps after 71 min, the frame waited microseconds to milliseconds),
           and the arrival time is the 64-bit clock read above minus that age. */
        stamp_age_us = (uint32_t)now - *isr_stamp_lo32;
        now -= (uint64_t)stamp_age_us;
        g_rxs_isr++;
        udp_sync_rxs_add(&g_rxs_all, stamp_age_us);
    }
    else
    {
        g_rxs_fallback++;
    }

    if (len < 14U + 20U + 8U)
    {
        return; /* eth + min-IP + UDP header */
    }
    if (frame[12] != 0x08U || frame[13] != 0x00U)
    {
        return; /* EtherType IPv4 */
    }
    if (frame[23] != 17U)
    {
        return; /* IP proto UDP (14+9) */
    }
    uint32_t ihl = (uint32_t)(frame[14] & 0x0FU) * 4U; /* IP header length */
    if (ihl < 20U || len < 14U + ihl + 8U)
    {
        return;
    }
    uint16_t src_port = (uint16_t)((frame[14 + ihl] << 8) | frame[14 + ihl + 1]);
    uint16_t dst_port = (uint16_t)((frame[14 + ihl + 2] << 8) | frame[14 + ihl + 3]);
    uint16_t udp_len = (uint16_t)((frame[14 + ihl + 4] << 8) | frame[14 + ihl + 5]);

    /* --- announce branch: queue with arrival stamp, judged at drain --- */
    if (dst_port == BERPS_ANNOUNCE_PORT)
    {
        /* Queue only once the clock is established: the BERPS task does
           not drain before that (it waits on the same predicate), and a
           ring filled with the boot window's backlog would be replayed on
           the first drain -- stale but self-consistent copies, accepted,
           then age-dropped at the next boundary and re-inserted with a
           future valid_from: a private one-epoch gap on this node. The
           gate keeps the first drain fresh and the drop counter honest. */
        if (g_first_burst_done &&
            udp_len == 8U + (uint16_t)sizeof(berps_announce_packet_t) &&
            len >= 14U + ihl + (uint32_t)udp_len)
        {
            (void)berps_announce_fifo_push(
                now, &frame[14U + ihl + 8U],
                (uint16_t)sizeof(berps_announce_packet_t));
        }
        return; /* other sizes on the announce port are not this protocol */
    }

    /* --- sync branch: unchanged single-outstanding-reply matcher --- */
    if (!g_sync_rx_pending)
    {
        return;
    }
    if (src_port != SYNC_PORT)
    {
        return; /* not the sync reply */
    }
    /* Match the echoed t1 so a stale/reordered reply from another burst
       exchange can't mis-stamp this one. The server copies our Transmit
       nonce (raw t1, big-endian) into the reply's Originate field. */
    uint32_t pl = 14U + ihl + 8U; /* start of UDP payload = NTP packet */
    if (len < pl + NTP_PKT_LEN)
    {
        return;
    }
    uint64_t rep_t1 = 0;
    for (int i = 0; i < 8; i++)
    {
        rep_t1 = (rep_t1 << 8) | frame[pl + NTP_OFF_ORIGINATE + i];
    }
    if (rep_t1 != g_sync_expect_t1)
    {
        return; /* reply belongs to a different exchange */
    }
    taskENTER_CRITICAL();
    g_sync_rx_arrival_us = now;
    g_sync_rx_pending = false;
    taskEXIT_CRITICAL();
    if (isr_stamp_lo32 != NULL)
    {
        udp_sync_rxs_add(&g_rxs_sync, stamp_age_us);
    }
}

/**
 * @brief Format the arrival-stamp statistics for the 'rxs' line of the :9000 stream.
 *
 * isr/fb: frames that carried an interrupt stamp / that fell back to the
 * thread's own clock read. all_*: age of the interrupt stamp when the EthIf
 * thread read the frame, over every frame; syn_*: the same over matched sync
 * replies only, which is the error the thread stamp put into t4. Count, sum
 * (modulo 2^32, the reader differences two lines), max in microseconds and a
 * histogram (<8 <16 <32 <64 <128 <256 <512 <1024
 * <4096 >=4096 us). Cumulative since boot. All zero when BERPS_RX_ISR_STAMP is 0.
 *
 * @param buf destination.
 * @param len space left in buf.
 * @return characters written (0 if len is not positive).
 */
int udp_sync_rx_stamp_format(char *buf, int len)
{
    if (len <= 0)
    {
        return 0;
    }
    int n = snprintf(buf, (size_t)len, " isr=%lu fb=%lu",
                     (unsigned long)g_rxs_isr, (unsigned long)g_rxs_fallback);
    const udp_sync_rxs_t *st[2] = {&g_rxs_all, &g_rxs_sync};
    const char *name[2] = {"all", "syn"};
    for (int k = 0; k < 2 && n < len; k++)
    {
        uint32_t cnt = st[k]->n;
        n += snprintf(buf + n, (size_t)(len - n), " %s_n=%lu %s_sum=%lu %s_max=%lu %s_h=",
                      name[k], (unsigned long)cnt,
                      name[k], (unsigned long)st[k]->sum_us,
                      name[k], (unsigned long)st[k]->max_us, name[k]);
        for (uint32_t i = 0U; i < UDP_SYNC_RXS_BINS && n < len; i++)
        {
            n += snprintf(buf + n, (size_t)(len - n), "%s%lu", (i == 0U) ? "" : "/",
                          (unsigned long)st[k]->bin[i]);
        }
    }
    return (n < len) ? n : (len - 1);
}
/**
 * @brief Has any inbound Ethernet frame been seen since boot?
 *
 * Sticky: set true by udp_sync_rx_arrival_hook() on the first frame of
 * any kind (ARP, a peer's announce, a sync reply) and never cleared. A
 * true result proves the receive path is alive, independent of whether a
 * time server is reachable. The boot-order link watchdog uses it to tell
 * a dead PHY (nothing ever arrives) from a merely absent time server
 * (peer traffic arrives, replies do not).
 *
 * @return true once at least one frame has been received.
 */
bool udp_sync_any_frame_received(void)
{
    return g_any_frame_received;
}

bool udp_sync_clock_established(void)
{
    return (g_any_frame_received && g_first_burst_done) || g_clock_self_set;
}

bool udp_sync_last_step_leaped(void)
{
    return g_last_step_leaped;
}

/**
 * @brief Get synchronized local time in microseconds.
 *
 * Applies the currently estimated offset to the raw TIM2 timebase.
 *
 * @return Corrected time in microseconds.
 */
uint64_t udp_sync_get_corrected_time_us(void)
{
    taskENTER_CRITICAL();
    int64_t off = g_time_offset_us;
    taskEXIT_CRITICAL();
    return (uint64_t)((int64_t)udp_sync_get_raw_time_us() + off);
}

/** @brief Raw TIM2 counter, low 32 bits — reentrant, lock-free (no wrap state). */
uint32_t udp_sync_get_raw_time_lo32(void)
{
    return (uint32_t)__HAL_TIM_GET_COUNTER(&htim2);
}

/**
 * @brief Get the current clock offset estimate.
 *
 * @return Offset in microseconds.
 */
/**
 * @brief Make a stored sync result the clock's offset.
 *
 * Called by the cycle task once per pass, before it re-anchors the probe and arms
 * the next cycle's compares, so that the clock never steps inside a cycle
 * (BERPS_SYNC_APPLY_AT_PASS). Without that knob results are applied by the sync
 * worker itself and there is never anything stored.
 *
 * @return true if the offset changed.
 */
bool udp_sync_apply_pending_offset(void)
{
#if BERPS_SYNC_APPLY_AT_PASS
    bool applied = false;
    taskENTER_CRITICAL();
    if (g_time_offset_is_pending)
    {
        g_time_offset_us = g_time_offset_pending_us;
        g_time_offset_is_pending = false;
        applied = true;
    }
    taskEXIT_CRITICAL();
    return applied;
#else
    return false;
#endif
}

/**
 * @brief The newest offset a burst has produced, whether the pass has applied it yet or not.
 *
 * For the status line, which is printed when a result is published and would
 * otherwise show the previous offset for one line.
 *
 * @return offset in microseconds.
 */
int64_t udp_sync_get_published_offset_us(void)
{
    taskENTER_CRITICAL();
#if BERPS_SYNC_APPLY_AT_PASS
    int64_t off = g_time_offset_is_pending ? g_time_offset_pending_us : g_time_offset_us;
#else
    int64_t off = g_time_offset_us;
#endif
    taskEXIT_CRITICAL();
    return off;
}

int64_t udp_sync_get_offset_us(void)
{
    taskENTER_CRITICAL();
    int64_t off = g_time_offset_us;
    taskEXIT_CRITICAL();
    return off;
}

/**
 * @brief Get the number of successful synchronization updates.
 *
 * @return Successful sync count.
 */
uint32_t udp_sync_get_sync_count(void)
{
    return g_sync_count;
}

uint32_t udp_sync_hook_miss_count(void)
{
    return g_sync_rx_hook_miss;
}

int32_t udp_sync_last_rtt_us(void)
{
    return g_last_rtt_us;
}

int32_t udp_sync_last_rtt_margin_us(void)
{
    return g_last_rtt_margin_us;
}

/**
 * @brief Convert a UDP sync status code to text.
 *
 * @param s Status code.
 * @return Constant string describing the status.
 */
const char *udp_sync_status_str(udp_sync_status_t s)
{
    switch (s)
    {
    case UDP_SYNC_OK:
        return "OK";
    case UDP_SYNC_SOCKET_INIT_FAIL:
        return "SOCKET_INIT_FAIL";
    case UDP_SYNC_SOCKET_SET_FAIL:
        return "SOCKET_SET_FAIL";
    case UDP_SYNC_SEND_FAIL:
        return "SEND_FAIL";
    case UDP_SYNC_RECV_FAIL:
        return "RECV_FAIL";
    case UDP_SYNC_RESET:
        return "RESET";
    default:
        return "?";
    }
}

/**
 * @brief Create and configure the UDP socket if needed.
 *
 * The socket is created once and reused between synchronization attempts.
 * A receive timeout is configured so recvfrom() returns instead of blocking
 * forever when the server is not reachable.
 *
 * @param sock Pointer to socket descriptor.
 * @param server_addr Pointer to server address storage.
 * @return UDP_SYNC_OK on success, otherwise an error status.
 */
static udp_sync_status_t udp_sync_init_socket_if_needed(
    int *sock,
    struct sockaddr_in *server_addr)
{
    if (*sock >= 0)
    {
        return UDP_SYNC_OK;
    }

    *sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (*sock < 0)
    {
        return UDP_SYNC_SOCKET_INIT_FAIL;
    }

    struct timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = SYNC_RECV_TIMEOUT_US;

    int ret = setsockopt(*sock, SOL_SOCKET, SO_RCVTIMEO,
                         &timeout, sizeof(timeout));

    if (ret < 0)
    {
        DBG_PRINT("sync: setsockopt timeout failed\r\n");
        lwip_close(*sock);
        *sock = -1;
        return UDP_SYNC_SOCKET_SET_FAIL;
    }

    memset(server_addr, 0, sizeof(*server_addr));
    server_addr->sin_family = AF_INET;
    server_addr->sin_port = htons(SYNC_PORT);
    server_addr->sin_addr.s_addr = inet_addr(BERPS_SYNC_SERVER_IP);

    DBG_PRINT("sync: socket initialized\r\n");

    return UDP_SYNC_OK;
}

/**
 * @brief Reset synchronization state.
 *
 * This is used after repeated receive misses.
 */
static void udp_sync_reset_state(void)
{
    g_sync_count = 0;
    g_sync_miss_count = 0;
    g_have_sync = false; /* re-arm the pre-sync recovery watchdog: a node that
                            loses the server must fall back to acquisition,
                            not zombie with a stale clock */
}

/**
 * @brief Reset synchronization state and close the socket.
 *
 * This is used after repeated receive misses or socket setup errors.
 *
 * @param sock Pointer to socket descriptor.
 */
static void udp_sync_reset_full(int *sock)
{
    if (*sock >= 0)
    {
        lwip_close(*sock);
        *sock = -1;
    }
    udp_sync_reset_state();
}

/**
 * @brief Read 8 bytes at p as a big-endian 64-bit value.
 *
 * Used for the echoed t1 nonce, which is matched verbatim rather than
 * interpreted as NTP time.
 *
 * @param p Pointer to the 8 bytes.
 * @return The decoded value.
 */
static uint64_t be64_read(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
    {
        v = (v << 8) | p[i];
    }
    return v;
}

/* NTP counts from 1900-01-01; ROS 2, MAVLink and POSIX count from 1970-01-01.
   Rebase at the single point where server time enters the system, so every
   downstream user -- the cycle grid, the payload tx stamp, any future frame
   timestamp -- is already on the epoch the rest of the robot stack expects. */
#define NTP_UNIX_OFFSET_US 2208988800000000ULL

/**
 * @brief Convert an on-wire NTP timestamp to microseconds since 1970-01-01.
 *
 * Decodes the big-endian NTP format (32-bit seconds, 32-bit fraction) and
 * rebases it from the NTP epoch to the Unix epoch, so the whole system --
 * cycle grid, payload tx stamp, any future frame timestamp -- speaks the
 * epoch ROS 2, MAVLink and POSIX expect. An all-zero timestamp means "unset"
 * per RFC 5905 and is rejected, as is anything decoding to before 1970.
 *
 * @param p Pointer to the 8 timestamp bytes inside the packet.
 * @param out_us Receives the converted value on success.
 * @return true on success, false for an unset or pre-epoch timestamp.
 */
static bool ntp_ts_to_us(const uint8_t *p, uint64_t *out_us)
{
    uint32_t secs = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                    ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    uint32_t frac = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
                    ((uint32_t)p[6] << 8) | (uint32_t)p[7];
    if (secs == 0U && frac == 0U)
    {
        return false;
    }
    uint64_t us = (uint64_t)secs * 1000000ULL +
                  (((uint64_t)frac * 1000000ULL) >> 32);
    if (us < NTP_UNIX_OFFSET_US)
    {
        return false; /* pre-1970: server clock unset or nonsense, not a sample */
    }
    *out_us = us - NTP_UNIX_OFFSET_US;
    return true;
}
/**
 * @brief Build an NTPv4 client request with t1 as the Transmit nonce.
 *
 * LI=0, VN=4, Mode=3 (client); all other fields zero. The raw local t1 is
 * written big-endian into the Transmit Timestamp field; the server echoes
 * it verbatim into Originate, which lets the arrival hook and the burst
 * loop match replies to exchanges exactly as before.
 *
 * @param pkt Buffer of NTP_PKT_LEN bytes, fully overwritten.
 * @param t1_us Raw local send timestamp in microseconds.
 */
static void ntp_build_request(uint8_t pkt[NTP_PKT_LEN], uint64_t t1_us)
{
    memset(pkt, 0, NTP_PKT_LEN);
    pkt[0] = 0x23; /* LI=0, VN=4, Mode=3 (client) */
    for (int i = 0; i < 8; i++)
    {
        pkt[NTP_OFF_TRANSMIT + i] = (uint8_t)(t1_us >> (8 * (7 - i)));
    }
}

/**
 * @brief One-exchange reachability probe of the time server (holdover only).
 *
 * Sends a single NTP request and waits one receive timeout for a reply
 * carrying the echoed t1 nonce. Publishes nothing: no offset, no sync
 * state, no telemetry — reachability is the only question, so sync state
 * remains writable exclusively by full udp_sync_run_once() bursts. The
 * worker escalates to a full burst when this returns true.
 *
 * @return true if the server answered this probe, false on timeout/error.
 */
static bool udp_sync_probe(void)
{
    if (udp_sync_init_socket_if_needed(&g_sync_sock, &g_sync_server_addr) !=
        UDP_SYNC_OK)
    {
        return false;
    }

    uint8_t req[NTP_PKT_LEN];
    uint8_t reply[NTP_PKT_LEN];
    uint8_t scratch[NTP_PKT_LEN];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);

    /* drain stale replies; the nonce check below would reject them anyway,
       draining just keeps the queue clean */
    while (recvfrom(g_sync_sock, scratch, sizeof(scratch), MSG_DONTWAIT,
                    NULL, NULL) > 0)
    {
    }

    uint64_t t1 = udp_sync_get_raw_time_us();
    ntp_build_request(req, t1);
    if (sendto(g_sync_sock, req, sizeof(req), 0,
               (struct sockaddr *)&g_sync_server_addr,
               sizeof(g_sync_server_addr)) != (int)sizeof(req))
    {
        return false;
    }

    for (;;)
    {
        int n = recvfrom(g_sync_sock, reply, sizeof(reply), 0,
                         (struct sockaddr *)&from, &from_len);
        if (n != (int)NTP_PKT_LEN)
        {
            return false; /* timeout or short read: server absent */
        }
        if ((reply[0] & 0x07U) != 4U || reply[1] == 0U)
        {
            continue; /* not a server reply, or Kiss-o'-Death */
        }
        if (be64_read(&reply[NTP_OFF_ORIGINATE]) == t1)
        {
            return true; /* our nonce came back: server alive */
        }
        /* stale reply from an earlier exchange: keep waiting */
    }
}

/**
 * @brief Run one sync burst against the server and publish the offset.
 *
 * Performs SYNC_ROUNDTRIPS four-timestamp exchanges back to back. Reachability
 * probing in holdover is udp_sync_probe()'s job, not a short burst here: this
 * function is the only writer of offset and sync state.
 * Each exchange: t1 = local send, t2 = server receive, t3 = server send,
 * t4 = local receive (latched by the arrival hook, matched by the echoed t1;
 * software fallback if the hook missed). From each exchange:
 *
 *   offset = ((t2 - t1) + (t3 - t4)) / 2
 *   rtt    = (t4 - t1) - (t3 - t2)
 *
 * The burst keeps the offset from the exchange with the smallest rtt:
 * queueing only ever adds delay, so the least-delayed sample is the least
 * biased (NTP's minimum filter, applied per burst). A running minimum over
 * the first five exchanges is latched separately (rtt5/doff) for the
 * 5-vs-8 burst-depth comparison.
 *
 * On success (>= 1 exchange completed):
 *  - publishes the min-RTT offset to g_time_offset_us
 *  - updates rtt/margin/n telemetry, increments g_sync_count,
 *    clears g_sync_miss_count, sets the synced flag
 *
 * On a fully failed burst:
 *  - increments g_sync_miss_count, keeps the previous offset
 *  - after SYNC_MAX_MISSES consecutive misses resets sync state entirely
 *    (node falls back to acquisition rather than running on a stale clock)
 *
 * @return UDP_SYNC_OK on success, otherwise a detailed failure status.
 */
udp_sync_status_t udp_sync_run_once(void)
{
    DBG_PRINT("udp_sync_run_once\r\n");

    udp_sync_status_t init_status =
        udp_sync_init_socket_if_needed(&g_sync_sock, &g_sync_server_addr);

    if (init_status != UDP_SYNC_OK)
    {
        return init_status;
    }

    uint8_t req[NTP_PKT_LEN];
    uint8_t reply[NTP_PKT_LEN];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);
    uint8_t scratch[NTP_PKT_LEN];

    int64_t best_offset = 0;
    int64_t best_rtt = INT64_MAX;
    int64_t worst_rtt = INT64_MIN;  /* track the spread the min is rejecting */
    int64_t best_rtt_5 = INT64_MAX; /* running minimum over the first 5 attempts */
    int64_t best_offset_5 = 0;

    int got = 0; /* successful exchanges this burst */

    for (int rt = 0; rt < SYNC_ROUNDTRIPS; rt++)
    {
        /* clear any leftover reply so the arrival-hook stamps only this exchange */
        while (recvfrom(g_sync_sock, scratch, sizeof(scratch), MSG_DONTWAIT, NULL, NULL) > 0)
        {
        }

        uint64_t t1 = udp_sync_get_raw_time_us();
        ntp_build_request(req, t1);

        taskENTER_CRITICAL();
        g_sync_rx_arrival_us = 0;
        g_sync_expect_t1 = t1;    /* hook stamps only the reply echoing this t1 */
        g_sync_rx_pending = true; /* arm: stamp this reply on arrival */
        taskEXIT_CRITICAL();

        int sent = sendto(g_sync_sock, req, sizeof(req), 0,
                          (struct sockaddr *)&g_sync_server_addr, sizeof(g_sync_server_addr));
        if (sent != (int)sizeof(req))
        {
            DBG_PRINT("sync: send failed sent=%d\r\n", sent);
            udp_sync_reset_full(&g_sync_sock);
            return UDP_SYNC_SEND_FAIL;
        }

        /* read until the reply matching this t1 (drain stale ones) */
        for (;;)
        {
            int n = recvfrom(g_sync_sock, reply, sizeof(reply), 0,
                             (struct sockaddr *)&from, &from_len);

            uint64_t t4;
            taskENTER_CRITICAL();
            t4 = g_sync_rx_arrival_us;
            taskEXIT_CRITICAL();
            if (t4 == 0) /* hook missed it -> software fallback */
            {
                t4 = udp_sync_get_raw_time_us();
            }

            if (n != (int)NTP_PKT_LEN)
            {
                break; /* timeout/short: this exchange failed */
            }
            if ((reply[0] & 0x07U) != 4U || reply[1] == 0U)
            {
                continue; /* not a server reply, or Kiss-o'-Death (stratum 0) */
            }
            if (be64_read(&reply[NTP_OFF_ORIGINATE]) != t1)
            {
                continue; /* stale reply from another exchange */
            }
            uint64_t t2_us;
            uint64_t t3_us;
            if (!ntp_ts_to_us(&reply[NTP_OFF_RECEIVE], &t2_us) ||
                !ntp_ts_to_us(&reply[NTP_OFF_TRANSMIT], &t3_us))
            {
                continue; /* server clock not set: unusable sample */
            }
            if (g_sync_rx_arrival_us == 0) /* reply received, but hook never stamped it */
            {
                g_sync_rx_hook_miss++;
            }
            int64_t t1i = (int64_t)t1;
            int64_t t2i = (int64_t)t2_us;
            int64_t t3i = (int64_t)t3_us;

            int64_t t4i = (int64_t)t4;

            int64_t rtt = (t4i - t1i) - (t3i - t2i); /* round-trip delay */
            int64_t offset = ((t2i - t1i) + (t3i - t4i)) / 2;
            if (rtt < best_rtt) /* keep the least-delayed (least-biased) sample */
            {
                best_rtt = rtt;
                best_offset = offset;
            }
            if (rtt > worst_rtt)
            {
                worst_rtt = rtt;
            }
            if (rt < 5 && rtt < best_rtt_5)
            {
                best_rtt_5 = rtt;
                best_offset_5 = offset;
            }

            got++;
            break;
        }
    }

    if (got == 0) /* whole burst failed */
    {
        g_sync_miss_count++;
        DBG_PRINT("sync burst miss %lu/%u\r\n",
                  (unsigned long)g_sync_miss_count, SYNC_MAX_MISSES);
        if (g_sync_miss_count >= SYNC_MAX_MISSES)
        {
            udp_sync_reset_state();
            return UDP_SYNC_RESET;
        }
        return UDP_SYNC_RECV_FAIL;
    }
    g_last_rtt_us = (int32_t)best_rtt;
    g_last_n = got;
    g_last_rtt_margin_us = (int32_t)(worst_rtt - best_rtt);
    if (best_rtt_5 != INT64_MAX)
    {
        g_last_rtt5_us = (int32_t)best_rtt_5;
        g_last_doff_us = (int32_t)(best_offset - best_offset_5);
    }
    else
    {
        g_last_rtt5_us = -1; /* none of the first five exchanges succeeded */
        g_last_doff_us = 0;
    }

    taskENTER_CRITICAL();
    int64_t prev_offset = g_time_offset_us;
    int64_t step = best_offset - prev_offset;
    g_last_step_leaped = (step > (int64_t)BERPS_EPOCH_US ||
                          step < -(int64_t)BERPS_EPOCH_US);
#if BERPS_SYNC_APPLY_AT_PASS
    if (g_have_sync && !g_last_step_leaped)
    {
        /* a node with a clock: the cycle task's pass makes this the clock */
        g_time_offset_pending_us = best_offset;
        g_time_offset_is_pending = true;
    }
    else
#endif
    {
        g_time_offset_us = best_offset; /* min-RTT pick of the burst */
#if BERPS_SYNC_APPLY_AT_PASS
        g_time_offset_is_pending = false; /* a stored older result is superseded */
#endif
    }
    taskEXIT_CRITICAL();
    g_sync_count++;
    g_sync_miss_count = 0;
    g_have_sync = true;
    g_ever_synced = true;
    g_clock_self_set = false;

    return UDP_SYNC_OK;
}

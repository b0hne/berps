#include "main.h"
#include "lwip/netif.h"
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>

#include "berps_task.h"
#include "udp_sync.h"
#include "berps_epoch_plane.h"
#include "berps_membership.h"
#include "berps_scheduler.h"
#include "berps_protocol.h"
#include "ethernetif.h"

extern struct netif gnetif;
extern TIM_HandleTypeDef htim2;
extern osThreadId berpsTaskHandle;

#define BERPS_DEBUG 0

#if BERPS_DEBUG
#include <stdio.h>

#define DBG_PRINT(fmt, ...)                                       \
    do                                                            \
    {                                                             \
        char buf[128];                                            \
        int len = snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
        if (len > 0)                                              \
        {                                                         \
            berps_uart_write((uint8_t *)buf, len);                \
        }                                                         \
    } while (0)
#else
#define DBG_PRINT(...)
#endif

#if BERPS_CYCLE_LEAD_US > 0U
_Static_assert(BERPS_SEND_TIMER_PACED,
               "the fixed-lead cycle job needs the timer-paced sender: CH3 must be the sender's alone");
_Static_assert(BERPS_CYCLE_LEAD_US < 2000U,
               "the lead must stay inside the 2 ms before an epoch boundary that are free of announces");
#endif

#define BERPS_SLOT_START_SIGNAL (1U << 0)
#define BERPS_JOB_SIGNAL (1U << 1) /* to the cycle task: the lead point before a cycle boundary (CH4) */

#define BERPS_SEND_WINDOW_SIGNAL (1U << 0) /* signalled to the sender task */
#define BERPS_PRESLOT_SIGNAL (1U << 1)     /* to the sender task: lead point reached */
#define BERPS_SLOT_OPEN_SIGNAL (1U << 2)   /* to the sender task: the CH2 handler opened our slot */
#define BERPS_TICK_SIGNAL (1U << 3)        /* to the sender task: the armed tick (CH3) is here */

#define BERPS_PRESYNC_BASE_US BERPS_EPOCH_US /* probe spacing while unsynced */

#define BERPS_PRESYNC_JITTER_US 50000U       /* UID-derived spread to break lockstep */
#define BERPS_BOOT_SYNC_TIMEOUT_US 15000000U /* never synced this long after boot -> self-reset (switch slower than MCU) */
#define BERPS_LINK_KICK_TIMEOUT_US 10000000U /* link up + unsynced this long -> restart the link */
#define BERPS_MAX_LINK_KICKS 3U              /* then full reset as last resort */

static volatile uint32_t g_preslot_lead_us = 0; /* 0 = pre-slot wake disabled */

static volatile bool g_slot_open = false;
static bool g_my_slot_next_cycle = false; /* set by housekeeping for the next wake */

static volatile uint32_t g_slot_deadline_lo = 0; /* TIM2 low-32 deadline */

#if BERPS_TICK_CENTI_US > 0U
/* ISR-open staging: the task stages width and eligibility BEFORE arming CH2
   (the arm's critical section orders the writes ahead of the interrupt
   enable), so the CH2 ISR can open the window at the compare event itself
   instead of after task wake-up latency -- the doorway that cost ~1 grid
   tick per slot (r006: 22.98/24). Sync-busy is the one gate that cannot be
   staged (a burst may start inside the armed cycle); the ISR reads that
   volatile flag live. */
static volatile uint32_t g_armed_width = 0;      /* slot width staged at arm  */
static volatile uint32_t g_armed_width_dur = 0;  /* the same in contract units (ticks) */
/* The width the OPEN window was opened with. The sender takes its grid origin, its border and
   the clamp of its demand report from here, not from the contract in effect: with the
   fixed-lead cycle job the next contract can be activated while a slot at the end of the
   cycle is still being sent (step6-mixed-fleet-2: such nodes reported their demand against
   the NEW width, their contract evolved differently and the ramp refused them 37 % more
   often). With the job behind the own slot the two are always the same value. */
static volatile uint32_t g_open_width_us = 0;
static volatile uint32_t g_open_width_dur = 0;
static volatile bool g_armed_eligible = false;   /* slot held + synced at arm */
static volatile bool g_slot_isr_decided = false; /* CH2 ISR ruled this cycle  */
#endif
static uint32_t g_slots_lost_to_sync = 0;        /* had a slot, but a sync exchange took the window */
static volatile uint32_t g_slots_over_sync = 0;  /* slots opened with a sync burst in flight (BERPS_SYNC_TAKES_SLOT 0) */
static uint32_t g_slots_empty = 0;               /* slot taken but the sender emitted 0 packets */
static uint32_t g_slots_missed_closed = 0U;      /* opened by CH2, closed again before the sender came round (timer-paced) */
static osThreadId g_sender_task = NULL;
/* Fixed-lead cycle job (BERPS_CYCLE_LEAD_US, restructure step 6). Set once at task start. */
static bool g_lead_mode = false;
static volatile bool g_ch4_job_phase = false; /* CH4's next event is the lead point, not the boundary */
/* A slot start the job could not arm yet because the PREVIOUS cycle's slot start is still
   pending on CH2 (a short slot in the last BERPS_CYCLE_LEAD_US of the cycle). The CH2 handler
   arms it the moment the pending one has fired. Written under a critical section. */
static volatile bool g_stage_valid = false;
static volatile uint32_t g_stage_raw_target = 0U;
static volatile uint32_t g_stage_width = 0U;
static volatile uint32_t g_stage_width_dur = 0U;
#if (BERPS_TICK_CENTI_US > 0U) || BERPS_WAKE_PROBE
static uint32_t g_job_overruns = 0U;          /* jobs that finished after their own slot start */
static uint32_t g_job_overrun_max_us = 0U;    /* the worst of them, past the slot start */
#endif
static volatile uint32_t g_slot_open_seq = 0U; /* slots the CH2 handler has opened (timer-paced sender) */
static uint32_t g_next_slot_offset_us = 0; /* slot offset within the next cycle (us) */

static uint32_t g_my_denied = 0;                            /* cycles this node was due but denied */
static uint32_t g_my_due_builds = 0; /* passes whose build gave this node a slot */
static uint32_t g_my_zero_width = 0; /* builds that listed this node with width zero: no slot armed */
static uint32_t g_demand_last_us = 0;                       /* schedule demand of the last built cycle */
static int32_t g_headroom_min_us = (int32_t)BERPS_CYCLE_DUR; /* worst headroom seen, contract units */
static uint64_t g_sched_digest_cycle = 0;
static uint32_t g_sched_digest = 0;
static uint8_t g_sched_blob[BERPS_SCHED_BLOB_MAX];
static uint16_t g_sched_blob_len = 0;

void berps_set_schedule_digest(uint64_t cycle, uint32_t digest,
                               const uint8_t *blob, uint16_t blob_len)
{
    taskENTER_CRITICAL();
    g_sched_digest_cycle = cycle;
    g_sched_digest = digest;
    memcpy(g_sched_blob, blob, blob_len);
    g_sched_blob_len = blob_len;
    taskEXIT_CRITICAL();
}

void berps_get_schedule_digest(uint64_t *cycle, uint32_t *digest,
                               uint8_t *blob, uint16_t *blob_len)
{
    taskENTER_CRITICAL();
    *cycle = g_sched_digest_cycle;
    *digest = g_sched_digest;
    memcpy(blob, g_sched_blob, g_sched_blob_len);
    *blob_len = g_sched_blob_len;
    taskEXIT_CRITICAL();
}

#if BERPS_WAKE_PROBE
#define BERPS_WAKE_BINS 10U /* <4 <8 <16 <32 <64 <128 <256 <512 <1024 >=1024 us */
typedef struct
{
    uint32_t n;
    uint64_t sum;
    uint32_t max;
    uint32_t bin[BERPS_WAKE_BINS];
} berps_wake_stat_t;
static berps_wake_stat_t g_wk_isr; /* compare event -> handler, us, from TIM2 */
static berps_wake_stat_t g_wk_snd; /* CH3 handler -> sender running, us         */
/* The cycle task's pass, wall time in us (2026-09-21, for restructure step 6: the pass
   is to move to a fixed lead before the cycle boundary and then has a deadline). Wall
   time on purpose: what the deadline has to cover includes whatever preempts the pass.
     pas  from the end of the step-aside to the next cycle's compares being armed
     drn  of that, draining the announce FIFO
     bld  of that, candidates -> sort -> offsets -> digest -> own slot
   max is per log line (the printer clears it), so the boot phase does not mask a run. */
static berps_wake_stat_t g_wk_pas;
static berps_wake_stat_t g_wk_drn;
static berps_wake_stat_t g_wk_bld;
static uint32_t g_pass_t0_cy = 0U;
static bool g_pass_open = false;
static berps_wake_stat_t g_wk_brp; /* CH2 handler -> BERPS task running, us     */
static volatile uint32_t g_wk_ch3_cy = 0U, g_wk_ch2_cy = 0U;
static volatile bool g_wk_ch3_armed = false, g_wk_ch2_armed = false;

/**
 * @brief Add one latency sample to a probe statistic.
 *
 * @param st Statistic to update.
 * @param us Latency in microseconds.
 */
static void berps_wake_add(berps_wake_stat_t *st, uint32_t us)
{
    uint32_t b = 0U;
    uint32_t edge = 4U;
    while ((b < (BERPS_WAKE_BINS - 1U)) && (us >= edge))
    {
        edge <<= 1;
        b++;
    }
    st->bin[b]++;
    st->n++;
    st->sum += us;
    if (us > st->max)
    {
        st->max = us;
    }
}

/**
 * @brief Format the three wake-latency statistics for the :9000 stream.
 *
 * Cumulative since boot, so a lost log line costs nothing; the reader takes
 * the last line of a run.
 *
 * @param buf Destination buffer.
 * @param len Its size.
 * @return Number of characters written.
 */
/**
 * @brief Format the cycle task's pass durations for the 'pass' line of the :9000 stream.
 *
 * Count, sum and histogram are cumulative (the reader differences two lines); max is the
 * largest value since the previous line and is cleared here. lead: the lead this board's
 * cycle job runs on (0 = behind its own slot); jovr/jomax: jobs that finished after their
 * own slot start, and the worst of them in us.
 *
 * @param buf destination.
 * @param len space left in buf.
 * @return characters written.
 */
int berps_pass_probe_format(char *buf, int len)
{
    int n = snprintf(buf, (size_t)len, " lead=%lu jovr=%lu jomax=%lu",
                     (unsigned long)(g_lead_mode ? BERPS_CYCLE_LEAD_US : 0U),
                     (unsigned long)g_job_overruns, (unsigned long)g_job_overrun_max_us);
    berps_wake_stat_t *st[3] = {&g_wk_pas, &g_wk_drn, &g_wk_bld};
    static const char *const nm[3] = {"pas", "drn", "bld"};
    for (uint32_t k = 0U; k < 3U; k++)
    {
        n += snprintf(buf + n, (size_t)(len - n), " %s_n=%lu %s_sum=%lu %s_max=%lu %s_h=",
                      nm[k], (unsigned long)st[k]->n, nm[k], (unsigned long)st[k]->sum,
                      nm[k], (unsigned long)st[k]->max, nm[k]);
        st[k]->max = 0U;
        for (uint32_t b = 0U; b < BERPS_WAKE_BINS; b++)
        {
            n += snprintf(buf + n, (size_t)(len - n), "%s%lu", (b != 0U) ? "/" : "",
                          (unsigned long)st[k]->bin[b]);
        }
    }
    return n;
}

int berps_wake_probe_format(char *buf, int len)
{
    int n = 0;
    const berps_wake_stat_t *st[3] = {&g_wk_isr, &g_wk_snd, &g_wk_brp};
    static const char *const nm[3] = {"isr", "snd", "brp"};
    for (uint32_t k = 0U; k < 3U; k++)
    {
        uint32_t mean = (st[k]->n != 0U) ? (uint32_t)(st[k]->sum / st[k]->n) : 0U;
        n += snprintf(buf + n, (size_t)(len - n), " %s_n=%lu %s_mean=%lu %s_max=%lu %s_h=",
                      nm[k], (unsigned long)st[k]->n, nm[k], (unsigned long)mean,
                      nm[k], (unsigned long)st[k]->max, nm[k]);
        for (uint32_t b = 0U; b < BERPS_WAKE_BINS; b++)
        {
            n += snprintf(buf + n, (size_t)(len - n), "%s%lu", (b != 0U) ? "/" : "",
                          (unsigned long)st[k]->bin[b]);
        }
    }
    return n;
}
#endif /* BERPS_WAKE_PROBE */

/**
 * @brief TIM2 output-compare demux: all BERPS wakes live on one timer.
 *
 * CH1 wakes the epoch-plane task (armed there). CH2 wakes the BERPS task at
 * its slot start (one-shot: the interrupt is disabled here and re-armed by
 * the task each cycle). CH3 is the optional pre-slot lead wake for the
 * sender task (one-shot, armed per scheduled cycle when a lead is
 * registered). CH4 is the cycle-boundary probe: it pulses PB14 (LD3) for
 * the logic analyzer and self-re-arms one cycle ahead in raw time, so
 * the heartbeat keeps running even if every task is dead; the task
 * re-anchors it to the corrected grid whenever a sync result lands.
 *
 * ISR context: nothing beyond the signal / pulse / compare update.
 *
 * @param htim Pointer to the timer handle that triggered the interrupt.
 */
void HAL_TIM_OC_DelayElapsedCallback(TIM_HandleTypeDef *htim)
{
    if (htim->Instance != TIM2)
    {
        return;
    }
    if (htim->Channel == HAL_TIM_ACTIVE_CHANNEL_1)
    {
        berps_epoch_plane_wake_isr();
    }
    else if (htim->Channel == HAL_TIM_ACTIVE_CHANNEL_2)
    {
#if BERPS_WAKE_PROBE
        berps_wake_add(&g_wk_isr, __HAL_TIM_GET_COUNTER(&htim2) -
                                      __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2));
        g_wk_ch2_cy = DWT->CYCCNT;
        g_wk_ch2_armed = true;
#endif
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC2); /* one-shot */
#if BERPS_TICK_CENTI_US > 0U
        /* ISR-open: this compare event IS the slot start, so the window's
           opening edge comes from the same hardware instant as its deadline
           (CCR2 + width) -- no task wake-up latency in the doorway. Beyond
           the file's usual signal-only ISR discipline by four volatile
           accesses; the alternative is losing the slot's first tick. */
#if BERPS_SYNC_TAKES_SLOT
        if (g_armed_eligible &&
            (udp_sync_in_holdover() || !udp_sync_is_busy()))
#else
        if (g_armed_eligible)
#endif
        {
            g_slot_deadline_lo =
                __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2) + g_armed_width;
            g_open_width_us = g_armed_width;
            g_open_width_dur = g_armed_width_dur;
            g_slot_open = true;
#if BERPS_SEND_TIMER_PACED
            /* Timer-paced sender: this compare IS its wake. The sequence number
               is what the sender trusts; the signal only gets it out of bed. */
            g_slot_open_seq++;
            if (g_sender_task != NULL)
            {
                osSignalSet(g_sender_task, BERPS_SLOT_OPEN_SIGNAL);
            }
#endif
#if !BERPS_SYNC_TAKES_SLOT
            if (udp_sync_is_busy() && !udp_sync_in_holdover())
            {
                g_slots_over_sync++; /* sent anyway: the burst's min-RTT pick copes */
            }
#endif
        }
        else
        {
            g_slot_open = false;
        }
        g_slot_isr_decided = true;
        if (g_stage_valid)
        {
            /* The job for the NEXT cycle ran while this slot start was still pending and
               left its slot here instead of overwriting the compare (step6-mixed-fleet,
               breathe: .110 lost 729 of 6,288 granted slots that way, with no counter
               moving, whenever its short slot started in the last 500 us of the cycle).
               Arm it now. If it has passed already, the compare below has too: open it
               here, anchored on its true start, and let the sender skip what is gone. */
            g_stage_valid = false;
            g_armed_width = g_stage_width;
            g_armed_width_dur = g_stage_width_dur;
            g_armed_eligible = true;
            __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_2, g_stage_raw_target);
            __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC2);
            __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC2);
            if ((int32_t)(udp_sync_get_raw_time_lo32() - g_stage_raw_target) >= 0)
            {
                __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC2);
                if (g_slot_open)
                {
                    g_slots_missed_closed++; /* the window opened above is overwritten unserved */
                }
                g_slot_deadline_lo = g_stage_raw_target + g_stage_width;
                g_open_width_us = g_stage_width;
                g_open_width_dur = g_stage_width_dur;
                g_slot_open = true;
#if BERPS_SEND_TIMER_PACED
                g_slot_open_seq++;
                if (g_sender_task != NULL)
                {
                    osSignalSet(g_sender_task, BERPS_SLOT_OPEN_SIGNAL);
                }
#endif
            }
        }
#endif
        if (!g_lead_mode)
        {
            osSignalSet(berpsTaskHandle, BERPS_SLOT_START_SIGNAL);
        }
    }
    else if (htim->Channel == HAL_TIM_ACTIVE_CHANNEL_3)
    {
#if BERPS_WAKE_PROBE
        berps_wake_add(&g_wk_isr, __HAL_TIM_GET_COUNTER(&htim2) -
                                      __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_3));
        g_wk_ch3_cy = DWT->CYCCNT;
        g_wk_ch3_armed = true;
#endif
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC3); /* one-shot */
        if (g_sender_task != NULL)
        {
#if BERPS_SEND_TIMER_PACED
            osSignalSet(g_sender_task, BERPS_TICK_SIGNAL); /* the sender's next tick */
#else
            osSignalSet(g_sender_task, BERPS_PRESLOT_SIGNAL);
#endif
        }
    }
    else if ((htim->Channel == HAL_TIM_ACTIVE_CHANNEL_4) && g_lead_mode && g_ch4_job_phase)
    {
        /* Fixed-lead cycle job: this compare is the lead point, BERPS_CYCLE_LEAD_US
           before the cycle boundary. Wake the cycle task and move the compare on to
           the boundary itself, where the probe pulse below fires as it always did. */
        g_ch4_job_phase = false;
#if BERPS_WAKE_PROBE
        g_wk_ch2_cy = DWT->CYCCNT; /* 'brp' keeps its meaning: interrupt -> cycle task running */
        g_wk_ch2_armed = true;
#endif
        __HAL_TIM_SET_COMPARE(
            &htim2, TIM_CHANNEL_4,
            __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_4) + BERPS_CYCLE_LEAD_US);
        osSignalSet(berpsTaskHandle, BERPS_JOB_SIGNAL);
    }
    else if (htim->Channel == HAL_TIM_ACTIVE_CHANNEL_4)
    {
#if !BERPS_SLOT_PROBE
        /* Cycle-boundary probe. Suppressed in a slot-probe build: PB14 then
           carries slot occupancy as a level, and a 1 us pulse on the same pin
           every cycle would punch holes in it. */
        HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, GPIO_PIN_SET);
        for (volatile int d = 0; d < 100; d++)
        {
            __NOP();
        }
        HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, GPIO_PIN_RESET);
#endif
        if (g_lead_mode)
        {
            /* next: the lead point of the following cycle */
            g_ch4_job_phase = true;
            __HAL_TIM_SET_COMPARE(
                &htim2, TIM_CHANNEL_4,
                __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_4) + BERPS_CYCLE_US - BERPS_CYCLE_LEAD_US);
        }
        else
        {
            __HAL_TIM_SET_COMPARE(
                &htim2, TIM_CHANNEL_4,
                __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_4) + BERPS_CYCLE_US);
        }
    }
}

/**
 * @brief Get the BERPS cycle length in microseconds.
 *
 * The cycle is a compile-time constant since the move to the TIM2 grid;
 * kept as a function for API stability.
 *
 * @return Cycle duration in microseconds.
 */
uint32_t berps_get_cycle_us(void)
{
    return BERPS_CYCLE_US;
}

/**
 * @brief Per-board cold-start sync backoff jitter, in microseconds.
 *
 * Before the first sync the clock is undefined, so every board retries on its
 * own free-running raw-clock grid. Powered up together they would request in
 * lockstep and swamp the single-threaded sync server within the same few
 * milliseconds. A fixed offset derived from the UID hash spreads those first
 * requests deterministically across the jitter window.
 *
 * @return UID-derived offset in [0, BERPS_PRESYNC_JITTER_US).
 */
static uint32_t berps_presync_jitter_us(void)
{
    return berps_uid_key() % BERPS_PRESYNC_JITTER_US;
}

/**
 * @brief Get the configured slot start offset (t_s) for the next cycle.
 *
 * @return Slot start time in microseconds relative to the cycle boundary.
 */
uint32_t berps_get_slot_start_us(void)
{
    return g_next_slot_offset_us;
}

/**
 * @brief Arm TIM2 CH2 to wake the BERPS task at a corrected-time target.
 *
 * Converts the target to raw time by subtracting the current sync offset.
 * The register sequence runs in a critical section: TIM2's DIER is shared
 * with the epoch plane (CH1) and the boundary probe (CH4), and the HAL
 * enable/disable macros are read-modify-write.
 *
 * Guards the set-and-missed race: a compare fires on equality only, so a
 * target the counter already passed would wait a full ~71.6 min wrap. In
 * that case the arm is rolled back and the caller proceeds immediately.
 *
 * @param target_corrected_us Absolute corrected-time target.
 * @return true if armed (caller should wait), false if the target already
 *         passed (caller proceeds without waiting).
 */
static bool berps_cycle_wake_arm(uint64_t target_corrected_us)
{
    int64_t off = udp_sync_get_offset_us();
    uint32_t raw_target = (uint32_t)((int64_t)target_corrected_us - off);
    bool armed = true;

    taskENTER_CRITICAL();
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_2, raw_target);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC2);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC2);

    if ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) >= 0)
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC2);
        armed = false;
    }
    taskEXIT_CRITICAL();
    return armed;
}

#if !BERPS_SEND_TIMER_PACED /* timer-paced: no lead wake, CH3 is the sender's tick channel */
/**
 * @brief Arm TIM2 CH3 to wake the sender task lead_us before slot start.
 *
 * Converts the corrected-time slot target to raw counter time by
 * subtracting the current sync offset, then backs off by the lead. Runs in
 * a critical section: TIM2's DIER is shared with CH1-CH3 and the HAL
 * enable macros are read-modify-write. Set-and-missed guard: if the lead
 * point has already passed, the arm is rolled back and no pre-slot wake
 * fires this cycle; the sender simply proceeds at the window signal.
 *
 * @param target_corrected_us Slot-start target in corrected time.
 * @param lead_us             Wake this many microseconds before the target.
 */
static void berps_preslot_arm(uint64_t target_corrected_us, uint32_t lead_us)
{
    int64_t off = udp_sync_get_offset_us();
    uint32_t raw_target =
        (uint32_t)((int64_t)target_corrected_us - off) - lead_us;

    taskENTER_CRITICAL();
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_3, raw_target);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC3);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC3);
    if ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) >= 0)
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC3);
    }
    taskEXIT_CRITICAL();
}
#endif

/**
 * @brief Anchor the TIM2 CH3 cycle-boundary probe to the corrected grid.
 *
 * Arms CH3 at the next cycle boundary (corrected % BERPS_CYCLE_US == 0).
 * From there the ISR self-re-arms it every BERPS_CYCLE_US of raw time;
 * between syncs the offset is constant, so raw steps equal corrected steps
 * and the probe stays on-grid. Called at task start and after every
 * applied sync result, to absorb offset steps.
 *
 * If the boundary slips past while arming, the compare is pushed one cycle
 * ahead instead of waiting out a counter wrap.
 */
static void berps_probe_anchor(void)
{
    int64_t off = udp_sync_get_offset_us();
    uint64_t boundary =
        ((udp_sync_get_corrected_time_us() / BERPS_CYCLE_US) + 1U) *
        (uint64_t)BERPS_CYCLE_US;
    uint32_t raw_target = (uint32_t)((int64_t)boundary - off);

    taskENTER_CRITICAL();
    g_ch4_job_phase = false; /* the compare written here is a boundary, not a lead point */
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_4, raw_target);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC4);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC4);

    if ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) >= 0)
    {
        /* boundary slipped past while arming: push one cycle ahead */
        __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_4,
                              raw_target + BERPS_CYCLE_US);
        __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC4);
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Set the slot start offset (t_s) for the next cycle.
 *
 * Stores the offset; the task loop folds it into the next TIM2 CH2 wake
 * target (cycle boundary + offset). Values >= the cycle length are ignored.
 *
 * @param slot_start_us Slot start time in microseconds relative to the
 *                      cycle boundary.
 */
void berps_set_slot_start_us(uint32_t slot_start)
{
    if (slot_start >= BERPS_CYCLE_DUR)
    {
        return;
    }
    /* contract units end here: the offset feeds TIM2 target arithmetic */
    g_next_slot_offset_us = BERPS_DUR_TO_US(slot_start);
}

#if BERPS_SEND_TIMER_PACED
/**
 * @brief Timer-paced sender: block until the slot-start interrupt has opened a NEW slot.
 *
 * The CH2 handler opens the window at the hardware instant of the slot start,
 * counts it and signals the sender. The count is the authority, not the signal:
 * a task notification's pending state is shared by all signal bits, so a wait
 * for a tick can swallow the wake of the next slot's opening (a slot that fills
 * the cycle opens while the previous one is still being sent). A slot is served
 * once: the same open window never satisfies two calls, so a sender that
 * finishes early does not send a second batch into the graze allowance. A slot
 * whose window has closed before the sender came round is skipped.
 *
 * @param remaining_us Out: microseconds left in the window (may be NULL).
 * @param timeout_ms   Give up after this long without a new slot.
 * @return true if a new slot is open now.
 */
bool berps_wait_slot_open(uint32_t *remaining_us, uint32_t timeout_ms)
{
    static uint32_t s_served_seq = 0U;
    uint32_t t_start = osKernelSysTick();
    for (;;)
    {
        uint32_t seq = g_slot_open_seq;
        if (seq != s_served_seq)
        {
            if (berps_can_send(remaining_us))
            {
                s_served_seq = seq;
                return true;
            }
            g_slots_missed_closed++; /* a granted slot with nothing sent: skp= on the :9000 line */
            s_served_seq = seq; /* opened and closed again before we came round */
        }
        uint32_t waited = osKernelSysTick() - t_start;
        if (waited >= timeout_ms)
        {
            return false;
        }
        osEvent ev = osSignalWait(BERPS_SLOT_OPEN_SIGNAL, timeout_ms - waited);
        if (ev.status != osEventSignal)
        {
            return false;
        }
    }
}

/**
 * @brief Timer-paced sender: sleep until the raw timer reaches a tick.
 *
 * Arms TIM2 CH3, which belongs to the sender alone in a timer-paced build, and
 * blocks until its interrupt signals the tick. Set-and-missed guard: a compare
 * written behind the counter would not match again for 71 minutes, so such an
 * arm is rolled back and the call returns at once; the frame then goes out late
 * by however much the caller was late, which is the catch-up the polling loop
 * had too. The raw clock decides, not the signal: any other notification ends the
 * wait early and the loop goes back to sleep, and the 2 ms timeout (a tick is
 * 123 us) keeps a lost interrupt from parking the sender.
 *
 * @param raw_target Tick instant on the raw TIM2 clock (low 32 bits, microseconds).
 */
void berps_sender_tick_wait(uint32_t raw_target)
{
    osSignalWait(BERPS_TICK_SIGNAL, 0); /* drop a stale tick */
    taskENTER_CRITICAL();
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_3, raw_target);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC3);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC3);
    bool missed = ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) >= 0);
    if (missed)
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC3);
    }
    taskEXIT_CRITICAL();
    if (missed)
    {
        return;
    }
    while ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) < 0)
    {
        osEvent ev = osSignalWait(BERPS_TICK_SIGNAL, 2);
        if (ev.status != osEventSignal)
        {
            break; /* timeout: the interrupt was lost, do not park the sender */
        }
    }
#if BERPS_WAKE_PROBE
    if (g_wk_ch3_armed)
    {
        uint32_t cy = DWT->CYCCNT - g_wk_ch3_cy;
        g_wk_ch3_armed = false;
        berps_wake_add(&g_wk_snd, cy / (SystemCoreClock / 1000000UL));
    }
#endif
}
#endif /* BERPS_SEND_TIMER_PACED */

/**
 * @brief Register the application's sender task for slot-open notifications.
 * @param sender CMSIS-RTOS handle of the task that calls berps_wait_slot().
 */
void berps_set_sender_task(osThreadId sender)
{
    g_sender_task = sender;
}

/**
 * @brief Non-blocking check: may the application transmit right now?
 *
 * True only while this node's slot is open. Writes the microseconds left in
 * the slot so the caller can size/split its send and stop before the skew reserve.
 *
 * @param[out] remaining_us Time left in the slot (0 if not open).
 * @return true if the application may transmit now.
 */
bool berps_can_send(uint32_t *remaining_us)
{
    if (!g_slot_open)
    {
        if (remaining_us != NULL)
        {
            *remaining_us = 0;
        }
        return false;
    }

    uint32_t now = udp_sync_get_raw_time_lo32();
    int32_t left = (int32_t)(g_slot_deadline_lo - now); /* wrap-safe for short spans */

    if (left <= 0)
    {
        if (remaining_us != NULL)
        {
            *remaining_us = 0;
        }
        return false;
    }

    if (remaining_us != NULL)
    {
        *remaining_us = (uint32_t)left;
    }
    return true;
}

/**
 * @brief Raw-clock instant this slot's send window opened (grid origin).
 *
 * The deadline is armed as open-instant plus the width in effect, so the
 * origin is recovered by subtraction. The tick-paced sender aligns every
 * packet to origin + k ticks: wake-up latency then skips ticks instead of
 * shifting the train, and the last frame cannot cross the border.
 *
 * @return TIM2 low-32 microsecond timestamp of the window opening.
 */
uint32_t berps_slot_start_lo32(void)
{
#if BERPS_TICK_CENTI_US > 0U
    return g_slot_deadline_lo - g_open_width_us;
#else
    return g_slot_deadline_lo -
           BERPS_DUR_TO_US(berps_epoch_plane_get_duration_in_effect());
#endif
}

/**
 * @brief Width the open window was opened with, in contract units (ticks on the grid).
 *
 * What the sender's border check and its demand report have to use: the contract in effect
 * may already be the next one while a slot at the end of the cycle is still being sent.
 */
uint32_t berps_slot_open_width_dur(void)
{
#if BERPS_TICK_CENTI_US > 0U
    return g_open_width_dur;
#else
    return berps_epoch_plane_get_duration_in_effect();
#endif
}

/**
 * @brief Count of due slots skipped because a sync exchange held the window.
 *
 * Incremented when the node had a slot this cycle but was mid-sync at slot
 * start, so the send window stayed shut. A high value on a node that sends
 * little points at sync/slot contention rather than denial.
 *
 * @return Monotonic count since boot.
 */
uint32_t berps_slots_lost_to_sync(void)
{
    return g_slots_lost_to_sync;
}

/**
 * @brief Record whether the sender emitted anything in the slot just taken.
 *
 * Called by the sender task after each open slot. A zero count means the node
 * held the window but produced no packets, isolating a payload-path stall from
 * denial or sync loss.
 *
 * @param packets_sent Datagrams the sender emitted this slot.
 */
void berps_note_slot_send(int packets_sent)
{
    if (packets_sent == 0)
    {
        g_slots_empty++;
    }
}

/**
 * @brief Count of slots that opened while a sync burst was in flight. Monotonic since boot.
 *
 * Only moves with BERPS_SYNC_TAKES_SLOT 0, where such a slot is sent instead of
 * being given up ('sovl' on the :9000 line; its counterpart is 'lts').
 */
uint32_t berps_slots_over_sync(void)
{
    return g_slots_over_sync;
}

/**
 * @brief Count of taken slots that emitted nothing. Monotonic since boot.
 */
uint32_t berps_slots_empty(void)
{
    return g_slots_empty;
}

/* Slack on the lead test below: the wake fires exactly lead_us early, so the
   distance to the slot start is a shade under the lead by the time the task
   runs. One tick of room absorbs the wake-up latency. */
#define BERPS_LEAD_SLACK_US 200U

static volatile uint32_t g_lead_ignored = 0U; /* lead wakes judged not current */

/**
 * @brief Count of lead wakes the sender ignored as not current. Monotonic since boot.
 *
 * Every one of them is a slot the sender did not prepare for, so outside the
 * boot phase this must stay flat ('lign' on the :9000 line).
 */
uint32_t berps_lead_ignored_count(void)
{
    return g_lead_ignored;
}

/**
 * @brief Count of slots the timer-paced sender found closed again on arrival. Monotonic since boot.
 *
 * The CH2 handler opened the window and it had run out before the sender
 * came round to it: a granted slot that carried nothing, skipped without a
 * frame tried, so neither the shed counters nor uns= see it ('skp' on the
 * :9000 line). Stays 0 in a build without BERPS_SEND_TIMER_PACED.
 */
uint32_t berps_slots_missed_closed(void)
{
    return g_slots_missed_closed;
}

/**
 * @brief Is a lead wake the one for the slot that is about to open?
 *
 * The signal machinery carries no cycle number. A wake is current when the
 * window is open already, or when the slot-start compare (TIM2 CH2) is armed
 * and no further away than the lead. The first case covers a slot that fills
 * the cycle: the lead point lies inside the previous slot, so the wake is set
 * while the sender is still sending and is collected late. t448 drained exactly
 * that wake as stale and started every slot a whole cycle late (35,968 of
 * 36,400 slots, worst case 32.7 ms).
 *
 * The second case is judged on the RAW timer against the armed compare, not on
 * a slot start recomputed from the corrected clock. CH2 and CH3 are armed
 * together, with the offset of that moment; a sync result that lands between
 * arming and the slot moves the corrected clock, and the recomputed start with
 * it, but not the two compares. The boards' crystals differ from the server by
 * up to 11 ppm, so one sync step is up to +-90 us (t457: median +50 us on .103
 * and .111). Against a 500 us lead that never mattered. With a 50 us lead the
 * recomputed start already lay in the past when the wake arrived, the wake was
 * ignored and the slot went unsent without any counter moving: t457 lost 28 and
 * 29 of 8,891 slots on exactly those two boards, one per sync.
 *
 * @param lead_us The lead the caller registered.
 * @return true if the wake belongs to the imminent slot.
 */
static bool berps_lead_is_current(uint32_t lead_us)
{
    if (berps_can_send(NULL))
    {
        return true; /* the slot is open: late, but ours */
    }
    if (__HAL_TIM_GET_IT_SOURCE(&htim2, TIM_IT_CC2) != SET)
    {
        return false; /* no slot start armed: fired already without opening, or rolled back */
    }
    int32_t ahead = (int32_t)(__HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2) -
                              udp_sync_get_raw_time_lo32());
    return (ahead >= 0) && ((uint32_t)ahead <= (lead_us + BERPS_LEAD_SLACK_US));
}

/**
 * @brief Block until this node's slot opens -- or, with a lead, until
 *        shortly before it.
 *
 * lead_us == 0: returns when the send window has opened, with the
 * remaining slot time (classic behavior).
 *
 * lead_us > 0: registers the lead and returns at slot start minus
 * lead_us (TIM2 CH3 wake), with *remaining_us = lead_us, the time left
 * to prepare data. The window is NOT open at that point: collect, then
 * call berps_wait_slot(0, ...) to wait for the window itself. The
 * registration is sticky across cycles; in cycles where the node holds
 * no slot, no lead wake fires and the call times out. Keep the lead
 * well below one cycle.
 *
 * Must be called from the task registered via berps_set_sender_task().
 *
 * @param lead_us      0 = wait for the open window; >0 = wake this many
 *                     microseconds before slot start.
 * @param[out] remaining_us Remaining slot time (lead_us == 0) or the
 *                     preparation budget, i.e. lead_us (lead_us > 0).
 * @param timeout_ms   Max wait.
 * @return true on the wake as described, false on timeout.
 */
bool berps_wait_slot(uint32_t lead_us, uint32_t *remaining_us, uint32_t timeout_ms)
{
    if (lead_us > 0U)
    {
        g_preslot_lead_us = lead_us;
        /* No blind drain here: a wake pending on entry is not stale by virtue
           of being early. With a slot that fills the cycle it is the wake for
           the slot now opening, set while the sender was still inside the last
           one. berps_lead_is_current() asks the clock instead (t448). */
        /* The deadline is the caller's, not each wake's: ignoring a wake must
           not buy another full timeout. t432 did exactly that -- with no CH3
           armed (a slot of nearly the whole cycle, see the step-aside), the
           window signal arrived every cycle, restarted the 1200 ms wait, and
           the caller's fallback to the classic window wait was never reached:
           the sender stood silent for 25 min while it was due every slot. */
        uint32_t t_start = osKernelSysTick();
        for (;;)
        {
            uint32_t waited = osKernelSysTick() - t_start;
            if (waited >= timeout_ms)
            {
                return false;
            }
            osEvent ev = osSignalWait(BERPS_PRESLOT_SIGNAL, timeout_ms - waited);
#if BERPS_WAKE_PROBE
            if (g_wk_ch3_armed && (ev.status == osEventSignal) &&
                ((ev.value.signals & (int32_t)BERPS_PRESLOT_SIGNAL) != 0))
            {
                uint32_t cy = DWT->CYCCNT - g_wk_ch3_cy;
                g_wk_ch3_armed = false;
                berps_wake_add(&g_wk_snd, cy / (SystemCoreClock / 1000000UL));
            }
#endif
            if (ev.status != osEventSignal)
            {
                return false;
            }
            /* osSignalWait returns on ANY notification. The send-window
               signal arrives here after the BERPS task's step-aside, i.e.
               just after our slot, and woke the sender into a 5.5 ms spin
               for a window that was not coming, every cycle (t427: nowin
               ~ one per slot). Only the lead bit is a lead wake. */
            if ((ev.value.signals & (int32_t)BERPS_PRESLOT_SIGNAL) != 0)
            {
                if (berps_lead_is_current(lead_us))
                {
                    break;
                }
                g_lead_ignored++; /* never silent again: t457 */
            }
        }
        if (remaining_us != NULL)
        {
            *remaining_us = lead_us;
        }
        return true;
    }

    osEvent ev = osSignalWait(BERPS_SEND_WINDOW_SIGNAL, timeout_ms);
    if (ev.status != osEventSignal)
    {
        return false;
    }
    return berps_can_send(remaining_us);
}

/**
 * @brief Main BERPS worker task.
 *
 * Waits for an IPv4 address, then runs once per TIM2 CH2 slot-start wake.
 *
 * Until the first successful clock sync the corrected clock equals the raw
 * clock, so the task free-runs a 33 ms retry cadence (sync attempts only).
 * Once synced, each wake it:
 *  - recomputes the announce slot and resets pending at epoch boundaries
 *  - applies a finished clock-sync result, re-anchoring the boundary probe
 *  - opens the application send window when scheduled and not syncing
 *  - drains incoming announces
 *  - filters due+pending candidates and rebuilds the schedule for the
 *    next cycle
 *
 * Sync cadence lives in udp_sync's interval ladder and admission on
 * the epoch plane; this task only applies finished results and reports
 * phase health
 *
 * Timing model:
 *  - TIM2 CH2 wakes the task at (cycle boundary + slot offset); targets
 *    derive directly from the corrected clock, so the grid is aligned by
 *    construction and needs no phase discipline.
 *  - TIM2 is also udp_sync's free-running microsecond timebase; CH4
 *    carries the cycle-boundary probe (PB14).
 *
 * @param argument Unused CMSIS-RTOS task argument.
 */

void berps_task(void const *argument)
{
    (void)argument;
    while (gnetif.ip_addr.addr == 0)
    {
        osDelay(100);
    }

    osDelay(1000); // let LwIP/ARP settle

    uint8_t my_uid[BERPS_UID_LEN];
    berps_get_uid(my_uid);

    berps_set_slot_start_us(0);
    berps_probe_anchor(); /* PB14 boundary probe runs from boot (raw grid pre-sync) */

    berps_membership_init();
    berps_epoch_plane_init();

    uint32_t last_sync_seq = 0;
    uint64_t last_announce_epoch = UINT64_MAX;
    static uint32_t kick_count = 0;

    DBG_PRINT("cycle=%lu us slot_start=%lu us\r\n",
              (unsigned long)berps_get_cycle_us(),
              (unsigned long)berps_get_slot_start_us());

    /* cycle of the most recent slot wake; see the capture site below */
    uint64_t wake_cycle =
        udp_sync_get_corrected_time_us() / (uint64_t)BERPS_CYCLE_US;

#if (BERPS_CYCLE_LEAD_US > 0U) && (BERPS_TICK_CENTI_US > 0U)
    /* Fixed-lead cycle job. BERPS_CYCLE_LEAD_MIXED puts only the odd priorities on it,
       so that one image gives a mixed fleet: both timings must derive the same schedule,
       and the sink's digest comparison shows whether they do. */
#if BERPS_CYCLE_LEAD_MIXED
    g_lead_mode = ((berps_get_priority() & 1U) != 0U);
#else
    g_lead_mode = true;
#endif
    if (g_lead_mode)
    {
        berps_probe_anchor(); /* CH4 again, now in its two-phase rhythm */
    }
#endif

    for (;;)
    {
        if (g_lead_mode)
        {
            /* --- fixed-lead cycle job (restructure step 6) ---------------------
             * TIM2 CH4 wakes this task BERPS_CYCLE_LEAD_US before every cycle
             * boundary, on every node alike, whatever the node's own slot looks
             * like. The job below then builds the cycle that is about to start
             * and arms CH2 for the node's slot in it. Nothing here waits for the
             * node's own slot any more, so a slot that fills the cycle cannot
             * push the job out of its place (the root of the t432 stall, of the
             * late starts and of the ignored lead wakes on a greedy node).
             * Timeout: two cycles, as a lost-interrupt fallback; the probe is
             * re-anchored and the job runs at once. */
            bool got_job = false;
            uint32_t j_start = osKernelSysTick();
            const uint32_t j_timeout_ms = (2U * BERPS_CYCLE_US) / 1000U + 2U;
            while (!got_job)
            {
                uint32_t waited = osKernelSysTick() - j_start;
                if (waited >= j_timeout_ms)
                {
                    break;
                }
                osEvent ev = osSignalWait(BERPS_JOB_SIGNAL, j_timeout_ms - waited);
                if (ev.status != osEventSignal)
                {
                    break;
                }
                got_job = ((ev.value.signals & (int32_t)BERPS_JOB_SIGNAL) != 0);
            }
            if (!got_job)
            {
                berps_probe_anchor(); /* CH4 lost its place: put it back on the grid */
            }
#if BERPS_WAKE_PROBE
            if (got_job && g_wk_ch2_armed)
            {
                uint32_t cy = DWT->CYCCNT - g_wk_ch2_cy;
                g_wk_ch2_armed = false;
                berps_wake_add(&g_wk_brp, cy / (SystemCoreClock / 1000000UL));
            }
#endif
            /* The cycle that is ending. Rounded to the NEAREST boundary, so a job
               that starts a little late still builds the cycle it was woken for
               instead of skipping it. Same number the job after the own slot used,
               so old and new timing derive the same schedule. */
            wake_cycle = ((udp_sync_get_corrected_time_us() + (uint64_t)(BERPS_CYCLE_US / 2U)) /
                          (uint64_t)BERPS_CYCLE_US) - 1U;
        }
        else
        {
            /* --- wake at this node's next slot start ---------------------------
             *
             * target is the next cycle boundary plus our offset within it, in
             * corrected time. Both terms are shared quantities: the boundary
             * because the grid is corrected_time / BERPS_CYCLE_US and every node is
             * disciplined to the same server, the offset because it came out of a
             * schedule every node built from the same membership. The pair resolves
             * to one absolute instant fleet-wide, with no local counter to drift
             * and no phase to negotiate.
             *
             * ((now / CYCLE) + 1) * CYCLE is strictly ahead of now, so there is no
             * already-passed case to repair here -- unlike the epoch plane, which
             * anchors on the sub-epoch currently in progress and has to push its
             * target forward a sub-epoch when the slot has gone by.
             *
             * Then three steps, each load-bearing:
             *
             *   drain   a CC interrupt that fired after the previous pass's timeout
             *           had already returned leaves the signal set. Left there it
             *           satisfies the wait below at once and returns before target.
             *   arm     TIM2 CH2, one-shot. berps_cycle_wake_arm() returns false
             *           when the compare already sits behind the counter, in which
             *           case there is nothing to wait for. The timeout is a
             *           lost-interrupt fallback: a dropped compare degrades to tick
             *           timing instead of hanging the plane.
             *   verify  the signal is not proof the instant arrived. The arm
             *           converts corrected to raw using the offset as it stood at
             *           arm time, so a sync landing before the compare fires moves
             *           the target out from under it. The corrected clock is the
             *           only authority, so re-wait in 1 ms steps until it agrees.
             *           This catches an early fire; a late one is already past the
             *           target and falls straight through.
             *
             * The pre-slot wake (CH3) arms only when a lead is configured and we
             * actually hold a slot next cycle. It hands the sender its preparation
             * time -- fetching a frame, filling a buffer -- ahead of the slot
             * rather than spending the slot's own microseconds on it. */

            {
                uint64_t now = udp_sync_get_corrected_time_us();
                /* Absolute: the slot of the cycle this pass BUILT for
                   (wake_cycle + 1), never "the next slot after now" -- that
                   form armed next cycle's slot inside the current cycle when
                   the offset lay ahead of the task's position (t109's send
                   doubler), and keying on wake_cycle also survives the
                   step-aside sleeping past a boundary (r008). A target the
                   counter already passed is caught by the arm's set-and-missed
                   rollback below. */
                uint64_t target =
                    (wake_cycle + 1U) * (uint64_t)BERPS_CYCLE_US +
                    g_next_slot_offset_us;
#if !BERPS_SEND_TIMER_PACED
                if (g_preslot_lead_us != 0U && g_my_slot_next_cycle)
                {
                    berps_preslot_arm(target, g_preslot_lead_us);
                }
#endif /* timer-paced: CH3 is the sender's tick channel, nobody else arms it */

#if BERPS_TICK_CENTI_US > 0U
                /* stage the CH2 ISR's open decision; the arm below enables the
                   interrupt inside a critical section, ordering these writes
                   ahead of any fire */
                g_slot_isr_decided = false;
                g_armed_width_dur = berps_epoch_plane_get_duration_in_effect();
                g_armed_width = BERPS_DUR_TO_US(g_armed_width_dur);
                g_armed_eligible = g_my_slot_next_cycle &&
                                   (udp_sync_is_synced() || udp_sync_clock_self_set());
#endif
                osSignalWait(BERPS_SLOT_START_SIGNAL, 0); /* drain stale wake */
                bool cycle_armed = berps_cycle_wake_arm(target);
#if BERPS_WAKE_PROBE
                if (g_pass_open)
                {
                    /* the pass ends here: the next cycle's compares are armed */
                    g_pass_open = false;
                    berps_wake_add(&g_wk_pas, (DWT->CYCCNT - g_pass_t0_cy) /
                                                  (SystemCoreClock / 1000000UL));
                }
#endif
                if (cycle_armed)
                {
                    uint32_t wait_ms = (uint32_t)((target - now) / 1000U) + 2U;
                    osSignalWait(BERPS_SLOT_START_SIGNAL, wait_ms);
#if BERPS_WAKE_PROBE
                    if (g_wk_ch2_armed)
                    {
                        uint32_t cy = DWT->CYCCNT - g_wk_ch2_cy;
                        g_wk_ch2_armed = false;
                        berps_wake_add(&g_wk_brp, cy / (SystemCoreClock / 1000000UL));
                    }
#endif
                }
                while (udp_sync_get_corrected_time_us() < target)
                {
                    osSignalWait(BERPS_SLOT_START_SIGNAL, 1);
                }
            }
        }
        /* The cycle this wake belongs to, captured BEFORE any deliberate
           delay. Both the schedule build (sched_cycle = wake_cycle + 1) and
           the next arm anchor to THIS number: sampling `now` again later
           let the step-aside slip past the boundary (r008, rank 10), and
           arming "the next slot after now" executed next cycle's slot one
           cycle early whenever the offset lay ahead of the task's position
           -- invisible while consecutive schedules were identical, a send
           doubler under multirate (t109: every period-N node delivered at
           residues 0 AND N-1). */
        if (!g_lead_mode)
        {
            wake_cycle = udp_sync_get_corrected_time_us() / (uint64_t)BERPS_CYCLE_US;
        }
#if BERPS_TICK_CENTI_US > 0U
        /* ISR-open leaves this task nothing slot-critical to do -- but its
           wake preempts the Normal-priority sender at the very instant the
           window opens (this task is AboveNormal): r007 measured the same
           22.98/24 ticks as the task-opened build. Step aside until the
           slot is over; everything below (sync digestion, bookkeeping,
           membership, rebuild, next arm) has the rest of the cycle. */
        if (!g_lead_mode && g_slot_isr_decided && g_slot_open)
        {
            /* Capped, so this pass always gets back before the next cycle's
               lead point: a slot of nearly the whole cycle (t432: 252 of 268
               ticks at the ramp peak) otherwise slept past it, both arms hit
               their set-and-missed rollback, and no CH3 wake was armed again
               for as long as the slot stayed that wide. The cap costs the
               last milliseconds of such a slot a task that shares its
               priority; the alternative was losing the slot entirely. */
            uint32_t step_ms = (g_armed_width / 1000U) + 2U;
            const uint32_t cap_ms = (BERPS_CYCLE_US / 1000U) - 4U;
            osDelay((step_ms < cap_ms) ? step_ms : cap_ms);
        }
#endif
#if BERPS_WAKE_PROBE
        g_pass_t0_cy = DWT->CYCCNT; /* the pass starts here, after the step-aside */
        g_pass_open = true;
#endif
        /* No clock yet: kick off a sync (async) and wait; can't schedule.
         * Rate-limit with a per-board jitter so boards powered up together
         * don't retry in lockstep and swamp the single-threaded sync server. */
        if (!udp_sync_is_synced())
        {
            static bool jitter_set = false;
            static uint32_t boot_lo = 0;
            static uint32_t next_presync_lo = 0;

            if (!netif_is_link_up(&gnetif))
            {
                jitter_set = false;
                continue;
            }

            uint32_t now_lo = udp_sync_get_raw_time_lo32();

            if (!jitter_set)
            {
                boot_lo = now_lo;
                next_presync_lo = now_lo + berps_presync_jitter_us();
                jitter_set = true;
            }

            /* Boot-order watchdog: kick/reset the link only while RX is
               unproven -- no frame of any kind has arrived. A missing time
               server no longer triggers a reset; peers' announces (or any
               other frame) prove the link, after which the node runs on
               whatever clock it has rather than rebooting. */
            if (!udp_sync_any_frame_received() &&
                (uint32_t)(now_lo - boot_lo) > BERPS_LINK_KICK_TIMEOUT_US)
            {
                if (kick_count < BERPS_MAX_LINK_KICKS)
                {
                    ethernetif_request_link_restart(); /* re-negotiate, keep running */
                    kick_count++;
                    boot_lo = now_lo; /* fresh window for this attempt */
                }
                else
                {
                    NVIC_SystemReset(); /* last resort */
                }
            }

            /* attempt to sync -- also the recovery path: keeps reaching for
               a server so a node left unsynced picks one up when it returns.
               Not gated on probe mode: while unsynced this is the ONLY
               driver, since the epoch plane's driver sits behind
               clock_established and requires membership. Gating it here
               would silence the probes it was meant to schedule. */
            if (!udp_sync_is_busy() &&
                (int32_t)(now_lo - next_presync_lo) >= 0)
            {
                udp_sync_request();
                next_presync_lo = now_lo + BERPS_PRESYNC_BASE_US +
                                  berps_presync_jitter_us();
            }
        }

        /* Don't schedule until the clock is established: link proven and the
           first burst resolved (synced, or fallen back to local time). The
           epoch plane gates on the same predicate, so both planes begin
           participating together, on whichever clock was established. */
        if (!udp_sync_clock_established())
        {
#if BERPS_WAKE_PROBE
            g_pass_open = false; /* no clock: nothing was built, not a pass */
#endif
            continue;
        }

        /* One grid sample per iteration: every cycle/epoch question below is
           answered from this struct, so no two readers in one pass can land
           on different sides of a boundary. grid.epoch is anchored to the
           cycle's start, so every node computes the same epoch for the same
           cycle regardless of its slot offset within it. */
        /* Anchor the grid sample to the WAKE cycle's start, not to `now`:
           after the step-aside a big-slot node processes this pass inside
           the NEXT cycle, and a now-based sample crossed epoch boundaries
           one cycle before its early-slot peers -- contract generations
           then applied one cycle apart and the boundary cycle's digests
           diverged (t112: 1.86 percent, one divergence per epoch, big-slot
           reporters only). wake_cycle's start gives every node building for
           the same sched_cycle the identical epoch by construction. */
        berps_grid_t grid =
            berps_grid_at(wake_cycle * (uint64_t)BERPS_CYCLE_US);

        berps_membership_advance_cycle(&grid); /* epoch bookkeeping */

        /* Recompute our announce slot only at epoch boundaries — synchronous
         * across nodes, like contract activation. */
        uint64_t epoch = grid.epoch;


        if (epoch != last_announce_epoch)
        {
            last_announce_epoch = epoch;
            /* Everything that turns over at an epoch boundary, in one place.
               advance_cycle() above adopted every PEER's new contract; this
               adopts ours off the same epoch, so local and remote entries
               change generation together. Fires once per epoch, so the matching
               call in berps_epoch_plane_announce() is not a duplicate: it
               covers a low-rank announce reaching the boundary first, which
               would otherwise publish over a contract never adopted. */
            berps_epoch_plane_activate_contract(epoch);
            berps_schedule_reset_pending(); /* pending dies at the boundary */
            uint8_t members;
            uint8_t rank = berps_membership_member_rank(
                my_uid, berps_epoch_plane_is_member(), &grid, &members);
            berps_epoch_plane_set_slot(rank, members);
            // DBG_PRINT("berps stack headroom: %lu words\r\n",
            //           (unsigned long)uxTaskGetStackHighWaterMark(NULL));
        }

        /* --- 1. apply a finished sync result, if a new one is ready --- */
        uint32_t seq = udp_sync_result_seq();
        if (seq != last_sync_seq)
        {
            last_sync_seq = seq;
            /* A stored result becomes the clock HERE, once per cycle and before
               anything below looks at the clock or arms a compare
               (BERPS_SYNC_APPLY_AT_PASS). */
            (void)udp_sync_apply_pending_offset();
            if (udp_sync_last_status() == UDP_SYNC_OK)
            {
                if (udp_sync_last_step_leaped())
                {
                    /* the offset jumped more than an epoch (first sync, or
                       recovery after a long loss): the epoch number is
                       discontinuous, so membership latched on the old
                       timeline is stale -- rejoin on the new clock */
                    berps_epoch_plane_reset_membership();
                }
                /* the offset may have stepped: re-anchor the boundary
                 * probe, which otherwise self-advances in raw time */
                berps_probe_anchor();
            }
            /* grid targets derive from the corrected clock directly, so
             * phase is aligned by construction; the ladder relaxes on
             * offset stability alone */
            udp_sync_ladder_update();
        }

        /* With the fixed lead this task runs BEFORE the slot, so there is no window to
           look after here: the job arms the slot below, after the build. */
        if (!g_lead_mode)
        {
            /* --- 2. open the send window only when NOT syncing, so the sync
             *        exchange in this slot stays clear of our own data; in
             *        holdover there is no measurement to protect, so the
             *        window opens regardless of the probe --- */
#if BERPS_TICK_CENTI_US > 0U
            if (g_slot_isr_decided)
            {
                /* the CH2 ISR already opened (or refused) the window at the
                   compare event itself; only the sender signal and the
                   bookkeeping remain here. The branch below is the fallback
                   for an arm that fell through (no ISR this cycle). */
#if !BERPS_SEND_TIMER_PACED
                if (g_slot_open && g_sender_task != NULL)
                {
                    osSignalSet(g_sender_task, BERPS_SEND_WINDOW_SIGNAL);
                }
#endif /* timer-paced: the CH2 handler has woken the sender already */
                if (!g_slot_open && g_my_slot_next_cycle && udp_sync_is_busy())
                {
                    g_slots_lost_to_sync++; /* had a slot, lost it to an overlapping sync */
                }
            }
            else
#endif
#if BERPS_SYNC_TAKES_SLOT
            if ((udp_sync_in_holdover() || !udp_sync_is_busy()) &&
                g_my_slot_next_cycle)
#else
            if (g_my_slot_next_cycle)
#endif
            {
                uint32_t my_width =
                    BERPS_DUR_TO_US(berps_epoch_plane_get_duration_in_effect());
            
                /* allow the graze zone, deny at its end: the rest of the
                   guard stays as the clock-skew reserve */
#if BERPS_TICK_CENTI_US > 0U
                /* Grid anchor: TIM2 CH2's compare register holds the exact raw
                   slot start this wake was armed for, so the deadline -- and the
                   grid origin derived from it -- is hardware-exact regardless of
                   task wake-up latency. If the arming fell through (target too
                   near, the while-loop fallthrough above), the compare is stale;
                   fall back to now. */
                {
                    uint32_t ccr2 = __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2);
                    uint32_t now_raw = udp_sync_get_raw_time_lo32();
                    if ((now_raw - ccr2) > 5000U)
                    {
                        ccr2 = now_raw; /* stale compare: anchor to now */
                    }
                    g_slot_deadline_lo = ccr2 + my_width;
                    g_open_width_us = my_width;
                    g_open_width_dur = berps_epoch_plane_get_duration_in_effect();
                }
#else
                g_slot_deadline_lo = udp_sync_get_raw_time_lo32() +
                                     my_width;
#endif

                g_slot_open = true;
                if (g_sender_task != NULL)
                {
#if BERPS_SEND_TIMER_PACED
                    /* the arm fell through and this task opened the window in the
                       handler's place: count and signal it the same way */
                    g_slot_open_seq++;
                    osSignalSet(g_sender_task, BERPS_SLOT_OPEN_SIGNAL);
#else
                    osSignalSet(g_sender_task, BERPS_SEND_WINDOW_SIGNAL);
#endif
                }
            }
            else
            {
                g_slot_open = false; /* syncing, not due, or denied -> no data this cycle */
                if (g_my_slot_next_cycle && udp_sync_is_busy())
                {
                    g_slots_lost_to_sync++; /* had a slot, lost it to an overlapping sync */
                }
            }
        }

        /* --- 3. housekeeping: drain announces, rebuild next slot --- */
        berps_membership_result_t poll_result;
#if BERPS_WAKE_PROBE
        uint32_t drn_t0 = DWT->CYCCNT;
#endif
        do
        {
            poll_result = berps_membership_poll(&grid);
        } while (poll_result != BERPS_MEMBERSHIP_NO_PACKET &&
                 poll_result != BERPS_MEMBERSHIP_SOCKET_ERROR);
#if BERPS_WAKE_PROBE
        berps_wake_add(&g_wk_drn, (DWT->CYCCNT - drn_t0) / (SystemCoreClock / 1000000UL));
        uint32_t bld_t0 = DWT->CYCCNT;
#endif

        static berps_node_snapshot_t nodes[BERPS_MAX_NODES];
        static berps_node_snapshot_t cand[BERPS_MAX_NODES];
        static uint32_t offsets[BERPS_MAX_NODES];

        uint32_t count = berps_membership_get_nodes(nodes, &grid, BERPS_MAX_REMOTE_NODES);
        // should never not be the case
        if (count < BERPS_MAX_NODES && berps_epoch_plane_is_member())
        {
            /* Self joins its own schedule only from its valid_from epoch --
               the same epoch-wait peers apply. Ungated, a rejoiner scheduled
               itself in its private view and could transmit its bootstrap
               contract during the join window (measured harmless across 25
               rejoins, but against the design's intent); a lone booting node
               still self-promotes through valid_from one epoch after its
               first announce, so a fleet of one waits one epoch and runs. */
            berps_epoch_plane_get_local_node(&nodes[count]);
            count++;
        }

        /* The schedule computed now ttakes effect at the next wake", so
         * due-ness is evaluated for cycle N+1 */
        uint64_t sched_cycle = wake_cycle + 1U;

        uint32_t cand_count =
            berps_schedule_filter_candidates(nodes, count, sched_cycle, cand);
        berps_schedule_sort_nodes(cand, cand_count);
        uint32_t total_dur =
            berps_schedule_build(cand, cand_count, offsets);
        {
            uint32_t h = 2166136261UL; /* FNV-1a offset basis */
            uint8_t blob[BERPS_SCHED_BLOB_MAX];
            uint16_t bl = 2U;
            blob[0] = (uint8_t)cand_count;
            blob[1] = 0U;
            for (uint32_t i = 0; i < cand_count; i++)
            {
                uint32_t key = 2166136261UL; /* per-candidate uid_key, same fold */
                const uint8_t *p = cand[i].uid;
                for (uint32_t b = 0; b < BERPS_UID_LEN; b++)
                {
                    h = (h ^ p[b]) * 16777619UL;
                    key = (key ^ p[b]) * 16777619UL;
                }
                /* the blob stays MICROSECONDS for the sink's parsers; the
                   conversion is deterministic, so digests agree fleet-wide,
                   and the denial sentinel passes through unconverted */
                uint32_t f[2] = {
                    (offsets[i] == BERPS_SCHEDULE_NO_SLOT)
                        ? BERPS_SCHEDULE_NO_SLOT
                        : BERPS_DUR_TO_US(offsets[i]),
                    BERPS_DUR_TO_US(cand[i].estimated_duration_ticks)};
                const uint8_t *q = (const uint8_t *)f;
                for (uint32_t b = 0; b < sizeof(f); b++)
                {
                    h = (h ^ q[b]) * 16777619UL;
                }
                memcpy(&blob[bl], &key, 4U);
                bl += 4U;
                memcpy(&blob[bl], &f[0], 4U);
                bl += 4U;
                memcpy(&blob[bl], &f[1], 4U);
                bl += 4U;
            }
            berps_set_schedule_digest(sched_cycle, h, blob, bl);
        }

        berps_schedule_update_pending(cand, cand_count, offsets);

        /* demand/headroom telemetry: total includes denied candidates, so
           headroom goes negative under overload — that is the signal */
        g_demand_last_us = total_dur;
        int32_t headroom = (int32_t)BERPS_CYCLE_DUR - (int32_t)total_dur;
        if (headroom < g_headroom_min_us)
        {
            g_headroom_min_us = headroom;
        }

        uint32_t my_offset;
        g_my_slot_next_cycle = false;
        if (berps_schedule_get_my_offset(cand, cand_count, offsets,
                                         my_uid, &my_offset) == 0)
        {
            if (my_offset == BERPS_SCHEDULE_NO_SLOT)
            {
                g_my_denied++; /* due (or pending) but the cycle had no room */
                berps_epoch_plane_note_denied();
                berps_set_slot_start_us(0);
            }
            else if (berps_epoch_plane_get_duration_in_effect() == 0U)
            {
                /* Listed with a contract of width zero: this node advertised
                   nothing to send (2026-09-24). The width in effect is what the
                   local snapshot above put into the candidate list, so this is
                   the schedule's own view of the node. The schedule carries it
                   at the running offset, but there is no window to open: no CH2
                   arm, no sender wake, no empty window in esl. Not a denial
                   either, nothing was asked. zw= on the :9000 line. */
                g_my_zero_width++;
                berps_set_slot_start_us(0);
            }
            else
            {
                berps_set_slot_start_us(my_offset);
                g_my_slot_next_cycle = true;
                g_my_due_builds++;
            }
        }
        else
        {
            /* not due this cycle: wake at the boundary for housekeeping only —
               not a denial, the contract simply isn't scheduled now */
            berps_set_slot_start_us(0);
        }
#if BERPS_WAKE_PROBE
        berps_wake_add(&g_wk_bld, (DWT->CYCCNT - bld_t0) / (SystemCoreClock / 1000000UL));
#endif

#if BERPS_TICK_CENTI_US > 0U
        if (g_lead_mode)
        {
            /* Fixed-lead cycle job: arm this node's slot in the cycle just built.
               Same staging as the loop top of the other timing, only here it sits
               directly behind the build, BERPS_CYCLE_LEAD_US before the boundary
               minus what the job took. */
            bool eligible = g_my_slot_next_cycle &&
                            (udp_sync_is_synced() || udp_sync_clock_self_set());
            uint32_t new_width_dur = berps_epoch_plane_get_duration_in_effect();
            uint32_t new_width = BERPS_DUR_TO_US(new_width_dur);
            uint64_t slot_target =
                sched_cycle * (uint64_t)BERPS_CYCLE_US + g_next_slot_offset_us;
            bool staged = false;

            /* Is the slot start of the cycle that is ENDING still pending on CH2? That is a
               short slot in the last BERPS_CYCLE_LEAD_US of the cycle: its compare, its width
               and its eligibility belong to it until it has fired. Then hand the new slot to
               the handler instead of arming over it. */
            taskENTER_CRITICAL();
            {
                int32_t ahead = (int32_t)(__HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2) -
                                          udp_sync_get_raw_time_lo32());
                /* An enabled CC2 with its compare ahead of the counter is always a slot start
                   that has not fired: a fired one is disabled by its handler, a missed one by
                   the arm's rollback. Anything up to a cycle ahead counts, so a job that runs a
                   little early (a fresh clock value) still sees it. */
                bool pending = (__HAL_TIM_GET_IT_SOURCE(&htim2, TIM_IT_CC2) == SET) &&
                               (ahead >= 0) && ((uint32_t)ahead < BERPS_CYCLE_US);
                if (pending)
                {
                    staged = true;
                    g_stage_valid = eligible;
                    if (eligible)
                    {
                        g_stage_raw_target =
                            (uint32_t)((int64_t)slot_target - udp_sync_get_offset_us());
                        g_stage_width = new_width;
                        g_stage_width_dur = new_width_dur;
                    }
                }
                else
                {
                    g_stage_valid = false;
                    g_slot_isr_decided = false;
                    g_armed_width = new_width;
                    g_armed_width_dur = new_width_dur;
                    g_armed_eligible = eligible;
                }
            }
            taskEXIT_CRITICAL();

            if (eligible && !staged)
            {
                if (!berps_cycle_wake_arm(slot_target))
                {
                    /* The job finished after its own slot start: only a node whose
                       slot sits at the very beginning of the cycle can get here. Open
                       the window now, anchored on the compare just written (the true
                       slot start), so the sender skips the ticks that are gone instead
                       of shifting the train. Counted: this must stay at zero. */
                    uint32_t ccr2 = __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2);
                    uint32_t over = udp_sync_get_raw_time_lo32() - ccr2;
                    g_job_overruns++;
                    if (over > g_job_overrun_max_us)
                    {
                        g_job_overrun_max_us = over;
                    }
                    taskENTER_CRITICAL();
                    g_slot_deadline_lo = ccr2 + g_armed_width;
                    g_open_width_us = g_armed_width;
                    g_open_width_dur = g_armed_width_dur;
                    g_slot_open = true;
                    g_slot_isr_decided = true;
                    g_slot_open_seq++;
                    taskEXIT_CRITICAL();
                    if (g_sender_task != NULL)
                    {
                        osSignalSet(g_sender_task, BERPS_SLOT_OPEN_SIGNAL);
                    }
                }
            }
#if BERPS_WAKE_PROBE
            if (g_pass_open)
            {
                /* the job ends here: this cycle's slot is armed */
                g_pass_open = false;
                berps_wake_add(&g_wk_pas, (DWT->CYCCNT - g_pass_t0_cy) /
                                              (SystemCoreClock / 1000000UL));
            }
#endif
        }
#endif
    }
}

/**
 * @brief Cycles in which this node was a candidate but received no slot.
 * @return Monotonic count since boot.
 */
uint32_t berps_get_denied_count(void)
{
    return g_my_denied;
}

/**
 * @brief Schedule demand of the most recently built cycle, in microseconds.
 *
 * Includes denied candidates and guards, so values above BERPS_CYCLE_US mean
 * the fleet asked for more than the cycle holds.
 */
/**
 * @brief Passes whose schedule build granted this node a slot.
 * @return Monotonic count since boot (diagnostic for multirate due-ness).
 */
uint32_t berps_get_due_builds(void)
{
    return g_my_due_builds;
}

uint32_t berps_get_demand_last_us(void)
{
    return BERPS_DUR_TO_US(g_demand_last_us);
}

/**
 * @brief Worst (minimum) cycle headroom seen since boot, in microseconds.
 * @return BERPS_CYCLE_US - demand at its worst; negative under overload.
 */
int32_t berps_get_headroom_min_us(void)
{
    int32_t h = g_headroom_min_us;
    if (h < 0)
    {
        return -(int32_t)BERPS_DUR_TO_US((uint32_t)(-h));
    }
    return (int32_t)BERPS_DUR_TO_US((uint32_t)h);
}

/**
 * @brief Fill of the most recently built cycle, in percent of the cycle.
 *
 * Demand of all candidates (denied ones included, each with its guard)
 * relative to BERPS_CYCLE_US. Every node computes the same schedule, so
 * this is fleet-wide load observed locally, at zero packet cost. Values
 * above 100 mean overload: the schedule is currently denying slots.
 *
 * BERPS only provides the measurement. Whether a node acts on it, for
 * example by shrinking its payload until the fill drops back below 100,
 * is application policy.
 *
 * @return Fill in percent; 0 before the first schedule build.
 */
uint32_t berps_get_fill_percent(void)
{
    return (g_demand_last_us * 100U) / BERPS_CYCLE_DUR;
}

/**
 * @brief Builds that listed this node with a contract of width zero. Monotonic since boot.
 *
 * Each one is a cycle in which the node stood in the schedule and held no slot
 * because it had advertised nothing to send: the counterpart of esl, which counts
 * the windows such a node used to open and leave empty ('zw' on the :9000 line).
 */
uint32_t berps_get_zero_width_count(void)
{
    return g_my_zero_width;
}

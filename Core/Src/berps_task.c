/**
 * @file berps_task.c
 * @brief The cycle plane: the cycle job, the slot timer, the send window.
 *
 * TIM2 is the one timer of the protocol. Its counter is the raw clock; its four compare
 * channels are the four wakes:
 *
 *   CH1  the epoch task's announce instant            (berps_epoch_plane.c)
 *   CH2  the start of this node's data slot           -> opens the send window, wakes the sender
 *   CH3  the sender's next tick inside its slot       -> wakes the sender
 *   CH4  the cycle boundary and, BERPS_CYCLE_LEAD_US before it, the lead point
 *                                                     -> wakes the cycle task
 *
 * THE CYCLE JOB is a sequence. It runs once per cycle at the lead point, on every node at the
 * same instant, and plans the cycle that is about to start:
 *
 *   wait for the lead point -> (no server clock: reach for a server) -> epoch boundary work
 *   -> adopt a new sync result -> drain the announces -> elect the time server
 *   -> (a retry period begins: ask the given time server again)
 *   -> build the schedule and its digest -> read off the own slot -> hand it to the slot timer
 *
 * A node that has no clock yet only reaches for a server, drains the announces, elects and
 * retries: the announces tell it which member serves time.
 *
 * THE SLOT TIMER is a state machine around CH2. The cycle job plans slots (under a critical
 * section), the CH2 interrupt consumes them:
 *
 *   state    event                                    action                         next
 *   IDLE     plan a slot                              arm CH2                        ARMED
 *            plan a slot whose start has passed       open the window at once        IDLE
 *   ARMED    CH2                                      open the window                IDLE
 *            plan a slot (the earlier one pending)    keep it for later              STAGED
 *            plan "no slot"                           -                              ARMED
 *   STAGED   CH2                                      open the window, arm the       ARMED
 *                                                     staged slot
 *            CH2, staged start already passed         open both windows in turn      IDLE
 *            plan a slot                              replace the staged slot        STAGED
 *            plan "no slot"                           drop the staged slot           ARMED
 *
 *   IDLE    no slot start on the timer; the CH2 interrupt is disabled.
 *   ARMED   CH2 holds the start of the node's next slot.
 *   STAGED  as ARMED, and the slot after it waits for CH2 to come free. This happens when a
 *           short slot starts inside the lead, after the job for the following cycle has run.
 *
 * CH4 alternates between two phases:
 *
 *   BOUNDARY_NEXT --CH4: pulse LD3--> LEAD_POINT_NEXT --CH4: wake the cycle task--> BOUNDARY_NEXT
 *   any phase --ch4_anchor (task start, applied sync result, missing lead point)--> BOUNDARY_NEXT
 *   any phase --ch4_anchor in a cycle whose lead point no job has served--> LEAD_POINT_NEXT
 *
 * THE SEND WINDOW is what the sender sees: open from a slot start until its deadline
 * (start + width). It has no closing event in normal operation; the sender compares the clock
 * with the deadline.
 * Every opening carries a sequence number, and a slot is served once.
 */
#include "main.h"
#include "lwip/netif.h"
#include <stdbool.h>
#include <stdio.h>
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

/* ------------------------------------------------------------------ configuration */

/* to the cycle task */
#define BERPS_JOB_SIGNAL (1U << 1) /* the lead point (CH4) */
/* to the sender task */
#define BERPS_SLOT_OPEN_SIGNAL (1U << 2) /* the window opened (CH2) */
#define BERPS_TICK_SIGNAL (1U << 3)      /* the armed tick is here (CH3) */

/* a node without a server clock asks for a sync attempt this often, plus a per-board offset */
#define BERPS_PRESYNC_INTERVAL_US BERPS_EPOCH_US
#define BERPS_PRESYNC_JITTER_US 50000U
/* a node that has never received a frame restarts its link, then itself */
#define BERPS_LINK_KICK_TIMEOUT_US 10000000U
#define BERPS_MAX_LINK_KICKS 3U

/* ------------------------------------------------------------------ state */

typedef enum
{
    SLOT_TIMER_IDLE = 0,
    SLOT_TIMER_ARMED,
    SLOT_TIMER_STAGED,
} slot_timer_state_t;

typedef struct
{
    uint32_t start_raw;   /* slot start on the raw timer; used for the staged slot only, an armed
                             slot's start is the compare register of CH2 */
    uint32_t width_us;
    uint32_t width_ticks;
} slot_t;

static volatile slot_timer_state_t g_slot_timer = SLOT_TIMER_IDLE;
static volatile slot_t g_armed;
static volatile slot_t g_staged;

/* the send window */
static volatile bool g_window_open = false;
static volatile uint32_t g_window_deadline = 0; /* raw timer, low 32 bits */
static volatile uint32_t g_window_width_us = 0;
static volatile uint32_t g_window_width_ticks = 0;
static volatile uint32_t g_window_seq = 0; /* openings so far */

typedef enum
{
    CH4_BOUNDARY_NEXT = 0, /* the compare holds a cycle boundary */
    CH4_LEAD_POINT_NEXT,   /* the compare holds a lead point */
} ch4_phase_t;
static volatile ch4_phase_t g_ch4_phase = CH4_BOUNDARY_NEXT;

/** ch4_anchor: no job is running, so no lead point counts as unserved. */
#define CH4_NO_JOB UINT64_MAX
/** ch4_anchor: the clock is on another time line, where no lead point has been served yet. */
#define CH4_NONE_SERVED 0U

static uint64_t g_boundary_epoch = UINT64_MAX; /* the epoch whose boundary work the cycle job has done */

static osThreadId g_sender_task = NULL;
static uint32_t g_next_slot_offset_us = 0; /* own slot offset in the cycle last built; 0 without a slot */

/* the slot, in the cycle last built, of the member whose time server this node asks */
static uint32_t g_server_slot_offset_us = 0;
static uint32_t g_server_slot_width_us = 0; /* 0: no such slot */

/* the schedule last built, published in every data frame */
static uint64_t g_sched_digest_cycle = 0;
static uint32_t g_sched_digest = 0;
static uint8_t g_sched_blob[BERPS_SCHED_BLOB_MAX];
static uint16_t g_sched_blob_len = 0;

/* reaching for a server while the node has no server clock */
static bool g_presync_started = false;
static uint32_t g_presync_since = 0; /* raw time the link watchdog counts from */
static uint32_t g_presync_next = 0;  /* raw time of the next sync request */
static uint32_t g_link_kicks = 0;

/* diagnostics */
static uint32_t g_my_denied = 0;
static uint32_t g_my_granted = 0;
static uint32_t g_my_zero_width = 0;
static uint32_t g_demand_last = 0;                        /* ticks */
static int32_t g_headroom_min = (int32_t)BERPS_CYCLE_TICKS; /* ticks */
static uint32_t g_slots_empty = 0;
static uint32_t g_slots_missed_closed = 0U;
static volatile uint32_t g_slots_over_sync = 0;
static uint32_t g_job_overruns = 0U;
static uint32_t g_job_overrun_max_us = 0U;

/* ------------------------------------------------------------------ probes (BERPS_WAKE_PROBE) */

#if BERPS_WAKE_PROBE
#define BERPS_WAKE_BINS 10U /* <4 <8 <16 <32 <64 <128 <256 <512 <1024 >=1024 us */
typedef struct
{
    uint32_t n;
    uint64_t sum;
    uint32_t max;
    uint32_t bin[BERPS_WAKE_BINS];
} berps_wake_stat_t;
static berps_wake_stat_t g_wk_isr; /* compare event -> its handler */
static berps_wake_stat_t g_wk_snd; /* CH3 handler -> sender running */
static berps_wake_stat_t g_wk_brp; /* CH4 lead point -> cycle task running */
static berps_wake_stat_t g_wk_pas; /* the whole cycle job */
static berps_wake_stat_t g_wk_drn; /* of it: draining the announces */
static berps_wake_stat_t g_wk_bld; /* of it: building the schedule */
static volatile uint32_t g_wk_ch3_cy = 0U, g_wk_ch4_cy = 0U;
static volatile bool g_wk_ch3_armed = false, g_wk_ch4_armed = false;
static uint32_t g_pass_t0_cy = 0U;

/**
 * @brief Add one sample to a probe statistic.
 *
 * @param st statistic.
 * @param us sample in microseconds.
 */
static void probe_add(berps_wake_stat_t *st, uint32_t us)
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

/** @brief Microseconds since a DWT cycle-counter stamp. */
static uint32_t probe_us_since(uint32_t cyccnt)
{
    return (DWT->CYCCNT - cyccnt) / (SystemCoreClock / 1000000UL);
}

/**
 * @brief Format the 'pass' line of the :9000 stream: the cycle job's durations.
 *
 * lead: the job's lead; jovr/jomax: jobs that finished after their own slot start and the
 * worst of them. Count, sum and histogram are cumulative; max is per line.
 *
 * @param buf destination.
 * @param len space left.
 * @return characters written.
 */
int berps_pass_probe_format(char *buf, int len)
{
    int n = snprintf(buf, (size_t)len, " lead=%lu jovr=%lu jomax=%lu",
                     (unsigned long)BERPS_CYCLE_LEAD_US,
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

/**
 * @brief Format the 'wake' line of the :9000 stream: the three wake latencies.
 *
 * @param buf destination.
 * @param len space left.
 * @return characters written.
 */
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

#define PROBE_ISR_LATENCY(channel) \
    probe_add(&g_wk_isr, __HAL_TIM_GET_COUNTER(&htim2) - __HAL_TIM_GET_COMPARE(&htim2, (channel)))
#define PROBE_STAMP(name) \
    do                    \
    {                     \
        g_wk_##name##_cy = DWT->CYCCNT; \
        g_wk_##name##_armed = true;     \
    } while (0)
#define PROBE_TAKE(name, stat) \
    do                         \
    {                          \
        if (g_wk_##name##_armed)                                \
        {                                                       \
            g_wk_##name##_armed = false;                        \
            probe_add(&(stat), probe_us_since(g_wk_##name##_cy)); \
        }                                                       \
    } while (0)
#define PROBE_PASS_BEGIN() (g_pass_t0_cy = DWT->CYCCNT)
#define PROBE_PASS_END() probe_add(&g_wk_pas, probe_us_since(g_pass_t0_cy))
#define PROBE_SPAN_BEGIN(var) uint32_t var = DWT->CYCCNT
#define PROBE_SPAN_END(var, stat) probe_add(&(stat), probe_us_since(var))
#else
#define PROBE_ISR_LATENCY(channel)
#define PROBE_STAMP(name)
#define PROBE_TAKE(name, stat)
#define PROBE_PASS_BEGIN()
#define PROBE_PASS_END()
#define PROBE_SPAN_BEGIN(var)
#define PROBE_SPAN_END(var, stat)
#endif

/* ------------------------------------------------------------------ the send window */

/**
 * @brief Open the send window for a slot. Interrupt context or critical section.
 *
 * @param start_raw   slot start on the raw timer.
 * @param width_us    slot width in microseconds.
 * @param width_ticks slot width in ticks.
 */
static inline __attribute__((always_inline)) void window_open(uint32_t start_raw, uint32_t width_us, uint32_t width_ticks)
{
    g_window_deadline = start_raw + width_us;
    g_window_width_us = width_us;
    g_window_width_ticks = width_ticks;
    g_window_open = true;
    g_window_seq++;
}

/** @brief Tell the sender that the window has opened. */
static inline __attribute__((always_inline)) void window_wake_sender(void)
{
    if (g_sender_task != NULL)
    {
        osSignalSet(g_sender_task, BERPS_SLOT_OPEN_SIGNAL);
    }
}

/**
 * @brief May the sender transmit now?
 *
 * @param[out] remaining_us microseconds left in the window, 0 if closed (may be NULL).
 * @return true while the window is open.
 */
bool berps_can_send(uint32_t *remaining_us)
{
    int32_t left = 0;
    if (g_window_open)
    {
        uint32_t now = udp_sync_get_raw_time_lo32();
        left = (int32_t)(g_window_deadline - now);
    }
    if (left <= 0)
    {
        left = 0;
    }
    if (remaining_us != NULL)
    {
        *remaining_us = (uint32_t)left;
    }
    return left > 0;
}

/** @brief Raw-timer instant the open window started at: tick 0 of the slot. */
uint32_t berps_slot_start_lo32(void)
{
    return g_window_deadline - g_window_width_us;
}

/** @brief Width the open window was opened with, in ticks. */
uint32_t berps_slot_open_width_ticks(void)
{
    return g_window_width_ticks;
}

/**
 * @brief Register the sender task: the task the window and tick wakes go to.
 *
 * @param sender its handle.
 */
void berps_set_sender_task(osThreadId sender)
{
    g_sender_task = sender;
}

/**
 * @brief Sender: block until a window opens that has not been served yet.
 *
 * The opening's sequence number decides, not the signal: a signal can be consumed by another
 * wait of the sender. A window that has closed again before the sender came round is counted
 * and skipped.
 *
 * @param[out] remaining_us microseconds left in the window (may be NULL).
 * @param timeout_ms        give up after this long.
 * @return true if a new window is open now.
 */
bool berps_wait_slot_open(uint32_t *remaining_us, uint32_t timeout_ms)
{
    static uint32_t s_served_seq = 0U;
    uint32_t t_start = osKernelSysTick();
    for (;;)
    {
        uint32_t seq = g_window_seq;
        if (seq != s_served_seq)
        {
            s_served_seq = seq;
            if (berps_can_send(remaining_us))
            {
                return true;
            }
            g_slots_missed_closed++;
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
 * @brief Sender: sleep until the raw timer reaches a tick (TIM2 CH3).
 *
 * A tick that has passed already returns at once. The clock decides, not the signal; the
 * 2 ms timeout covers a lost interrupt.
 *
 * @param raw_target tick instant on the raw timer, low 32 bits.
 */
void berps_sender_tick_wait(uint32_t raw_target)
{
    osSignalWait(BERPS_TICK_SIGNAL, 0); /* drop a stale tick */
    taskENTER_CRITICAL();
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_3, raw_target);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC3);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC3);
    bool passed = ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) >= 0);
    if (passed)
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC3);
    }
    taskEXIT_CRITICAL();
    if (passed)
    {
        return;
    }
    while ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) < 0)
    {
        osEvent ev = osSignalWait(BERPS_TICK_SIGNAL, 2);
        if (ev.status != osEventSignal)
        {
            break;
        }
    }
    PROBE_TAKE(ch3, g_wk_snd);
}

/**
 * @brief Sender: how many frames the slot just served carried.
 *
 * @param packets_sent frames sent in the slot.
 */
void berps_note_slot_send(int packets_sent)
{
    if (packets_sent == 0)
    {
        g_slots_empty++;
    }
}

/* ------------------------------------------------------------------ the slot timer (CH2) */

/**
 * @brief Arm TIM2 CH2 for a raw-timer instant. Critical section inside.
 *
 * @param raw_target the instant.
 * @return false if it has passed already; the compare is then not armed.
 */
static bool slot_timer_arm(uint32_t raw_target)
{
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

/**
 * @brief Is the slot start on CH2 still to come? Call inside a critical section.
 *
 * An enabled compare ahead of the counter has not fired: its handler disables it when it
 * fires, the arm disables one it wrote too late.
 */
static bool slot_timer_start_pending(void)
{
    int32_t ahead = (int32_t)(__HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2) -
                              udp_sync_get_raw_time_lo32());
    return (__HAL_TIM_GET_IT_SOURCE(&htim2, TIM_IT_CC2) == SET) &&
           (ahead >= 0) && ((uint32_t)ahead < BERPS_CYCLE_US);
}

/**
 * @brief Cycle job: hand the node's slot in the cycle just built to the slot timer.
 *
 *   an earlier slot start still pending -> STAGED (or stay ARMED if there is no new slot)
 *   else, with a slot                   -> ARMED; if its start has passed already, the
 *                                          window opens at once on its true start (counted)
 *   else                                -> IDLE
 *
 * The compare interrupt is enabled exactly while the state is not IDLE; the branch without
 * a pending start therefore disables it before it changes the state.
 *
 * @param has_slot    the node holds a slot in that cycle and has a clock to send on.
 * @param target_us   corrected time of the slot start.
 * @param width_ticks slot width in ticks.
 */
static void slot_timer_plan(bool has_slot, uint64_t target_us, uint32_t width_ticks)
{
    uint32_t width_us = BERPS_TICKS_TO_US(width_ticks);
    uint32_t raw_target = (uint32_t)((int64_t)target_us - udp_sync_get_offset_us());
    bool earlier_start_pending;

    taskENTER_CRITICAL();
    earlier_start_pending = slot_timer_start_pending();
    if (earlier_start_pending)
    {
        if (has_slot)
        {
            g_staged.start_raw = raw_target;
            g_staged.width_us = width_us;
            g_staged.width_ticks = width_ticks;
            g_slot_timer = SLOT_TIMER_STAGED;
        }
        else
        {
            g_slot_timer = SLOT_TIMER_ARMED; /* the pending slot stays; a staged one is dropped */
        }
    }
    else
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC2);
        g_armed.width_us = width_us;
        g_armed.width_ticks = width_ticks;
        g_slot_timer = has_slot ? SLOT_TIMER_ARMED : SLOT_TIMER_IDLE;
    }
    taskEXIT_CRITICAL();

    if (!has_slot || earlier_start_pending)
    {
        return;
    }
    if (!slot_timer_arm(raw_target))
    {
        uint32_t over = udp_sync_get_raw_time_lo32() - raw_target;
        g_job_overruns++;
        if (over > g_job_overrun_max_us)
        {
            g_job_overrun_max_us = over;
        }
        taskENTER_CRITICAL();
        g_slot_timer = SLOT_TIMER_IDLE;
        window_open(raw_target, g_armed.width_us, g_armed.width_ticks);
        taskEXIT_CRITICAL();
        window_wake_sender();
    }
}

/**
 * @brief TIM2 CH2 compare interrupt: the slot start.
 *
 *   ARMED   open the window                                         -> IDLE
 *   STAGED  open the window, arm the staged slot                    -> ARMED
 *           (staged start already passed: open that window at once  -> IDLE)
 *   IDLE    cannot happen (the interrupt is disabled in IDLE); handled by closing the window
 */
static inline __attribute__((always_inline)) void slot_timer_on_start_isr(void)
{
    PROBE_ISR_LATENCY(TIM_CHANNEL_2);
    __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC2); /* one-shot */

    slot_timer_state_t state = g_slot_timer;
    if (state == SLOT_TIMER_IDLE)
    {
        g_window_open = false;
        return;
    }

    window_open(__HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2), g_armed.width_us, g_armed.width_ticks);
    window_wake_sender();
    if (udp_sync_burst_in_flight())
    {
        g_slots_over_sync++; /* a slot sent while a sync burst is in flight */
    }

    if (state == SLOT_TIMER_ARMED)
    {
        g_slot_timer = SLOT_TIMER_IDLE;
        return;
    }

    /* STAGED */
    uint32_t start = g_staged.start_raw;
    g_armed.width_us = g_staged.width_us;
    g_armed.width_ticks = g_staged.width_ticks;
    g_slot_timer = SLOT_TIMER_ARMED;
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_2, start);
    __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC2);
    __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC2);
    if ((int32_t)(udp_sync_get_raw_time_lo32() - start) >= 0)
    {
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC2);
        g_slot_timer = SLOT_TIMER_IDLE;
        g_slots_missed_closed++; /* the window just opened is replaced unserved */
        window_open(start, g_armed.width_us, g_armed.width_ticks);
        window_wake_sender();
    }
}

/* ------------------------------------------------------------------ CH4: boundary and lead point */

/**
 * @brief Put CH4 back on the grid of the corrected clock.
 *
 * From there the handler alternates between lead point and boundary in raw time. Called at
 * task start, after every applied sync result (the offset may have stepped) and when a lead
 * point failed to come.
 *
 * The next instant is the boundary of the running cycle. Unless the clock stands in a cycle
 * whose lead point no job has served (a step forward across a boundary, a job that runs
 * late): CH4 is then put on that lead point, so the cycle after it is planned like every
 * other. If that lead point is less than one lead ahead, the caller runs the job at once.
 *
 * An instant that passes while it is being armed is replaced by the one that follows it on
 * the grid.
 *
 * @param served_cycle the cycle whose lead point the running job serves, CH4_NO_JOB if none.
 * @return true if the running cycle's lead point is unserved and CH4 does not hold it: the
 *         caller runs the job again at once.
 */
static bool ch4_anchor(uint64_t served_cycle)
{
    int64_t off = udp_sync_get_offset_us();
    uint64_t now = udp_sync_get_corrected_time_us();
    uint64_t cycle = now / (uint64_t)BERPS_CYCLE_US;
    uint64_t boundary = (cycle + 1U) * (uint64_t)BERPS_CYCLE_US;
    uint64_t lead_point = boundary - (uint64_t)BERPS_CYCLE_LEAD_US;
    bool unserved = (served_cycle != CH4_NO_JOB) && (cycle > served_cycle);
    bool lead = unserved && ((now + (uint64_t)BERPS_CYCLE_LEAD_US) < lead_point);
    bool holds_unserved = lead; /* until that lead point passes while arming */
    uint32_t raw_target = (uint32_t)((int64_t)(lead ? lead_point : boundary) - off);

    taskENTER_CRITICAL();
    for (;;)
    {
        g_ch4_phase = lead ? CH4_LEAD_POINT_NEXT : CH4_BOUNDARY_NEXT;
        __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_4, raw_target);
        __HAL_TIM_CLEAR_IT(&htim2, TIM_IT_CC4);
        __HAL_TIM_ENABLE_IT(&htim2, TIM_IT_CC4);
        if ((int32_t)(udp_sync_get_raw_time_lo32() - raw_target) < 0)
        {
            break;
        }
        /* passed while arming: after a lead point its boundary, after a boundary the lead
           point of the cycle that began */
        raw_target += lead ? BERPS_CYCLE_LEAD_US : (BERPS_CYCLE_US - BERPS_CYCLE_LEAD_US);
        lead = !lead;
        holds_unserved = false;
    }
    taskEXIT_CRITICAL();
    return unserved && !holds_unserved;
}

/**
 * @brief TIM2 CH4 compare interrupt.
 *
 *   lead point  wake the cycle task; next: the boundary
 *   boundary    pulse LD3 for the logic analyser; next: the lead point of the following cycle
 */
static inline __attribute__((always_inline)) void ch4_on_compare_isr(void)
{
    uint32_t compare = __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_4);
    if (g_ch4_phase == CH4_LEAD_POINT_NEXT)
    {
        g_ch4_phase = CH4_BOUNDARY_NEXT;
        PROBE_STAMP(ch4);
        __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_4, compare + BERPS_CYCLE_LEAD_US);
        osSignalSet(berpsTaskHandle, BERPS_JOB_SIGNAL);
        return;
    }
#if !BERPS_SLOT_PROBE /* in a slot-probe build LD3 shows slot occupancy instead */
    HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, GPIO_PIN_SET);
    for (volatile int d = 0; d < 100; d++)
    {
        __NOP();
    }
    HAL_GPIO_WritePin(LD3_GPIO_Port, LD3_Pin, GPIO_PIN_RESET);
#endif
    g_ch4_phase = CH4_LEAD_POINT_NEXT;
    __HAL_TIM_SET_COMPARE(&htim2, TIM_CHANNEL_4, compare + BERPS_CYCLE_US - BERPS_CYCLE_LEAD_US);
}

/**
 * @brief TIM2 output-compare interrupt: one handler per channel.
 *
 * @param htim the timer that fired.
 */
void HAL_TIM_OC_DelayElapsedCallback(TIM_HandleTypeDef *htim)
{
    if (htim->Instance != TIM2)
    {
        return;
    }
    switch (htim->Channel)
    {
    case HAL_TIM_ACTIVE_CHANNEL_1:
        berps_epoch_plane_wake_isr();
        break;
    case HAL_TIM_ACTIVE_CHANNEL_2:
        slot_timer_on_start_isr();
        break;
    case HAL_TIM_ACTIVE_CHANNEL_3:
        PROBE_ISR_LATENCY(TIM_CHANNEL_3);
        PROBE_STAMP(ch3);
        __HAL_TIM_DISABLE_IT(&htim2, TIM_IT_CC3); /* one-shot */
        if (g_sender_task != NULL)
        {
            osSignalSet(g_sender_task, BERPS_TICK_SIGNAL);
        }
        break;
    case HAL_TIM_ACTIVE_CHANNEL_4:
        ch4_on_compare_isr();
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ the cycle job, step by step */

/**
 * @brief Step: wait for the lead point.
 *
 * A lead point that does not come within two cycles (a lost interrupt) puts CH4 back on the
 * grid, and the job runs at once.
 *
 * @return the cycle that is ending; the job plans the one after it. Rounded to the nearest
 *         boundary, so a job that starts a little late still plans the cycle it was woken for.
 */
static uint64_t job_wait_for_lead_point(void)
{
    const uint32_t timeout_ms = (2U * BERPS_CYCLE_US) / 1000U + 2U;
    uint32_t t_start = osKernelSysTick();
    bool woken = false;
    while (!woken)
    {
        uint32_t waited = osKernelSysTick() - t_start;
        if (waited >= timeout_ms)
        {
            break;
        }
        osEvent ev = osSignalWait(BERPS_JOB_SIGNAL, timeout_ms - waited);
        if (ev.status != osEventSignal)
        {
            break;
        }
        woken = ((ev.value.signals & (int32_t)BERPS_JOB_SIGNAL) != 0);
    }
    if (!woken)
    {
        (void)ch4_anchor(CH4_NO_JOB);
    }
#if BERPS_WAKE_PROBE
    if (woken)
    {
        PROBE_TAKE(ch4, g_wk_brp);
    }
#endif
    return ((udp_sync_get_corrected_time_us() + (uint64_t)(BERPS_CYCLE_US / 2U)) /
            (uint64_t)BERPS_CYCLE_US) - 1U;
}

/**
 * @brief Step, only without a server clock, or before joining with a clock that is not the
 *        fleet's (udp_sync_clock_is_foreign): reach for a time server.
 *
 * While there is a server to ask, requests a sync attempt every BERPS_PRESYNC_INTERVAL_US
 * plus a per-board offset, so boards powered up together do not ask in step. While no frame
 * has ever arrived, the link is restarted every BERPS_LINK_KICK_TIMEOUT_US, and after
 * BERPS_MAX_LINK_KICKS restarts the board resets itself.
 *
 * @return false if the link is down: the job is skipped.
 */
static bool job_reach_for_server(void)
{
    if (!netif_is_link_up(&gnetif))
    {
        g_presync_started = false;
        return false;
    }
    uint32_t now = udp_sync_get_raw_time_lo32();
    uint32_t jitter = berps_uid_key() % BERPS_PRESYNC_JITTER_US;
    if (!g_presync_started)
    {
        g_presync_since = now;
        g_presync_next = now + jitter;
        g_presync_started = true;
    }

    if (!udp_sync_any_frame_received() &&
        (uint32_t)(now - g_presync_since) > BERPS_LINK_KICK_TIMEOUT_US)
    {
        if (g_link_kicks < BERPS_MAX_LINK_KICKS)
        {
            ethernetif_request_link_restart();
            g_link_kicks++;
            g_presync_since = now;
        }
        else
        {
            NVIC_SystemReset();
        }
    }

    if (!udp_sync_is_busy() && (int32_t)(now - g_presync_next) >= 0)
    {
        if (udp_sync_wants_attempt())
        {
            udp_sync_request();
        }
        g_presync_next = now + BERPS_PRESYNC_INTERVAL_US + jitter;
    }
    return true;
}

/**
 * @brief Step: what changes over at an epoch boundary.
 *
 * The peers' contracts (berps_membership_advance_cycle), then this node's own, the deferred
 * marks of the scheduler, and the announce layout for the new epoch. The clock plane is
 * told what the members' announces of the closed epoch said about a change of the fleet's
 * time: it decides here, on every node in the same job, whether the step is added.
 *
 * @param grid   grid of the cycle that is ending.
 * @param my_uid this node's UID.
 */
static void job_epoch_boundary(const berps_grid_t *grid, const uint8_t my_uid[BERPS_UID_LEN])
{
    berps_membership_advance_cycle(grid);
    if (grid->epoch == g_boundary_epoch)
    {
        return;
    }
    g_boundary_epoch = grid->epoch;
    berps_epoch_plane_on_epoch_boundary(grid->epoch);
    berps_schedule_reset_deferred();
    uint8_t members;
    uint8_t rank = berps_membership_member_rank(my_uid, berps_epoch_plane_is_member(), grid, &members);
    berps_epoch_plane_set_announce_rank(rank, members);

    uint64_t closed_epoch;
    uint32_t peers;
    uint32_t flagged;
    berps_membership_change_view(&closed_epoch, &peers, &flagged);
    udp_sync_change_on_epoch(closed_epoch, grid->epoch, peers, flagged);
}

/**
 * @brief How many epochs the fleet's time line moves when all nodes add a step in this job.
 *
 * Taken from two instants that are the same on every node: the cycle this job serves, and
 * the boundary it would have planned for, moved by the step. So all nodes move their stored
 * epochs by the same number, however far their clocks are apart by a few microseconds.
 *
 * @param grid grid of the cycle that is ending.
 * @param step the step all nodes add, microseconds.
 * @return epochs to add to every stored epoch.
 */
static int64_t job_epoch_shift(const berps_grid_t *grid, int64_t step)
{
    uint64_t boundary = grid->cycle_start_us + (uint64_t)BERPS_CYCLE_US;
    berps_grid_t landing = berps_grid_at((uint64_t)((int64_t)boundary + step));

    return (int64_t)landing.epoch - (int64_t)grid->epoch;
}

/**
 * @brief Step: adopt a sync result the worker has published since the last job.
 *
 * A stored offset becomes the clock here, before anything below reads the clock or arms a
 * compare; the first offset of another server waits for the first job of the next epoch.
 * The step of a change of the fleet's time is added here too, in the job in which the epoch
 * boundary step found the change complete. A leap (udp_sync_take_leap) makes the node join
 * again and forget its peers. CH4 is put back on the corrected grid, and the sync ladder
 * moves.
 *
 * A step forward may carry the clock across the boundary this job was woken for. The cycle
 * it lands in still needs its job: CH4 is put on that cycle's lead point, or, when that is
 * too close or past, the job signals itself and plans the following cycle at once.
 *
 * When the step of a change moves the whole fleet to another time line
 * (UDP_SYNC_CHANGE_MOVED), the node keeps its membership and its peers: every epoch they
 * name moves by the number of epochs the line moved (job_epoch_shift). The cycle this job
 * was about to plan belongs to the line the fleet has left, so the job plans nothing; the
 * next one runs at the first lead point of the new line.
 *
 * @param grid         grid of the cycle that is ending.
 * @param ending_cycle the cycle whose lead point woke this job.
 * @return false if the fleet moved to another time line: this job plans no cycle.
 */
static bool job_adopt_sync_result(const berps_grid_t *grid, uint64_t ending_cycle)
{
    static uint32_t s_seq = 0;

    uint32_t seq = udp_sync_result_seq();
    bool fresh = (seq != s_seq);
    s_seq = seq;
    int64_t step = 0;
    udp_sync_change_t changed = udp_sync_change_apply(&step);
    if (changed == UDP_SYNC_CHANGE_MOVED)
    {
        int64_t delta = job_epoch_shift(grid, step);
        berps_membership_move_epochs(delta);
        berps_epoch_plane_move_epochs(delta);
        g_boundary_epoch = (uint64_t)((int64_t)g_boundary_epoch + delta);
        if (ch4_anchor(CH4_NONE_SERVED))
        {
            osSignalSet(berpsTaskHandle, BERPS_JOB_SIGNAL);
        }
        if (fresh)
        {
            udp_sync_ladder_update();
        }
        return false;
    }
    bool applied = udp_sync_apply_pending_offset(grid->epoch);
    bool leaped = udp_sync_take_leap();
    if (leaped)
    {
        berps_epoch_plane_reset_membership(); /* another time line: join again ... */
        berps_membership_forget_peers();      /* ... and learn its members anew */
    }
    if ((changed != UDP_SYNC_CHANGE_NONE) || applied || leaped ||
        (fresh && (udp_sync_last_status() == UDP_SYNC_OK)))
    {
        /* the clock may have stepped */
        if (ch4_anchor(ending_cycle))
        {
            osSignalSet(berpsTaskHandle, BERPS_JOB_SIGNAL);
        }
    }
    if (fresh)
    {
        udp_sync_ladder_update();
    }
    return true;
}

/**
 * @brief Step: read the link, and join again when it has come back.
 *
 * A node whose link was down has lost its peers and holds the schedule of a fleet of one.
 * When the link returns it resets its membership and forgets its peers, so it joins the
 * fleet again instead of sending by that schedule.
 *
 * @return true if the link is up.
 */
static bool job_link_is_up(void)
{
    static bool s_link_was_up = true;

    bool link_up = netif_is_link_up(&gnetif);
    if (link_up && !s_link_was_up)
    {
        berps_epoch_plane_reset_membership();
        berps_membership_forget_peers();
    }
    s_link_was_up = link_up;
    return link_up;
}

/** @brief Step: book every announce that arrived since the last job. */
static void job_drain_announces(void)
{
    berps_membership_result_t result;
    do
    {
        result = berps_membership_poll();
    } while (result != BERPS_MEMBERSHIP_NO_PACKET && result != BERPS_MEMBERSHIP_SOCKET_ERROR);
}

/**
 * @brief Step: elect the time server.
 *
 * As the fallback, this node serves time if it is a member and one of the
 * BERPS_TIME_SERVER_COUNT lowest members in the election order. The clock plane then
 * decides whom the node asks for the time (udp_sync_elect).
 *
 * @param grid   grid of the cycle that is ending: its epoch selects the members.
 * @param my_uid this node's UID.
 */
static void job_elect_time_server(const berps_grid_t *grid, const uint8_t my_uid[BERPS_UID_LEN])
{
    bool lowest_member = berps_epoch_plane_is_member() &&
                         berps_membership_is_among_lowest(my_uid, berps_get_priority(), grid,
                                                          BERPS_TIME_SERVER_COUNT);
    udp_sync_elect(lowest_member);
}

/**
 * @brief Step: when a retry period begins, ask again who did not answer.
 *
 * The given time server while it is away, on the node whose retry it is (the node that
 * leads the time, or a node whose leader follows the given server), and a member's server
 * that fell silent. The periods are counted on the shared clock, so the retries of
 * successive periods lie one period apart.
 */
static void job_retry_given_server(void)
{
    if (udp_sync_probe_due() && !udp_sync_is_busy())
    {
        udp_sync_request();
    }
}

/**
 * @brief Publish the slot of the member whose time server this node asks.
 *
 * The epoch task keeps its sync bursts out of that slot.
 *
 * @param cand    candidates of the built schedule, in schedule order.
 * @param count   their number.
 * @param offsets their slot offsets in ticks, or BERPS_SCHEDULE_NO_SLOT.
 */
static void job_publish_server_slot(const berps_node_snapshot_t *cand, uint32_t count,
                                    const uint32_t *offsets)
{
    uint8_t server_uid[BERPS_UID_LEN];
    uint32_t offset_us = 0U;
    uint32_t width_us = 0U;

    if (udp_sync_member_server(server_uid))
    {
        for (uint32_t i = 0; i < count; i++)
        {
            if ((memcmp(cand[i].uid, server_uid, BERPS_UID_LEN) == 0) &&
                (offsets[i] != BERPS_SCHEDULE_NO_SLOT))
            {
                offset_us = BERPS_TICKS_TO_US(offsets[i]);
                width_us = BERPS_TICKS_TO_US(cand[i].width_ticks);
            }
        }
    }
    taskENTER_CRITICAL();
    g_server_slot_offset_us = offset_us;
    g_server_slot_width_us = width_us;
    taskEXIT_CRITICAL();
}

/**
 * @brief Epoch task: the slot, in the cycle last built, of the member whose time server
 *        this node asks.
 *
 * @param[out] offset_us slot offset in the cycle, microseconds.
 * @param[out] width_us  slot width, microseconds.
 * @return false if the node asks no member, or that member has no slot in the cycle.
 */
bool berps_time_server_slot_us(uint32_t *offset_us, uint32_t *width_us)
{
    taskENTER_CRITICAL();
    *offset_us = g_server_slot_offset_us;
    *width_us = g_server_slot_width_us;
    taskEXIT_CRITICAL();
    return *width_us > 0U;
}

/**
 * @brief Publish the digest of a built schedule.
 *
 * The digest is an FNV-1a hash over, per candidate in schedule order, its UID, its offset
 * and its width (both in microseconds; a denied candidate keeps the no-slot value). The blob
 * is the same content readable: count, pad, then UID key, offset and width per candidate.
 * Both travel in every data frame, so a sink can compare the nodes' schedules.
 *
 * @param cycle   cycle the schedule is for.
 * @param cand    candidates in schedule order.
 * @param count   their number.
 * @param offsets their slot offsets in ticks, or BERPS_SCHEDULE_NO_SLOT.
 */
static void job_publish_digest(uint64_t cycle, const berps_node_snapshot_t *cand, uint32_t count,
                               const uint32_t *offsets)
{
    uint32_t h = 2166136261UL;
    uint8_t blob[BERPS_SCHED_BLOB_MAX];
    uint16_t bl = 2U;
    blob[0] = (uint8_t)count;
    blob[1] = 0U;
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t key = 2166136261UL;
        const uint8_t *p = cand[i].uid;
        for (uint32_t b = 0; b < BERPS_UID_LEN; b++)
        {
            h = (h ^ p[b]) * 16777619UL;
            key = (key ^ p[b]) * 16777619UL;
        }
        uint32_t f[2] = {
            (offsets[i] == BERPS_SCHEDULE_NO_SLOT) ? BERPS_SCHEDULE_NO_SLOT : BERPS_TICKS_TO_US(offsets[i]),
            BERPS_TICKS_TO_US(cand[i].width_ticks)};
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

    taskENTER_CRITICAL();
    g_sched_digest_cycle = cycle;
    g_sched_digest = h;
    memcpy(g_sched_blob, blob, bl);
    g_sched_blob_len = bl;
    taskEXIT_CRITICAL();
}

/**
 * @brief Sender: the digest and blob of the schedule last built.
 *
 * @param[out] cycle    cycle the schedule is for.
 * @param[out] digest   its digest.
 * @param[out] blob     its blob, up to BERPS_SCHED_BLOB_MAX bytes.
 * @param[out] blob_len length of the blob.
 */
void berps_get_schedule_digest(uint64_t *cycle, uint32_t *digest, uint8_t *blob, uint16_t *blob_len)
{
    taskENTER_CRITICAL();
    *cycle = g_sched_digest_cycle;
    *digest = g_sched_digest;
    memcpy(blob, g_sched_blob, g_sched_blob_len);
    *blob_len = g_sched_blob_len;
    taskEXIT_CRITICAL();
}

/** What the schedule of one cycle holds for this node. */
typedef enum
{
    OWN_SLOT_NOT_DUE = 0, /* not a candidate in this cycle */
    OWN_SLOT_DENIED,      /* a candidate, but the cycle was full */
    OWN_SLOT_ZERO_WIDTH,  /* listed with a contract of width zero: nothing to send */
    OWN_SLOT_GRANTED,     /* a slot at g_next_slot_offset_us */
} own_slot_t;

/**
 * @brief Step: build the schedule of a cycle and read off this node's slot.
 *
 * Candidates are the members due in that cycle (and those denied in the previous one), this
 * node included once it is a member; sorted by priority, placed back to back from the cycle
 * start. Every node builds the same schedule from the same contracts.
 *
 * @param cycle  cycle to build.
 * @param grid   grid of the cycle that is ending: its epoch selects the contracts.
 * @param my_uid this node's UID.
 * @return this node's verdict; for OWN_SLOT_GRANTED the offset is in g_next_slot_offset_us.
 */
static own_slot_t job_build_schedule(uint64_t cycle, const berps_grid_t *grid,
                                     const uint8_t my_uid[BERPS_UID_LEN])
{
    static berps_node_snapshot_t nodes[BERPS_MAX_NODES];
    static berps_node_snapshot_t cand[BERPS_MAX_NODES];
    static uint32_t offsets[BERPS_MAX_NODES];

    uint32_t count = berps_membership_get_nodes(nodes, grid, BERPS_MAX_REMOTE_NODES);
    if (berps_epoch_plane_is_member())
    {
        berps_epoch_plane_get_local_node(&nodes[count]);
        count++;
    }

    uint32_t cand_count = berps_schedule_filter_candidates(nodes, count, cycle, cand);
    berps_schedule_sort_nodes(cand, cand_count);
    uint32_t total = berps_schedule_build(cand, cand_count, offsets);
    job_publish_digest(cycle, cand, cand_count, offsets);
    job_publish_server_slot(cand, cand_count, offsets);
    berps_schedule_update_deferred(cand, cand_count, offsets);

    g_demand_last = total;
    int32_t headroom = (int32_t)BERPS_CYCLE_TICKS - (int32_t)total;
    if (headroom < g_headroom_min)
    {
        g_headroom_min = headroom;
    }

    own_slot_t verdict = OWN_SLOT_NOT_DUE;
    uint32_t my_offset = 0U;
    if (berps_schedule_get_my_offset(cand, cand_count, offsets, my_uid, &my_offset) == 0)
    {
        if (my_offset == BERPS_SCHEDULE_NO_SLOT)
        {
            verdict = OWN_SLOT_DENIED;
        }
        else if (berps_epoch_plane_get_duration_in_effect() == 0U)
        {
            verdict = OWN_SLOT_ZERO_WIDTH;
        }
        else
        {
            verdict = OWN_SLOT_GRANTED;
        }
    }

    g_next_slot_offset_us = 0U;
    switch (verdict)
    {
    case OWN_SLOT_DENIED:
        g_my_denied++;
        berps_epoch_plane_note_denied();
        break;
    case OWN_SLOT_ZERO_WIDTH:
        g_my_zero_width++;
        break;
    case OWN_SLOT_GRANTED:
        g_next_slot_offset_us = BERPS_TICKS_TO_US(my_offset);
        g_my_granted++;
        break;
    case OWN_SLOT_NOT_DUE:
    default:
        break;
    }
    return verdict;
}

/* ------------------------------------------------------------------ the cycle task */

/**
 * @brief The cycle task: one job per cycle, at the lead point.
 *
 * @param argument unused.
 */
void berps_task(void const *argument)
{
    (void)argument;
    while (gnetif.ip_addr.addr == 0)
    {
        osDelay(100);
    }
    osDelay(1000); /* let the IP stack settle */

    uint8_t my_uid[BERPS_UID_LEN];
    berps_get_uid(my_uid);

    (void)ch4_anchor(CH4_NO_JOB); /* the boundary pulse runs from here on */
    berps_membership_init();
    berps_epoch_plane_init();
    udp_sync_time_server_init();
    (void)ch4_anchor(CH4_NO_JOB); /* and the first job starts from a fresh boundary, not from a lead point */
    osSignalWait(BERPS_JOB_SIGNAL, 0); /* that passed during the two inits */

    for (;;)
    {
        uint64_t ending_cycle = job_wait_for_lead_point();
        uint64_t next_cycle = ending_cycle + 1U;
        PROBE_PASS_BEGIN();

        bool link_up = job_link_is_up();
        if (udp_sync_is_synced() && (berps_epoch_plane_is_member() || !udp_sync_clock_is_foreign()))
        {
            g_presync_started = false; /* the next reach starts its timers anew */
        }
        else if (!job_reach_for_server())
        {
            udp_sync_elect(false); /* no link: this node serves nobody, and what it heard grows old */
            continue;
        }

        /* One grid for the whole job, taken at the START of the ending cycle: every node
           planning the same cycle then uses the same epoch, wherever its job runs. */
        berps_grid_t grid = berps_grid_at(ending_cycle * (uint64_t)BERPS_CYCLE_US);

        if (!udp_sync_startup_done())
        {
            job_drain_announces(); /* no clock yet: only the time-server status is taken */
            job_elect_time_server(&grid, my_uid);
            job_retry_given_server();
            continue;
        }

        job_epoch_boundary(&grid, my_uid);
        if (!job_adopt_sync_result(&grid, ending_cycle))
        {
            continue; /* the fleet moved to another time line: the next job plans its first cycle */
        }

        PROBE_SPAN_BEGIN(t_drain);
        job_drain_announces();
        PROBE_SPAN_END(t_drain, g_wk_drn);

        job_elect_time_server(&grid, my_uid);
        job_retry_given_server();

        PROBE_SPAN_BEGIN(t_build);
        own_slot_t own = job_build_schedule(next_cycle, &grid, my_uid);
        PROBE_SPAN_END(t_build, g_wk_bld);

        bool has_slot = (own == OWN_SLOT_GRANTED) && udp_sync_has_clock() && link_up;
        slot_timer_plan(has_slot,
                        next_cycle * (uint64_t)BERPS_CYCLE_US + g_next_slot_offset_us,
                        berps_epoch_plane_get_duration_in_effect());
        PROBE_PASS_END();
    }
}

/* ------------------------------------------------------------------ diagnostics */

/** @brief This node's slot offset in the cycle last built, microseconds; 0 without a slot. */
uint32_t berps_own_slot_offset_us(void)
{
    return g_next_slot_offset_us;
}

/** @brief Cycles in which this node was due and got no slot. */
uint32_t berps_get_denied_count(void)
{
    return g_my_denied;
}

/** @brief Cycles in which this node got a slot. */
uint32_t berps_get_granted_count(void)
{
    return g_my_granted;
}

/** @brief Cycles in which this node was listed with a contract of width zero. */
uint32_t berps_get_zero_width_count(void)
{
    return g_my_zero_width;
}

/** @brief Demand of the cycle last built, denied candidates included, microseconds. */
uint32_t berps_get_demand_last_us(void)
{
    return BERPS_TICKS_TO_US(g_demand_last);
}

/** @brief Smallest cycle headroom since boot, microseconds; negative under overload. */
int32_t berps_get_headroom_min_us(void)
{
    int32_t h = g_headroom_min;
    if (h < 0)
    {
        return -(int32_t)BERPS_TICKS_TO_US((uint32_t)(-h));
    }
    return (int32_t)BERPS_TICKS_TO_US((uint32_t)h);
}

/** @brief Slots that were opened and carried no frame. */
uint32_t berps_slots_empty(void)
{
    return g_slots_empty;
}

/** @brief Windows that had closed again before the sender came round. */
uint32_t berps_slots_missed_closed(void)
{
    return g_slots_missed_closed;
}

/** @brief Slots that opened while a sync burst was in flight. */
uint32_t berps_slots_over_sync(void)
{
    return g_slots_over_sync;
}

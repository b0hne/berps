/**
 * @file berps_bench.c
 * @brief How long the per-cycle schedule derivation actually takes, on the board.
 *
 * The figure in thesis/figures/fig_cycle_timeline.png draws the BERPS task's
 * post-slot pass as a 1.5 ms bar, which was an estimate, not a measurement --
 * and the step-aside cap added on 2026-09-20 assumes that pass plus the arm fit
 * into 4 ms. This bench replaces the estimate with a number.
 *
 * It runs from main() BEFORE osKernelStart(), so no task, no interrupt of ours
 * and no network traffic can interleave: HAL and the clock tree are up, nothing
 * else is. Each stage of the derivation is timed on its own with the DWT cycle
 * counter (4.6 ns at 216 MHz), first cold, then averaged over BENCH_ITERS runs,
 * across fleet sizes and across the three shapes the schedule sees: every node
 * due and fitting, mixed periods, and overload where the cut denies.
 *
 * Build and flash ONE board:
 *   BERPS_BENCH=1 ./build.sh && ./flash.sh <stlink-serial>
 * then read its UART; the board halts after printing instead of joining.
 */
#include "berps_bench.h"

#if BERPS_BENCH

#include <stdio.h>
#include <string.h>

#include "stm32f7xx_hal.h"

#include "berps_protocol.h"
#include "berps_scheduler.h"
#include "berps_task.h" /* BERPS_SCHED_BLOB_MAX */

#define BENCH_ITERS 100U
#define BENCH_MAX_N BERPS_MAX_NODES

extern void berps_uart_write(const uint8_t *buf, int len);

/* The results also land in RAM, so they can be read over SWD with the debug
   probe (scripts/bench_readout.sh). The firmware's UART is USART2 on the
   Morpho header, and only one board in the fleet has an adapter on it; the
   probe is attached to every board by definition. */
typedef struct
{
    char name[16];
    uint32_t n;
    uint32_t ticks;
    uint32_t mixed;
    uint32_t cold;
    uint32_t mean;
    uint32_t lo;
    uint32_t hi;
} bench_rec_t;

#define BENCH_MAX_REC 64U
volatile bench_rec_t g_bench_out[BENCH_MAX_REC];
volatile uint32_t g_bench_count = 0U;
volatile uint32_t g_bench_mhz = 0U;
volatile uint32_t g_bench_iters = BENCH_ITERS;
volatile uint32_t g_bench_magic = 0U; /* 0xBE4C0DE5 once the table is complete */
static uint32_t g_bench_ticks = 0U;   /* scenario tag for the record being filled */
static uint32_t g_bench_mixed = 0U;

static berps_node_snapshot_t g_tpl[BENCH_MAX_N];  /* the unsorted template */
static berps_node_snapshot_t g_work[BENCH_MAX_N]; /* what each stage chews on */
static berps_node_snapshot_t g_cand[BENCH_MAX_N];
static uint32_t g_offsets[BENCH_MAX_N];

/**
 * @brief Start the DWT cycle counter.
 *
 * On Cortex-M7 the trace block sits behind a software lock whose CMSIS name
 * differs between versions, so it is written by address, as main.c does for
 * the send-path probe.
 *
 * @return true if the counter is running.
 */
static bool bench_dwt_start(void)
{
    volatile uint32_t *demcr = (volatile uint32_t *)0xE000EDFCU;
    volatile uint32_t *lar = (volatile uint32_t *)0xE0001FB0U;
    volatile uint32_t *ctrl = (volatile uint32_t *)0xE0001000U;
    volatile uint32_t *cyccnt = (volatile uint32_t *)0xE0001004U;

    *demcr |= (1UL << 24); /* TRCENA */
    *lar = 0xC5ACCE55UL;   /* unlock, ignored where not implemented */
    *cyccnt = 0U;
    *ctrl |= 1UL; /* CYCCNTENA */

    uint32_t a = *cyccnt;
    for (volatile int i = 0; i < 100; i++)
    {
    }
    return (*cyccnt != a);
}

#define BENCH_NOW() (*(volatile uint32_t *)0xE0001004U)

/**
 * @brief Fill the template with a synthetic fleet.
 *
 * @param n      Number of nodes.
 * @param ticks  Contract width each node asks for, in grid ticks.
 * @param mixed  true gives the multirate period ladder instead of every cycle.
 */
static void bench_fill(uint32_t n, uint32_t ticks, bool mixed)
{
    static const uint16_t periods[BENCH_MAX_N] = {1, 1, 2, 3, 3, 15, 30, 3, 3, 15, 30,
                                                 1, 1, 2, 3, 3};
    for (uint32_t i = 0; i < n; i++)
    {
        for (uint32_t b = 0; b < BERPS_UID_LEN; b++)
        {
            /* distinct, non-sequential UIDs: the sort and the FNV fold both
               walk these bytes, and a run of equal keys would flatter both */
            g_tpl[i].uid[b] = (uint8_t)((i * 37U + b * 101U + 7U) & 0xFFU);
        }
        /* reverse priority order, so the sort never gets a sorted input */
        g_tpl[i].priority = (uint8_t)(n - 1U - i);
        g_tpl[i].estimated_duration_ticks = ticks;
        g_tpl[i].period_cycles = mixed ? periods[i] : 1U;
    }
}

/**
 * @brief Print one timed stage.
 *
 * @param what   Stage name.
 * @param n      Fleet size it ran at.
 * @param cold   Cycles of the first, cache-cold run.
 * @param total  Summed cycles of the warm runs.
 * @param lo,hi  Fastest and slowest warm run, in cycles.
 */
static void bench_report(const char *what, uint32_t n, uint32_t cold,
                         uint64_t total, uint32_t lo, uint32_t hi)
{
    uint32_t mean = (uint32_t)(total / BENCH_ITERS);
    uint32_t mhz = SystemCoreClock / 1000000U;
    if (g_bench_count < BENCH_MAX_REC)
    {
        volatile bench_rec_t *r = &g_bench_out[g_bench_count];
        for (uint32_t i = 0; i < sizeof(r->name); i++)
        {
            r->name[i] = (i < strlen(what)) ? what[i] : '\0';
        }
        r->n = n;
        r->ticks = g_bench_ticks;
        r->mixed = g_bench_mixed;
        r->cold = cold;
        r->mean = mean;
        r->lo = lo;
        r->hi = hi;
        g_bench_count++;
    }
    char line[160];
    int len = snprintf(line, sizeof(line),
                       "BENCH %-14s n=%2lu cold=%6lu cy  mean=%6lu cy = %4lu.%02lu us"
                       "  min=%6lu  max=%6lu\r\n",
                       what, (unsigned long)n, (unsigned long)cold,
                       (unsigned long)mean, (unsigned long)(mean / mhz),
                       (unsigned long)((mean % mhz) * 100U / mhz),
                       (unsigned long)lo, (unsigned long)hi);
    berps_uart_write((const uint8_t *)line, len);
}

/* One timed stage: BODY runs once cold, then BENCH_ITERS times warm. PREP runs
   before each timed body and is not counted, which is how the sort gets an
   unsorted array every pass without paying for the copy. */
#define BENCH_STAGE(name, n, PREP, BODY)                       \
    do                                                         \
    {                                                          \
        uint32_t lo = 0xFFFFFFFFU, hi = 0U, cold;              \
        uint64_t tot = 0U;                                     \
        PREP;                                                  \
        uint32_t t0 = BENCH_NOW();                             \
        BODY;                                                  \
        cold = BENCH_NOW() - t0;                               \
        for (uint32_t it = 0; it < BENCH_ITERS; it++)          \
        {                                                      \
            PREP;                                              \
            uint32_t s = BENCH_NOW();                          \
            BODY;                                              \
            uint32_t d = BENCH_NOW() - s;                      \
            tot += d;                                          \
            lo = (d < lo) ? d : lo;                            \
            hi = (d > hi) ? d : hi;                            \
        }                                                      \
        bench_report(name, (n), cold, tot, lo, hi);            \
    } while (0)

/**
 * @brief The FNV-1a fold of berps_task.c section 3, byte for byte.
 *
 * Kept here rather than exported, so the bench measures the same work the task
 * does without the task growing a seam for the sake of being measured.
 *
 * @param cand   Candidate array.
 * @param count  Candidates in it.
 * @param offs   Their offsets, as berps_schedule_build() left them.
 * @return The digest, returned so the compiler cannot fold the loop away.
 */
static uint32_t bench_digest(const berps_node_snapshot_t *cand, uint32_t count,
                             const uint32_t *offs)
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
        uint32_t f[2] = {(offs[i] == BERPS_SCHEDULE_NO_SLOT)
                             ? BERPS_SCHEDULE_NO_SLOT
                             : BERPS_DUR_TO_US(offs[i]),
                         BERPS_DUR_TO_US(cand[i].estimated_duration_ticks)};
        const uint8_t *q = (const uint8_t *)f;
        for (uint32_t b = 0; b < sizeof(f); b++)
        {
            h = (h ^ q[b]) * 16777619UL;
        }
        if ((uint32_t)bl + 12U <= sizeof(blob))
        {
            memcpy(&blob[bl], &key, 4U);
            memcpy(&blob[bl + 4U], &f[0], 4U);
            memcpy(&blob[bl + 8U], &f[1], 4U);
            bl = (uint16_t)(bl + 12U);
        }
    }
    return h ^ (uint32_t)bl;
}

/**
 * @brief Time every stage of one schedule derivation at one fleet size.
 *
 * @param n      Fleet size.
 * @param ticks  Contract width per node, in ticks.
 * @param mixed  Multirate periods instead of every-cycle contracts.
 * @param label  Scenario name for the header line.
 */
static void bench_one(uint32_t n, uint32_t ticks, bool mixed, const char *label)
{
    char head[120];
    int hl = snprintf(head, sizeof(head),
                      "BENCH --- %s: n=%lu, %lu ticks each, %s ---\r\n",
                      label, (unsigned long)n, (unsigned long)ticks,
                      mixed ? "mixed periods" : "every cycle");
    berps_uart_write((const uint8_t *)head, hl);

    g_bench_ticks = ticks;
    g_bench_mixed = mixed ? 1U : 0U;
    bench_fill(n, ticks, mixed);
    volatile uint32_t sink = 0U; /* keeps the results live */
    uint32_t cnt = 0U;

    BENCH_STAGE("copy", n, (void)0, memcpy(g_work, g_tpl, n * sizeof(g_tpl[0])));
    BENCH_STAGE("filter", n, memcpy(g_work, g_tpl, n * sizeof(g_tpl[0])),
                cnt = berps_schedule_filter_candidates(g_work, n, 7U, g_cand));
    sink += cnt;
    BENCH_STAGE("sort", n, memcpy(g_cand, g_tpl, n * sizeof(g_tpl[0])),
                berps_schedule_sort_nodes(g_cand, n));
    BENCH_STAGE("build", n,
                {
                    memcpy(g_cand, g_tpl, n * sizeof(g_tpl[0]));
                    berps_schedule_sort_nodes(g_cand, n);
                },
                sink += berps_schedule_build(g_cand, n, g_offsets));
    BENCH_STAGE("digest", n, (void)0, sink += bench_digest(g_cand, n, g_offsets));
    BENCH_STAGE("pending", n, (void)0,
                berps_schedule_update_pending(g_cand, n, g_offsets));
    BENCH_STAGE("whole pass", n, memcpy(g_work, g_tpl, n * sizeof(g_tpl[0])),
                {
                    uint32_t c = berps_schedule_filter_candidates(g_work, n, 7U, g_cand);
                    berps_schedule_sort_nodes(g_cand, c);
                    sink += berps_schedule_build(g_cand, c, g_offsets);
                    sink += bench_digest(g_cand, c, g_offsets);
                    berps_schedule_update_pending(g_cand, c, g_offsets);
                });
    (void)sink;
}

void berps_bench_run(void)
{
    char line[140];
    int len;

    if (!bench_dwt_start())
    {
        berps_uart_write((const uint8_t *)"BENCH DWT unavailable\r\n", 23);
        return;
    }
    len = snprintf(line, sizeof(line),
                   "\r\nBENCH schedule derivation, %lu warm runs per stage, core %lu MHz, "
                   "tick %lu centi-us, fair share %u ticks\r\n",
                   (unsigned long)BENCH_ITERS,
                   (unsigned long)(SystemCoreClock / 1000000U),
                   (unsigned long)BERPS_TICK_CENTI_US, 24U);
    berps_uart_write((const uint8_t *)line, len);

    for (uint32_t n = 2U; n <= BENCH_MAX_N; n = (n == 2U) ? 4U : (n == 4U) ? 8U
                                              : (n == 8U) ? 11U
                                                          : 16U)
    {
        bench_one(n, 24U, false, "all fit");
        if (n == 11U)
        {
            bench_one(n, 24U, true, "multirate");
            bench_one(n, 40U, false, "overload, the cut denies");
        }
        if (n == BENCH_MAX_N)
        {
            break;
        }
    }
    g_bench_mhz = SystemCoreClock / 1000000U;
    g_bench_magic = 0xBE4C0DE5UL; /* the table is complete: safe to read over SWD */
    berps_uart_write((const uint8_t *)"BENCH done; halted, reflash to rejoin\r\n", 39);
    for (;;)
    {
        HAL_Delay(1000);
    }
}

#endif /* BERPS_BENCH */

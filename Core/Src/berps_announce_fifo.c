/**
 * @file berps_announce_fifo.c
 * @brief Stamped hand-off queue for announce packets: EthIf -> BERPS task.
 *
 * Single-producer / single-consumer ring. The producer is the Ethernet
 * receive hook (EthIf thread), which stamps each announce with the raw
 * TIM2 arrival time before any queueing or scheduling delay can accrue.
 * The consumer is the BERPS task's membership poll, which corrects the
 * stamp to fleet time at drain and judges the packet's epoch by its
 * ARRIVAL instant -- not by whichever cycle wake happened to drain it.
 *
 * Concurrency: g_head is written by the producer only, g_tail by the
 * consumer only; both are free-running uint32 indices masked on access,
 * and a single aligned 32-bit store publishes each side's progress. The
 * entry is written before the index that publishes it, with a data
 * memory barrier between (belt and braces on the single-core M7, where
 * preemption already implies program order).
 */
#include "berps_announce_fifo.h"

#include "stm32f7xx.h" /* __DMB */

#include <string.h>

typedef struct
{
    uint64_t t_raw_us;
    uint32_t source; /* IPv4 source address of the frame, network byte order */
    uint16_t len;
    uint8_t payload[BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX];
} berps_announce_fifo_entry_t;

static berps_announce_fifo_entry_t g_fifo[BERPS_ANNOUNCE_FIFO_DEPTH];
static volatile uint32_t g_head = 0;  /* producer-owned: next write index */
static volatile uint32_t g_tail = 0;  /* consumer-owned: next read index  */
static volatile uint32_t g_drops = 0; /* pushes refused: full or oversize */
static volatile bool g_open = false;  /* the consumer drains: pushes are taken */

_Static_assert((BERPS_ANNOUNCE_FIFO_DEPTH &
                (BERPS_ANNOUNCE_FIFO_DEPTH - 1U)) == 0U,
               "depth must be a power of two: indices are masked");

/**
 * @brief Open the queue (consumer side): from now on pushes are taken.
 *
 * Called once by the consumer when it starts to drain every cycle. Announces that arrive
 * before are not queued and not counted: nobody would take them out.
 */
void berps_announce_fifo_open(void)
{
    g_open = true;
}

/**
 * @brief Queue one announce with its raw arrival stamp (producer side).
 *
 * Called from the EthIf receive hook only. On a full ring the NEWEST
 * packet is dropped and counted -- the queued older copies are already
 * stamped truth, and the sender repeats every sub-epoch anyway.
 *
 * @param t_raw_us Raw TIM2 arrival time of the frame, microseconds.
 * @param source   IPv4 source address of the frame, network byte order.
 * @param payload  Announce bytes (UDP payload).
 * @param len      Payload length; must be <= BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX.
 * @return true if queued, false if dropped (counted) or the queue is not open yet.
 */
bool berps_announce_fifo_push(uint64_t t_raw_us, uint32_t source, const uint8_t *payload,
                              uint16_t len)
{
    if (!g_open)
    {
        return false;
    }
    if (payload == NULL || len > BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX)
    {
        g_drops++;
        return false;
    }
    uint32_t head = g_head;
    if ((head - g_tail) >= BERPS_ANNOUNCE_FIFO_DEPTH)
    {
        g_drops++; /* consumer a full ring behind: drop newest, count */
        return false;
    }
    berps_announce_fifo_entry_t *e =
        &g_fifo[head & (BERPS_ANNOUNCE_FIFO_DEPTH - 1U)];
    e->t_raw_us = t_raw_us;
    e->source = source;
    e->len = len;
    memcpy(e->payload, payload, len);
    __DMB(); /* entry contents land before the index publishes them */
    g_head = head + 1U;
    return true;
}

/**
 * @brief Pop the oldest queued announce (consumer side).
 *
 * Called from the BERPS task's membership poll only. The caller's payload
 * buffer must hold BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX bytes.
 *
 * @param[out] t_raw_us Raw TIM2 arrival stamp of the popped packet.
 * @param[out] source   IPv4 source address of its frame, network byte order.
 * @param[out] payload  Receives the packet bytes (up to PAYLOAD_MAX).
 * @param[out] len      Receives the payload length.
 * @return true if an entry was popped, false if the ring is empty.
 */
bool berps_announce_fifo_pop(uint64_t *t_raw_us, uint32_t *source, uint8_t *payload,
                             uint16_t *len)
{
    uint32_t tail = g_tail;
    if (tail == g_head)
    {
        return false; /* empty */
    }
    __DMB(); /* read the entry only after the index that published it */
    const berps_announce_fifo_entry_t *e =
        &g_fifo[tail & (BERPS_ANNOUNCE_FIFO_DEPTH - 1U)];
    *t_raw_us = e->t_raw_us;
    *source = e->source;
    *len = e->len;
    memcpy(payload, e->payload, e->len);
    __DMB(); /* copy completes before the slot is released for reuse */
    g_tail = tail + 1U;
    return true;
}

/**
 * @brief Number of announces the ring refused since boot (full/oversize).
 *
 * Expected to read 0: the hook queues only once the consumer has opened
 * the queue, and the task drains every cycle. A nonzero value means the
 * consumer stalled for more than 20 sub-epochs and is itself the finding.
 */
uint32_t berps_announce_fifo_drop_count(void)
{
    return g_drops;
}

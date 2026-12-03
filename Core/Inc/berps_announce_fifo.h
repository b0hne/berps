#ifndef BERPS_ANNOUNCE_FIFO_H
#define BERPS_ANNOUNCE_FIFO_H

#include <stdint.h>
#include <stdbool.h>

/* Depth 64 is >= 12x the worst pending load: the fleet announces one packet
   per node per sub-epoch (11 nodes / ~166 ms) and the consumer drains every
   cycle wake (33 ms), so a handful of entries are ever in flight. Overflow
   is counted, never silent. Power of two: indices are masked. */
#define BERPS_ANNOUNCE_FIFO_DEPTH 64U
#define BERPS_ANNOUNCE_FIFO_PAYLOAD_MAX 64U

void berps_announce_fifo_open(void);
bool berps_announce_fifo_push(uint64_t t_raw_us, uint32_t source, const uint8_t *payload,
                              uint16_t len);
bool berps_announce_fifo_pop(uint64_t *t_raw_us, uint32_t *source, uint8_t *payload,
                             uint16_t *len);
uint32_t berps_announce_fifo_drop_count(void);

#endif

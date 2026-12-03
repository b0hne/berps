#ifndef BERPS_BENCH_H
#define BERPS_BENCH_H

#include "berps_protocol.h" /* BERPS_BENCH default lives with the other knobs */

#if BERPS_BENCH
/**
 * @brief Run the schedule-derivation bench, print the table, then halt.
 *
 * Called from main() before osKernelStart(), so nothing else of ours runs.
 */
void berps_bench_run(void);
#endif

#endif /* BERPS_BENCH_H */

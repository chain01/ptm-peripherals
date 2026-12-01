#ifndef SWD_BENCH_H
#define SWD_BENCH_H
#include <stdbool.h>
#include <stdint.h>

/* The UART shell submits work to the thread that owns the SWD pins. */
bool swd_bench_submit(uint32_t hz, unsigned passes);
void swd_bench_run(uint32_t hz, unsigned passes);
#endif

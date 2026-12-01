#ifndef TEST_RTTHREAD_H
#define TEST_RTTHREAD_H

#include <stdint.h>
#include <stdio.h>

typedef uint32_t rt_tick_t;
typedef int rt_base_t;
rt_tick_t rt_tick_get(void);
static inline rt_tick_t rt_tick_from_millisecond(unsigned ms)
{
    return (ms + 1) / 2; /* The board uses a 500 Hz system tick. */
}

#define rt_kprintf printf
#define MSH_CMD_EXPORT(fn, help)
#endif

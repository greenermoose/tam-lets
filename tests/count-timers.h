/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Include before the applet's source: counts the timers it starts. One that
 * starts two each time it fires fills the processor within the hour (B1). */
#include <tam.h>

static int timers_started;

static int count_timer(tam_loop_t *loop, uint64_t ms, tam_loop_timer_fn fn,
    void *data)
{
    timers_started++;
    return tam_loop_timer(loop, ms, fn, data);
}
#define tam_loop_timer count_timer

/* call starts one timer. */
#define ONE_TIMER(call) do { \
    timers_started = 0; \
    call; \
    assert(timers_started == 1); \
} while (0)

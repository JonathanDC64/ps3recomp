#pragma once
/* WAIT_PROF=1: where the time of each frame went, for the physics steps.
 * A diagnostic knob, off by default, read once. With it on, each host thread
 * adds the time it spends blocked or waiting, by kind, to a slot of its own,
 * and the frame log (FRAME_LOG) gets one more column per kind: the sums since
 * the frame before, in milliseconds, per class of thread (the main PPU
 * thread, the Havok PPU thread, the SPU job workers, the rest). A wait is
 * counted in the frame it ends in.
 * Off, each site costs one load and compare of g_wait_prof. */
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

enum {
    WP_CLS_OTHER, WP_CLS_MAIN, WP_CLS_HAVOK, WP_CLS_JOB, WP_CLS_N
};
enum {
    WP_EQ,      /* blocked in sys_event_queue_receive (its spin included) */
    WP_COND,    /* blocked in sys_cond_wait / sys_lwcond_wait */
    WP_MUTEX,   /* blocked in a mutex, lwmutex, semaphore or event flag */
    WP_SLEEP,   /* sys_timer_usleep, sys_timer_sleep, sys_ppu_thread_yield */
    WP_LL,      /* waiting for a lock-line stripe another thread holds */
    WP_NAP,     /* an SPU napping on an unchanged GETLLAR line */
    WP_RUN7,    /* an SPU job of image 7 running, start to end */
    WP_RUN8,    /* an SPU job of image 8 */
    WP_RUNX,    /* an SPU job of any other image */
    WP_HAND,    /* an SPU job from its hand-over to a worker until it runs */
    WP_WAKE,    /* an event sent to a blocked receiver until it runs again */
    WP_N
};

extern volatile int g_wait_prof;    /* -1 until read, then 0 or 1 */
int wait_prof_init(void);           /* reads WAIT_PROF, returns the value */
static inline int wp_on(void)
{
    int v = g_wait_prof;
    return v >= 0 ? v : wait_prof_init();
}

/* The clock (plat_clock_now ticks). Call only when wp_on(). */
int64_t wait_prof_now(void);
/* Add now - t0 (or ticks) to this thread's slot, under kind `k`. */
void wait_prof_add(int k, int64_t t0);
void wait_prof_add_ticks(int k, int64_t ticks);
/* This thread's class (WP_CLS_*). The Havok class also keeps the thread's
 * CPU clock where the system has one (not on Windows), for the CPU column. */
void wait_prof_set_class(int cls);
/* Class from a PPU thread's name: "Havok..." is WP_CLS_HAVOK. */
void wait_prof_set_class_by_name(const char* name);

/* For the frame log: the column names, and this frame's values (since the
 * call before). Both start with a space. One reader thread only. */
const char* wait_prof_header(void);
void wait_prof_columns(char* buf, size_t n);

#ifdef __cplusplus
}
#endif

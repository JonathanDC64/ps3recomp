/* spu_async_pool.c -- host threads for async SPU jobs (see spu_async_pool.h).
 *
 * Every async dispatch used to create a host thread and let it exit with the
 * job. Demon's Souls runs ~650 such jobs a second (Havok image 7, image 10,
 * images 3-6), so that was ~650 thread starts a second on the dispatching PPU
 * threads, a fresh stack to fault in for each job's 260 KB stack-local
 * spu_context, and every job starting on cold caches.
 *
 * A finished worker now parks on its own event and the next dispatch hands it
 * a job. There is no queue and no cap: a dispatch with no idle worker creates
 * one, so a job never waits for another to finish (tasks block in WAIT_SIGNAL
 * on each other). Idle workers exit after 5 s, or at once beyond 64 idle.
 * SPU_ASYNC_POOL=0 (live) creates a thread per job again.
 *
 * Written once on plat.h. Windows had this alone until it moved here; Linux
 * and macOS created a thread per job.
 */
#include "spu_async_pool.h"
#include "ps3emu/ps3_knob.h"
#include "ps3emu/wait_prof.h"
#include "../platform/plat.h"
#include <stdio.h>
#include <stdlib.h>
#if defined(__linux__)
#include <sys/prctl.h>   /* PR_SET_NAME, PR_GET_NAME */
#elif defined(__APPLE__)
#include <pthread.h>
#endif

/* A test builds this file with shorter limits. */
#ifndef SPU_ASYNC_POOL_MAX_IDLE
#define SPU_ASYNC_POOL_MAX_IDLE 64
#endif
#ifndef SPU_ASYNC_POOL_IDLE_MS
#define SPU_ASYNC_POOL_IDLE_MS  5000
#endif

/* 256 MB of address space, committed as it is touched: the Bink SPU decoder's
 * per-macroblock brsl chains are deep host call chains with fat lifted frames,
 * and a 1 MB stack blew the guard page (STATUS_GUARD_PAGE_VIOLATION
 * 0x80000001, silent process death) the moment the real decode path first
 * executed. The default is 512 KB on Darwin. */
#define SPU_ASYNC_STACK     (256u << 20)
#define SPU_ASYNC_GUARANTEE (256u * 1024)

typedef struct spu_async_worker {
    plat_event ev;                    /* auto-reset: a job was handed over */
    spu_async_pool_fn fn;
    void* arg;
    int own;                          /* own thread: exit after the job */
    int64_t t_set;                    /* SPU_POOL_STATS: when the job was handed over */
    int64_t wp_hand;                  /* WAIT_PROF: when the job was handed over */
    struct spu_async_worker* next;    /* idle list */
} spu_async_worker;
static plat_mutex s_aw_lock = PLAT_MUTEX_INIT;
static spu_async_worker* s_aw_idle;
static int s_aw_idle_n;

/* SPU_POOL_SPIN_US (diagnostic, default 0): a worker that finished its job
 * watches for the next one that long before it sleeps on its event, so a job
 * handed out soon after does not wait for the thread to be woken. */
static int spu_pool_spin_us(void)
{
    static int s_us = -1;
    PS3_KNOB(s_us, ps3_env_int("SPU_POOL_SPIN_US", 0));
    return s_us;
}

/* SPU_POOL_KEEP (diagnostic, default 0): that many idle workers never time
 * out, so a burst of jobs after a quiet spell finds threads ready instead of
 * starting new ones. */
static int spu_pool_keep(void)
{
    static int s_n = -1;
    PS3_KNOB(s_n, ps3_env_int("SPU_POOL_KEEP", 0));
    return s_n;
}

/* SPU_POOL_STATS=<seconds> (diagnostic): every that many seconds, how long
 * the handed-over jobs waited for their worker to run (a parked worker woken,
 * or a new thread started), as counts per bucket. */
static int spu_pool_stats_s(void)
{
    static int s_s = -1;
    PS3_KNOB(s_s, ps3_env_int("SPU_POOL_STATS", 0));
    return s_s;
}
enum { SPS_NB = 7 };
static const int s_sps_lim_us[SPS_NB - 1] = { 20, 50, 100, 200, 500, 1000 };
static plat_mutex s_sps_lock = PLAT_MUTEX_INIT;
static long s_sps_n[2][SPS_NB];   /* [0] a parked worker, [1] a new thread */
static long long s_sps_sum_us[2];
static int64_t s_sps_next;
static void spu_pool_stats_note(int fresh, int64_t t_set)
{
    const int every = spu_pool_stats_s();
    if (every <= 0 || !t_set) return;
    const int64_t now = plat_clock_now();
    const long long us = (long long)((now - t_set) * 1000000 / plat_clock_freq());
    int b = 0;
    while (b < SPS_NB - 1 && us >= s_sps_lim_us[b]) b++;
    plat_mutex_lock(&s_sps_lock);
    s_sps_n[fresh][b]++;
    s_sps_sum_us[fresh] += us;
    if (!s_sps_next) s_sps_next = now + (int64_t)every * plat_clock_freq();
    if (now >= s_sps_next) {
        s_sps_next = now + (int64_t)every * plat_clock_freq();
        for (int f = 0; f < 2; f++) {
            long tot = 0;
            for (int k = 0; k < SPS_NB; k++) tot += s_sps_n[f][k];
            if (tot)
                fprintf(stderr, "[SPU] pool hand-overs (%s): %ld, mean %lld us; <20 %ld, <50 %ld, <100 %ld,"
                        " <200 %ld, <500 %ld, <1000 %ld, more %ld\n", f ? "new threads" : "parked workers",
                        tot, s_sps_sum_us[f] / tot, s_sps_n[f][0], s_sps_n[f][1], s_sps_n[f][2],
                        s_sps_n[f][3], s_sps_n[f][4], s_sps_n[f][5], s_sps_n[f][6]);
            for (int k = 0; k < SPS_NB; k++) s_sps_n[f][k] = 0;
            s_sps_sum_us[f] = 0;
        }
    }
    plat_mutex_unlock(&s_sps_lock);
}

/* Take an idle worker off the list, or NULL. */
static spu_async_worker* spu_aw_take(void)
{
    plat_mutex_lock(&s_aw_lock);
    spu_async_worker* w = s_aw_idle;
    if (w) { s_aw_idle = w->next; s_aw_idle_n--; }
    plat_mutex_unlock(&s_aw_lock);
    return w;
}

/* Park a worker that finished its job. Returns 0 if it should exit instead. */
static int spu_aw_park(spu_async_worker* w)
{
    plat_mutex_lock(&s_aw_lock);
    if (s_aw_idle_n >= SPU_ASYNC_POOL_MAX_IDLE) { plat_mutex_unlock(&s_aw_lock); return 0; }
    w->next = s_aw_idle; s_aw_idle = w; s_aw_idle_n++;
    plat_mutex_unlock(&s_aw_lock);
    const int spin = spu_pool_spin_us();
    if (spin > 0) {
        /* The dispatcher stores the job, then sets the event: seeing the job,
         * the wait below returns at once (or as soon as the set lands). */
        const int64_t end = plat_clock_now() + (int64_t)spin * plat_clock_freq() / 1000000;
        for (unsigned i = 1;; i++) {
            if (*(spu_async_pool_fn volatile*)&w->fn) break;
            plat_relax();
            if ((i & 31) == 0 && plat_clock_now() >= end) break;
        }
    }
    for (;;) {
        if (plat_event_wait(&w->ev, SPU_ASYNC_POOL_IDLE_MS)) return 1;
        /* Timed out: leave the list, unless a dispatcher took us off it in the
         * meantime -- then its job is on the way and the event will fire --
         * or SPU_POOL_KEEP keeps this many idle. */
        int on_list = 0, removed = 0;
        plat_mutex_lock(&s_aw_lock);
        for (spu_async_worker** pp = &s_aw_idle; *pp; pp = &(*pp)->next)
            if (*pp == w) {
                on_list = 1;
                if (s_aw_idle_n > spu_pool_keep()) { *pp = w->next; s_aw_idle_n--; removed = 1; }
                break;
            }
        plat_mutex_unlock(&s_aw_lock);
        if (removed) return 0;
        if (!on_list) { plat_event_wait(&w->ev, PLAT_WAIT_FOREVER); return 1; }
    }
}

/* SPU_JOB_FAST_CPUS. Where a phone has big and little cores, a frame waits on
 * these jobs: the game's main thread hands them out and sleeps until they
 * report back, about 20 times a frame, and the scheduler runs the short ones on
 * the little cores. 1: the pool's workers stay on the faster CPUs
 * (plat_thread_fast_cpus); 2: so do the threads that hand them jobs. Only with
 * at least 4 faster CPUs, which the jobs would otherwise crowd. 1 by default
 * on Android: on a Retroid Pocket 4 Pro (Demon's Souls, 1-1) frames over 45 ms
 * 3.3% -> 2.1% and 29.35 -> 29.7 fps (2 runs against 4). 2 did no better
 * there (2.5% in 6 runs), and with the big cores that busy the renderer's own
 * thread took 10-11 ms a frame instead of 9. */
#if defined(__ANDROID__)
#define SPU_JOB_FAST_CPUS_DEFAULT 1
#else
#define SPU_JOB_FAST_CPUS_DEFAULT 0
#endif
static int spu_job_fast_mode(void)
{
    static int s_mode = -1;
    PS3_KNOB(s_mode, ps3_env_int("SPU_JOB_FAST_CPUS", SPU_JOB_FAST_CPUS_DEFAULT));
    static int s_cpus = -1;
    if (s_cpus < 0) s_cpus = plat_fast_cpu_count();
    return s_cpus >= 4 ? s_mode : 0;
}

/* SPU_JOB_RAISE (diagnostic, default 0): the pool's workers one step up (2:
 * two) through ps3_host_raise_current (nice -5, or -10, on Linux and
 * Android). On the PS3 these jobs have SPUs of their own; on a phone they
 * share the fast cores with the guest's threads. Demon's Souls keeps its
 * threads at normal priority (the port's PPU_RAISE_BELOW=0) but for its
 * sound threads, and after breaks in 1-1 (Retroid Pocket 4 Pro) the workers
 * waited for a CPU about as long as they ran, while the Havok thread waited
 * on their completions. */
static int spu_job_raise(void)
{
    static int s_lv = -1;
    PS3_KNOB(s_lv, ps3_env_int("SPU_JOB_RAISE", 0));
    return s_lv;
}
extern int ps3_host_raise_current(int level);   /* (sys_ppu_thread.c) */

#if defined(__linux__)
static __thread int t_job_sender;   /* this thread was moved as one that hands out jobs */
#endif

/* The thread handing a job out (SPU_JOB_FAST_CPUS=2): to the faster CPUs, once. */
static void spu_job_sender_fast(void)
{
#if defined(__linux__)
    if (t_job_sender || spu_job_fast_mode() < 2) return;
    t_job_sender = 1;
    const int n = plat_thread_fast_cpus();
    static int s_told;
    if (n && __atomic_fetch_add(&s_told, 1, __ATOMIC_RELAXED) < 12) {
        char name[17] = {0};
        prctl(PR_GET_NAME, name, 0, 0, 0);
        fprintf(stderr, "[SPU] \"%s\" hands out SPU jobs: kept on the %d fastest CPUs\n", name, n);
    }
#endif
}

/* The worker. Its name is what tools and the debug console's thread list show
 * for these threads (they name a thread by its start address). */
static plat_thread_ret PLAT_THREAD_CALL spu_async_thread(void* p)
{
    /* Reserve handler headroom so a stack overflow in lifted SPU code (e.g. a
     * runaway brsl recursion) can actually reach the STACKOVERFLOW reporter
     * instead of killing the process silently with 0x80000001. */
    plat_thread_stack_guarantee(SPU_ASYNC_GUARANTEE);
    spu_async_worker* w = (spu_async_worker*)p;
    /* Its own name: a thread on Linux and macOS starts with the one of the
     * thread that made it (a game thread's), and profilers and the problem
     * report's CPU table show it. */
#if defined(__linux__)
    prctl(PR_SET_NAME, "SPU job", 0, 0, 0);
#elif defined(__APPLE__)
    pthread_setname_np("SPU job");
#endif
    if (!w->own && spu_job_raise() > 0) {
        const int lv = spu_job_raise() > 1 ? 2 : 1;
        const int up = ps3_host_raise_current(lv);
        static int s_told;
        if (!s_told) {
            s_told = 1;
            fprintf(stderr, "[SPU] SPU job workers %s (SPU_JOB_RAISE=%d)\n",
                    up ? (lv > 1 ? "two steps up" : "one step up") : "stay at normal priority: the system refused the raise",
                    spu_job_raise());
        }
    }
    int fast = 0;
    if (!w->own && spu_job_fast_mode() >= 1) {
        fast = plat_thread_fast_cpus();
#if defined(__linux__)
        t_job_sender = fast;   /* (a job it hands out itself: already there) */
#endif
        static int s_told;
        if (fast && !s_told) {
            s_told = 1;
            fprintf(stderr, "[SPU] SPU job workers kept on the %d fastest CPUs (SPU_JOB_FAST_CPUS=%d)\n",
                    fast, spu_job_fast_mode());
        }
    }
    if (wp_on()) wait_prof_set_class(WP_CLS_JOB);
    for (int fresh = 1;; fresh = 0) {
        spu_async_pool_fn fn = w->fn;
        void* arg = w->arg;
        w->fn = NULL;
        if (!w->own) spu_pool_stats_note(fresh, w->t_set);
        if (w->wp_hand) { const int64_t t = w->wp_hand; w->wp_hand = 0; wait_prof_add(WP_HAND, t); }
        fn(arg);
        if (w->own || !spu_aw_park(w)) break;
    }
    if (fast) plat_thread_fast_release();
    plat_event_destroy(&w->ev);
    free(w);
    return 0;
}

static int spu_async_pool_on(void)
{
    static int s_on = -1;
    PS3_KNOB(s_on, ps3_env_int("SPU_ASYNC_POOL", 1));
    return s_on;
}

int spu_async_pool_start(spu_async_pool_fn fn, void* arg, int own_thread)
{
    if (!own_thread) spu_job_sender_fast();
    spu_async_worker* w = (!own_thread && spu_async_pool_on()) ? spu_aw_take() : NULL;
    if (w) {
        w->arg = arg;
        w->t_set = spu_pool_stats_s() > 0 ? plat_clock_now() : 0;
        if (wp_on()) w->wp_hand = wait_prof_now();
        *(spu_async_pool_fn volatile*)&w->fn = fn;   /* last: a spinning worker starts on it */
        plat_event_set(&w->ev);
        return 1;
    }
    w = (spu_async_worker*)calloc(1, sizeof *w);
    if (!w) return 0;
    if (!plat_event_init(&w->ev)) { free(w); return 0; }
    w->fn = fn;
    w->arg = arg;
    w->own = own_thread;
    w->t_set = spu_pool_stats_s() > 0 ? plat_clock_now() : 0;
    if (wp_on()) w->wp_hand = wait_prof_now();
    if (!plat_thread_start_detached(spu_async_thread, w, SPU_ASYNC_STACK)) {
        plat_event_destroy(&w->ev);
        free(w);
        return 0;
    }
    return 1;
}

int spu_async_pool_idle(void)
{
    plat_mutex_lock(&s_aw_lock);
    const int n = s_aw_idle_n;
    plat_mutex_unlock(&s_aw_lock);
    return n;
}

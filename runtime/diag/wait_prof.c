/* WAIT_PROF: per-frame wait accounting. See include/ps3emu/wait_prof.h. */
#include "ps3emu/wait_prof.h"
#include "ps3emu/ps3_knob.h"
#include "../platform/plat.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#  if defined(_M_X64) || defined(__x86_64__)
#    include <intrin.h>
#    define WP_TSC 1
#  endif
#else
#  include <pthread.h>
#  include <time.h>
#endif

volatile int g_wait_prof = -1;

int wait_prof_init(void)
{
    int v = ps3_env_int("WAIT_PROF", 0) ? 1 : 0;
    g_wait_prof = v;
    return v;
}

int64_t wait_prof_now(void) { return plat_clock_now(); }

/* One slot per thread that ever counts, a cache line pair each so two
 * threads never write the same line. Single writer (the owning thread);
 * the reader (the frame log) reads aligned 64- and 32-bit words. */
typedef struct wp_slot {
    volatile int cls;
    volatile int64_t t[WP_N];
    volatile uint32_t n[WP_N];
    volatile uint32_t n1[WP_N];    /* the ones over 1 ms */
} wp_slot;
typedef union wp_cell { wp_slot s; char pad[256]; } wp_cell;
#define WP_SLOTS 1024
static wp_cell s_cell[WP_SLOTS];
static volatile int64_t s_nslots;  /* slots handed out (plat_atomic_cas64) */
static wp_slot s_spill;            /* past WP_SLOTS: counted nowhere */
static PLAT_THREAD_LOCAL wp_slot* t_slot;
static PLAT_THREAD_LOCAL int t_cls;

static wp_slot* wp_slot_get(void)
{
    wp_slot* s = t_slot;
    if (s) return s;
    int64_t i;
    do { i = s_nslots; } while (i < WP_SLOTS && plat_atomic_cas64(&s_nslots, i + 1, i) != i);
    s = i < WP_SLOTS ? &s_cell[i].s : &s_spill;
    s->cls = t_cls;
    t_slot = s;
    return s;
}

void wait_prof_add_ticks(int k, int64_t ticks)
{
    if ((unsigned)k >= WP_N || ticks < 0) return;
    wp_slot* s = wp_slot_get();
    s->t[k] += ticks;
    s->n[k]++;
    if (ticks > plat_clock_freq() / 1000) s->n1[k]++;
}

void wait_prof_add(int k, int64_t t0)
{
    wait_prof_add_ticks(k, plat_clock_now() - t0);
}

/* The CPU time of the Havok and main threads. */
#ifdef _WIN32
static HANDLE s_cpu_h[WP_CLS_N];
#elif !defined(__APPLE__)   /* (no pthread_getcpuclockid there: the column reads -1) */
static clockid_t s_cpu_id[WP_CLS_N];
static volatile int s_cpu_ok[WP_CLS_N];
#endif

void wait_prof_set_class(int cls)
{
    if ((unsigned)cls >= WP_CLS_N) cls = WP_CLS_OTHER;
    t_cls = cls;
    wp_slot_get()->cls = cls;
    if (cls != WP_CLS_HAVOK && cls != WP_CLS_MAIN) return;
#ifdef _WIN32
    if (!s_cpu_h[cls])
        s_cpu_h[cls] = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
#elif !defined(__APPLE__)
    if (!s_cpu_ok[cls] && pthread_getcpuclockid(pthread_self(), &s_cpu_id[cls]) == 0)
        s_cpu_ok[cls] = 1;
#endif
}

void wait_prof_set_class_by_name(const char* name)
{
    wait_prof_set_class(name && strncmp(name, "Havok", 5) == 0 ? WP_CLS_HAVOK : WP_CLS_OTHER);
}

/* A class's thread CPU time in milliseconds, or -1. On Windows, cycles
 * (QueryThreadCycleTime counts the time-stamp counter) at the counter's
 * rate against the performance counter since the first call. */
static double wp_cpu_ms(int cls)
{
#ifdef _WIN32
#  ifdef WP_TSC
    static uint64_t tsc0; static int64_t qpc0;
    if (!s_cpu_h[cls]) return -1;
    ULONG64 cyc = 0;
    if (!QueryThreadCycleTime(s_cpu_h[cls], &cyc)) return -1;
    uint64_t tsc = __rdtsc(); int64_t qpc = plat_clock_now();
    if (!tsc0) { tsc0 = tsc; qpc0 = qpc; return -1; }
    if (qpc - qpc0 < plat_clock_freq() / 10) return -1;   /* the rate needs 0.1 s */
    double tsc_per_ms = (double)(tsc - tsc0) * (double)plat_clock_freq() / (double)(qpc - qpc0) / 1000.0;
    return (double)cyc / tsc_per_ms;
#  else
    (void)cls; return -1;
#  endif
#elif !defined(__APPLE__)
    struct timespec ts;
    if (!s_cpu_ok[cls] || clock_gettime(s_cpu_id[cls], &ts) != 0) return -1;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#else
    (void)cls; return -1;
#endif
}

/* The columns. Each is a sum over the frame, ms unless said:
 *   mw mn     main thread: blocked in cond waits (ms, count)
 *   mcpu      main thread: CPU time (-1 where not known)
 *   hq hn     Havok thread: blocked in event queue receives (ms, count)
 *   hw        Havok thread: from an event's send until it ran again
 *   hc hs hl  Havok thread: cond/mutex waits, sleeps and yields, lock lines
 *   hcpu      Havok thread: CPU time
 *   j7 j8 jx  SPU jobs running: image 7, image 8, the rest
 *   jn        SPU jobs run (count)
 *   jh jh1    SPU jobs from hand-over to running (ms; count over 1 ms)
 *   jl jz     SPU jobs: lock-line waits, naps
 *   ol        other threads (PPU, raw SPU): lock-line waits */
const char* wait_prof_header(void)
{
    return " mw mn mcpu hq hn hw hc hs hl hcpu j7 j8 jx jn jh jh1 jl jz ol";
}

void wait_prof_columns(char* buf, size_t n)
{
    static int64_t prev_t[WP_CLS_N][WP_N];
    static uint32_t prev_n[WP_CLS_N][WP_N], prev_n1[WP_CLS_N][WP_N];
    static double prev_cpu[WP_CLS_N] = { -1, -1, -1, -1 };
    int64_t t[WP_CLS_N][WP_N]; uint32_t c[WP_CLS_N][WP_N], c1[WP_CLS_N][WP_N];
    memset(t, 0, sizeof t); memset(c, 0, sizeof c); memset(c1, 0, sizeof c1);
    int64_t ns = s_nslots; if (ns > WP_SLOTS) ns = WP_SLOTS;
    for (int64_t i = 0; i < ns; i++) {
        const wp_slot* s = &s_cell[i].s;
        int cl = s->cls; if ((unsigned)cl >= WP_CLS_N) cl = WP_CLS_OTHER;
        for (int k = 0; k < WP_N; k++) { t[cl][k] += s->t[k]; c[cl][k] += s->n[k]; c1[cl][k] += s->n1[k]; }
    }
    double ms[WP_CLS_N][WP_N]; unsigned cn[WP_CLS_N][WP_N], cn1[WP_CLS_N][WP_N];
    const double per_ms = (double)plat_clock_freq() / 1000.0;
    for (int cl = 0; cl < WP_CLS_N; cl++)
        for (int k = 0; k < WP_N; k++) {
            int64_t d = t[cl][k] - prev_t[cl][k];
            ms[cl][k] = d > 0 ? (double)d / per_ms : 0.0;   /* a slot that changed class can go back */
            cn[cl][k] = c[cl][k] - prev_n[cl][k];
            cn1[cl][k] = c1[cl][k] - prev_n1[cl][k];
            prev_t[cl][k] = t[cl][k]; prev_n[cl][k] = c[cl][k]; prev_n1[cl][k] = c1[cl][k];
        }
    double cpu[2];
    const int cpu_cls[2] = { WP_CLS_MAIN, WP_CLS_HAVOK };
    for (int i = 0; i < 2; i++) {
        double v = wp_cpu_ms(cpu_cls[i]), p = prev_cpu[cpu_cls[i]];
        cpu[i] = (v >= 0 && p >= 0) ? v - p : -1;
        prev_cpu[cpu_cls[i]] = v;
    }
    const int M = WP_CLS_MAIN, H = WP_CLS_HAVOK, J = WP_CLS_JOB, O = WP_CLS_OTHER;
    snprintf(buf, n,
             " %.2f %u %.2f %.2f %u %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %u %.2f %u %.2f %.2f %.2f",
             ms[M][WP_COND], cn[M][WP_COND], cpu[0],
             ms[H][WP_EQ], cn[H][WP_EQ], ms[H][WP_WAKE],
             ms[H][WP_COND] + ms[H][WP_MUTEX], ms[H][WP_SLEEP], ms[H][WP_LL], cpu[1],
             ms[J][WP_RUN7], ms[J][WP_RUN8], ms[J][WP_RUNX],
             cn[J][WP_RUN7] + cn[J][WP_RUN8] + cn[J][WP_RUNX],
             ms[J][WP_HAND], cn1[J][WP_HAND],
             ms[J][WP_LL], ms[J][WP_NAP],
             ms[M][WP_LL] + ms[O][WP_LL]);
}

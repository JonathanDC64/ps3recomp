/*
 * ps3recomp - the platform layer on Linux and macOS (see plat.h)
 *
 * The calls that take more than a line. Where the two systems differ (the
 * stack range, the clock a timed wait uses) the difference is here and
 * nowhere else. Empty on Windows, where plat.h has everything inline.
 */
#ifndef _WIN32

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* pthread_getattr_np, sched_setaffinity, CPU_AND */
#endif

#include "plat.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#endif

/* ---- Threads ------------------------------------------------------------ */

static int start_detached(plat_thread_fn fn, void* arg, size_t stack)
{
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return 0;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = 0;
    if (stack) {
        /* Darwin rejects a size that is not a page multiple; both reject one
         * under the minimum. */
        size_t page = (size_t)sysconf(_SC_PAGESIZE);
        if (page == 0) page = 4096;
        if (stack < (size_t)PTHREAD_STACK_MIN) stack = (size_t)PTHREAD_STACK_MIN;
        stack = (stack + page - 1) & ~(page - 1);
        rc = pthread_attr_setstacksize(&attr, stack);
    }
    pthread_t th;
    if (rc == 0) rc = pthread_create(&th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc == 0;
}

int plat_thread_start_detached(plat_thread_fn fn, void* arg, size_t stack_reserve)
{
    if (start_detached(fn, arg, stack_reserve)) return 1;
    return stack_reserve != 0 && start_detached(fn, arg, 0);
}

/* A thread's stack never moves, and asking is not free on Linux:
 * pthread_getattr_np also reads the thread's CPU affinity, a system call, and
 * for the main thread it reads /proc/self/maps. The pool asks after every
 * job, so each thread asks once. */
static _Thread_local uintptr_t t_stack_lo, t_stack_hi;

int plat_thread_stack_range(uintptr_t* lo, uintptr_t* hi)
{
    if (!t_stack_hi) {
#if defined(__APPLE__)
        /* The address Darwin gives is the top of the stack. */
        pthread_t self = pthread_self();
        const uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(self);
        const size_t size = pthread_get_stacksize_np(self);
        if (top && size && size <= top) { t_stack_lo = top - size; t_stack_hi = top; }
#elif defined(__linux__)
        pthread_attr_t a;
        if (pthread_getattr_np(pthread_self(), &a) == 0) {
            void* addr = NULL;
            size_t size = 0;
            if (pthread_attr_getstack(&a, &addr, &size) == 0 && addr && size) {
                t_stack_lo = (uintptr_t)addr;
                t_stack_hi = (uintptr_t)addr + size;
            }
            pthread_attr_destroy(&a);
        }
#endif
    }
    *lo = t_stack_lo;
    *hi = t_stack_hi;
    return t_stack_hi != 0;
}

/* ---- Events --------------------------------------------------------------- */

/* A timed wait counts against the monotonic clock, so a change to the wall
 * clock neither ends it early nor holds it. Linux's condition variable takes
 * that clock as an attribute; Darwin has no such attribute, but waits for a
 * relative time, which is computed from the same clock. */

static void mono_now(struct timespec* t) { clock_gettime(CLOCK_MONOTONIC, t); }

#if defined(__APPLE__)
static int ts_before(const struct timespec* a, const struct timespec* b)
{
    return a->tv_sec != b->tv_sec ? a->tv_sec < b->tv_sec : a->tv_nsec < b->tv_nsec;
}
#endif

int plat_event_init(plat_event* e)
{
    e->set = 0;
    if (pthread_mutex_init(&e->m, NULL) != 0) return 0;
    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0) { pthread_mutex_destroy(&e->m); return 0; }
#if !defined(__APPLE__)
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
#endif
    const int rc = pthread_cond_init(&e->c, &ca);
    pthread_condattr_destroy(&ca);
    if (rc != 0) { pthread_mutex_destroy(&e->m); return 0; }
    return 1;
}

void plat_event_destroy(plat_event* e)
{
    pthread_cond_destroy(&e->c);
    pthread_mutex_destroy(&e->m);
}

void plat_event_set(plat_event* e)
{
    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}

int plat_event_wait(plat_event* e, unsigned ms)
{
    pthread_mutex_lock(&e->m);
    if (!e->set && ms == PLAT_WAIT_FOREVER) {
        while (!e->set) pthread_cond_wait(&e->c, &e->m);
    } else if (!e->set && ms != 0) {
        struct timespec end;
        mono_now(&end);
        end.tv_sec  += (time_t)(ms / 1000u);
        end.tv_nsec += (long)(ms % 1000u) * 1000000L;
        if (end.tv_nsec >= 1000000000L) { end.tv_sec++; end.tv_nsec -= 1000000000L; }
        while (!e->set) {
#if defined(__APPLE__)
            struct timespec now, rel;
            mono_now(&now);
            if (!ts_before(&now, &end)) break;
            rel.tv_sec  = end.tv_sec - now.tv_sec;
            rel.tv_nsec = end.tv_nsec - now.tv_nsec;
            if (rel.tv_nsec < 0) { rel.tv_sec--; rel.tv_nsec += 1000000000L; }
            pthread_cond_timedwait_relative_np(&e->c, &e->m, &rel);
#else
            if (pthread_cond_timedwait(&e->c, &e->m, &end) == ETIMEDOUT) break;
#endif
        }
    }
    const int got = e->set;
    e->set = 0;
    pthread_mutex_unlock(&e->m);
    return got;
}

/* ---- Time ----------------------------------------------------------------- */

void plat_sleep_us(uint64_t us)
{
    struct timespec d;
    d.tv_sec  = (time_t)(us / 1000000u);
    d.tv_nsec = (long)(us % 1000000u) * 1000L;
    /* A signal ends a sleep early; sleep the rest. */
    while (nanosleep(&d, &d) != 0 && errno == EINTR) {}
}

/* ---- A file mapped read-only ---------------------------------------------- */

/* The descriptor is closed once the file is mapped: the mapping keeps the
 * file, and a rename over its name leaves the mapped one as it was. */
int plat_file_map_read(const char* path, plat_file_map* m)
{
    m->p = NULL;
    m->n = 0;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    void* v = MAP_FAILED;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
        (uint64_t)st.st_size <= (uint64_t)SIZE_MAX)
        v = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (v == MAP_FAILED) return 0;
    m->p = v;
    m->n = (size_t)st.st_size;
    return 1;
}

void plat_file_unmap(plat_file_map* m)
{
    if (m->p) munmap((void*)m->p, m->n);
    m->p = NULL;
    m->n = 0;
}

/* ---- A core for one thread (Linux) ---------------------------------------- */

#if defined(__linux__)
static cpu_set_t s_core_cpus;   /* the kept core's CPUs */
static cpu_set_t s_core_rest;   /* the process's other CPUs */
static int  s_core_cpu = -1;
static long s_core_tid;
static long s_core_threads;
static unsigned s_core_calls;

static long read_number(const char* path)
{
    FILE* f = fopen(path, "r");
    long v = -1;
    if (f) {
        if (fscanf(f, "%ld", &v) != 1) v = -1;
        fclose(f);
    }
    return v;
}

/* A sysfs CPU list ("2-3", "2,6", "0-1,8-9"). */
static int read_cpu_list(const char* path, cpu_set_t* set)
{
    CPU_ZERO(set);
    char buf[256];
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    const int got = fgets(buf, sizeof buf, f) != NULL;
    fclose(f);
    if (!got) return 0;
    for (char* p = buf; *p >= '0' && *p <= '9';) {
        char* e;
        const long lo = strtol(p, &e, 10);
        long hi = lo;
        if (*e == '-') {
            p = e + 1;
            hi = strtol(p, &e, 10);
            if (e == p || hi < lo) return 0;
        }
        for (long c = lo; c <= hi && c < CPU_SETSIZE; c++) CPU_SET((int)c, set);
        p = *e == ',' ? e + 1 : e;
    }
    return CPU_COUNT(set) > 0;
}

/* /proc/self/stat's 20th field. The name (field 2) can hold spaces and
 * brackets, so the count starts after its last ')'. */
static long count_threads(void)
{
    char buf[1024];
    FILE* f = fopen("/proc/self/stat", "r");
    if (!f) return -1;
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char* p = strrchr(buf, ')');
    if (!p) return -1;
    for (int field = 2; field < 20 && p; field++) p = strchr(p + 1, ' ');
    return p ? strtol(p + 1, NULL, 10) : -1;
}

static void core_move(pid_t tid)
{
    cpu_set_t m, on, to;
    if (sched_getaffinity(tid, sizeof m, &m) != 0) return;   /* it has ended */
    CPU_AND(&on, &m, &s_core_cpus);
    if (!CPU_COUNT(&on)) return;
    CPU_AND(&to, &m, &s_core_rest);
    if (!CPU_COUNT(&to)) to = s_core_rest;
    sched_setaffinity(tid, sizeof to, &to);
}

static void core_sweep(void)
{
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    for (struct dirent* e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const long tid = strtol(e->d_name, NULL, 10);
        if (tid != s_core_tid) core_move((pid_t)tid);
    }
    closedir(d);
}

int plat_core_reserve(int mode)
{
    if (s_core_cpu >= 0 || mode <= 0) return s_core_cpu;
    cpu_set_t allowed, seen, sib, in;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return -1;
    CPU_ZERO(&seen);
    int best = -1, best_first = 0, cores = 0, smt = 0;
    long best_freq = -1, best_perf = -1;
    char path[112];
    /* Each core once, by its first CPU; only a core whose CPUs are all the
     * process's is a candidate. */
    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (!CPU_ISSET(c, &allowed) || CPU_ISSET(c, &seen)) continue;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", c);
        if (!read_cpu_list(path, &sib)) return -1;
        CPU_OR(&seen, &seen, &sib);
        CPU_AND(&in, &sib, &allowed);
        if (!CPU_EQUAL(&in, &sib)) continue;
        cores++;
        if (CPU_COUNT(&sib) > 1) smt = 1;
        const int first = cores == 1;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        const long freq = read_number(path);
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/acpi_cppc/highest_perf", c);
        const long perf = read_number(path);
        if (best < 0 || freq > best_freq ||
            (freq == best_freq && (best_first > first || (best_first == first && perf > best_perf)))) {
            best = c;
            best_first = first;
            best_freq = freq;
            best_perf = perf;
        }
    }
    /* Mode 2 wants 6 cores. With 4, the reserved one is a quarter of the
     * machine and the 3 left can be too few for the rest: on a 4-core laptop
     * (Demon's Souls on Linux) every other thread, the sound's included,
     * waited for a CPU while the reserved CPU was busy a third of the time. */
    if (best < 0 || (mode == 2 && (!smt || cores < 6))) return -1;
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", best);
    if (!read_cpu_list(path, &s_core_cpus)) return -1;
    CPU_ZERO(&s_core_rest);
    for (int c = 0; c < CPU_SETSIZE; c++)
        if (CPU_ISSET(c, &allowed) && !CPU_ISSET(c, &s_core_cpus)) CPU_SET(c, &s_core_rest);
    if (!CPU_COUNT(&s_core_rest)) return -1;
    cpu_set_t self;
    CPU_ZERO(&self);
    CPU_SET(best, &self);
    if (sched_setaffinity(0, sizeof self, &self) != 0) return -1;
    s_core_cpu = best;
    s_core_tid = (long)syscall(SYS_gettid);
    core_sweep();
    s_core_threads = count_threads();
    return best;
}

void plat_core_keep(void)
{
    if (s_core_cpu < 0) return;
    const long n = count_threads();
    if (n == s_core_threads && (++s_core_calls & 15u)) return;
    s_core_threads = n;
    core_sweep();
}

/* ---- Off the slowest cores (plat.h) ------------------------------------- */

/* The process's CPUs outside its slowest kind, by the kernel's capacity
 * figure (cpu_capacity: the scheduler's own, clock and design together) or,
 * without it, the top clock. Empty when every CPU is of one kind. Worked out
 * once; two threads doing it at once get the same answer. */
static cpu_set_t s_fast_cpus, s_fast_all;   /* (s_fast_all: the process's CPUs, to give back) */
static int s_fast_state;   /* 0 not worked out yet, 1 some, -1 none */
static long s_fast_tids[64];   /* the threads put there (plat_fast_keep leaves them); 0: a free slot */
static int s_fast_used;        /* some thread was: plat_fast_keep has work */
static long s_fast_threads = -1;
static unsigned s_fast_calls;

static int fast_cpus_find(void)
{
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return -1;
    long v[CPU_SETSIZE < 1024 ? CPU_SETSIZE : 1024];
    const int nv = (int)(sizeof v / sizeof v[0]);
    long lo = -1, hi = -1;
    char path[112];
    for (int src = 0; src < 2 && hi <= lo; src++) {
        lo = hi = -1;
        for (int c = 0; c < nv; c++) {
            v[c] = -1;
            if (!CPU_ISSET(c, &allowed)) continue;
            snprintf(path, sizeof path, src == 0 ? "/sys/devices/system/cpu/cpu%d/cpu_capacity"
                                                 : "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
            v[c] = read_number(path);
            if (v[c] <= 0) { lo = hi = -1; break; }   /* (a CPU without the figure: the other one, or none) */
            if (lo < 0 || v[c] < lo) lo = v[c];
            if (v[c] > hi) hi = v[c];
        }
    }
    if (hi <= lo) return -1;
    s_fast_all = allowed;
    CPU_ZERO(&s_fast_cpus);
    for (int c = 0; c < nv; c++)
        if (v[c] > lo) CPU_SET(c, &s_fast_cpus);
    return 1;
}

int plat_thread_fast_cpus(void)
{
    if (!s_fast_state) s_fast_state = fast_cpus_find();
    if (s_fast_state < 0) return 0;
    /* (noted before it moves, so a plat_fast_keep in between does not take it back;
     * no free slot: it stays where it is) */
    const long tid = (long)syscall(SYS_gettid);
    const int cap = (int)(sizeof s_fast_tids / sizeof s_fast_tids[0]);
    int k = 0;
    while (k < cap && __atomic_load_n(&s_fast_tids[k], __ATOMIC_ACQUIRE) != tid) k++;   /* (already there) */
    if (k == cap) {
        for (k = 0; k < cap; k++) {
            long free_slot = 0;
            if (__atomic_compare_exchange_n(&s_fast_tids[k], &free_slot, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
        }
    }
    if (k == cap) return 0;
    __atomic_store_n(&s_fast_used, 1, __ATOMIC_RELEASE);
    return sched_setaffinity(0, sizeof s_fast_cpus, &s_fast_cpus) == 0 ? CPU_COUNT(&s_fast_cpus) : 0;
}

int plat_thread_slow_cpus(void)
{
    if (!s_fast_state) s_fast_state = fast_cpus_find();
    if (s_fast_state < 0) return 0;
    cpu_set_t slow;
    CPU_ZERO(&slow);
    for (int c = 0; c < CPU_SETSIZE; c++)
        if (CPU_ISSET(c, &s_fast_all) && !CPU_ISSET(c, &s_fast_cpus)) CPU_SET(c, &slow);
    if (!CPU_COUNT(&slow)) return 0;
    return sched_setaffinity(0, sizeof slow, &slow) == 0 ? CPU_COUNT(&slow) : 0;
}

int plat_fast_cpu_count(void)
{
    if (!s_fast_state) s_fast_state = fast_cpus_find();
    return s_fast_state < 0 ? 0 : CPU_COUNT(&s_fast_cpus);
}

void plat_thread_fast_release(void)
{
    const long tid = (long)syscall(SYS_gettid);
    for (int k = 0; k < (int)(sizeof s_fast_tids / sizeof s_fast_tids[0]); k++) {
        long mine = tid;
        __atomic_compare_exchange_n(&s_fast_tids[k], &mine, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

/* A thread started by one plat_thread_fast_cpus moved starts on the same
 * CPUs; this gives such threads every CPU again (the threads moved on
 * purpose stay). Reads the thread list only when the number of threads
 * changed, and every 16th call. */
void plat_fast_keep(void)
{
    if (!__atomic_load_n(&s_fast_used, __ATOMIC_ACQUIRE)) return;
    const int n = (int)(sizeof s_fast_tids / sizeof s_fast_tids[0]);
    const long count = count_threads();
    if (count == s_fast_threads && (++s_fast_calls & 15u)) return;
    s_fast_threads = count;
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    for (struct dirent* e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        const long tid = strtol(e->d_name, NULL, 10);
        int mine = 0;
        for (int k = 0; k < n && !mine; k++) mine = __atomic_load_n(&s_fast_tids[k], __ATOMIC_ACQUIRE) == tid;
        cpu_set_t m;
        if (mine || sched_getaffinity((pid_t)tid, sizeof m, &m) != 0) continue;
        if (CPU_EQUAL(&m, &s_fast_cpus)) sched_setaffinity((pid_t)tid, sizeof s_fast_all, &s_fast_all);
    }
    closedir(d);
    /* The places of threads that ended without plat_thread_fast_release (one
     * that handed out SPU jobs and was no guest thread): free again. */
    const pid_t pid = getpid();
    for (int k = 0; k < n; k++) {
        long t = __atomic_load_n(&s_fast_tids[k], __ATOMIC_ACQUIRE);
        if (t && syscall(SYS_tgkill, pid, (pid_t)t, 0) != 0 && errno == ESRCH)
            __atomic_compare_exchange_n(&s_fast_tids[k], &t, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

/* ---- The process's threads, as the kernel counts them (Linux) ------------- */

int plat_threads_list(long* tids, int max)
{
    DIR* d = opendir("/proc/self/task");
    if (!d) return 0;
    int n = 0;
    for (struct dirent* e; n < max && (e = readdir(d)) != NULL;) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        tids[n++] = strtol(e->d_name, NULL, 10);
    }
    closedir(d);
    return n;
}

/* schedstat is "<ns on a CPU> <ns waiting in a run queue> <timeslices>"
 * (Documentation/scheduler/sched-stats.rst). A kernel built without
 * CONFIG_SCHED_INFO has no such file; stat's fields 14 and 15 (user and
 * system time, in clock ticks) still give the time on a CPU. Its field 2,
 * the name, can hold spaces and brackets, so fields count from its last ')'.
 * (A build with PLAT_THREAD_TIMES_NO_SCHEDSTAT reads stat alone: the test of
 * that path, tests/plat_threads.) */
int plat_thread_times(long tid, uint64_t* run_ns, uint64_t* wait_ns)
{
    char path[64], buf[512];
    *run_ns = 0;
    *wait_ns = 0;
    FILE* f = NULL;
#ifndef PLAT_THREAD_TIMES_NO_SCHEDSTAT
    snprintf(path, sizeof path, "/proc/self/task/%ld/schedstat", tid);
    f = fopen(path, "r");
#endif
    if (f) {
        unsigned long long run = 0, wait = 0;
        const int got = fscanf(f, "%llu %llu", &run, &wait);
        fclose(f);
        if (got == 2) {
            *run_ns = run;
            *wait_ns = wait;
            return 2;
        }
    }
    snprintf(path, sizeof path, "/proc/self/task/%ld/stat", tid);
    f = fopen(path, "r");
    if (!f) return 0;
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    const char* p = strrchr(buf, ')');
    if (!p) return 0;
    for (int field = 2; field < 14 && p; field++) p = strchr(p + 1, ' ');   /* to the space before field 14 */
    if (!p) return 0;
    char* end;
    const unsigned long long utime = strtoull(p + 1, &end, 10);
    const unsigned long long stime = strtoull(end, NULL, 10);
    const long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) return 0;
    *run_ns = (utime + stime) * (1000000000ull / (unsigned long long)hz);
    return 1;
}

int plat_thread_runs(long tid, uint64_t* runs)
{
    *runs = 0;
#ifndef PLAT_THREAD_TIMES_NO_SCHEDSTAT
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%ld/schedstat", tid);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long run = 0, wait = 0, n = 0;
    const int got = fscanf(f, "%llu %llu %llu", &run, &wait, &n);
    fclose(f);
    if (got != 3) return 0;
    *runs = n;
    return 1;
#else
    (void)tid;
    return 0;
#endif
}

int plat_thread_name(long tid, char* out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%ld/comm", tid);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    const int got = fgets(out, (int)cap, f) != NULL;
    fclose(f);
    if (!got) { out[0] = 0; return 0; }
    out[strcspn(out, "\n")] = 0;
    return out[0] != 0;
}

/* /proc/stat's first line is the machine's "cpu  user nice system idle iowait
 * irq softirq steal guest guest_nice" (guest time is in user and nice
 * already, so the first eight); a "cpuN" line follows for each CPU. */
int plat_system_cpu(uint64_t* busy, uint64_t* total)
{
    *busy = 0;
    *total = 0;
    FILE* f = fopen("/proc/stat", "r");
    if (!f) return 0;
    char line[512];
    int cpus = 0, ok = 0;
    while (fgets(line, sizeof line, f) && strncmp(line, "cpu", 3) == 0) {
        if (line[3] >= '0' && line[3] <= '9') { cpus++; continue; }
        unsigned long long v[8] = { 0 };
        const int n = sscanf(line + 3, "%llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3],
                             &v[4], &v[5], &v[6], &v[7]);
        if (n < 4) continue;
        unsigned long long all = 0;
        for (int i = 0; i < n; i++) all += v[i];
        *total = all;
        *busy = all - v[3] - (n > 4 ? v[4] : 0);   /* less idle and iowait */
        ok = 1;
    }
    fclose(f);
    if (!ok || !cpus) { *busy = 0; *total = 0; return 0; }
    return cpus;
}

long plat_main_thread_id(void)
{
    return (long)getpid();   /* the first thread's id is the process's */
}

#elif defined(__APPLE__)

/* ---- The process's threads, as Mach counts them (macOS) ------------------- */

/* A thread's id here is its 64-bit thread id (THREAD_IDENTIFIER_INFO), not a
 * Mach port name: an id holds no right to anything, so the list hands out
 * nothing to give back. The port a call needs is found again by walking
 * task_threads, which gives a send right for every thread: apple_threads_close
 * gives each back, and the array's pages. A process has about 70 threads and
 * a report asks every few seconds, so walking the list once per thread asked
 * about is cheap enough. */
static int apple_thread_id(thread_act_t t, uint64_t* id)
{
    thread_identifier_info_data_t info;
    mach_msg_type_number_t cnt = THREAD_IDENTIFIER_INFO_COUNT;
    if (thread_info(t, THREAD_IDENTIFIER_INFO, (thread_info_t)&info, &cnt) != KERN_SUCCESS) return 0;
    *id = info.thread_id;
    return 1;
}

static int apple_threads_open(thread_act_array_t* list, mach_msg_type_number_t* n)
{
    *list = NULL;
    *n = 0;
    return task_threads(mach_task_self(), list, n) == KERN_SUCCESS;
}

static void apple_threads_close(thread_act_array_t list, mach_msg_type_number_t n)
{
    for (mach_msg_type_number_t i = 0; i < n; i++) mach_port_deallocate(mach_task_self(), list[i]);
    if (list) vm_deallocate(mach_task_self(), (vm_address_t)list, (vm_size_t)n * sizeof(thread_act_t));
}

/* The port of the thread with id `tid` in an opened list, MACH_PORT_NULL if
 * it is not there (it has ended). The port is the list's: it is given back
 * with the list, not by the caller. */
static thread_act_t apple_thread_find(thread_act_array_t list, mach_msg_type_number_t n, long tid)
{
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        uint64_t id;
        if (apple_thread_id(list[i], &id) && (long)id == tid) return list[i];
    }
    return MACH_PORT_NULL;
}

int plat_threads_list(long* tids, int max)
{
    thread_act_array_t list;
    mach_msg_type_number_t n;
    if (!apple_threads_open(&list, &n)) return 0;
    int k = 0;
    for (mach_msg_type_number_t i = 0; i < n && k < max; i++) {
        uint64_t id;
        if (apple_thread_id(list[i], &id)) tids[k++] = (long)id;
    }
    apple_threads_close(list, n);
    return k;
}

/* Mach counts a thread's user and system time (to the microsecond) and not
 * its time ready to run, so the answer is 1: time on a CPU only. */
int plat_thread_times(long tid, uint64_t* run_ns, uint64_t* wait_ns)
{
    *run_ns = 0;
    *wait_ns = 0;
    thread_act_array_t list;
    mach_msg_type_number_t n;
    if (!apple_threads_open(&list, &n)) return 0;
    int kind = 0;
    const thread_act_t t = apple_thread_find(list, n, tid);
    if (t != MACH_PORT_NULL) {
        thread_basic_info_data_t bi;
        mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
        if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&bi, &cnt) == KERN_SUCCESS) {
            const uint64_t us = ((uint64_t)bi.user_time.seconds + (uint64_t)bi.system_time.seconds) * 1000000u
                              + (uint64_t)bi.user_time.microseconds + (uint64_t)bi.system_time.microseconds;
            *run_ns = us * 1000u;
            kind = 1;
        }
    }
    apple_threads_close(list, n);
    return kind;
}

int plat_thread_runs(long tid, uint64_t* runs)
{
    (void)tid;
    *runs = 0;   /* Mach has no count of a thread's turns on a CPU */
    return 0;
}

int plat_thread_name(long tid, char* out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    thread_act_array_t list;
    mach_msg_type_number_t n;
    if (!apple_threads_open(&list, &n)) return 0;
    const thread_act_t t = apple_thread_find(list, n, tid);
    if (t != MACH_PORT_NULL) {
        thread_extended_info_data_t ei;
        mach_msg_type_number_t cnt = THREAD_EXTENDED_INFO_COUNT;
        if (thread_info(t, THREAD_EXTENDED_INFO, (thread_info_t)&ei, &cnt) == KERN_SUCCESS)
            snprintf(out, cap, "%s", ei.pth_name);
    }
    apple_threads_close(list, n);
    return out[0] != 0;
}

/* host_processor_info's PROCESSOR_CPU_LOAD_INFO is, for each CPU, its ticks
 * in user, system, idle and nice: the counts /proc/stat has, summed over the
 * CPUs here as there. The counters are 32 bits and wrap after weeks; the
 * report ignores a window in which busy went back. mach_host_self gives a
 * new send right on each call, which is given back. */
int plat_system_cpu(uint64_t* busy, uint64_t* total)
{
    *busy = 0;
    *total = 0;
    const mach_port_t host = mach_host_self();
    natural_t cpus = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t cnt = 0;
    const kern_return_t kr = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cpus, &info, &cnt);
    mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS || !info) return 0;
    uint64_t all = 0, idle = 0;
    for (natural_t c = 0; c < cpus; c++) {
        const processor_cpu_load_info_t l = &((processor_cpu_load_info_t)info)[c];
        for (int s = 0; s < CPU_STATE_MAX; s++) all += l->cpu_ticks[s];
        idle += l->cpu_ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)info, (vm_size_t)cnt * sizeof(integer_t));
    if (!cpus || !all) return 0;
    *total = all;
    *busy = all - idle;
    return (int)cpus;
}

/* The first thread's id as plat_threads_list gives it. macOS has no public
 * call that names the main thread from another one (pthread_main_thread_np is
 * FreeBSD's), so it is noted as the program loads, on that thread:
 * pthread_threadid_np gives the same 64-bit id as THREAD_IDENTIFIER_INFO. */
static uint64_t s_main_thread_id;

__attribute__((constructor)) static void apple_note_main_thread(void)
{
    pthread_threadid_np(NULL, &s_main_thread_id);
}

long plat_main_thread_id(void)
{
    return (long)s_main_thread_id;
}
#endif

#else
typedef int plat_posix_off;   /* (a file with no declaration is not ISO C) */
#endif /* !_WIN32 */

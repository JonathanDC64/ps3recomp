/*
 * ps3recomp - the platform layer
 *
 * The few calls that really differ between Windows, Linux and macOS, so the
 * code above them is written once. It grows one piece at a time: what the SPU
 * async job pool needs (detached threads with a large stack reservation, the
 * calling thread's stack range, an auto-reset event with a timed wait, a
 * small mutex), then time and sleep (one monotonic clock, a thread's sleep
 * timer, and the precise sleep written once on them), then a file mapped
 * read-only (the D3D12 pipeline library's), then a core kept for one thread
 * (the RSX thread's, RSX_CORE), then the process's threads as the kernel
 * counts them (the problem report's CPU table on Linux).
 *
 * On Windows each call is the Win32 call it stands for, inline, so code moved
 * onto this header makes the same calls in the same order as before. Off
 * Windows it is pthreads directly, not the Win32 shim (win32_compat.h); the
 * calls that take more than a line are in plat_posix.c.
 *
 * Calls that can fail return 1 on success and 0 on failure.
 * Usable from C and C++.
 */
#ifndef PS3RECOMP_PLAT_H
#define PS3RECOMP_PLAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <pthread.h>
#  include <sched.h>
#  include <time.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Threads ------------------------------------------------------------ */

/* A thread's entry has the operating system's own signature, so the OS calls
 * it directly: no wrapper frame and no allocation per thread, and tools that
 * name a thread by its start address see this function. Write one as
 *
 *     static plat_thread_ret PLAT_THREAD_CALL worker(void* arg) { ...; return 0; }
 */
#ifdef _WIN32
typedef DWORD plat_thread_ret;
#  define PLAT_THREAD_CALL WINAPI
#else
typedef void* plat_thread_ret;
#  define PLAT_THREAD_CALL
#endif
typedef plat_thread_ret (PLAT_THREAD_CALL* plat_thread_fn)(void* arg);

/* Start fn(arg) on a new thread that nobody joins. stack_reserve is address
 * space for the thread's stack (0: the default); pages are committed only as
 * the stack reaches them. Off Windows a host that refuses that size (a strict
 * overcommit policy, a low RLIMIT_AS) still gets the thread, on the default
 * stack: a shallow job runs fine there, and a deep one crashing beats not
 * starting at all. */
#ifdef _WIN32
static inline int plat_thread_start_detached(plat_thread_fn fn, void* arg, size_t stack_reserve)
{
    HANDLE th = CreateThread(NULL, stack_reserve, fn, arg,
                             STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!th) return 0;
    CloseHandle(th);
    return 1;
}
#else
int plat_thread_start_detached(plat_thread_fn fn, void* arg, size_t stack_reserve);
#endif

/* Keep `bytes` of the calling thread's stack for the stack-overflow handler,
 * so an overflow in deep lifted code reaches the reporter instead of ending
 * the process silently (Windows: SetThreadStackGuarantee). Off Windows there
 * is nothing to do here: a signal handler that needs room runs on its own
 * alternate stack (sigaltstack), which is per thread and set up by whoever
 * installs the handler. */
static inline void plat_thread_stack_guarantee(unsigned long bytes)
{
#ifdef _WIN32
    ULONG g = (ULONG)bytes;
    SetThreadStackGuarantee(&g);
#else
    (void)bytes;
#endif
}

/* The calling thread's stack: [*lo, *hi). Returns 0, with both 0, if the host
 * cannot say. */
#ifdef _WIN32
static inline int plat_thread_stack_range(uintptr_t* lo, uintptr_t* hi)
{
    ULONG_PTR l, h;
    GetCurrentThreadStackLimits(&l, &h);
    *lo = (uintptr_t)l;
    *hi = (uintptr_t)h;
    return 1;
}
#else
int plat_thread_stack_range(uintptr_t* lo, uintptr_t* hi);
#endif

/* ---- Events --------------------------------------------------------------- */

/* An auto-reset event: plat_event_set wakes one waiter, or the next one to
 * wait, and the wait that takes it resets it. Setting it twice before a wait
 * is one wake, not two. It lives where the caller puts it, and is not copied
 * once initialised. */
#ifdef _WIN32
typedef struct { HANDLE h; } plat_event;
#else
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t  c;
    int             set;
} plat_event;
#endif

#define PLAT_WAIT_FOREVER 0xFFFFFFFFu   /* Win32's INFINITE */

#ifdef _WIN32
/* Not set to start with. */
static inline int  plat_event_init(plat_event* e)
{ e->h = CreateEventW(NULL, FALSE, FALSE, NULL); return e->h != NULL; }
static inline void plat_event_destroy(plat_event* e) { CloseHandle(e->h); }
static inline void plat_event_set(plat_event* e)     { SetEvent(e->h); }
/* 1 if the event was set (it is reset again), 0 if `ms` passed first.
 * PLAT_WAIT_FOREVER waits with no time limit; 0 only looks. */
static inline int  plat_event_wait(plat_event* e, unsigned ms)
{ return WaitForSingleObject(e->h, ms) == WAIT_OBJECT_0; }
#else
int  plat_event_init(plat_event* e);
void plat_event_destroy(plat_event* e);
void plat_event_set(plat_event* e);
int  plat_event_wait(plat_event* e, unsigned ms);
#endif

/* ---- Mutex ---------------------------------------------------------------- */

/* A small exclusive lock, not recursive: an SRW lock on Windows, a pthread
 * mutex elsewhere. A static one starts as PLAT_MUTEX_INIT. */
#ifdef _WIN32
typedef struct { SRWLOCK l; } plat_mutex;
#  define PLAT_MUTEX_INIT { SRWLOCK_INIT }
static inline void plat_mutex_init(plat_mutex* m)    { InitializeSRWLock(&m->l); }
static inline void plat_mutex_destroy(plat_mutex* m) { (void)m; }
static inline void plat_mutex_lock(plat_mutex* m)    { AcquireSRWLockExclusive(&m->l); }
static inline void plat_mutex_unlock(plat_mutex* m)  { ReleaseSRWLockExclusive(&m->l); }
#else
typedef struct { pthread_mutex_t l; } plat_mutex;
#  define PLAT_MUTEX_INIT { PTHREAD_MUTEX_INITIALIZER }
static inline void plat_mutex_init(plat_mutex* m)    { pthread_mutex_init(&m->l, NULL); }
static inline void plat_mutex_destroy(plat_mutex* m) { pthread_mutex_destroy(&m->l); }
static inline void plat_mutex_lock(plat_mutex* m)    { pthread_mutex_lock(&m->l); }
static inline void plat_mutex_unlock(plat_mutex* m)  { pthread_mutex_unlock(&m->l); }
#endif

/* ---- Thread-local storage, one atomic ------------------------------------- */

/* A variable each thread has its own copy of: static PLAT_THREAD_LOCAL int t_n; */
#if defined(_MSC_VER)
#  define PLAT_THREAD_LOCAL __declspec(thread)
#elif defined(__cplusplus)
#  define PLAT_THREAD_LOCAL thread_local
#else
#  define PLAT_THREAD_LOCAL _Thread_local
#endif

/* If *p is cmp, store v. Returns what *p held before, either way, as Win32's
 * InterlockedCompareExchange64 does. A full barrier. */
#ifdef _WIN32
static inline int64_t plat_atomic_cas64(volatile int64_t* p, int64_t v, int64_t cmp)
{ return InterlockedCompareExchange64(p, v, cmp); }
#else
static inline int64_t plat_atomic_cas64(volatile int64_t* p, int64_t v, int64_t cmp)
{
    __atomic_compare_exchange_n(p, &cmp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}
#endif

/* ---- Time ----------------------------------------------------------------- */

/* The monotonic clock: plat_clock_now() counts plat_clock_freq() ticks a
 * second from an arbitrary origin and never goes back. The performance
 * counter on Windows (its frequency is read once per file that asks);
 * CLOCK_MONOTONIC in nanoseconds elsewhere. */
#ifdef _WIN32
static inline int64_t plat_clock_now(void)
{ LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart; }
static inline int64_t plat_clock_freq(void)
{ static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); return f.QuadPart; }
#else
static inline int64_t plat_clock_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static inline int64_t plat_clock_freq(void) { return 1000000000; }
#endif

/* `ticks` of a clock that counts `freq` a second, in a unit that counts
 * `per_sec` a second (1000000 for microseconds), rounded down. Whole seconds
 * and the rest apart, so the multiply does not overflow. */
static inline uint64_t plat_ticks_scale(uint64_t ticks, uint64_t freq, uint64_t per_sec)
{ return (ticks / freq) * per_sec + (ticks % freq) * per_sec / freq; }

/* Hand the core to another thread that is ready to run, if there is one. */
static inline void plat_yield(void)
{
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
}

/* A spin-wait's pause: tells the core this thread is only waiting. */
static inline void plat_relax(void)
{
#if defined(_WIN32)
    YieldProcessor();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

/* Sleep about `us` microseconds, one millisecond or more, with no timer of
 * the thread's own. On Windows a plain waitable timer made for the one sleep
 * (it wakes on the system tick), or Sleep if none can be made; elsewhere
 * nanosleep. */
#ifdef _WIN32
static inline void plat_sleep_us(uint64_t us)
{
    HANDLE timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -((LONGLONG)us * 10); /* 100ns units, negative = relative */
        SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        WaitForSingleObject(timer, INFINITE);
        CloseHandle(timer);
    } else {
        Sleep((DWORD)(us / 1000));
    }
}
#else
void plat_sleep_us(uint64_t us);
#endif

/* A thread's sleep timer. It starts zeroed (a static PLAT_THREAD_LOCAL), is
 * opened by the thread that sleeps on it and lasts the thread's life.
 * `precise` is 1 where a sleep on it ends within about half a millisecond:
 * Windows 10 1803's high-resolution timer, and every POSIX sleep (late by the
 * timer slack, 50 us by default on Linux). Older Windows has only a plain
 * waitable timer, which wakes on the system tick. */
#ifdef _WIN32
typedef struct { HANDLE h; int precise; } plat_timer;
/* 1 if the timer is open, now or from before. */
static inline int plat_timer_open(plat_timer* t)
{
    if (!t->h) {
        /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+). */
        t->h = CreateWaitableTimerExW(NULL, NULL, 0x00000002u, TIMER_ALL_ACCESS);
        t->precise = t->h != NULL;
        if (!t->h) t->h = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
    return t->h != NULL;
}
static inline int plat_timer_is_open(const plat_timer* t) { return t->h != NULL; }
/* Sleep about `us` microseconds on an open timer. */
static inline void plat_timer_sleep_us(plat_timer* t, uint64_t us)
{
    LARGE_INTEGER due;
    due.QuadPart = -((LONGLONG)us * 10);
    SetWaitableTimer(t->h, &due, 0, NULL, NULL, FALSE);
    WaitForSingleObject(t->h, INFINITE);
}
#else
typedef struct { int open, precise; } plat_timer;
static inline int plat_timer_open(plat_timer* t) { t->open = t->precise = 1; return 1; }
static inline int plat_timer_is_open(const plat_timer* t) { return t->open; }
static inline void plat_timer_sleep_us(plat_timer* t, uint64_t us) { (void)t; plat_sleep_us(us); }
#endif

/* The precise sleep, written once: until `us` microseconds after `start` (a
 * plat_clock_now reading), to the clock's tick. It sleeps on the thread's
 * timer for all but the last `tail_us`, then spins to the deadline; the tail
 * covers the timer's wake latency. (Windows' high-resolution timer fires on
 * ~0.5 ms boundaries: with a 500 us tail an 800 us sleep ends at ~830 us and
 * costs ~13% of a core, where spinning it all cost 50%.) It only spins when
 * tail_us < 0, the timer is not precise, or `us` is tail_us + 100 or less.
 * Between clock reads the spin hands the core to another ready thread, or
 * with in_place pauses on this one: a hand-over can cost a whole quantum.
 * Returns the clock reading that ended it. Meant for short sleeps: `us`
 * times the clock's frequency must fit 64 bits (hours, at 1 GHz). */
static inline int64_t plat_sleep_precise(plat_timer* t, int64_t start, uint64_t us,
                                         int tail_us, int in_place)
{
    int64_t deadline, now;
    if (tail_us >= 0 && t->precise && us > (uint64_t)tail_us + 100)
        plat_timer_sleep_us(t, us - (uint64_t)tail_us);
    deadline = start + (int64_t)((us * (uint64_t)plat_clock_freq()) / 1000000ULL);
    do {
        if (in_place) plat_relax();
        else plat_yield();
        now = plat_clock_now();
    } while (now < deadline);
    return now;
}

/* ---- A file mapped read-only ---------------------------------------------- */

/* A whole file mapped read-only, for bytes read in place for a long time (a
 * D3D12 pipeline library reads the file it was made from as long as it
 * lives). The pages are the file's, not the process's private memory:
 * nothing is read until it is touched, and under memory pressure the system
 * drops them and reads them again instead of writing them to the page file.
 * A page that cannot be read again (its drive gone) ends the process, as the
 * executable's own pages would.
 *
 * Only the view holds the file: no handle stays open. So while it is mapped
 * the file can still be replaced by a rename over it (a new copy written
 * under a temporary name, then moved there), and the view goes on reading
 * the old bytes. Windows refuses to delete or cut short a mapped file, but
 * not a rename over it. Writing into the file in place would change what the
 * view reads: a file mapped here is only ever replaced.
 *
 * plat_file_map_read: 1 with m->p and m->n set; 0, with m zeroed, for a
 * missing, empty or unreadable file. plat_file_unmap: once per mapped file;
 * a zeroed one is nothing to unmap. */
typedef struct { const void* p; size_t n; } plat_file_map;
#ifdef _WIN32
static inline int plat_file_map_read(const char* path, plat_file_map* m)
{
    m->p = NULL;
    m->n = 0;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size;
    HANDLE s = NULL;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && (uint64_t)size.QuadPart <= (uint64_t)SIZE_MAX)
        s = CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(f);
    if (!s) return 0;
    const void* v = MapViewOfFile(s, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(s);
    if (!v) return 0;
    m->p = v;
    m->n = (size_t)size.QuadPart;
    return 1;
}
static inline void plat_file_unmap(plat_file_map* m)
{
    if (m->p) UnmapViewOfFile(m->p);
    m->p = NULL;
    m->n = 0;
}
#else
int  plat_file_map_read(const char* path, plat_file_map* m);
void plat_file_unmap(plat_file_map* m);
#endif

/* ---- A core for one thread ------------------------------------------------ */

/* plat_core_reserve puts the calling thread alone on one CPU of a core and
 * every other thread of the process on the other cores' CPUs, so nothing runs
 * beside it on that core, its second hardware thread (SMT) included. The core
 * is the fastest by the system's own figures, not the first one when others
 * tie (CPU 0 takes most interrupts). mode 1: whenever another core is left
 * for the rest; mode 2: only with SMT and at least 6 cores, so that 5 are
 * left for the rest. Gives the CPU, or -1 when it changed nothing (mode 0, no
 * topology to read, or not Linux).
 *
 * A new thread starts on its starter's CPUs, so one the reserved thread
 * starts would share its CPU. plat_core_keep moves such threads to the other
 * cores. Call it from the reserved thread now and then: it reads the thread
 * list only when the number of threads changed, and every 16th call. */
#if defined(__linux__)
int  plat_core_reserve(int mode);
void plat_core_keep(void);
#else
static inline int  plat_core_reserve(int mode) { (void)mode; return -1; }
static inline void plat_core_keep(void) {}
#endif

/* plat_thread_fast_cpus keeps the calling thread off the system's slowest
 * CPUs, where they are of more than one kind (a phone's big and little
 * cores): the kernel's capacity figure, or the top clock, above the lowest.
 * Gives how many CPUs it may use now, or 0 when it changed nothing (all CPUs
 * alike, no figures, not Linux). A thread it starts later starts on the same
 * CPUs: plat_fast_keep gives those every CPU again. Call it now and then from
 * any thread; it reads the thread list only when the number of threads
 * changed, and every 16th call. A thread it moved calls
 * plat_thread_fast_release before it ends (64 threads can be there at once).
 * plat_fast_cpu_count: how many CPUs that is (0: all alike).
 * plat_thread_slow_cpus is the other way: the calling thread onto the
 * slowest CPUs only, for work that must not take a fast one from the game
 * (plat_fast_keep leaves it there). How many CPUs, or 0 when it changed
 * nothing. */
#if defined(__linux__)
int  plat_thread_fast_cpus(void);
void plat_thread_fast_release(void);
int  plat_fast_cpu_count(void);
void plat_fast_keep(void);
int  plat_thread_slow_cpus(void);
#else
static inline int  plat_thread_fast_cpus(void) { return 0; }
static inline void plat_thread_fast_release(void) {}
static inline int  plat_fast_cpu_count(void) { return 0; }
static inline void plat_fast_keep(void) {}
static inline int  plat_thread_slow_cpus(void) { return 0; }
#endif

/* ---- The process's threads, as the kernel counts them (Linux, macOS) ------ */

/* For the problem report's CPU table off Windows (ps3_diag_report).
 * plat_threads_list writes up to `max` thread ids of this process and
 * gives how many it wrote. plat_thread_times gives a thread's time on a CPU
 * and its time ready to run but waiting for one, in nanoseconds since it
 * started: 2 when both are known (the kernel's schedstat), 1 when only the
 * time on a CPU is (Linux: its stat file, to the clock tick; macOS: Mach's
 * user and system time, which has no run-queue wait; *wait_ns is 0), 0 when
 * neither (the thread has ended). plat_thread_runs gives how many times the
 * thread has been put on a CPU (schedstat's third count): 1 when known, else
 * 0 with *runs 0 (always, on macOS). plat_thread_name gives the thread's
 * name (15 characters at most on Linux), 0 if it has none to read.
 * plat_system_cpu gives the whole machine's time busy and its time in all,
 * summed over its CPUs, in clock ticks since the system started (/proc/stat;
 * on macOS Mach's per-CPU load counts), and how many CPUs it has; 0 when
 * unknown. plat_main_thread_id gives the id plat_threads_list has for the
 * process's first thread (Linux: the process id; macOS: the first thread's
 * thread id, not the thread plat_main runs the program on), 0 when unknown.
 * On macOS a thread's id is its 64-bit thread id (thread_info's
 * THREAD_IDENTIFIER_INFO), not a Mach port name: ports are looked up afresh
 * for each call and every right is given back, so nothing is held between
 * calls. Elsewhere all of them give 0. */
#if defined(__linux__) || defined(__APPLE__)
int plat_threads_list(long* tids, int max);
int plat_thread_times(long tid, uint64_t* run_ns, uint64_t* wait_ns);
int plat_thread_runs(long tid, uint64_t* runs);
int plat_thread_name(long tid, char* out, size_t cap);
int plat_system_cpu(uint64_t* busy, uint64_t* total);
long plat_main_thread_id(void);
#else
static inline int plat_threads_list(long* tids, int max) { (void)tids; (void)max; return 0; }
static inline int plat_thread_times(long tid, uint64_t* run_ns, uint64_t* wait_ns)
{ (void)tid; *run_ns = 0; *wait_ns = 0; return 0; }
static inline int plat_thread_runs(long tid, uint64_t* runs) { (void)tid; *runs = 0; return 0; }
static inline int plat_thread_name(long tid, char* out, size_t cap)
{ (void)tid; if (cap) out[0] = 0; return 0; }
static inline int plat_system_cpu(uint64_t* busy, uint64_t* total) { *busy = 0; *total = 0; return 0; }
static inline long plat_main_thread_id(void) { return 0; }
#endif

/* ---- The first thread (macOS) ------------------------------------------- */

/* macOS makes windows, and runs their events, on a process's first thread
 * only (AppKit; SDL's Cocoa video will not start on another). There
 * plat_main runs body(argc, argv) on a new thread with a stack as large as
 * the first thread's, and keeps the first thread for the work that
 * plat_on_first_thread hands it (the game window's thread, rsxc_window.inc),
 * until body returns: its value ends the process. Between pieces of work the
 * first thread runs its run loop, so what other threads hand macOS's main
 * queue (SDL's message boxes do) still runs. Elsewhere, and if the thread
 * cannot start, plat_main is body(argc, argv) on this thread.
 *
 * plat_on_first_thread hands fn(arg) to the first thread and returns at
 * once: 1 when it will run there, 0 when nothing serves the first thread
 * (off macOS, or not under plat_main), and the caller does the work its own
 * way. */
#if defined(__APPLE__)
int plat_main(int (*body)(int, char**), int argc, char** argv);
int plat_on_first_thread(void (*fn)(void*), void* arg);
#else
#if defined(__ANDROID__)
/* SDL_main runs on a Java thread with a small stack: plat_main (plat_android.c) runs the body on a thread with a big
 * one and waits for it; nothing serves the first thread. */
int plat_main(int (*body)(int, char**), int argc, char** argv);
#else
static inline int plat_main(int (*body)(int, char**), int argc, char** argv) { return body(argc, argv); }
#endif
static inline int plat_on_first_thread(void (*fn)(void*), void* arg) { (void)fn; (void)arg; return 0; }
#endif

/* ---- Android (plat_android.c, docs/200) ---------------------------------- */

/* An app has no exe folder, and no stdout. The Java side names its folders in the environment before SDL_main
 * (SDL's nativeSetenv): DES_ANDROID_FILES, the app's private folder (the game's module, the shader and pipeline
 * caches), and DES_ANDROID_HOME, the folder the player sees (logs, saves, the knob file). Each returns NULL when the
 * variable is not set. plat_android_start is what SDL_main does first: the two folders from SDL when the variables
 * are not set (an arm64 build under ARM translation does not see the Java side's environment), the log (fds 1 and 2
 * to logcat and <home>/logs/des.log), the knobs in <home>/knobs.txt, what a restart handed over in <files>/start.env
 * (an app cannot start its own program again: the game writes there what the new start sets, KEY=VALUE, and what it
 * does not, -KEY, and has the app started again; read once, then removed), then defaults for PS3_SAVEDATA_ROOT,
 * PS3_HDD0_ROOT, PS3_HDD1_ROOT, PS3_SHADER_CACHE, PS3_GAME_MODULE and PS3_EDAT_PLAIN, each only when it is not set. */
#if defined(__ANDROID__)
const char* plat_android_files(void);
const char* plat_android_home(void);
void plat_android_log_start(void);
void plat_android_start(void);
/* Android's performance hint, once a present, from the render thread: frame_ns the time since the last present,
 * gpu_ns the GPU's time in the recordings read since then (RSX_GPU_TIMES; 0 when none). A phone's clocks follow its
 * guess of the load, and a game that waits on its GPU each frame looks half idle to it: 1-1 ran with the GPU at 342
 * of 1200 MHz and missed every other frame. With the frames' times against their target, the phone raises the clocks
 * when frames run late. The first call makes the session for the calling thread, with a target of 1/PS3_HINT_FPS s
 * (30 when not set). PS3_PERF_HINT=0 turns it off. */
void plat_android_frame_hint(uint64_t frame_ns, uint64_t gpu_ns);
/* The start's hold (the renderer's pso_hold): its first present waits while the start builds the graphics pipelines,
 * and the app's progress screen reads how far it is. state: 0 not reached yet, 1 building (done of total), 2 over (or
 * no hold), 3 the renderer could not start, so no hold comes (boot_main.cpp; the screen says so, with
 * rsx_out_renderer_info's why). Set from the render thread, read from any. */
void plat_android_hold_set(int state, unsigned done, unsigned total);
int plat_android_hold_get(unsigned* done, unsigned* total);
#endif

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_PLAT_H */

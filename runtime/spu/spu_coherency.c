/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlocks (one stripe per line). A
 * writer holds only its own line's stripe, so the bitmap and the table are
 * updated atomically; dropping a context takes every stripe, which excludes
 * every walker. spu_coh_is_reserved reads without a lock, which is the
 * entire point: it is on every PPU store.
 */

#include <stdlib.h>
#include "ps3emu/ps3_knob.h"
#include "ps3emu/wait_prof.h"
#include "spu_coherency.h"
#include "../platform/plat.h"   /* PLAT_THREAD_LOCAL */

/* A variable alone on a 64-byte cache line. */
#if defined(_MSC_VER)
#define SPU_COH_LINE(T) __declspec(align(64)) struct { T v; char pad_[64 - sizeof(T)]; }
#else
#define SPU_COH_LINE(T) struct __attribute__((aligned(64))) { T v; char pad_[64 - sizeof(T)]; }
#endif

#include <stdint.h>
#include <stdio.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>   /* spu_coh_hint_match */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * spinlock, same semantics, now shared.
 * ===========================================================================*/
/* What differs by compiler. The lock below is the same everywhere. */
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
#define SPU_LL_NOINLINE   __declspec(noinline)
#define SPU_LL_INLINE     __forceinline
#define SPU_LL_STATS      1
#define spu_ll_take(l)    _interlockedbittestandset((l), 0)
#define spu_ll_give(l)    _InterlockedIncrement(l)
#define spu_ll_held(l)    (*(l) & 1)
#define spu_ll_pause()    _mm_pause()
#define spu_ll_yield()    SwitchToThread()
#define spu_ll_ctz(i, s)  _BitScanForward64(&(i), (s))
#else
#include <sched.h>     /* sched_yield */
#define SPU_LL_NOINLINE   __attribute__((noinline))
#define SPU_LL_INLINE     inline __attribute__((always_inline))
#define SPU_LL_STATS      0
/* Full fences, as MSVC's interlocked calls are: spu_coh_notify_write and
 * spu_lockline_read_ok rely on one between taking the stripe and reading a
 * reservation. On x86-64 the locked instruction is that fence. */
static SPU_LL_INLINE long spu_ll_take(volatile long* l)
{
    const long was = __atomic_fetch_or(l, 1L, __ATOMIC_SEQ_CST) & 1;
#if !defined(__x86_64__)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    return was;
}
static SPU_LL_INLINE void spu_ll_give(volatile long* l)
{
    (void)__atomic_fetch_add(l, 1L, __ATOMIC_SEQ_CST);
}
static SPU_LL_INLINE long spu_ll_held(volatile long* l)
{
    return __atomic_load_n(l, __ATOMIC_RELAXED) & 1;
}
#if defined(__x86_64__)
#define spu_ll_pause()    _mm_pause()
#elif defined(__aarch64__)
#define spu_ll_pause()    __asm__ __volatile__("yield")
#else
#define spu_ll_pause()    ((void)0)
#endif
#define spu_ll_yield()    sched_yield()
#define spu_ll_ctz(i, s)  ((i) = (unsigned long)__builtin_ctzll(s))
#endif

/* Striped by line: one spinlock per (line % 64), each on a cache line of its
 * own. What the lock serializes is per line -- a GETLLAR's snapshot, a
 * PUTLLC's compare and commit, a PPU or DMA store into a reserved line and its
 * notify -- so two lines never need to exclude each other. One global lock
 * made every SPU atomic wait on every other: in Demon's Souls the
 * HighGraphics ring (its producer's per-command store and the img-2
 * consumer's GETLLAR/PUTLLC, ~4 million a second) spent about half its lock
 * waits behind SPURS kernels polling their own lines. Striped, both ring
 * threads spend ~2% of their time on the lock instead of ~20%. The Palace
 * frame rate did not move (those waits were not on the frame's critical
 * path), but the spinning was most of a core, and a burst of SPU atomics
 * elsewhere (Havok tasks) no longer queues behind the ring.
 *
 * A transfer that spans lines takes each line's stripe in ascending stripe
 * order, and spu_lockline_lock() takes them all in the same order, so no two
 * holders can deadlock. SPU_LL_STRIPES=1 (read once at the first lock) puts
 * every line on one stripe: the old global lock, for an A/B. */
#define SPU_LL_NSTRIPE 64
static SPU_COH_LINE(volatile long) g_ll[SPU_LL_NSTRIPE];

/* SPU_LL_SLEEP=<n> (read at the first wait for a held stripe; 0, the default,
 * keeps the spin): a waiter that has spun n pauses sleeps until the holder
 * gives the stripe back, instead of spinning on with a yield every 4096.
 * Where more threads want to run than there are cores (phones, 4-thread
 * CPUs), a holder the system has taken off its core waits for one while the
 * waiters spin on the cores it needs. Each stripe counts its sleepers, and a
 * give that sees any wakes them; the wait also ends after 1 ms. The sleep is
 * the OS's wait on an address (Windows, and the futex on Linux and Android);
 * elsewhere the knob changes nothing. */
static SPU_COH_LINE(volatile long) g_ll_w[SPU_LL_NSTRIPE];
static int s_ll_sleep = -1;   /* pauses before a sleep; 0 off */
#if defined(_MSC_VER)
#pragma comment(lib, "synchronization.lib")   /* WaitOnAddress */
#define SPU_LL_CAN_SLEEP 1
static void spu_ll_os_wait(volatile long* l, long v) { WaitOnAddress(l, &v, sizeof v, 1); }
static void spu_ll_os_wake(volatile long* l) { WakeByAddressAll((PVOID)l); }
static long spu_ll_w_add(volatile long* w, long d) { return _InterlockedExchangeAdd(w, d); }
static long spu_ll_load_sc(volatile long* l) { return *l; }   /* (x64: after a locked add, in order) */
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <limits.h>
#include <time.h>
#define SPU_LL_CAN_SLEEP 1
/* The futex is the word's low half (little-endian), which every give changes. */
static void spu_ll_os_wait(volatile long* l, long v)
{
    struct timespec ts = { 0, 1000000 };
    syscall(SYS_futex, (int*)l, FUTEX_WAIT_PRIVATE, (int)v, &ts, NULL, 0);
}
static void spu_ll_os_wake(volatile long* l)
{
    syscall(SYS_futex, (int*)l, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}
static long spu_ll_w_add(volatile long* w, long d) { return __atomic_fetch_add(w, d, __ATOMIC_SEQ_CST); }
static long spu_ll_load_sc(volatile long* l) { return __atomic_load_n(l, __ATOMIC_SEQ_CST); }
#else
#define SPU_LL_CAN_SLEEP 0
#endif
#if SPU_LL_CAN_SLEEP
/* Counted, then the stripe read again: a give after the count sees it and
 * wakes; one before it changed the word, and the wait returns at once. */
static SPU_LL_NOINLINE void spu_ll_sleep(unsigned i, volatile long* l)
{
    spu_ll_w_add(&g_ll_w[i].v, 1);
    const long v = spu_ll_load_sc(l);
    if (v & 1) spu_ll_os_wait(l, v);
    spu_ll_w_add(&g_ll_w[i].v, -1);
}
#endif
/* Give stripe i back, and wake its sleepers. */
static SPU_LL_INLINE void spu_ll_release(unsigned i)
{
    spu_ll_give(&g_ll[i].v);
#if SPU_LL_CAN_SLEEP
    if (__atomic_load_n(&g_ll_w[i].v, __ATOMIC_SEQ_CST)) spu_ll_os_wake(&g_ll[i].v);
#endif
}
#if SPU_LL_STATS
/* SPU_LOCKLINE_STATS: the host thread holding the lock (its own line, so the
 * stats do not add traffic to the lock's). One for all stripes: a hint. */
static SPU_COH_LINE(volatile unsigned long) g_lockline_holder_line;
#endif
static unsigned spu_ll_mask(void)
{
    /* Same value from every thread, so a race on the first read is benign. */
    static volatile int s_mask = -1;
    if (s_mask < 0) s_mask = getenv("SPU_LL_STRIPES") ? 0 : SPU_LL_NSTRIPE - 1;
    return (unsigned)s_mask;
}
#if SPU_LL_STATS
/* SPU_LOCKLINE_STATS=1 (Windows): per host thread, every 2^20 acquisitions, how long
 * they took to accumulate and how many found the lock held -- which threads
 * share this lock, and how hard. */
static void spu_lockline_stats(int contended, unsigned long holder, unsigned long long wait)
{
    static __declspec(thread) unsigned long n, c;
    static __declspec(thread) unsigned long long t0, tw;
    /* ...and, of the contended ones, whose turn it was and how long the
     * wait took, so a lock held too long names its holder. */
    enum { HN = 32 };
    static __declspec(thread) unsigned long h_tid[HN], h_n[HN];
    static __declspec(thread) unsigned long long h_w[HN];
    n++; c += contended;
    if (contended) {
        tw += wait;
        int k = 0;
        while (k < HN && h_tid[k] && h_tid[k] != holder) k++;
        if (k == HN) k = HN - 1;             /* the last slot collects the rest */
        if (!h_tid[k]) h_tid[k] = holder;
        h_n[k]++; h_w[k] += wait;
    }
    if (n & ((1u << 20) - 1)) return;
    const unsigned long long now = GetTickCount64();
    if (t0) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        char buf[768];
        int p = snprintf(buf, sizeof buf, "[lockline] host tid %lu: 1M in %llu ms, %lu contended,"
                         " %.1f ms waiting; behind:", GetCurrentThreadId(), now - t0, c,
                         1000.0 * (double)tw / (double)f.QuadPart);
        for (int r = 0; r < 6; r++) {           /* the six longest waits */
            int b = -1;
            for (int k = 0; k < HN; k++) if (h_n[k] && (b < 0 || h_w[k] > h_w[b])) b = k;
            if (b < 0) break;
            p += snprintf(buf + p, sizeof buf - p, " %lu x%lu %.1fms", h_tid[b], h_n[b],
                          1000.0 * (double)h_w[b] / (double)f.QuadPart);
            h_n[b] = 0;
        }
        fprintf(stderr, "%s%c", buf, 10);
    }
    t0 = now; c = 0; tw = 0;
    memset(h_tid, 0, sizeof h_tid); memset(h_n, 0, sizeof h_n); memset(h_w, 0, sizeof h_w);
}
#endif
/* Each stripe is a sequence lock: odd while held, and every release moves it
 * on by two. A writer takes it as before (test-and-test-and-set below); a
 * GETLLAR on a line already reserved can instead read the line without
 * taking it (spu_lockline_read_begin/_ok), so the polling SPU stops writing
 * the lock's cache line on every read -- the HighGraphics ring consumer's
 * GETLLAR and its producer's store fought over that line once per entry.
 *
 * Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time.
 *
 * spu_ll_acquire takes a free stripe in line; this is the rest: a held one,
 * or any with SPU_LOCKLINE_STATS on. Kept out of line, as are the walks over
 * several stripes below, so that the store into one line pays for none of
 * their frame: in Demon's Souls, where HighGraphics makes about 5 million of
 * those stores a second, the vectorized stripe walk's xmm saves, the stack
 * cookie and the pushes were most of the lock's time outside its two locked
 * instructions. */
static SPU_LL_NOINLINE void spu_ll_acquire_wait(unsigned i, int s_st)
{
    volatile long* l = &g_ll[i].v;
    unsigned spins = 0;
    int contended = 0;
    int64_t wp0 = 0;   /* WAIT_PROF: when the first take failed */
#if SPU_LL_STATS
    unsigned long holder = 0;
    LARGE_INTEGER w0 = {0};
#else
    (void)s_st;
#endif
    /* lock bts: one read-for-ownership of the line, as the exchange was. A
     * plain read then a compare-exchange costs two transfers of a line the
     * other side has just written (shared, then the upgrade). */
    while (spu_ll_take(l)) {
#if SPU_LL_STATS
        if (!contended && s_st) { holder = g_lockline_holder_line.v; QueryPerformanceCounter(&w0); }
#endif
        if (!contended && wp_on()) wp0 = wait_prof_now();
        if (!contended && s_ll_sleep < 0) s_ll_sleep = ps3_env_int("SPU_LL_SLEEP", 0);
        contended = 1;
#if SPU_LL_CAN_SLEEP
        unsigned before_sleep = 0;
#endif
        do {
            spu_ll_pause();
#if SPU_LL_CAN_SLEEP
            if (s_ll_sleep > 0 && ++before_sleep >= (unsigned)s_ll_sleep) {
                before_sleep = 0;
                spu_ll_sleep(i, l);
                continue;
            }
#endif
            if (++spins >= 4096) { spins = 0; spu_ll_yield(); }
        } while (spu_ll_held(l));
    }
    if (wp0) wait_prof_add(WP_LL, wp0);
#if SPU_LL_STATS
    if (s_st) {
        unsigned long long wait = 0;
        if (contended) { LARGE_INTEGER w1; QueryPerformanceCounter(&w1);
                         wait = (unsigned long long)(w1.QuadPart - w0.QuadPart); }
        g_lockline_holder_line.v = GetCurrentThreadId();
        spu_lockline_stats(contended, holder, wait);
    }
#else
    (void)contended;
#endif
}
/* SPU_LL_ONE_LINE (live): 1 (default) takes a free stripe, and the stripe of
 * a range in one line, in line; 0 sends every acquire and every range through
 * the out-of-line paths, as before, for A/B. Both take the same stripes, so a
 * change between a lock and its unlock is harmless. */
static SPU_LL_INLINE int spu_ll_one_on(void)
{
    static int on = 1;
    PS3_KNOB(on, ps3_env_int("SPU_LL_ONE_LINE", 1));
    return on;
}
static SPU_LL_INLINE void spu_ll_acquire(unsigned i)
{
    static int s_st = -1;
    PS3_KNOB(s_st, getenv("SPU_LOCKLINE_STATS") ? 1 : 0);
    if (!s_st && spu_ll_one_on() && !spu_ll_take(&g_ll[i].v)) return;
    spu_ll_acquire_wait(i, s_st);
}
/* The stripes [ea, ea+len) touches, as a bit set. */
static unsigned long long spu_ll_set(uint32_t ea, uint32_t len)
{
    const unsigned m = spu_ll_mask();
    const unsigned long long l0 = ea >> 7;
    const unsigned long long l1 = ((unsigned long long)ea + (len ? len : 1) - 1) >> 7;
    if (l1 - l0 >= m) return m == SPU_LL_NSTRIPE - 1 ? ~0ull : 1ull;
    unsigned long long s = 0;
    for (unsigned long long l = l0; l <= l1; l++) s |= 1ull << (l & m);
    return s;
}
/* The stripe of [ea, ea+len) when it lies in one line, as spu_ll_set has it;
 * -1 when it spans lines. */
static SPU_LL_INLINE int spu_ll_one(uint32_t ea, uint32_t len)
{
    if (!spu_ll_one_on()) return -1;
    return (unsigned long long)(ea & 127u) + (len ? len : 1u) <= 128u ? (int)((ea >> 7) & spu_ll_mask())
                                                                      : -1;
}
static SPU_LL_NOINLINE void spu_ll_lock_set(uint32_t ea, uint32_t len)
{
    unsigned long long s = spu_ll_set(ea, len);
    while (s) { unsigned long i; spu_ll_ctz(i, s); s &= s - 1; spu_ll_acquire((unsigned)i); }
}
static SPU_LL_NOINLINE void spu_ll_unlock_set(uint32_t ea, uint32_t len)
{
    unsigned long long s = spu_ll_set(ea, len);
    while (s) { unsigned long i; spu_ll_ctz(i, s); s &= s - 1; spu_ll_release((unsigned)i); }
}
void spu_lockline_lock_ea(uint32_t ea, uint32_t len)
{
    const int i = spu_ll_one(ea, len);
    if (i < 0) { spu_ll_lock_set(ea, len); return; }
    spu_ll_acquire((unsigned)i);
}
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len)
{
    const int i = spu_ll_one(ea, len);
    if (i < 0) { spu_ll_unlock_set(ea, len); return; }
    spu_ll_release((unsigned)i);
}
int spu_lockline_read_begin(uint32_t ea, long* seq)
{
    const long v = __atomic_load_n(&g_ll[(ea >> 7) & spu_ll_mask()].v, __ATOMIC_ACQUIRE);
    *seq = v;
    return !(v & 1);
}
int spu_lockline_read_ok(uint32_t ea, long seq)
{
    /* StoreLoad: the caller's reservation stores must be visible before this
     * read, so a writer that takes the stripe after it finds and drops them. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return __atomic_load_n(&g_ll[(ea >> 7) & spu_ll_mask()].v, __ATOMIC_ACQUIRE) == seq;
}
int spu_lockline_read_same(uint32_t ea, long seq)
{
    /* The copy's loads before the second read of the stripe word. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&g_ll[(ea >> 7) & spu_ll_mask()].v, __ATOMIC_RELAXED) == seq;
}
/* Spin on plain reads, as spu_ll_acquire_wait does, but take nothing: the
 * readers of one line no longer queue for the stripe behind one another, and
 * none of them writes the lock's cache line. */
void spu_lockline_read_wait(uint32_t ea)
{
    volatile long* l = &g_ll[(ea >> 7) & spu_ll_mask()].v;
    unsigned spins = 0;
    while (spu_ll_held(l)) {
        spu_ll_pause();
        if (++spins >= 4096) { spins = 0; spu_ll_yield(); }
    }
}
void spu_lockline_lock(void)
{
    const unsigned m = spu_ll_mask();
    for (unsigned i = 0; i <= m; i++) spu_ll_acquire(i);
}
void spu_lockline_unlock(void)
{
    const unsigned m = spu_ll_mask();
    for (unsigned i = 0; i <= m; i++) spu_ll_release(i);
}

/* A guest that polls a lock with a try-lock and a short sleep between tries
 * (Havok's job queue: cellSyncMutexTryLock, usleep(1), again, while one of
 * its SPU jobs holds the queue) is waiting for that lock's word to change.
 * The usleep waited in place, the precise way, and where every core has a
 * thread to run (2- and 4-core CPUs, phones) the poller kept a core the
 * holder needed: on two cores at 60 fps, Havok's usleeps came to 25-32 ms of
 * a slow frame, and the jobs it waited for queued behind it.
 *
 * SYNC_POLL_PARK=<n> (default 1; 0 keeps the wait in place): after n failed
 * tries in a row on the same lock, the thread's next short sleep lasts until
 * the lock's line is written (the holder's unlock takes the line's stripe,
 * and its give wakes the sleeper), or 1 ms. It goes by guest state alone: a
 * try that takes the lock costs nothing, and a poller of a held lock gives its
 * core back until the holder lets go.
 *
 * Breaking objects in 1-1 on two cores at 60 fps (Windows, four runs each,
 * the first 15 s left out): frames over 50 ms 316-376 -> 87-193, over 100 ms
 * 77 / 128 -> 7 / 6, Havok's usleeps 5.4-6.6 -> 0.1-0.2 ms a frame. On eight
 * threads no frame went over 50 ms either way. 0 on Android: on the Retroid
 * Pocket 4 Pro, whose short usleeps sleep on the timer (USLEEP_YIELD_US=0),
 * the park was no better (frames over 50 ms 77 / 62 -> 99 / 76). The Mac has
 * no sleep for it yet (SPU_LL_CAN_SLEEP). */
#if defined(__ANDROID__)
#define SYNC_POLL_PARK_DEF 0
#else
#define SYNC_POLL_PARK_DEF 1
#endif
static PLAT_THREAD_LOCAL uint32_t t_poll_line;   /* lock of the failed tries */
static PLAT_THREAD_LOCAL unsigned t_poll_fails;  /* failed tries in a row */
static PLAT_THREAD_LOCAL uint32_t t_poll_armed;  /* lock the next sleep waits on */
static PLAT_THREAD_LOCAL long     t_poll_seq;    /* its stripe before that try */
long spu_lockline_seq(uint32_t ea)
{
    return __atomic_load_n(&g_ll[(ea >> 7) & spu_ll_mask()].v, __ATOMIC_ACQUIRE);
}
void spu_lockline_poll_busy(uint32_t ea, long seq)
{
    if (ea != t_poll_line) { t_poll_line = ea; t_poll_fails = 0; }
    t_poll_fails++;
    t_poll_armed = ea;
    t_poll_seq = seq;
}
void spu_lockline_poll_done(void)
{
    t_poll_line = 0;
    t_poll_fails = 0;
    t_poll_armed = 0;
}
int spu_lockline_poll_park(void)
{
#if SPU_LL_CAN_SLEEP
    static int s_n = -1;
    PS3_KNOB(s_n, ps3_env_int("SYNC_POLL_PARK", SYNC_POLL_PARK_DEF));
    const uint32_t ea = t_poll_armed;
    if (s_n <= 0 || !ea || t_poll_fails < (unsigned)s_n) return 0;
    t_poll_armed = 0;   /* one sleep per failed try */
    const unsigned i = (ea >> 7) & spu_ll_mask();
    (void)__atomic_fetch_add(&g_ll_w[i].v, 1L, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_ll[i].v, __ATOMIC_SEQ_CST) == t_poll_seq)
        spu_ll_os_wait(&g_ll[i].v, t_poll_seq);
    (void)__atomic_fetch_sub(&g_ll_w[i].v, 1L, __ATOMIC_SEQ_CST);
    return 1;
#else
    return 0;
#endif
}

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

/* Exported (ppu_loader.cpp tests it inline on every guest store). */
#ifndef PS3_GAME_SPLIT
unsigned char g_spu_coh_bitmap[SPU_COH_BITMAP_SZ];
#define s_coh_bitmap g_spu_coh_bitmap
#else
/* Split build: the lifted code's inline stores test the game module's copy,
 * so the host uses it too once the module loads (ps3emu/game_split.h). */
static unsigned char s_coh_bitmap_host[SPU_COH_BITMAP_SZ];
unsigned char* ps3_split_coh_bitmap = s_coh_bitmap_host;
#define s_coh_bitmap ps3_split_coh_bitmap
#endif

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run. */
#ifndef PS3_GAME_SPLIT
SPU_COH_LINE(int) g_spu_coh_armed_line;   /* own line, as g_lockline; exported as above */
#define s_coh_armed g_spu_coh_armed_line.v
#else
static SPU_COH_LINE(int) s_coh_armed_host;   /* the game module's once it loads */
int* ps3_split_coh_armed = &s_coh_armed_host.v;
#define s_coh_armed (*ps3_split_coh_armed)
#endif

/* The lifted code's stack-store limit (vm_write*_stk, ps3emu/ppu_lift.h):
 * the word after the armed flag on its line, here and in a game module
 * (game_module.c), so the module needs no new export. Stores with base r1 to
 * an address below 0xD0000000 + the limit skip the reservation test. It
 * follows the store limit (spu_coh_stk_eval), and is 0 for good once an SPU
 * reserves a line in the stack region: those stores then take the full path.
 * A store that read the limit just before that first stack reservation can
 * miss its one event, as any store can at the first GETLLAR (above).
 *
 * The word after it is the run limit (vm_stk_run): a run of frame saves the
 * lifter writes under one test stores straight through one pointer while the
 * run lies below it. The same value, or 0 with PPU_STK_RUN=0 (live), which
 * sends every run's stores through vm_write*_stk one by one, as before.
 *
 * The fourth word lets runs through other base registers (vm_st_run) do the
 * same: 1 while the store limit is on, 0 with PPU_ST_RUN=0 (live). */
#define SPU_COH_STK_LIM 0x0FFF0000u   /* the stack region, 0xD0000000 up, less its last 64 KB */
static int s_coh_stack_resv;   /* an SPU has reserved a stack line */
static void spu_coh_set_stk(unsigned v)
{
    __atomic_store_n((unsigned*)&s_coh_armed + 1, v, __ATOMIC_SEQ_CST);
    __atomic_store_n((unsigned*)&s_coh_armed + 2, ps3_env_int("PPU_STK_RUN", 1) ? v : 0u, __ATOMIC_SEQ_CST);
}
void spu_coh_stk_eval(int allow)
{
    /* Set, then look again: a first stack reservation between the two would
     * be overwritten. Both sides store, then load, all seq_cst, so at least
     * one of them sees the other's store. */
    spu_coh_set_stk(allow && !__atomic_load_n(&s_coh_stack_resv, __ATOMIC_SEQ_CST) ? SPU_COH_STK_LIM : 0u);
    if (allow && __atomic_load_n(&s_coh_stack_resv, __ATOMIC_SEQ_CST)) spu_coh_set_stk(0);
    __atomic_store_n((unsigned*)&s_coh_armed + 3, allow && ps3_env_int("PPU_ST_RUN", 1) ? 1u : 0u, __ATOMIC_SEQ_CST);
}

/* The SPU contexts that have reserved a line. A context left out gets no
 * lock-line wake: its GETLLAR idle wait sleeps the full 2 ms and an Lr event
 * wait its 10 ms re-poll. With 8 slots Demon's Souls left contexts out all
 * the time. About 19 of its contexts reserve lines: one per SPURS and
 * async-worker thread (each job's context is a stack local at the same
 * address on its thread) and the long-lived ones. In 90 s at the Palace,
 * 16.7 million GETLLARs came from contexts outside the table, most of them
 * polling image 7's line 0x477FD980. */
#define SPU_COH_MAX_CTX 64
static spu_context* s_coh_ctxs[SPU_COH_MAX_CTX];

/* Slots [0, s_coh_used) have been claimed at some time, and every walk of the
 * table stops there, so a walk costs the contexts in use, not the table's
 * size. Raised (never lowered) by the claim before it writes the slot's hint,
 * so a notifier that sees the hint (below) also sees the slot in range. */
static SPU_COH_LINE(int) s_coh_used;

static inline int spu_coh_used(void) { return __atomic_load_n(&s_coh_used.v, __ATOMIC_ACQUIRE); }

static void spu_coh_used_raise(int n)
{
    int u = __atomic_load_n(&s_coh_used.v, __ATOMIC_RELAXED);
    while (u < n && !__atomic_compare_exchange_n(&s_coh_used.v, &u, n, 0,
                                                 __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {}
}

/* The line (ea & ~127) each slot's context reserved last, so a notify passes
 * over the contexts whose reservation is on another line without reading
 * them. spu_coh_notify_write looked at all eight on every store into a
 * reserved line -- Demon's Souls' HighGraphics makes ~30,000 a frame, and the
 * scan was 3.3% of that thread -- although nearly every store is to a line
 * one context or none holds.
 *
 * Written only by the slot's own context, in spu_coh_reserve, before the
 * GETLLAR sets resv_valid: under the line's stripe on the locked path, and
 * before the StoreLoad fence of spu_lockline_read_ok on the lock-free one. A
 * notifier holds the line's stripe, so it sees the hint of every reservation
 * it has to break, by the argument that makes it see resv_valid (see
 * spu_coh_notify_write). A hint is never cleared: a stale one names a line
 * whose context then fails the full check, as before. 256 bytes on cache
 * lines of their own, as a hint changes only when a context moves to another
 * line. */
typedef struct { uint32_t v[SPU_COH_MAX_CTX]; } spu_coh_hint_t;
#if defined(_MSC_VER)
static __declspec(align(64)) spu_coh_hint_t s_coh_hint;
#else
static spu_coh_hint_t s_coh_hint __attribute__((aligned(64)));
#endif

static void spu_coh_hint_set(int i, uint32_t line_ea)
{
    if (__atomic_load_n(&s_coh_hint.v[i], __ATOMIC_RELAXED) != line_ea)
        __atomic_store_n(&s_coh_hint.v[i], line_ea, __ATOMIC_RELAXED);
}

/* The slots in [0, n) whose hint is `line`, one bit each. On x86-64 four
 * hints go to one SSE2 compare, so a notify over Demon's Souls' ~19 used
 * slots costs fewer instructions than the old loop over eight. The 16-byte
 * load reads each 4-byte hint whole, and x86 keeps it after the load of
 * s_coh_used. arm64 keeps the loop, not sse2neon: its loads are atomic in
 * C, and a movemask there is several instructions, which a few groups of
 * four do not pay back. SPU_COH_HINT=0 in the callers takes every used
 * slot. */
static inline uint64_t spu_coh_hint_match(uint32_t line, int n)
{
    uint64_t m = 0;
#if defined(__x86_64__) || defined(_M_X64)
    const __m128i want = _mm_set1_epi32((int)line);
    for (int i = 0; i < n; i += 4) {
        const __m128i h = _mm_load_si128((const __m128i*)&s_coh_hint.v[i]);
        m |= (uint64_t)(unsigned)_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(h, want))) << i;
    }
    if (n < 64) m &= (1ull << n) - 1;   /* the last group's slots past n */
#else
    for (int i = 0; i < n; i++)
        if (__atomic_load_n(&s_coh_hint.v[i], __ATOMIC_RELAXED) == line) m |= 1ull << i;
#endif
    return m;
}

static inline uint64_t spu_coh_slots(int n) { return n < 64 ? (1ull << n) - 1 : ~0ull; }

static inline int spu_coh_ctz(uint64_t m)
{
#if defined(_MSC_VER)
    unsigned long i; _BitScanForward64(&i, m); return (int)i;
#else
    return __builtin_ctzll(m);
#endif
}

unsigned long g_spu_lr_raise = 0;

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    /* Store only on a change. Every guest store on every PPU thread reads
     * s_coh_armed and its line's bitmap byte (spu_coh_is_reserved), and an SPU
     * polling one line re-reserves it on each GETLLAR -- Demon's Souls'
     * HighGraphics ring consumer ~1.8 million times a second. An unconditional
     * store dirties those cache lines every time and takes them away from
     * every core that reads them. */
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    /* A line in the stack region: the stack stores stop skipping the test
     * before the bit below is set (its atomic is the fence). */
    if ((ea >> 28) == 0xDu && !__atomic_load_n(&s_coh_stack_resv, __ATOMIC_ACQUIRE)) {
        const int first = !__atomic_exchange_n(&s_coh_stack_resv, 1, __ATOMIC_SEQ_CST);
        spu_coh_set_stk(0);
        if (first)
            fprintf(stderr, "[coh] an SPU reserved stack line 0x%08X: stack stores take the full path from now on\n",
                    ea & ~127u);
    }
    /* Atomic: the caller holds only its own line's stripe, and eight lines
     * share a bitmap byte. A lost bit would leave a reserved line that PPU
     * stores do not see. */
    if (!(s_coh_bitmap[line >> 3] & bit))
        __atomic_fetch_or(&s_coh_bitmap[line >> 3], bit, __ATOMIC_SEQ_CST);
    if (!s_coh_armed) s_coh_armed = 1;

    if (!ctx) return;
    /* Look for ctx in the whole table before claiming a slot. Only ctx's own
     * thread adds or removes it, so this pass is exact; but other slots empty
     * under us (the GETLLAR fast path reserves without the stripe lock, so it
     * runs during other threads' unregisters), and stopping at the first empty
     * slot registered a context a second time below its own entry. Unregister
     * cleared one; the other dangled once the context's stack was gone, and
     * spu_coh_notify_write faulted on it. The slot found or claimed takes
     * the line's hint before the caller sets resv_valid. ctx's own entry is
     * below s_coh_used, which its own claim raised. */
    const uint32_t line_ea = ea & ~127u;
    const int used = spu_coh_used();
    for (int i = 0; i < used; i++)
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE) == ctx) {
            spu_coh_hint_set(i, line_ea);
            return;
        }
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
        if (c == NULL) {
            /* Claim the slot: another stripe's holder may be claiming it too. */
            spu_context* expect = NULL;
            if (__atomic_compare_exchange_n(&s_coh_ctxs[i], &expect, ctx, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ||
                expect == ctx) {
                spu_coh_used_raise(i + 1);
                spu_coh_hint_set(i, line_ea);
                return;
            }
        }
    }
    /* More live SPU contexts than the registry holds. The ones already in it
     * still get their events; this one would silently never wake, so say so. */
    { static int warned = 0;
      if (!warned) { warned = 1;
          fprintf(stderr, "[spu-coh] more than %d reserving SPU contexts -- "
                          "spu=0x%X will not receive lock-line events\n",
                  SPU_COH_MAX_CTX, ctx->spu_id);
          fflush(stderr); } }
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before the NULL store would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack.
     *
     * A context only ever enters the table from its own thread's GETLLAR,
     * and this runs on that thread, so a context not in it now cannot be
     * added under us: most jobs never reserve a line and skip the 64 locks. */
    const int used = spu_coh_used();
    int in = 0;
    for (int i = 0; i < used; i++) if (s_coh_ctxs[i] == ctx) in = 1;
    if (!in) return;
    spu_lockline_lock();
    for (int i = 0; i < used; i++)
        if (s_coh_ctxs[i] == ctx) s_coh_ctxs[i] = NULL;
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (int i = 0, used = spu_coh_used(); i < used; i++) {
        uintptr_t c = (uintptr_t)s_coh_ctxs[i];
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (_n < 16 && ++_n)
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, s_coh_ctxs[i]->image_id);
            s_coh_ctxs[i] = NULL;
        }
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    if (!s_coh_armed) return 0;
    uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (s_coh_bitmap[line >> 3] >> (line & 7)) & 1u;
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* SPU_COH_HINT=0 (live): a notify checks every used slot, not only the ones
 * whose hint is its line. */
static int spu_coh_hint_on(void)
{
    static int s_hint = -1;
    PS3_KNOB(s_hint, ps3_env_int("SPU_COH_HINT", 1));
    return s_hint;
}

/* The used slots a store to `line` has to look at. The caller holds the
 * line's stripe (spu_coh_notify_write says why the hints are then enough). */
static inline uint64_t spu_coh_notify_slots(uint32_t line)
{
    const int used = spu_coh_used();
    return spu_coh_hint_on() ? spu_coh_hint_match(line, used) : spu_coh_slots(used);
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    for (uint64_t m = spu_coh_notify_slots(line); m; m &= m - 1) {
        spu_context* c = s_coh_ctxs[spu_coh_ctz(m)];
        if (!c || (const void*)c == self) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            __atomic_fetch_or(&c->event_status, SPU_EVENT_LR, __ATOMIC_SEQ_CST);   /* the SPU acks without the lock */
            c->resv_valid = 0;
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

/* A read-modify-write the runtime makes on guest memory an SPU updates
 * atomically -- the SPURS taskset bitsets, where tasks 0-7 share one byte of
 * each. Done as vm_read then vm_write, an SPU PUTLLC can commit between the
 * two and be overwritten: Demon's Souls' Havok task enables the next task
 * (task 4) on that line while our runtime clears the bits of a task that just
 * exited, and the cleared-back enabled bit means task 4 never starts, its
 * semaphore post never comes, and the physics step waits forever.
 *
 * Under the lock-line lock the RMW is one transaction against every PUTLLC,
 * and the notify fails any reservation taken before it, as a store from
 * another processor does on hardware. */
uint32_t spu_coh_rmw32(uint32_t ea, uint32_t set, uint32_t clr)
{
    extern uint8_t* vm_base;
    uint32_t* p = (uint32_t*)(vm_base + (ea & ~3u));
    spu_lockline_lock_ea(ea & ~3u, 4);
    uint32_t raw = __atomic_load_n(p, __ATOMIC_SEQ_CST), nraw;
    do {
        nraw = __builtin_bswap32((__builtin_bswap32(raw) | set) & ~clr);
    } while (nraw != raw &&
             !__atomic_compare_exchange_n(p, &raw, nraw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    if (nraw != raw) spu_coh_notify_write(ea);
    spu_lockline_unlock_ea(ea & ~3u, 4);
    return __builtin_bswap32(raw);
}

void spu_coh_notify_write(uint32_t ea)
{
    uint32_t line = ea & ~127u;
    /* Only the slots whose hint is this line (s_coh_hint). Every caller holds
     * the line's stripe, taken with a locked RMW before this runs. A GETLLAR
     * that took its reservation under the stripe released it after writing
     * the hint; one that took it without the lock wrote the hint, fenced, and
     * found the stripe word unchanged, so its fence came before our RMW and
     * the hint is visible here. Either way a reservation this store has to
     * break shows its line in the hint, unless its context has since begun a
     * GETLLAR of another line: that GETLLAR replaces the reservation, and the
     * store reads as one that landed after it. A reservation whose GETLLAR
     * this store overlaps redoes its read under the stripe and sees the
     * store. SPU_COH_HINT=0 (live) checks every context, as before. */
    for (uint64_t m = spu_coh_notify_slots(line); m; m &= m - 1) {
        spu_context* c = s_coh_ctxs[spu_coh_ctz(m)];
        if (!c) continue;
        if (c->resv_valid && (c->resv_ea & ~127u) == line) {
            __atomic_fetch_or(&c->event_status, SPU_EVENT_LR, __ATOMIC_SEQ_CST);   /* the SPU acks without the lock */
            c->resv_valid = 0;          /* reservation lost, PUTLLC must fail */
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static int s_w = -1;
              PS3_KNOB(s_w, getenv("SPU_PUTLLC_WHY") ? 1 : 0);
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself. */
            spu_ch_wake(c);
        }
    }
}

#ifdef __cplusplus
}
#endif

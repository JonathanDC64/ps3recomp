/*
 * ps3recomp - PPU thread management syscalls (implementation)
 */

#include <setjmp.h>
#include "ps3emu/ps3_knob.h"
#include "ps3emu/wait_prof.h"

/* sys_ppu_thread_exit never returns on hardware. Returning CELL_OK to the
 * guest lets it run on past the call: Twisted Metal has a thread that exits
 * from inside a loop and so called exit 1,435 times in one run, staying alive
 * and holding whatever it held. Arm a jump in the thread proc and unwind to it
 * instead. PS3_NO_THREAD_EXIT_UNWIND=1 restores the old behaviour. */
#if defined(_WIN32)
#  define PPU_TLS __declspec(thread)
#else
#  define PPU_TLS __thread
#endif
static PPU_TLS jmp_buf s_exit_jmp;
static PPU_TLS int     s_exit_armed = 0;
/* Set by a title whose lift keeps a guest shadow stack: publishes the calling
 * thread's shadow stack so the debug console can print every thread's. */
void (*g_ds_register_shadow_hook)(unsigned long long guest_tid) = 0;

#include <stddef.h>
#include "sys_ppu_thread.h"
#include "../platform/win32_compat.h"   /* GetCurrentThreadId on POSIX */
#include "../platform/plat.h"           /* plat_thread_fast_cpus */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv (else return value truncated to int on x64) */
#ifndef _WIN32
#include <errno.h>
#endif

/* Host stack reserved per guest thread, for pthread_attr_setstacksize. The
 * same 256 MB the Win32 branch hands _beginthreadex a few hundred lines
 * down; keep the two in step so a stack-depth bug reproduces on both. */
#define PPU_HOST_STACK_BYTES  (256u * 1024u * 1024u)

#ifdef _WIN32
#include <process.h>   /* _beginthreadex: CRT-aware thread creation (raw CreateThread
                        * leaves per-thread CRT state uninit -> buffered fread() silently
                        * returns 0 on those threads). */
#endif
#if defined(__linux__)
#include <SDL3/SDL.h>     /* SDL_SetLinuxThreadPriority: nice through RealtimeKit */
#include <sys/prctl.h>    /* PR_SET_NAME: declared without _GNU_SOURCE */
#include <sys/syscall.h>
#include <unistd.h>
#endif

/* Which guest threads get a raised host priority. A title orders its threads
 * from 0 (most urgent) to 3071. Its main thread and most workers sit at the
 * SDK's default, 1001; what it puts ahead of them are the threads that must
 * not wait, its audio and I/O pollers. On the PS3 those preempt the rest
 * (RPCS3 likewise runs two guest threads at a time, chosen by priority). Here
 * every guest thread is a host thread of one priority, so under a busy frame
 * they wake late:
 * - The Simpsons Arcade Game's music thread (prio 0) polls the audio read
 *   index every 2.5 ms and misses a 5.3 ms block whenever it is delayed.
 * - Demon's Souls' libmixer threads (400-404) write each 5.3 ms block when
 *   cellAudio's notify wakes them. Held to 2 CPUs, the game had 216 and 317
 *   gaps in two 4-minute runs at normal priority, and 15 with those three
 *   raised. Raising only the thread that takes the notify left 39: the
 *   other two do part of the work.
 * Each miss is an audible gap. The boost is mild (above normal on Windows,
 * nice -5 elsewhere; libmixer's threads a step more, ppu_host_raise_level),
 * not TIME_CRITICAL: these threads sleep between blocks.
 * PPU_RAISE_BELOW=<prio> moves the line: 256 is where it was before, 0 turns
 * it off. */
static int ppu_host_raised(int32_t prio)
{
    static int below = -1;
    PS3_KNOB(below, ps3_env_int("PPU_RAISE_BELOW", 1000));
    return prio < below;
}

/* How far up a new guest thread goes: 0, 1 (ppu_host_raised) or 2. Level 2
 * is libmixer's three threads, by the names the SDK's cellSurMixer gives them
 * in every title that links it: they write each block cellAudio asks for.
 * One step up still left them behind the busy threads one step up with them
 * (Demon's Souls' Havok, 80-200): held to 2 CPUs, 31 and 20 gaps in two
 * 4-minute runs; two steps up, 2 in one. Each uses well under 1% of a CPU, so
 * going ahead of the title's own order costs the rest nothing. PPU_MIXER_RAISE=1
 * leaves them at one step. */
static int ppu_host_raise_level(int32_t prio, const char* name)
{
    static int mixer = -1;
    PS3_KNOB(mixer, ps3_env_int("PPU_MIXER_RAISE", 2));
    if (mixer >= 2 && name && (strcmp(name, "_cellsurMixerMain") == 0 || strcmp(name, "_sys_mixerSurBusReq") == 0 ||
                               strcmp(name, "_sys_MixerChStripMain") == 0))
        return 2;
    return ppu_host_raised(prio) ? 1 : 0;
}

/* PPU_FAST_CPUS: on a CPU with cores of more than one kind (a phone's big and
 * little ones), the guest's threads kept off the slowest kind
 * (plat_thread_fast_cpus), for the calling thread: 0 none, 1 the main thread,
 * 2 every guest thread. The system's own placement put Demon's Souls' main
 * thread on a Retroid Pocket 4 Pro's little cores more than half the time
 * while its big cores were 40% idle, and the frame came late. Every guest
 * thread (2) by default on Android: there its Havok thread ran on the little
 * cores half the time, and after barrels and crates broke, frames over 60 ms
 * went from 57-60 to 30-46 a run (1-1, 10 rolls), with the walk unchanged.
 * Elsewhere the system decides. */
#define PPU_FAST_CPUS_ANDROID 2
static void ppu_host_fast_cpus(int main_thread)
{
    static int mode = -1;
#if defined(__ANDROID__)
    PS3_KNOB(mode, ps3_env_int("PPU_FAST_CPUS", PPU_FAST_CPUS_ANDROID));
#else
    PS3_KNOB(mode, ps3_env_int("PPU_FAST_CPUS", 0));
#endif
    if (mode <= 0 || (mode == 1 && !main_thread)) return;
    const int n = plat_thread_fast_cpus();
    static int told;
    if (n && !told) {
        told = 1;
        fprintf(stderr, "[SYS] guest threads kept on the %d fastest CPUs (PPU_FAST_CPUS=%d)\n", n, mode);
    }
}

#ifndef _WIN32
/* The calling thread to a raised level. Linux: nice -5 (level 2: -10) by
 * setpriority, or, without the right to lower its own nice, through
 * RealtimeKit (SDL asks it over D-Bus; desktop Linux and SteamOS run it for
 * PipeWire and PulseAudio). Elsewhere the shim's mapping (macOS: QoS
 * user-interactive). Best effort: a refusal leaves the thread as it was, and
 * the first one is logged. 1 if the thread went up. */
static int ppu_host_raise_self(int level)
{
#if defined(__linux__) && !defined(__ANDROID__)   /* (Android: the shim's setpriority, below) */
    if (!SDL_SetLinuxThreadPriority((Sint64)syscall(SYS_gettid), level > 1 ? -10 : -5)) {
        static int told;
        if (!told) {
            told = 1;
            fprintf(stderr, "[SYS] guest threads ahead of the rest stay at normal priority: %s\n",
                    SDL_GetError());
        }
        return 0;
    }
    return 1;
#else
    return SetThreadPriority(GetCurrentThread(), level > 1 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL)
               ? 1 : 0;
#endif
}
#endif

/* The calling host thread one or two steps up, as a raised guest thread goes:
 * for a runtime thread doing a guest's work, such as an SPU group's thread
 * (lv2_register.c). 1 if it went up. */
int ps3_host_raise_current(int level)
{
#ifdef _WIN32
    return SetThreadPriority(GetCurrentThread(), level > 1 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL)
               ? 1 : 0;
#else
    return ppu_host_raise_self(level);
#endif
}

/* ---------------------------------------------------------------------------
 * Globals
 * -----------------------------------------------------------------------*/
ppu_thread_info       g_ppu_threads[PPU_THREAD_MAX];
vm_stack_alloc        g_vm_stack_alloc;
ppu_thread_entry_fn   g_ppu_thread_entry_trampoline = NULL;

/* Simple mutex for thread table access */
#ifdef _WIN32
static CRITICAL_SECTION s_table_lock;
static int              s_table_lock_init = 0;
#else
static pthread_mutex_t  s_table_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static void table_lock(void)
{
#ifdef _WIN32
    if (!s_table_lock_init) {
        InitializeCriticalSection(&s_table_lock);
        s_table_lock_init = 1;
    }
    EnterCriticalSection(&s_table_lock);
#else
    pthread_mutex_lock(&s_table_lock);
#endif
}

static void table_unlock(void)
{
#ifdef _WIN32
    LeaveCriticalSection(&s_table_lock);
#else
    pthread_mutex_unlock(&s_table_lock);
#endif
}

/* A guest stack for a host thread that runs guest callbacks (the vblank
 * clock in boot_main). Taken from the same region as thread stacks, under the
 * table lock thread creation holds. Returns the stack TOP (0 on failure). */
uint32_t sys_ppu_thread_alloc_host_stack(uint32_t size)
{
    table_lock();
    uint32_t base = vm_stack_allocate(&g_vm_stack_alloc, size);
    table_unlock();
    return base ? base + size - 0x100u : 0;
}

/* Find a free slot. Returns index or -1. Must be called under lock. */
static int find_free_slot(void)
{
    for (int i = 0; i < PPU_THREAD_MAX; i++) {
        if (g_ppu_threads[i].state == PPU_THREAD_STATE_FREE)
            return i;
    }
    return -1;
}

/* Find thread by ID. The ID is the index + 1 (0 is invalid). */
static ppu_thread_info* find_thread(uint64_t thread_id)
{
    if (thread_id == 0 || thread_id > PPU_THREAD_MAX) return NULL;
    ppu_thread_info* t = &g_ppu_threads[thread_id - 1];
    if (t->state == PPU_THREAD_STATE_FREE) return NULL;
    return t;
}

/* 1 while a guest thread of this name is alive (created, not yet exited). The
 * name is set in sys_ppu_thread_create, before the thread runs, so its creator
 * already sees it on return. For HLE that needs to know a library's thread is
 * there (cellAudio and libmixer's _cellsurMixerMain). */
int ppu_thread_named(const char* name)
{
    int found = 0;
    table_lock();
    for (int i = 0; i < PPU_THREAD_MAX && !found; i++) {
        const ppu_thread_info* t = &g_ppu_threads[i];
        found = (t->state == PPU_THREAD_STATE_RUNNING || t->state == PPU_THREAD_STATE_DETACHED) &&
                strcmp(t->name, name) == 0;
    }
    table_unlock();
    return found;
}

/* ---------------------------------------------------------------------------
 * Host thread entry point
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
static DWORD WINAPI ppu_host_thread_proc(LPVOID param)
#else
static void* ppu_host_thread_proc(void* param)
#endif
{
    ppu_thread_info* info = (ppu_thread_info*)param;

#ifdef _WIN32
    /* Reserve stack for the STACK_OVERFLOW handler, same as main() does for the
     * main thread. Deep recompiled call chains DO overflow even a 256 MB stack
     * (a lifter bug that turns a tail call into recursion is unbounded), and
     * without the guarantee the handler faults while reporting -- the process
     * then dies silently with an access violation INSIDE the handler and the
     * backtrace that would name the recursing function is lost. */
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }
#else
    { const int lv = ppu_host_raise_level(info->priority, info->name); if (lv) ppu_host_raise_self(lv); }
    ppu_host_fast_cpus(0);
#endif
#if defined(__linux__)
    /* The host thread takes the guest thread's name (the kernel keeps its
     * first 15 characters), so the CPU table of a problem report on Linux
     * (ps3_diag_report) and a system monitor can tell the guest's threads
     * apart. The main thread, which runs on the boot thread, keeps the
     * program's name. */
    if (info->name[0])
        prctl(PR_SET_NAME, info->name, 0, 0, 0);
#elif defined(__APPLE__)
    /* The same on macOS, where a thread can name only itself. */
    if (info->name[0])
        pthread_setname_np(info->name);
#endif
    if (wp_on()) wait_prof_set_class_by_name(info->name);

    /* Register this thread's context for lwarx/stwcx cross-thread reservation
     * invalidation (ppu_loader.cpp) -- so a concurrent stwcx breaks this thread's
     * reservation and prevents ABA corruption of the guest's lock-free lists. */
    { extern void ppu_resv_register(ppu_context*); ppu_resv_register(&info->ctx); }

    /* Publish this thread's guest shadow stack to the debug console. */
    if (g_ds_register_shadow_hook) g_ds_register_shadow_hook(info->ctx.thread_id);

    fprintf(stderr, "[THREAD %llu] host thread started, entry=0x%08llX hosttid=%lu\n",
            (unsigned long long)info->ctx.thread_id,
            (unsigned long long)info->entry_addr, (unsigned long)GetCurrentThreadId());

    /* Invoke the recompiled entry point */
    if (g_ppu_thread_entry_trampoline) {
        /* (each pass of the entry starts with no live guest setjmp: an exit
         * unwind below drops the lifted frames that held them) */
        extern void ps3_sjlj_thread_reset(void);
        ps3_sjlj_thread_reset();
        s_exit_armed = 1;
        if (setjmp(s_exit_jmp) == 0)
            g_ppu_thread_entry_trampoline(&info->ctx);
        else
            fprintf(stderr, "[THREAD %llu] unwound out of sys_ppu_thread_exit\n",
                    (unsigned long long)info->ctx.thread_id);
        s_exit_armed = 0;
        fprintf(stderr, "[THREAD %llu] entry RETURNED (r3=0x%llX) -- thread finished\n",
                (unsigned long long)info->ctx.thread_id,
                (unsigned long long)info->ctx.gpr[3]);

        /* An established interrupt handler does not finish when its body
         * returns. lv2 re-enters such a thread at its ENTRY on the next
         * interrupt -- ps1_netemu's two SPU handlers both end in `blr` right
         * after their `sc 88` (eoi), so a return IS the end of one pass, not
         * the end of the thread. Wait for the next interrupt and run it again;
         * without this each handler ran once and the SPUs were never answered,
         * which is why SPUs 0-3 parked on SPU_RdInMbox and SPU 4 exited. */
        { extern int ps3_intr_is_handler(unsigned long long);
          extern int ps3_intr_wait(unsigned long long);
          if (ps3_intr_is_handler(info->ctx.thread_id)) {
              fprintf(stderr, "[intr] thread %llu is an interrupt handler -- \n",
                      (unsigned long long)info->ctx.thread_id);
              while (ps3_intr_wait(info->ctx.thread_id)) {
                  ps3_sjlj_thread_reset();
                  s_exit_armed = 1;
                  if (setjmp(s_exit_jmp) == 0)
                      g_ppu_thread_entry_trampoline(&info->ctx);
                  s_exit_armed = 0;
              }
          } }

        /* No more guest code on this thread: its TLS block can go to the next
         * one (ppu_tls_new_block in ppu_loader.cpp). */
        { extern void ppu_tls_thread_done(void); ppu_tls_thread_done(); }
    } else {
        fprintf(stderr, "[THREAD %llu] g_ppu_thread_entry_trampoline is NULL — thread is a no-op!\n",
                (unsigned long long)info->ctx.thread_id);
    }

    plat_thread_fast_release();   /* (PPU_FAST_CPUS, SPU_JOB_FAST_CPUS=2: its place in the list) */

    /* Mark as finished, and signal anyone waiting for join, both under the
     * table lock: once the slot reads FINISHED or FREE a joiner or a detach can
     * free it and a new thread take it, so this is the last use of the slot. */
    table_lock();
    info->exit_status = (int64_t)info->ctx.gpr[3];

    if (info->state == PPU_THREAD_STATE_DETACHED) {
        /* Detached threads self-clean */
        info->state = PPU_THREAD_STATE_FREE;
    } else {
        info->state = PPU_THREAD_STATE_FINISHED;
    }

#ifdef _WIN32
    SetEvent(info->finish_event);
#else
    pthread_mutex_lock(&info->finish_mutex);
    info->finished = 1;
    pthread_cond_signal(&info->finish_cond);
    pthread_mutex_unlock(&info->finish_mutex);
#endif
    table_unlock();
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* ---------------------------------------------------------------------------
/* PPU_THREADGATE: PS3 priority scheduling — a newly created same/lower-priority
 * thread does NOT run until the creating thread blocks. Our HLE spawns host threads
 * immediately, so a worker (GThread entry=0x5353C0) can read its job object's
 * [arg+0x10] owner link BEFORE the main thread finishes linking it -> null -> spin.
 * Fix: create workers SUSPENDED and resume them only when a thread first blocks on
 * an event-queue wait (by then the creator has finished initialization). */
#ifdef _WIN32
static HANDLE g_gate_pending[256];
static int    g_gate_n = 0;
static int    g_gate_on = -1;
void ydkj_release_pending_threads(void)
{
    if (g_gate_on <= 0) return;
    table_lock();
    int n = g_gate_n; g_gate_n = 0;
    for (int i = 0; i < n; i++) if (g_gate_pending[i]) ResumeThread(g_gate_pending[i]);
    table_unlock();
    if (n) fprintf(stderr, "[THREADGATE] released %d pending worker thread(s) on first block\n", n);
}
#else
void ydkj_release_pending_threads(void) {}
#endif

/* ---------------------------------------------------------------------------

 * Main-thread registration. The main guest thread used to run with
 * thread_id 0 -- an id every owner-tracking primitive treated specially:
 * sys_lwmutex mapped 0 to owner id 1 (COLLIDING with the first created
 * thread, so main and that thread mutually satisfied each other's recursive
 * re-lock check and both "owned" the lock -- LBP: main + "bringup" emitted
 * GCM concurrently and fences vanished), and sys_mutex uses owner_tid==0 as
 * its FREE marker (a mutex held by main read as free). Claim slot 0 (id 1)
 * for main before any sys_ppu_thread_create so every thread has a unique
 * nonzero id and the special cases die.
 * -----------------------------------------------------------------------*/
uint64_t ppu_thread_register_main(void)
{
    table_lock();
    ppu_thread_info* t = &g_ppu_threads[0];
    if (t->state == PPU_THREAD_STATE_FREE) {
        memset(t, 0, sizeof(*t));
        t->ctx.thread_id = 1;
        t->state    = PPU_THREAD_STATE_RUNNING;
        t->joinable = 0;                    /* nobody joins the main thread */
        strncpy(t->name, "main", sizeof(t->name) - 1);
#ifdef _WIN32
        t->finish_event = CreateEventA(NULL, TRUE, FALSE, NULL);
        t->host_tid = GetCurrentThreadId();   /* the boot thread runs main */
#else
        pthread_mutex_init(&t->finish_mutex, NULL);
        pthread_cond_init(&t->finish_cond, NULL);
#endif
    }
    table_unlock();
    ppu_host_fast_cpus(1);   /* (the boot thread, which runs main) */
    if (wp_on()) wait_prof_set_class(WP_CLS_MAIN);   /* (the boot thread runs main) */
    return 1;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_create
 *
 * r3 = pointer to receive thread ID (u64*)
 * r4 = entry point address
 * r5 = argument (passed in new thread's r3)
 * r6 = priority (s32)
 * r7 = stack size
 * r8 = flags
 * r9 = thread name pointer
 * -----------------------------------------------------------------------*/

/* CPU-time accessor for the lwmutex convoy trace: user+kernel CPU consumed by
 * guest thread `tid`'s HOST thread, in microseconds. Distinguishes a lock
 * holder that is CPU-BOUND in recompiled code (cpu delta ~= wall delta) from
 * one BLOCKED in a wait (cpu delta ~= 0). Returns 0 if unknown. */
unsigned long long ppu_thread_cpu_us(unsigned tid)
{
#ifdef _WIN32
    if (tid < 2 || tid > PPU_THREAD_MAX) return 0;   /* main (tid 1) not in table */
    ppu_thread_info* t = &g_ppu_threads[tid - 1];
    if (t->state == PPU_THREAD_STATE_FREE || !t->host_thread) return 0;
    FILETIME c, e, k, u;
    if (!GetThreadTimes(t->host_thread, &c, &e, &k, &u)) return 0;
    ULARGE_INTEGER ku, uu;
    ku.LowPart = k.dwLowDateTime; ku.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime; uu.HighPart = u.dwHighDateTime;
    return (ku.QuadPart + uu.QuadPart) / 10ull;      /* 100ns -> us */
#else
    (void)tid; return 0;
#endif
}
/* The guest function that holds host address ra (ppu_loader.cpp). Weak: not
 * every program that links the runtime links the loader. */
extern __attribute__((weak)) uint32_t ppu_prof_resolve_host(void* ra);
#if defined(__APPLE__)
/* Mach-O's linker rejects a weak reference that nothing defines (see the note
 * in ppu_hle.cpp), so there the runtime carries a weak default instead, and the
 * loader's definition overrides it. Elsewhere the reference is null. */
uint32_t ppu_prof_resolve_host(void* ra) { (void)ra; return 0; }
#endif

static unsigned prof_resolve(void* ra)
{
    return (ra && ppu_prof_resolve_host) ? ppu_prof_resolve_host(ra) : 0;
}

/* Last syscall/HLE callsite of guest thread `tid` (see prof_ra). */
unsigned ppu_thread_prof_pc(unsigned tid)
{
    if (tid < 2 || tid > PPU_THREAD_MAX) return 0;
    ppu_thread_info* t = &g_ppu_threads[tid - 1];
    if (t->state == PPU_THREAD_STATE_FREE) return 0;
    return prof_resolve(t->prof_ra);
}

/* Profiler accessor: snapshot slot idx (0-based). Returns 1 if the slot holds
 * a live thread, filling tid/cia/name. Lets a host-side sampling profiler
 * iterate guest threads without depending on ppu_thread_info's layout. */
static void* s_prof_main_ra = NULL;   /* main guest thread: ctx lives outside the table */

int ppu_prof_snapshot(int idx, unsigned* tid, unsigned* cia, const char** name)
{
    if (idx < 0 || idx >= PPU_THREAD_MAX) return 0;
    ppu_thread_info* t = &g_ppu_threads[idx];
    if (idx == 0 && t->state == PPU_THREAD_STATE_FREE) {
        /* slot 0 stays FREE (the main thread never registers) -- serve its
         * dispatcher breadcrumb here so the profiler sees tid 1. */
        *tid = 1; *cia = prof_resolve(s_prof_main_ra); *name = "main";
        return *cia != 0;
    }
    if (t->state == PPU_THREAD_STATE_FREE) return 0;
    *tid  = (unsigned)(idx + 1);
    *cia  = prof_resolve(t->prof_ra);
    if (!*cia) *cia = (unsigned)t->ctx.cia;
    *name = t->name;
    return 1;
}

/* Called from the lv2/HLE dispatchers with the guest ctx (== &info->ctx) and
 * the dispatcher's host return address. This runs on every syscall and HLE
 * call, so it only stores the address: naming the guest function (a binary
 * search of every lifted function) waits until someone reads it. */
void ppu_prof_stamp(void* vctx, void* ra)
{
    /* container-of: every dispatched ctx is embedded in its ppu_thread_info */
    char* p = (char*)vctx - offsetof(ppu_thread_info, ctx);
    ppu_thread_info* t = (ppu_thread_info*)p;
    if (t >= g_ppu_threads && t < g_ppu_threads + PPU_THREAD_MAX)
        t->prof_ra = ra;
    else
        s_prof_main_ra = ra;
}

int64_t sys_ppu_thread_create(ppu_context* ctx)
{
    uint32_t tid_out_addr = LV2_ARG_PTR(ctx, 0);
    uint64_t entry        = LV2_ARG_U64(ctx, 1);
    uint64_t arg          = LV2_ARG_U64(ctx, 2);
    int32_t  priority     = LV2_ARG_S32(ctx, 3);
    uint32_t stack_size   = LV2_ARG_U32(ctx, 4);
    /* uint64_t flags     = LV2_ARG_U64(ctx, 5); */
    uint32_t name_addr    = LV2_ARG_PTR(ctx, 6);

    if (stack_size == 0) stack_size = VM_PPU_STACK_SIZE;
    if (stack_size < 0x4000) stack_size = 0x4000; /* 16 KB minimum */

    table_lock();

    int slot = find_free_slot();
    if (slot < 0) {
        table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }

    ppu_thread_info* t = &g_ppu_threads[slot];
    memset(t, 0, sizeof(*t));

    /* Allocate guest stack */
    uint32_t stack_addr = vm_stack_allocate(&g_vm_stack_alloc, stack_size);
    if (stack_addr == 0) {
        table_unlock();
        return (int64_t)(int32_t)CELL_ENOMEM;
    }

    /* Set up the PPU context for the new thread */
    ppu_context_init(&t->ctx);
    t->ctx.cia = entry;
    t->ctx.gpr[3] = arg;
    ppu_set_stack(&t->ctx, (uint64_t)stack_addr, (uint64_t)stack_size);
    /* Copy TOC from creating thread */
    t->ctx.gpr[2] = ctx->gpr[2];

    uint64_t thread_id = (uint64_t)(slot + 1);
    t->ctx.thread_id = thread_id;

    t->state      = PPU_THREAD_STATE_RUNNING;
    t->priority   = priority;
    t->joinable   = 1;
    t->stack_addr = stack_addr;
    t->stack_size = stack_size;
    t->entry_addr = entry;

    /* Copy thread name if provided */
    if (name_addr != 0) {
        const char* name = (const char*)vm_to_host(name_addr);
        strncpy(t->name, name, sizeof(t->name) - 1);
        t->name[sizeof(t->name) - 1] = '\0';
    }

    /* Create synchronization for join */
#ifdef _WIN32
    t->finish_event = CreateEventA(NULL, TRUE, FALSE, NULL);
#else
    pthread_mutex_init(&t->finish_mutex, NULL);
    pthread_cond_init(&t->finish_cond, NULL);
    t->finished = 0;
#endif

    /* Write thread ID to output pointer */
    if (tid_out_addr != 0) {
        uint64_t* out = (uint64_t*)vm_to_host(tid_out_addr);
        /* Store as big-endian u64 */
        uint64_t be_id = thread_id;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        be_id = ((be_id >> 56) & 0xFF) |
                ((be_id >> 40) & 0xFF00) |
                ((be_id >> 24) & 0xFF0000) |
                ((be_id >>  8) & 0xFF000000ULL) |
                ((be_id <<  8) & 0xFF00000000ULL) |
                ((be_id << 24) & 0xFF0000000000ULL) |
                ((be_id << 40) & 0xFF000000000000ULL) |
                ((be_id << 56) & 0xFF00000000000000ULL);
#endif
        *out = be_id;
    }

    fprintf(stderr, "[SYS] sys_ppu_thread_create tid=%llu name=\"%s\" entry=0x%08llX arg=0x%llX stack=0x%X prio=%d cia=0x%08llX\n",
            (unsigned long long)thread_id, t->name, (unsigned long long)entry, (unsigned long long)arg,
            stack_size, priority,
            (unsigned long long)ctx->cia);

    /* A thread created with a NULL entry can never run, and the caller is the
     * thing worth naming. Under libsre LLE the lifted firmware does not stamp
     * ctx->cia, so that field is stale game-space -- symbolise the HOST stack
     * instead, which resolves through the same function table libsre's 756
     * functions are registered in. */
    if (entry == 0) {
        static int _n = 0;
        if (_n < 4 && ++_n) {
            fprintf(stderr, "[thread] NULL entry for \"%s\" -- caller chain:%c", t->name, 10);
            extern void ppu_log_host_chain(const char* tag);
            ppu_log_host_chain("null-thread-entry");
        }
    }
    /* YDKJ: dump the worker arg-object: func_000750A8 (thread body) does
     * this=[arg+0x8], vtable=[arg+0xC], method=[vtable+0]. If this(+0x8) is null
     * the worker dispatches its job on a null object -> construction never runs. */
    { extern uint8_t* vm_base; uint32_t a=(uint32_t)arg;
      if(a && a<0x50000000u && getenv("PPU_THREADARG")){
        #define RB(o) (((uint32_t)vm_base[(a+(o))&0x0FFFFFFFu]<<24)|((uint32_t)vm_base[(a+(o)+1)&0x0FFFFFFFu]<<16)|((uint32_t)vm_base[(a+(o)+2)&0x0FFFFFFFu]<<8)|vm_base[(a+(o)+3)&0x0FFFFFFFu])
        uint32_t self=RB(0x0), thisp=RB(0x8), vtbl=RB(0xC);
        fprintf(stderr,"[THREADARG] arg=0x%08X [+0]=0x%08X this[+8]=0x%08X vtbl[+C]=0x%08X\n", a, self, thisp, vtbl);
        #undef RB
      } }

    /* Diagnostic (YDKJ_NOHDLR): suppress libsre's SPURS handler threads (entry in
     * the libsre image range) -- they assert that the SPU side isn't operational
     * and crash. Skipping them lets the main thread (already past
     * cellSpursInitialize) keep running, to see how far it gets. The thread is
     * "created" (tid returned) but never spawned. */
    if (getenv("YDKJ_NOHDLR") && entry >= 0x30000000 && entry < 0x30040000) {
        fprintf(stderr, "[SYS]   (suppressed libsre handler thread entry=0x%08llX)\n",
                (unsigned long long)entry);
        t->state = PPU_THREAD_STATE_RUNNING; /* leave it parked */
        table_unlock();
        return CELL_OK;
    }

    /* Create the host thread. Give it a large RESERVED stack: each recompiled
     * guest call is a real host call, so deep guest call chains nest deeply on
     * the host stack and overflow the 1 MB default. Reserve 256 MB (committed
     * lazily by the OS via STACK_SIZE_PARAM_IS_A_RESERVATION). */
#ifdef _WIN32
    PS3_KNOB(g_gate_on, getenv("PPU_THREADGATE") ? 1 : 0);
    /* Gate only guest worker threads (game .text entry), never libsre/system threads. */
    unsigned _initflag = STACK_SIZE_PARAM_IS_A_RESERVATION;
    int _gate_this = (g_gate_on > 0 && entry >= 0x10000 && entry < 0x10000000);
    if (_gate_this) _initflag |= CREATE_SUSPENDED;
    t->host_thread = (HANDLE)_beginthreadex(NULL, 256u * 1024 * 1024,
                                  (unsigned (__stdcall*)(void*))ppu_host_thread_proc, t,
                                  _initflag, (unsigned*)&t->host_tid);
    if (t->host_thread == NULL) {
        t->state = PPU_THREAD_STATE_FREE;
        CloseHandle(t->finish_event);
        table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }
    if (_gate_this && g_gate_n < 256) g_gate_pending[g_gate_n++] = t->host_thread;
    /* (ppu_host_raise_level. Off Windows the new thread raises itself, in
     * ppu_host_thread_proc: Linux's nice is per thread id, macOS's QoS only
     * for the calling thread.) */
    { const int lv = ppu_host_raise_level(priority, t->name);
      if (lv) SetThreadPriority(t->host_thread, lv > 1 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL); }
#else
    /* Same reservation, for the same reason. This is the HOST stack the
     * recompiled C frames run on, not the guest stack (allocated above out of
     * guest VM), and the default is nowhere near enough: 512 KB on Darwin,
     * where a recompiled call chain that spills a whole ppu_context per frame
     * overflows in a few hundred frames. Like the Win32 branch it is a
     * reservation, not a commitment -- the pages are mapped lazily. */
    int rc;
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        if (pthread_attr_setstacksize(&attr, PPU_HOST_STACK_BYTES) == 0) {
            rc = pthread_create(&t->host_thread, &attr, ppu_host_thread_proc, t);
        } else {
            rc = EINVAL;
        }
        pthread_attr_destroy(&attr);
        /* A host that will not hand out that much address space (a strict
         * overcommit policy, a low RLIMIT_AS) gets the thread anyway on the
         * default stack. A shallow guest thread runs fine there, and a deep
         * one crashing beats not starting at all. */
        if (rc != 0) {
            fprintf(stderr, "[SYS] tid=%llu: no %zu MB host stack (%d), "
                            "falling back to the default\n",
                    (unsigned long long)thread_id,
                    (size_t)(PPU_HOST_STACK_BYTES / (1024 * 1024)), rc);
            rc = pthread_create(&t->host_thread, NULL, ppu_host_thread_proc, t);
        }
    }
    if (rc != 0) {
        t->state = PPU_THREAD_STATE_FREE;
        pthread_mutex_destroy(&t->finish_mutex);
        pthread_cond_destroy(&t->finish_cond);
        table_unlock();
        return (int64_t)(int32_t)CELL_EAGAIN;
    }
#endif

    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_exit
 *
 * r3 = exit status
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_exit(ppu_context* ctx)
{
    uint64_t status = LV2_ARG_U64(ctx, 0);
    uint64_t tid = ctx->thread_id;
    fprintf(stderr, "[SYS] sys_ppu_thread_exit(tid=%llu status=%llu)\n",
            (unsigned long long)tid, (unsigned long long)status);

    /* Hardware never returns from this. Unwind to the thread proc so the guest
     * cannot keep running past its own exit. The proc's epilogue then marks the
     * thread finished, with the status still in r3, after its last use of the
     * slot. Marking it here as well, as this used to, woke a joiner before the
     * epilogue ran: the joiner freed the slot and the epilogue stamped it
     * FINISHED again, so it was never handed out again. Demon's Souls joins two
     * threads on every level load and ran out of the PPU_THREAD_MAX slots. */
    {
        static int allow = -1;
        PS3_KNOB(allow, getenv("PS3_NO_THREAD_EXIT_UNWIND") ? 0 : 1);
        if (allow && s_exit_armed) { s_exit_armed = 0; longjmp(s_exit_jmp, 1); }
    }

    /* No unwind: the thread runs on, so mark it finished here. */
    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (t) {
        t->exit_status = (int64_t)status;
        if (t->state == PPU_THREAD_STATE_DETACHED) {
            t->state = PPU_THREAD_STATE_FREE;
        } else {
            t->state = PPU_THREAD_STATE_FINISHED;
        }

#ifdef _WIN32
        SetEvent(t->finish_event);
#else
        pthread_mutex_lock(&t->finish_mutex);
        t->finished = 1;
        pthread_cond_signal(&t->finish_cond);
        pthread_mutex_unlock(&t->finish_mutex);
#endif
    }
    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_join
 *
 * r3 = thread_id
 * r4 = pointer to receive exit status (s64*)
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_join(ppu_context* ctx)
{
    uint64_t tid          = LV2_ARG_U64(ctx, 0);
    uint32_t status_addr  = LV2_ARG_PTR(ctx, 1);
    { static int n=0; if(n < 30 && ++n) fprintf(stderr,"[WAIT] ppu_thread_join(tid=%llu)\n", (unsigned long long)tid); }

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (!t) {
        table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }
    if (!t->joinable || t->state == PPU_THREAD_STATE_DETACHED) {
        table_unlock();
        return (int64_t)(int32_t)CELL_EINVAL;
    }
    table_unlock();

    /* Wait for completion */
#ifdef _WIN32
    WaitForSingleObject(t->finish_event, INFINITE);
#else
    pthread_mutex_lock(&t->finish_mutex);
    while (!t->finished) {
        pthread_cond_wait(&t->finish_cond, &t->finish_mutex);
    }
    pthread_mutex_unlock(&t->finish_mutex);
#endif

    /* Write exit status */
    if (status_addr != 0) {
        int64_t es = t->exit_status;
        int64_t* out = (int64_t*)vm_to_host(status_addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        uint64_t u = (uint64_t)es;
        u = ((u >> 56) & 0xFF) |
            ((u >> 40) & 0xFF00) |
            ((u >> 24) & 0xFF0000) |
            ((u >>  8) & 0xFF000000ULL) |
            ((u <<  8) & 0xFF00000000ULL) |
            ((u << 24) & 0xFF0000000000ULL) |
            ((u << 40) & 0xFF000000000000ULL) |
            ((u << 56) & 0xFF00000000000000ULL);
        *out = (int64_t)u;
#else
        *out = es;
#endif
    }

    /* Clean up */
#ifdef _WIN32
    /* Wait for the thread procedure to return first, as pthread_join does
     * below, with the table lock released for the same reason: when
     * sys_ppu_thread_exit cannot unwind it sets finish_event from inside the
     * thread body, and the epilogue still to come would stamp a freed slot
     * FINISHED again. */
    WaitForSingleObject(t->host_thread, INFINITE);
    table_lock();
    CloseHandle(t->host_thread);
    CloseHandle(t->finish_event);
    t->host_thread = NULL;
    t->finish_event = NULL;
#else
    /* Reap the host thread with the table lock RELEASED.
     *
     * pthread_join blocks until the thread procedure returns, and that
     * procedure's epilogue takes the table lock to stamp its own state. The
     * joiner can be woken before that epilogue runs: sys_ppu_thread_exit
     * signals `finished` from INSIDE the thread body when it cannot unwind,
     * and it used to every time. So a joiner that holds the lock across the
     * join is waiting for a thread that is waiting for the lock -- and the
     * whole title stops with no message.
     *
     * Windows never saw it: its half of this block was only CloseHandle, which
     * records nothing about whether the thread has finished and never waits.
     * The two halves have to be read as one thing, and only one of them was.
     * Take the lock again afterwards for the teardown, which is what actually
     * needs it: nothing can claim this slot in between, because it is still
     * FINISHED rather than FREE until the line below. */
    pthread_join(t->host_thread, NULL);
    table_lock();
    pthread_mutex_destroy(&t->finish_mutex);
    pthread_cond_destroy(&t->finish_cond);
#endif
    t->state = PPU_THREAD_STATE_FREE;
    table_unlock();

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_detach
 *
 * r3 = thread_id
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_detach(ppu_context* ctx)
{
    uint64_t tid = LV2_ARG_U64(ctx, 0);

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (!t) {
        table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    if (t->state == PPU_THREAD_STATE_FINISHED) {
        /* Already finished, free it */
#ifdef _WIN32
        CloseHandle(t->host_thread);
        CloseHandle(t->finish_event);
#else
        pthread_detach(t->host_thread);
        pthread_mutex_destroy(&t->finish_mutex);
        pthread_cond_destroy(&t->finish_cond);
#endif
        t->state = PPU_THREAD_STATE_FREE;
    } else {
        t->state = PPU_THREAD_STATE_DETACHED;
        t->joinable = 0;
#ifndef _WIN32
        pthread_detach(t->host_thread);
#endif
    }

    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_yield
 * -----------------------------------------------------------------------*/
/* Every bit ever observed in the emulated PS1 I_STAT / I_MASK. */
static uint32_t g_ps1_istat_or, g_ps1_imask_or;
static uint32_t g_ps1_sr_or, g_ps1_cause_or, g_ps1_line_or;
static unsigned long g_cdl_hits;
static uint32_t g_yield_ctr;
static uint32_t g_cdl_v0, g_cdl_s0, g_cdl_s1, g_cdl_s6;

static int64_t sys_ppu_thread_yield_impl(ppu_context* ctx);
int64_t sys_ppu_thread_yield(ppu_context* ctx)
{
    int64_t wp0 = wp_on() ? wait_prof_now() : 0;
    int64_t r = sys_ppu_thread_yield_impl(ctx);
    if (wp0) wait_prof_add(WP_SLEEP, wp0);
    return r;
}
static int64_t sys_ppu_thread_yield_impl(ppu_context* ctx)
{
    /* PS1_SPINWAIT=1: who is yielding, and what is it waiting for?
     *
     * The chain, established from lr + ctr on a caught stall: the interpreter
     * calls the event scheduler (bl 0x105fa8, so lr = 0x00106824), the
     * scheduler fires an event callback through bctrl at 0x106050 with
     * ctr = 0x000D2298, and func_000D2298 spins:
     *
     *   000D22C0  lwz  r31, 0(r30)      ; r30 = *(TOC-0x7D4C)
     *   000D22C4  lwz  r0,  0x88(r30)
     *   000D22D8  beq  cr7, 0xd22f4     ; equal -> done waiting
     *   000D22E4  sc   (43 = yield)
     *   000D22F0  bne  cr7, 0xd22e0     ; still unequal -> yield again
     *
     * Deriving r30 statically gave 0x001B9298, whose contents are byte-identical
     * to the ELF image and look like {code,toc} pairs -- so either that
     * derivation is wrong or the struct is never initialised. Read r30 out of
     * the live context instead of deriving it: no TOC arithmetic, no
     * assumption about which callback is running. */
    { static int sw = -1;
      PS3_KNOB(sw, getenv("PS1_SPINWAIT") ? 1 : 0);
      if (sw) {
          static unsigned long n;
          extern uint32_t vm_read32(uint64_t);
          const uint32_t r30 = (uint32_t)ctx->gpr[30];
          if (++n <= 6 || (n % 500000ul) == 0)
              fprintf(stderr, "[spinwait] n=%lu lr=%08X ctr=%08X r2=%08X"
                              " r30=%08X w0=%08X w88=%08X r31=%08X\n",
                      n, (uint32_t)ctx->lr, (uint32_t)ctx->ctr,
                      (uint32_t)ctx->gpr[2], r30,
                      vm_read32(r30), vm_read32(r30 + 0x88u),
                      (uint32_t)ctx->gpr[31]);
      } }

    /* PS1_R3000_PC=1: the R3000's LIVE program counter.
     *
     * The interpreter (func_001066A8, 0x1066A8..0x108348) loads PC from its
     * state block at +0x108 on entry and writes it back only in its epilogue --
     * and it never returns, so that field is stale from boot and useless. It
     * keeps the live PC in r26 instead.
     *
     * It also calls sys_ppu_thread_yield from inside its own loop, millions of
     * times (lr=0x00106824 and 0x001068F4). So the guest context arriving here
     * carries r26: the PS1 program counter, sampled for free.
     *
     * This is the only handle on "what is the PS1 actually executing?" -- the
     * emulator retires over a billion R3000 instructions while emitting no GP0
     * drawing commands, and nothing else distinguishes "running the game" from
     * "spinning in a wait loop". */
    { static int pc_on = -1;
      PS3_KNOB(pc_on, getenv("PS1_R3000_PC") ? 1 : 0);
      if (pc_on) {
          const uint32_t lr = (uint32_t)ctx->lr;
          if (lr >= 0x001066A8u && lr < 0x00108348u) {
              /* Bucket by 4 KB so a tight loop shows as one hot bucket rather
               * than a smear, and report the top few periodically. */
              /* 64-byte buckets, not 4 KB: 4 KB was enough to see the PS1
               * move between BIOS and RAM, but naming the actual loop needs
               * resolution finer than a page. */
              enum { NB = 192 };
              static uint32_t key[NB]; static unsigned long cnt[NB];
              static unsigned long total;
              const uint32_t pc = (uint32_t)ctx->gpr[26];
              /* Accumulate every bit ever seen in the emulated PS1 I_STAT and
               * I_MASK. The state block (*(TOC-0x79FC) = 0x0076C080) holds
               * I_STAT at +0x688 and I_MASK at +0x68C -- read out of
               * func_0010577C, the registered handler for 0x1F801070.
               *
               * A store watch on those words WOULD show every write, but it
               * costs a check on every vm_write32 and slows the run enough to
               * change the outcome: watched runs reach 23 BIOS buckets, unwatched
               * ones 79-87. Same observer effect as the framebuffer dump earlier.
               * Sampling and OR-ing is free, and "which bits ever appeared" is
               * exactly the question. */
              { extern uint32_t vm_read32(uint64_t);
                static uint32_t st_or, mk_or, sr_or, cs_or, ln_or;
                st_or |= vm_read32(0x0076C080u + 0x688u);
                mk_or |= vm_read32(0x0076C080u + 0x68Cu);
                /* Cop0 SR (+0xB0) and CAUSE (+0xB4), plus the PS1 IRQ line flag
                 * (+0x694) -- all read out of func_001063AC, which is the
                 * registered write handler for 0x1F801070 and the ONLY place
                 * that asserts the interrupt:
                 *
                 *   r0 = CAUSE; r0 |= 0x400;  CAUSE = r0     ; assert IP bit 10
                 *   if (!(SR & 1)) skip                      ; SR.IEc
                 *   if (((SR & CAUSE) >> 8) & 0xFF) take_it  ; SR.IM & CAUSE.IP
                 *
                 * The mechanism is present and correct, so whether the
                 * interrupt can ever be TAKEN comes down to SR: bit 0 (IEc)
                 * and bit 10 (IM2, 0x400) both have to be set. */
                sr_or |= vm_read32(0x0076C080u + 0x0B0u);
                cs_or |= vm_read32(0x0076C080u + 0x0B4u);
                ln_or |= vm_read32(0x0076C080u + 0x694u);
                g_ps1_istat_or = st_or; g_ps1_imask_or = mk_or;
                g_ps1_sr_or = sr_or; g_ps1_cause_or = cs_or; g_ps1_line_or = ln_or;
                /* Latch the CD poll loop's own R3000 registers, but ONLY on a
                 * sample where the pc is actually inside CdReadSector
                 * (0xBFC5361C..0xBFC538B0). Reading them unconditionally gave
                 * s1=0 on a run that never reached the loop, and s1 must be 1
                 * there (addiu $s1,$zero,1 at 0xBFC53654) -- so unconditional
                 * reads are meaningless and the self-check correctly rejected
                 * them.
                 *
                 * Register file is at state + reg*4 (lwzx r11,r23,r9 at
                 * 0x1068B0 with r9 = (reg & 0x1F) << 2): $v0 +0x08, $s0 +0x40,
                 * $s1 +0x44, $s6 +0x58. s1 == 1 in the output confirms that. */
                /* Name the R3000 instruction being executed at each yield.
                 *
                 * lr is useless for this: every opcode handler is reached by
                 * bctr, which does not write lr, so a yielding handler carries
                 * the interpreter's last `bl` address instead of its own. The
                 * dispatched target is in ctr, and the instruction itself is at
                 * the R3000 pc -- read it and take its opcode.
                 *
                 * PS1 RAM is little-endian in guest memory (the interpreter uses
                 * lwbrx), so byte-swap. Histogram by primary opcode, and for
                 * SPECIAL (0) by funct, which is what selects the handler. */
                { static unsigned long op_n[64], sp_n[64];
                  static unsigned long tot;
                  const uint32_t ram = vm_read32(0x001BC35Cu);
                  const uint32_t insn =
                      __builtin_bswap32(vm_read32(ram + (pc & 0x001FFFFCu)));
                  const uint32_t op = insn >> 26;
                  op_n[op & 63]++;
                  if (op == 0) sp_n[insn & 63]++;
                  g_yield_ctr = (uint32_t)ctx->ctr;
                  if ((++tot % 200000ul) == 0) {
                      fprintf(stderr, "[yieldop] %lu yields; ctr=0x%08X;"
                                      " top R3000 opcodes:", tot, g_yield_ctr);
                      for (int q = 0; q < 6; q++) {
                          int best = -1; unsigned long bv = 0;
                          for (int k = 0; k < 64; k++)
                              if (op_n[k] > bv) { bv = op_n[k]; best = k; }
                          if (best < 0 || !bv) break;
                          fprintf(stderr, " op%02X=%lu", best, bv);
                          op_n[best] = 0;
                      }
                      for (int q = 0; q < 3; q++) {
                          int best = -1; unsigned long bv = 0;
                          for (int k = 0; k < 64; k++)
                              if (sp_n[k] > bv) { bv = sp_n[k]; best = k; }
                          if (best < 0 || !bv) break;
                          fprintf(stderr, " special:funct%02X=%lu", best, bv);
                          sp_n[best] = 0;
                      }
                      fprintf(stderr, "\n");
                      /* Bug 1: func_00105FA8 fires every event whose due time
                       * has passed and RE-APPENDS the node to the same ring
                       * with its due time UNCHANGED (0x106020..0x10603C), so a
                       * callback that does not re-arm its own node leaves it
                       * permanently due and the loop never reaches the
                       * sentinel. Dump the ring so the culprit names itself.
                       *
                       * Sentinel = the list-head cell at state+0x540; it IS a
                       * node, its own +8 is the stop time. Node layout, read
                       * off the fire path at 0x105FF0..0x106050:
                       *   +0 next  +4 prev  +8 due  +0xC callback OPD
                       *   +0x10 callback arg (loaded into r3)
                       * NOT "+0xC flag / +0x10 OPD" as the commit before this
                       * one said: r10 comes from +0xC and is dereferenced as
                       * the OPD at 0x106040/0x10604C, and +0xC is what gets
                       * zeroed once the node fires. */
                      { const uint32_t st = 0x0076C080u, sent = st + 0x540u;
                        uint32_t n = vm_read32(sent);
                        fprintf(stderr, "[evring] total=%u sent{due=%u next=%08X"
                                        " prev=%08X}",
                                vm_read32(st + 0x124u), vm_read32(sent + 8u),
                                n, vm_read32(sent + 4u));
                        for (int q = 0; q < 8 && n && n != sent; q++) {
                            const uint32_t opd = vm_read32(n + 0xCu);
                            fprintf(stderr, "  [%08X due=%u opd=%08X fn=%08X"
                                            " arg=%08X]",
                                    n, vm_read32(n + 8u), opd,
                                    opd ? vm_read32(opd) : 0u,
                                    vm_read32(n + 0x10u));
                            n = vm_read32(n);
                        }
                        fprintf(stderr, "\n"); }
                  } }
                /* PS1_LOOPWATCH=<hex pc>: sample the R3000 register file only
                 * when the pc is inside a 256-byte window, and report which of
                 * the interesting registers actually CHANGE across samples.
                 *
                 * For the decode loop at 0x80164F00: $a0 is the packed word the
                 * bit-field extractions (srl 19 / srl 22) read, $a1 the output
                 * cursor, $a3 the Huffman table base. If $a0 never changes the
                 * bitstream is not advancing and the loop is chewing one word
                 * forever; if it changes, the input is moving and the fault is
                 * in the extraction or the table lookup. Sampling at yields is
                 * enough because this window already takes 15,213 of them. */
                { static int lw = -2; static uint32_t lwb;
                  if (lw == -2) { const char* e = getenv("PS1_LOOPWATCH");
                                  lw = e ? 1 : 0;
                                  lwb = e ? (uint32_t)strtoul(e, 0, 16) : 0u; }
                  if (lw && (pc & ~0xFFu) == (lwb & ~0xFFu)) {
                      static unsigned long ln;
                      static uint32_t seen_a0[8], seen_a1[8]; static int n0, n1;
                      const uint32_t sb = 0x0076C080u;
                      const uint32_t a0 = vm_read32(sb + 4u * 4u);
                      const uint32_t a1 = vm_read32(sb + 5u * 4u);
                      const uint32_t a3 = vm_read32(sb + 7u * 4u);
                      int f0 = 0, f1 = 0;
                      for (int z = 0; z < n0; z++) if (seen_a0[z] == a0) f0 = 1;
                      for (int z = 0; z < n1; z++) if (seen_a1[z] == a1) f1 = 1;
                      if (!f0 && n0 < 8) seen_a0[n0++] = a0;
                      if (!f1 && n1 < 8) seen_a1[n1++] = a1;
                      if (++ln <= 8 || (ln % 20000) == 0) {
                          fprintf(stderr, "[loopwatch] n=%lu pc=0x%08X"
                                          " a0=%08X a1=%08X a3=%08X"
                                          " distinct[a0=%d a1=%d]\n",
                                  ln, pc, a0, a1, a3, n0, n1);
                      }
                  } }
                if (pc >= 0xBFC5361Cu && pc <= 0xBFC538B0u) {
                    const uint32_t sb = 0x0076C080u;
                    g_cdl_hits++;
                    g_cdl_v0 = vm_read32(sb + 0x08u);
                    g_cdl_s0 = vm_read32(sb + 0x40u);
                    g_cdl_s1 = vm_read32(sb + 0x44u);
                    g_cdl_s6 = vm_read32(sb + 0x58u);
                } }
              /* PS1_PC_CENSUS=1: has the R3000 EVER executed in a given range?
               *
               * The top-N bucket report answers "where is it now"; it cannot
               * answer "did it ever run X", and I have been INFERRING that
               * answer for CdInit from the fact that its stores never land.
               * This measures it instead: a flag per 64-byte bucket across the
               * BIOS, reported once, so "CdInit was entered" becomes an
               * observation rather than a deduction. */
              { static int cen = -1;
                PS3_KNOB(cen, getenv("PS1_PC_CENSUS") ? 1 : 0);
                if (cen) {
                    /* 0xBFC00000..0xBFC80000 in 64-byte buckets = 8192 flags */
                    static unsigned char seen[8192];
                    static unsigned long cn = 0;
                    if (pc >= 0xBFC00000u && pc < 0xBFC80000u)
                        seen[(pc - 0xBFC00000u) >> 6] = 1;
                    if ((++cn % 600000ul) == 0) {
                        /* CdInit spans 0xBFC52B9C..0xBFC52C60 -> buckets for
                         * 0xBFC52B80, BC0, C00, C40. Report those explicitly,
                         * plus a total, so a zero is legible. */
                        /* CdInit's four buckets, then the BIOS interrupt
                         * dispatcher's CD branch (0xBFC046AC calls DeliverEvent
                         * for class 3 when I_STAT bit 2 is set) and the bucket
                         * holding the I_STAT read that gates it. If the CD
                         * branch never executes, the CD interrupt never fires. */
                        static const uint32_t probe[6] = {
                            0xBFC52B80u, 0xBFC52BC0u, 0xBFC52C00u, 0xBFC52C40u,
                            0xBFC04680u, 0xBFC046A0u };
                        unsigned tot = 0;
                        for (unsigned q = 0; q < 8192; q++) tot += seen[q];
                        fprintf(stderr, "[census] %lu samples, %u/8192 BIOS buckets"
                                        " ever executed; CdInit:", cn, tot);
                        for (int q = 0; q < 6; q++)
                            fprintf(stderr, " %08X=%d", probe[q],
                                    seen[(probe[q] - 0xBFC00000u) >> 6]);
                        /* The PS1 kernel's A/B/C call gates live at RAM 0xA0,
                         * 0xB0 and 0xC0 -- every BIOS service call jumps there
                         * with the function index in $t1. Whether they execute
                         * at all separates "the game makes no BIOS calls" from
                         * "it makes them, but never asks for CdInit". Address
                         * bits: KUSEG/KSEG0/KSEG1 all alias, so mask to 0x1FFFFF
                         * before bucketing. */
                        { static unsigned char gate[4];
                          const uint32_t phys = pc & 0x1FFFFFu;
                          if (phys < 0x100u) {
                              if (phys >= 0xA0u && phys < 0xB0u) gate[0] = 1;
                              else if (phys >= 0xB0u && phys < 0xC0u) gate[1] = 1;
                              else if (phys >= 0xC0u && phys < 0xD0u) gate[2] = 1;
                              else gate[3] = 1;
                          }
                          fprintf(stderr, "  A-gate=%d B-gate=%d C-gate=%d other-low=%d",
                                  gate[0], gate[1], gate[2], gate[3]); }
                        /* Read the five CD event handles HERE, in the same
                         * report as the census. They used to be read from the
                         * render heartbeat, which is a different thread on a
                         * different schedule -- and comparing a census from one
                         * run against a handle read from another is precisely
                         * the error that produced six retractions. PS1 RAM is
                         * little-endian in guest memory (the interpreter uses
                         * lwbrx), so swap. */
                        { extern uint32_t vm_read32(uint64_t);
                          const uint32_t ram = vm_read32(0x001BC35Cu);
                          static const uint32_t sl[5] = { 0xB218u, 0xB21Cu, 0xB220u,
                                                          0xB224u, 0xB228u };
                          fprintf(stderr, "  handles:");
                          for (int q = 0; q < 5; q++)
                              fprintf(stderr, " %08X",
                                      __builtin_bswap32(vm_read32(ram + sl[q])));
                          /* And each CD event's STATUS, from its EvCB. This is
                           * the delivery question: EvStACTIVE (0x2000) means
                           * open and waiting; EvStALREADY (0x4000) means it has
                           * been DELIVERED and not yet consumed. All 0x2000
                           * forever = the CD interrupt never fires. Read here,
                           * in the same report, deliberately. */
                          { const uint32_t tot = __builtin_bswap32(vm_read32(ram + 0x0120u));
                            const uint32_t tb = tot & 0x1FFFFFu;
                            fprintf(stderr, "  I_STAT_or=%08X I_MASK_or=%08X"
                                          " SR_or=%08X CAUSE_or=%08X line_or=%X",
                                  g_ps1_istat_or, g_ps1_imask_or,
                                  g_ps1_sr_or, g_ps1_cause_or, g_ps1_line_or);
                          /* The CD poll loop's own R3000 registers. The
                           * interpreter addresses the register file at
                           * state + reg*4 -- `lwzx r11, r23, r9` at 0x1068B0
                           * with r9 = (reg & 0x1F) << 2. So $v0 is +0x08,
                           * $s0 +0x40, $s1 +0x44, $s6 +0x58.
                           *
                           * SELF-VALIDATING: the loop at 0xBFC5384C sets
                           * $s1 = 1 (addiu $s1,$zero,1 at 0xBFC53654) and
                           * compares TestEvent's result against it. If $s1
                           * reads 1, the register offset is confirmed. If it
                           * reads anything else, this probe is wrong and the
                           * numbers beside it mean nothing.
                           *
                           * $s6 is the retry counter tested against 10
                           * (slti $v0,$s6,0xa); $v0 is TestEvent's last result. */
                          fprintf(stderr, "  in_cdloop=%lu", g_cdl_hits);
                          if (g_cdl_hits)
                              fprintf(stderr, " r3000[v0=%u s0=%d s1=%u s6=%u]%s",
                                      g_cdl_v0, (int32_t)g_cdl_s0, g_cdl_s1,
                                      g_cdl_s6,
                                      g_cdl_s1 == 1u ? "" : "  <== s1!=1, PROBE INVALID");
                          fprintf(stderr, "  ev[cls/status]:");
                            for (int q = 0; q < 5; q++) {
                                const uint32_t h =
                                    __builtin_bswap32(vm_read32(ram + sl[q]));
                                if ((h >> 24) != 0xF1u) { fprintf(stderr, " -"); continue; }
                                const uint32_t cb = tb + (h & 0xFFFFu) * 0x1Cu;
                                fprintf(stderr, " %X/%04X",
                                        __builtin_bswap32(vm_read32(ram + cb)) & 0xFu,
                                        __builtin_bswap32(vm_read32(ram + cb + 4)) & 0xFFFFu);
                            } }
                        }
                        fprintf(stderr, "\n");
                    }
                } }
              const uint32_t b = pc & ~0x3Fu;
              int i = 0;
              for (; i < NB; i++) { if (cnt[i] && key[i] == b) break;
                                    if (!cnt[i]) { key[i] = b; break; } }
              if (i < NB) cnt[i]++;
              ++total;
              if (total == 20000ul || (total % 200000ul) == 0) {
                  fprintf(stderr, "[r3000pc] %lu yields from the interpreter;"
                                  " hottest PS1 PC buckets:\n", total);
                  for (int k = 0; k < NB; k++) {
                      int best = -1; unsigned long bv = 0;
                      for (int q = 0; q < NB; q++)
                          if (cnt[q] > bv) { bv = cnt[q]; best = q; }
                      if (best < 0 || k >= 6) break;
                      fprintf(stderr, "   pc~0x%08X  %lu (%.1f%%)\n",
                              key[best], cnt[best],
                              100.0 * (double)cnt[best] / (double)total);
                      cnt[best] = 0;   /* consume for this report */
                  }
                  /* The hottest bucket names WHERE the R3000 is; it cannot
                   * say what it is waiting for. Dump the loop body and the
                   * register file at the same instant, from the same thread,
                   * so the two are readable together instead of guessed at.
                   *
                   * `top` is recomputed here because the report loop above
                   * consumes cnt[] as it prints. PS1 RAM is little-endian in
                   * guest memory (the interpreter uses lwbrx), so swap.
                   * Register file: state + reg*4 (lwzx r11, r23, r9 at
                   * 0x1068B0 with r9 = (reg & 0x1F) << 2). */
                  { uint32_t top = 0; unsigned long tv = 0;
                    for (int q = 0; q < NB; q++)
                        if (cnt[q] > tv) { tv = cnt[q]; top = key[q]; }
                    if (!top) top = key[0];
                    { extern uint32_t vm_read32(uint64_t);
                      const uint32_t ram = vm_read32(0x001BC35Cu);
                      const uint32_t base = (top & 0x001FFFC0u);
                      fprintf(stderr, "[r3000mem] %08X:", 0x80000000u | base);
                      for (int q = 0; q < 16; q++)
                          fprintf(stderr, " %08X",
                                  __builtin_bswap32(vm_read32(ram + base + q * 4u)));
                      fprintf(stderr, "\n");
                      { static const char* rn[32] = {
                            "zr","at","v0","v1","a0","a1","a2","a3",
                            "t0","t1","t2","t3","t4","t5","t6","t7",
                            "s0","s1","s2","s3","s4","s5","s6","s7",
                            "t8","t9","k0","k1","gp","sp","fp","ra" };
                        fprintf(stderr, "[r3000reg]");
                        for (int q = 1; q < 32; q++)
                            fprintf(stderr, " %s=%08X", rn[q],
                                    vm_read32(0x0076C080u + (uint32_t)q * 4u));
                        fprintf(stderr, "\n"); } } }
                  for (int q = 0; q < NB; q++) { cnt[q] = 0; key[q] = 0; }
              }
          }
      } }
    (void)ctx;
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_get_priority
 *
 * r3 = thread_id
 * r4 = pointer to receive priority (s32*)
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_get_priority(ppu_context* ctx)
{
    uint64_t tid       = LV2_ARG_U64(ctx, 0);
    uint32_t prio_addr = LV2_ARG_PTR(ctx, 1);

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (!t) {
        /* The main thread (and any thread we didn't spawn via sys_ppu_thread_create)
         * isn't in our table. Returning ESRCH here is fatal for engines that query
         * their own priority at startup (PhyreEngine PApplication::PlatformInit ->
         * "Error initializing PSSG"). Report a sane default priority + success. */
        table_unlock();
        if (prio_addr != 0) {
            int32_t prio = 1000;
            int32_t* out = (int32_t*)vm_to_host(prio_addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
            uint32_t u = (uint32_t)prio;
            u = ((u >> 24) & 0xFF) | ((u >> 8) & 0xFF00) |
                ((u <<  8) & 0xFF0000) | ((u << 24) & 0xFF000000u);
            *out = (int32_t)u;
#else
            *out = prio;
#endif
        }
        return CELL_OK;
    }

    if (prio_addr != 0) {
        int32_t prio = t->priority;
        int32_t* out = (int32_t*)vm_to_host(prio_addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        uint32_t u = (uint32_t)prio;
        u = ((u >> 24) & 0xFF) | ((u >> 8) & 0xFF00) |
            ((u <<  8) & 0xFF0000) | ((u << 24) & 0xFF000000u);
        *out = (int32_t)u;
#else
        *out = prio;
#endif
    }

    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_set_priority
 *
 * r3 = thread_id
 * r4 = priority
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_set_priority(ppu_context* ctx)
{
    uint64_t tid      = LV2_ARG_U64(ctx, 0);
    int32_t  priority = LV2_ARG_S32(ctx, 1);

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (!t) {
        table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    t->priority = priority;
    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_rename
 *
 * r3 = thread_id
 * r4 = name pointer
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_rename(ppu_context* ctx)
{
    uint64_t tid       = LV2_ARG_U64(ctx, 0);
    uint32_t name_addr = LV2_ARG_PTR(ctx, 1);

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (!t) {
        table_unlock();
        return (int64_t)(int32_t)CELL_ESRCH;
    }

    if (name_addr != 0) {
        const char* name = (const char*)vm_to_host(name_addr);
        strncpy(t->name, name, sizeof(t->name) - 1);
        t->name[sizeof(t->name) - 1] = '\0';
    }

    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_get_join_state
 *
 * r3 = pointer to receive join state (s32*)
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_get_join_state(ppu_context* ctx)
{
    uint32_t out_addr = LV2_ARG_PTR(ctx, 0);
    uint64_t tid = ctx->thread_id;

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    int32_t joinable = t ? t->joinable : 0;
    table_unlock();

    if (out_addr != 0) {
        int32_t* out = (int32_t*)vm_to_host(out_addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        uint32_t u = (uint32_t)joinable;
        u = ((u >> 24) & 0xFF) | ((u >> 8) & 0xFF00) |
            ((u <<  8) & 0xFF0000) | ((u << 24) & 0xFF000000u);
        *out = (int32_t)u;
#else
        *out = joinable;
#endif
    }

    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * sys_ppu_thread_get_stack_information
 *
 * r3 = pointer to receive stack info struct
 *   struct { u32 addr; u32 size; }
 * -----------------------------------------------------------------------*/
int64_t sys_ppu_thread_get_stack_information(ppu_context* ctx)
{
    uint32_t out_addr = LV2_ARG_PTR(ctx, 0);
    uint64_t tid = ctx->thread_id;

    table_lock();
    ppu_thread_info* t = find_thread(tid);
    if (!t) {
        table_unlock();
        /* For the main thread, return sensible defaults */
        if (out_addr != 0) {
            uint32_t* out = (uint32_t*)vm_to_host(out_addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
            /* byteswap both fields */
            uint32_t sa = VM_STACK_BASE;
            uint32_t ss = VM_PPU_STACK_SIZE;
            sa = ((sa >> 24) & 0xFF) | ((sa >> 8) & 0xFF00) |
                 ((sa <<  8) & 0xFF0000) | ((sa << 24) & 0xFF000000u);
            ss = ((ss >> 24) & 0xFF) | ((ss >> 8) & 0xFF00) |
                 ((ss <<  8) & 0xFF0000) | ((ss << 24) & 0xFF000000u);
            out[0] = sa;
            out[1] = ss;
#else
            out[0] = VM_STACK_BASE;
            out[1] = VM_PPU_STACK_SIZE;
#endif
        }
        return CELL_OK;
    }

    if (out_addr != 0) {
        uint32_t* out = (uint32_t*)vm_to_host(out_addr);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ || defined(_WIN32)
        uint32_t sa = t->stack_addr;
        uint32_t ss = t->stack_size;
        sa = ((sa >> 24) & 0xFF) | ((sa >> 8) & 0xFF00) |
             ((sa <<  8) & 0xFF0000) | ((sa << 24) & 0xFF000000u);
        ss = ((ss >> 24) & 0xFF) | ((ss >> 8) & 0xFF00) |
             ((ss <<  8) & 0xFF0000) | ((ss << 24) & 0xFF000000u);
        out[0] = sa;
        out[1] = ss;
#else
        out[0] = t->stack_addr;
        out[1] = t->stack_size;
#endif
    }

    table_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Registration
 * -----------------------------------------------------------------------*/
void sys_ppu_thread_init(lv2_syscall_table* tbl)
{
    /* Initialize stack allocator */
    vm_stack_alloc_init(&g_vm_stack_alloc);

    /* Clear thread table */
    memset(g_ppu_threads, 0, sizeof(g_ppu_threads));

#ifdef _WIN32
    if (!s_table_lock_init) {
        InitializeCriticalSection(&s_table_lock);
        s_table_lock_init = 1;
    }
#endif

    lv2_syscall_register(tbl, SYS_PPU_THREAD_CREATE,              sys_ppu_thread_create);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_EXIT,                sys_ppu_thread_exit);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_YIELD,               sys_ppu_thread_yield);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_JOIN,                sys_ppu_thread_join);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_DETACH,              sys_ppu_thread_detach);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_GET_JOIN_STATE,      sys_ppu_thread_get_join_state);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_SET_PRIORITY,        sys_ppu_thread_set_priority);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_GET_PRIORITY,        sys_ppu_thread_get_priority);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_GET_STACK_INFORMATION, sys_ppu_thread_get_stack_information);
    lv2_syscall_register(tbl, SYS_PPU_THREAD_RENAME,              sys_ppu_thread_rename);
}

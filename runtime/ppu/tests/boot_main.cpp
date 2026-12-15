/*
 * ps3recomp - integrated PPU boot harness.
 *
 * Links the whole PPU runtime half into one executable and starts executing a
 * recompiled program's entry point:
 *
 *   lifted code (ppu_recomp.c) + loader (ppu_loader.cpp) + HLE bridge
 *   (ppu_hle.cpp + generated NID table) + HLE libs (cellGcmSys, rsx_commands)
 *
 * It loads the PPU ELF named on the command line, registers the lifted
 * functions and the HLE NID handlers, starts the frame clock, then dispatches
 * the entry OPD. Execution runs real guest code until it reaches a function
 * outside the lifted subset (logged by the unlifted stub), an unimplemented
 * firmware import (logged by ps3_hle_call), or an lv2 syscall (logged by
 * lv2_syscall) -- telling us exactly what to implement next.
 *
 * Nothing here is title-specific: the ELF path, the VFS root derived from it
 * and the window title all come from the command line or the environment. Two
 * things drive it today -- a game port, which supplies its own lifted
 * ppu_recomp.c and its own HLE overrides, and the smoke title in
 * tests/smoke/, which is the same harness with a synthetic program in it and
 * is what proves this path runs at all on POSIX.
 */
#include <stdarg.h>
#include "ps3emu/ppu_lift.h"     /* ppu_context, function_table: the lift's fixed part */
#include "ps3emu/milestone.h"   /* ps3_ms / ps3_ms_kv -- boot milestone log */
#include "ps3emu/vfs_pack.h"   /* the game folder may be a pack */
/* PPU_THREAD_LOCAL only -- NOT ppu_context.h, which would redefine the struct
 * ps3emu/ppu_lift.h already declares. The fixed header defines the qualifier
 * too; the #ifndef in both makes the pair harmless. */
#include "../ppu_tls.h"
#include "../../platform/win32_compat.h"      /* Sleep, GetTickCount64, threads on POSIX */
#include "../../platform/win32_backtrace.h"   /* RtlCaptureStackBackTrace / GetModuleHandleA on POSIX */
#include "../../platform/plat.h"              /* plat_core_reserve (RSX_CORE) */
/* ps3emu/ppu_lift.h already defines `struct ppu_context` (the same layout as
 * runtime/ppu/ppu_context.h by design -- "keep the two in sync"; the vector
 * registers' type differs, so the two cannot be one definition). A syscall
 * header included later (sys_ppu_thread.h -> lv2_syscall_table.h -> ppu_context.h)
 * would redefine it, so claim ppu_context.h's guard now: this TU has the struct,
 * and boot_main uses none of that header's PPU_CR or XER bit macros. */
#ifndef PPU_CONTEXT_H
#define PPU_CONTEXT_H
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>   /* getpid: the CPU table's main thread */
#endif

extern "C" {
uint32_t ppu_load_elf(const char* path);
void     ppu_recomp_register(void);
void     ppu_hle_init(void);
uint32_t ps3_hle_count(void);   /* handlers actually registered, for the milestone log */
void     ppu_sysprx_register(void);
void     ppu_fs_register(void);
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);
extern const char* ppu_vfs_root;   /* host dir that PS3 mount points map into */
/* The status a guest handed to sys_process_exit, published by
 * libs/system/sysPrxForUser.c before it calls the host exit(). A title that
 * exits that way never returns through ppu_run, so this is only read on the
 * path where the guest fell out of its entry function instead. */
extern int     g_sys_process_exit_called;
extern int32_t g_sys_process_exit_code;
void     cellGame_init_from_paramsfo(const char* sfo_path);  /* libs/system/cellGame.c */
const char* cellGame_get_title_id(void);
const char* cellGame_get_app_ver(void);
void     ppu_patch_set_title(const char* title_id, const char* app_version);  /* runtime/patch/ppu_patch.cpp */
/* Optional hook: load real system PRX modules (libsre = cellSpurs/cellSync) into
 * guest RAM and register their exports. Weak default is a no-op; a title that
 * links a lifted PRX defines a strong version. Called after the lifted function
 * table is registered and vm_base is live, before the game runs. */
void     ps3_load_prx_modules(void) __attribute__((weak));
void     ps3_load_prx_modules(void) {}
/* Optional hook: a title's own host-side options (user-facing knobs that act on
 * the game's state, not workarounds). Weak default is a no-op. Called once the
 * lifted function table is registered, so it may re-register addresses. */
void     ps3_title_options_init(void) __attribute__((weak));
void     ps3_title_options_init(void) {}
/* Optional hook: a title's startup work (filling the shader cache, say), run
 * with the window open, after the frame clock starts and before the guest
 * does. The ticker presents frames until the guest's first flip, so an
 * overlay can show progress meanwhile. Weak default is a no-op. */
void     ps3_title_prework(void) __attribute__((weak));
void     ps3_title_prework(void) {}
/* Optional hook: the title decides how this start goes, before main reads its
 * arguments. It may change argc/argv (supply the ELF, say) and the environment
 * (ps3_setenv). Returns PS3_LAUNCH_BOOT to boot the game, PS3_LAUNCH_WINDOW for
 * the window alone (below), or a status of 0 or more to exit with at once.
 * Weak default: boot. */
enum { PS3_LAUNCH_BOOT = -1, PS3_LAUNCH_WINDOW = -2 };
int      ps3_title_launch(int* argc, char*** argv) __attribute__((weak));
int      ps3_title_launch(int*, char***) { return PS3_LAUNCH_BOOT; }
/* Optional hook: with the window alone, the title's own init, in place of
 * ps3_title_options_init, before the present thread opens the window. That
 * thread then draws the title's overlay with no guest frame (as it does before
 * the first flip) until the window closes: no game module, ELF, HLE or guest
 * thread, so no game code, SPU or audio runs. A title's own screens before the
 * game (setup, say) live there. Weak default is a no-op. */
void     ps3_title_window_only_init(void) __attribute__((weak));
void     ps3_title_window_only_init(void) {}
}

#include <string.h>
#include <stdlib.h>
#include <signal.h>
#include "ps3emu/ps3_knob.h"
#include "ps3emu/net_upnp.h"   /* net_upnp_unmap_bounded: a router forward, removed at the window's close */
#include "ps3emu/psnr_host.h"  /* psnr_host_unregister_all: a hosted room, unregistered then too */

#ifdef _WIN32
#include <windows.h>
#include <intrin.h>   /* _ReturnAddress */
/* timeBeginPeriod: windows.h is included with WIN32_LEAN_AND_MEAN, which
 * excludes the multimedia timer API, so it must be asked for by name -- and
 * AFTER windows.h, since timeapi.h uses UINT and friends. */
#include <timeapi.h>

/* Process-wide getenv cache. The runtime has ~700 `if (getenv("X"))` diagnostic
 * gates, many on per-draw / per-syscall paths, and the UCRT getenv takes the
 * environment lock and scans every variable each time: profiled at ~30% of
 * GH3's main PPU thread and ~35% of the RSX thread in gameplay. With the DLL
 * C runtime (/MD), defining the import slot here (an object in the link beats
 * the import library's lazy definition) routes every dllimport'ed getenv call
 * through this cache; with the static one (/MT) getenv itself is defined here
 * (see the end of the namespace).
 * Only the debug console changes the environment after startup, through
 * cached_setenv below; otherwise a value is looked up once and the pointer
 * stays valid forever. Reads are lock-free:
 * a slot's key is published last, after its value.
 * ponytail: 1024 open-addressed slots, fixed; names past that fall back to the OS lookup. */
namespace {
struct EnvSlot { const char* volatile key; const char* val; };
EnvSlot  s_env[1024];
SRWLOCK  s_env_lock = SRWLOCK_INIT;

unsigned env_hash(const char* s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)(*s >= 'a' && *s <= 'z' ? *s - 32 : *s)) * 16777619u;
    return h;
}

const char* env_lookup_os(const char* name)
{
    DWORD n = GetEnvironmentVariableA(name, NULL, 0);
    if (!n) return NULL;
    char* v = (char*)malloc(n);
    if (!v || GetEnvironmentVariableA(name, v, n) >= n) { free(v); return NULL; }
    return v;
}

char* __cdecl cached_getenv(const char* name)
{
    if (!name || !*name) return NULL;
    const unsigned mask = 1023, h = env_hash(name);
    for (unsigned i = h & mask, n = 0; n <= mask; n++, i = (i + 1) & mask) {
        const char* k = s_env[i].key;
        MemoryBarrier();
        if (!k) break;
        if (!_stricmp(k, name)) {
            /* GETENV_STATS=1: which gate is being polled on a hot path. */
            static int st = -1;
            if (st < 0) st = env_lookup_os("GETENV_STATS") ? 1 : 0;
            if (st) {
                static unsigned cnt[1024]; static void* ra[1024]; static unsigned long long tot;
                cnt[i]++; ra[i] = _ReturnAddress();
                if ((++tot & ((1u << 22) - 1)) == 0) {
                    const uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
                    for (int r = 0; r < 5; r++) {
                        unsigned b = 0;
                        for (unsigned j = 1; j <= mask; j++) if (cnt[j] > cnt[b]) b = j;
                        if (!cnt[b]) break;
                        fprintf(stderr, "[getenv-stats] %-28s %u calls  caller rva=0x%llX%c",
                                s_env[b].key, cnt[b], (unsigned long long)((uintptr_t)ra[b] - exe), 10);
                        cnt[b] = 0;
                    }
                    memset(cnt, 0, sizeof cnt);
                }
            }
            return (char*)s_env[i].val;
        }
    }
    AcquireSRWLockExclusive(&s_env_lock);
    const char* val = NULL; int found = 0;
    unsigned i = h & mask, n = 0;
    for (; n <= mask; n++, i = (i + 1) & mask) {
        if (!s_env[i].key) break;
        if (!_stricmp(s_env[i].key, name)) { val = s_env[i].val; found = 1; break; }
    }
    if (!found) {
        val = env_lookup_os(name);
        if (n <= mask) {
            s_env[i].val = val;
            MemoryBarrier();
            s_env[i].key = _strdup(name);
        }
    }
    ReleaseSRWLockExclusive(&s_env_lock);
    return (char*)val;
}

/* The console's setenv: set the variable and replace its cached value, so the
 * next getenv sees it. The old value is leaked on purpose, because a reader may
 * still hold it. */
void cached_setenv(const char* name, const char* value)
{
    _putenv_s(name, value);
    const char* v = (value && *value) ? _strdup(value) : NULL;
    AcquireSRWLockExclusive(&s_env_lock);
    unsigned i = env_hash(name) & 1023, n = 0;
    for (; n <= 1023; n++, i = (i + 1) & 1023) {
        if (!s_env[i].key) {
            s_env[i].val = v;
            MemoryBarrier();
            s_env[i].key = _strdup(name);
            break;
        }
        if (!_stricmp(s_env[i].key, name)) { s_env[i].val = v; break; }
    }
    ReleaseSRWLockExclusive(&s_env_lock);
    ps3_env_bump();   /* PS3_KNOB statics re-read on their next use */
}
}
#ifdef _DLL
extern "C" char* (__cdecl* __imp_getenv)(const char*) = cached_getenv;
#else
/* The static Visual C++ runtime (/MT, as in a host exe linked with the hybrid
 * CRT): getenv calls are plain calls, and the import slot would collide with
 * ucrt.lib's (lld-link: duplicate symbol __declspec(dllimport) getenv). So the
 * function goes here instead, and ucrt.lib's getenv is never linked.
 * cached_getenv reads the OS's copy, so this does not loop. */
extern "C" char* __cdecl getenv(const char* name) { return cached_getenv(name); }
#endif
extern "C" void ps3_setenv(const char* name, const char* value) { cached_setenv(name, value); }

/* Last-chance crash reporter: vm_base accesses are bounds-guarded, so a real
 * access violation means a HOST pointer deref (e.g. a bad function pointer or a
 * runtime-struct walk). Print the faulting address and the RIP as a module
 * offset (RVA) so it can be symbolized with llvm-symbolizer against the PDB. */
extern "C" uint32_t    g_last_hle_nid;    /* ppu_hle.cpp breadcrumb */
extern "C" const char* g_last_hle_name;
extern "C" volatile unsigned long long g_spu_image_runs[64];  /* spu_workload.c */
extern "C" ppu_context* volatile g_ppu_main_ctx;            /* ppu_loader.cpp: main thread ctx */

extern "C" PPU_THREAD_LOCAL ppu_context* g_active_ctx;
static LONG WINAPI ydkj_crash_filter(EXCEPTION_POINTERS* ep)
{
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    fprintf(stderr, "\n[CRASH] code=0x%08lX rip=%p\n",
            (unsigned long)er->ExceptionCode, er->ExceptionAddress);
    fprintf(stderr, "[CRASH] last HLE NID 0x%08X (%s)\n",
            g_last_hle_nid, g_last_hle_name ? g_last_hle_name : "");
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        fprintf(stderr, "[CRASH] %s fault address 0x%llX\n",
                er->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)er->ExceptionInformation[1]);
    if (g_active_ctx) fprintf(stderr, "[CRASH] guest ctr=0x%08X lr=0x%08X r3=0x%08X\n",
          (uint32_t)g_active_ctx->ctr, (uint32_t)g_active_ctx->lr, (uint32_t)g_active_ctx->gpr[3]);
    HMODULE mod = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)er->ExceptionAddress, &mod);
    fprintf(stderr, "[CRASH] module=%p rva=0x%llX  (llvm-symbolizer --obj=ydkj_boot.exe 0x%llX)\n",
            (void*)mod, (unsigned long long)((char*)er->ExceptionAddress - (char*)mod),
            (unsigned long long)((char*)er->ExceptionAddress - (char*)mod));
    /* Host call stack (RVAs) so the lifted caller can be symbolized. Every
     * frame, with the module its RVA is in: a fault in a system DLL
     * (ucrtbase's memcpy, a driver) is found from its callers, which are in
     * other modules. */
    void* frames[32];
    USHORT n = RtlCaptureStackBackTrace(0, 32, frames, NULL);
    for (USHORT i = 0; i < n; i++) {
        HMODULE m = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &m);
        char path[MAX_PATH] = "?";
        if (m) GetModuleFileNameA(m, path, sizeof path);
        const char* name = strrchr(path, '\\');
        fprintf(stderr, "[CRASH]   #%-2u rva=0x%llX %s\n", i,
                (unsigned long long)((char*)frames[i] - (char*)m), name ? name + 1 : path);
    }
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

#ifdef _WIN32
/* abort()/exit(3) reporter: the recompiled CRT (or a failed invariant) can call
 * abort() — Windows turns that into exit code 3 with no message. Capture a host
 * backtrace (RVAs) + the last HLE NID so the aborting caller can be symbolized. */
static void ydkj_abort_handler(int)
{
    fprintf(stderr, "\n[ABORT] SIGABRT raised; last HLE NID 0x%08X (%s)\n",
            g_last_hle_nid, g_last_hle_name ? g_last_hle_name : "");
    void* frames[32];
    USHORT n = RtlCaptureStackBackTrace(0, 32, frames, NULL);
    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&ydkj_abort_handler, &self);
    for (USHORT i = 0; i < n; i++) {
        HMODULE m = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &m);
        if (m == self)
            fprintf(stderr, "[ABORT]   #%-2u rva=0x%llX\n", i,
                    (unsigned long long)((char*)frames[i] - (char*)m));
    }
    fflush(stderr);
    _exit(3);
}
#endif

/* Derive the VFS root (the dir containing PS3_GAME) from the EBOOT path
 * <root>/PS3_GAME/USRDIR/EBOOT.elf  -> <root>. $PS3_VFS_ROOT overrides. */
static char s_vfs_root[1024];
static void derive_vfs_root(const char* eboot)
{
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) { ppu_vfs_root = env; return; }
    strncpy(s_vfs_root, eboot, sizeof s_vfs_root - 1);
    for (char* p = s_vfs_root; *p; p++) if (*p == '\\') *p = '/';
    /* strip three trailing components: EBOOT.elf / USRDIR / PS3_GAME */
    for (int i = 0; i < 3; i++) { char* s = strrchr(s_vfs_root, '/'); if (s) *s = 0; }
    if (!s_vfs_root[0]) strcpy(s_vfs_root, ".");
    ppu_vfs_root = s_vfs_root;
}

/* Host-provided symbols the runtime + HLE libs need. */
extern "C" uint8_t* vm_base = nullptr;
extern "C" uint32_t ppu_vm_size;   /* defined in ppu_loader.cpp (OOB guard) */
extern "C" void lv2_init_syscalls(void);   /* runtime/syscalls/lv2_register.c */
extern "C" void np_psnr_setup(const char* username, const char* server);  /* libs/network/np_psnr.c */

/* Guest-callback dispatch + RSX vblank/flip driver.
 *
 * g_ps3_guest_caller (defined NULL by libs/system/cellSysutil.c) is the hook the
 * HLE runtime uses to call back into recompiled code -- cellSysutil events and
 * the GCM vblank/flip handlers. ppu_guest_call (ppu_loader.cpp) does the OPD ->
 * dispatch. On real hardware the RSX fires a vblank interrupt ~60x/s that drives
 * the game's frame loop; with no RSX we synthesize it from a host timer thread
 * calling cellGcmTickVBlank()/TickFlip(), which invoke the registered handlers.
 * Without this the game inits, registers its handlers, and then waits forever
 * for a vblank that never comes. */
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" ps3_guest_caller_fn g_ps3_guest_caller;        /* libs/system/cellSysutil.c */
extern "C" uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t);
extern "C" void cellGcmTickVBlank(void);
extern "C" void cellGcmTickFlip(void);
extern "C" int  cellGcm_take_flip_pending(void);  /* hoisted to file scope: clang-cl rejects block-scope extern "C" */

static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{ ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7); }

/* RSX present backend. D3D12 on Windows (and on vkd3d off it, with
 * PS3RECOMP_RSX_D3D12_VKD3D), Metal on Apple, and the null backend's headless
 * software path anywhere else -- the same selection runtime/host/host_posix.c
 * makes, so the ticker below is backend-agnostic and a POSIX host gets a
 * frame clock instead of no clock at all. A Mac built with the portable
 * renderer goes through its route switch too (rsx_out.c has it there with the
 * Vulkan backend alone). */
#if defined(_WIN32) || defined(PS3RECOMP_RSX_D3D12_VKD3D) || ((defined(__APPLE__) || defined(__ANDROID__)) && defined(PS3RECOMP_RSX_HAL))
#if defined(PS3RECOMP_RSX_HAL)
/* Built with the portable renderer: the route switch picks the new path (its
 * D3D12 the default on Windows) or the legacy renderer at run time
 * (RSX_BACKEND, libs/video/rsx_out.h). */
#include "../../../libs/video/rsx_out.h"
#  define rsx_backend_init    rsx_out_backend_init
#  define rsx_backend_present rsx_out_backend_present
#  define rsx_backend_pump    rsx_out_backend_pump_messages
#  define rsx_backend_idle    rsx_out_overlay_tick
#  define rsx_backend_display_timing rsx_out_display_timing
#else
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
extern "C" void rsx_d3d12_overlay_tick(void);
extern "C" long long rsx_d3d12_display_timing(long long* vblank);
#  define rsx_backend_init    rsx_d3d12_backend_init
#  define rsx_backend_present rsx_d3d12_backend_present
#  define rsx_backend_pump    rsx_d3d12_backend_pump_messages
#  define rsx_backend_idle    rsx_d3d12_overlay_tick
#  define rsx_backend_display_timing rsx_d3d12_display_timing
#endif
#elif defined(__APPLE__)
extern "C" int  rsx_metal_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_metal_backend_present(void);
extern "C" int  rsx_metal_backend_pump_messages(void);
#  define rsx_backend_init    rsx_metal_backend_init
#  define rsx_backend_present rsx_metal_backend_present
#  define rsx_backend_pump    rsx_metal_backend_pump_messages
#  define rsx_backend_idle()  ((void)0)
#  define rsx_backend_display_timing(vb) (*(vb) = 0, 0LL)
#else
extern "C" int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_null_backend_present(void);
extern "C" int  rsx_null_backend_pump_messages(void);
#  define rsx_backend_init    rsx_null_backend_init
#  define rsx_backend_present rsx_null_backend_present
#  define rsx_backend_pump    rsx_null_backend_pump_messages
#  define rsx_backend_idle()  ((void)0)
#  define rsx_backend_display_timing(vb) (*(vb) = 0, 0LL)
#endif
extern "C" void cellGcm_rsx_process_fifo(void);   /* cellGcmSys.c: drain get->put */
extern "C" void cellGcm_fifo_kick_wait(unsigned ms); /* idle wait, woken by a kick */
extern "C" unsigned cellGcm_flip_request_count(void);
extern "C" unsigned cellGcmGetCurrentDisplayBufferId(void);
extern "C" int sys_event_queue_inject(unsigned int, unsigned long long, unsigned long long, unsigned long long, unsigned long long);

/* Live NV4097->D3D12 engine (libs/video/rsx_live_draw.c, from caner /
 * canersaka's Yakuza: Dead Souls port). Opt-in with RSX_LIVE_DRAW=1: the null
 * backend opens the window, the engine binds its swap chain to that HWND and
 * owns presentation, so rsx_d3d12_backend is left out entirely rather than run
 * alongside it. Unset, every path below is exactly what it was. */
extern "C" int   rsx_live_draw_enabled(void);
extern "C" int   rsx_live_draw_init(void* hwnd, uint32_t w, uint32_t h,
                                    const uint8_t* (*guest_ptr)(void*, uint32_t,
                                                                uint32_t, uint32_t),
                                    void* user);
extern "C" void  rsx_live_draw_present(uint32_t buffer_id);
extern "C" uint32_t rsx_live_draw_get_frames(void);
extern "C" uint32_t rsx_live_draw_get_last_draws(void);
extern "C" int   rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" int   rsx_null_backend_pump_messages(void);
extern "C" void* rsx_null_backend_get_hwnd(void);
extern "C" void  rsx_null_backend_suppress_present(int on);
extern "C" uint32_t cellGcmResolveLocated(int local, uint32_t offset);
extern "C" uint32_t cellGcmResolveIO(uint32_t offset);

static int s_rsx_live = 0;   /* live engine selected AND up */
static int s_window_only = 0;   /* PS3_LAUNCH_WINDOW: the present thread alone, no guest */

/* Resolve (location, offset) to host memory for the engine. location 0 is RSX
 * local VRAM, 1 is main/IO memory; the engine promises its callers the whole
 * min_bytes span is readable, so validate the interval, not just its start.
 * The location comes straight from the RSX DMA context selector and is
 * authoritative -- cellGcmResolveOffset()'s heuristic prefers VRAM for any page
 * the guest ever derived from a local EA, which maps a title's MAIN-memory
 * textures into local memory where they read as garbage (caner hit exactly
 * that in the Yakuza port; the geometry came out flat white). */
static const uint8_t* rsx_live_guest_ptr(void* user, uint32_t location,
                                         uint32_t offset, uint32_t min_bytes)
{
    (void)user;
    if (!vm_base) return nullptr;
    uint32_t ea;
    if (location == 0) {
        ea = cellGcmResolveLocated(1, offset);          /* RSX local VRAM */
    } else {
        ea = cellGcmResolveIO(offset);                  /* main, via the IO table */
        if (!ea) ea = cellGcmResolveLocated(0, offset); /* unmapped: old behaviour */
    }
    if (!ea || ea == 0xFFFFFFFFu ||
        (uint64_t)ea + min_bytes > 0x100000000ull) return nullptr;
    return (const uint8_t*)vm_base + ea;
}

/* Present / pump through whichever backend is live. */
static void rsx_present_frame(void)
{
    /* Present the buffer the guest actually flipped to, not buffer 0.
     *
     * rsx_live_draw_present() looks up the surface registered for the display
     * buffer it is given, so hardcoding 0 presented buffer 0's surface for
     * EVERY flip. A double-buffered title flips 0,1,0,1..., so half its frames
     * showed the previous image instead of the one just drawn -- content
     * appearing and vanishing at ~30 Hz, and black wherever buffer 0 had not
     * been drawn yet. The Simpsons Arcade Game flips 0,1 alternately and that
     * is exactly what it looked like.
     *
     * cellGcmGetCurrentDisplayBufferId() is set by cellGcmSetFlipCommand,
     * which the FIFO walker calls on this same thread before setting the
     * pending flag we are responding to, so it is current here. */
    if (s_rsx_live) rsx_live_draw_present(cellGcmGetCurrentDisplayBufferId());
    else            rsx_backend_present();   /* platform backend: D3D12 / Metal / null */
}
static int rsx_pump_messages(void)
{ return s_rsx_live ? rsx_null_backend_pump_messages() : rsx_backend_pump(); }

/* Frames handed to the backend at a guest FLIP boundary -- one per frame the
 * guest actually finished, which is the number a port means by "is anything
 * reaching the screen". The presents the ticker makes before the guest's first
 * flip (so a fresh window is not left white through a long boot) are
 * deliberately not counted: they carry no guest frame. */
static volatile LONG g_frames_presented = 0;
extern "C" unsigned ppu_boot_frames_presented(void) { return (unsigned)g_frames_presented; }
static volatile ULONGLONG s_last_frame_ms = 0;   /* GetTickCount64 at the last one */
static unsigned s_frames_flip = 0;   /* the flip count the last counted frame had (ticker only) */
static void present_guest_frame(void)
{
    rsx_present_frame();
    /* One count a flip. The ticker calls this twice for a flip its own drain
     * reached: at the end of that pass, when the flip count has moved, and
     * at the start of the next, when it takes the flip's pending flag. So a
     * game at a steady 60 fps read 120 frames a second in a problem report. */
    const unsigned fc = cellGcm_flip_request_count();
    if (fc == s_frames_flip) return;
    s_frames_flip = fc;
    /* The ticker increments, a guest thread reads: interlocked rather than a
     * volatile ++, which is neither atomic nor a fence on arm64. */
    InterlockedIncrement(&g_frames_presented);
    s_last_frame_ms = GetTickCount64();
}
/* Milliseconds since the last of those frames, or -1 before the first: for a
 * port's problem report ("no new frame for 12 s"). Any thread. */
extern "C" long long ps3_ms_since_frame(void)
{
    const ULONGLONG t = s_last_frame_ms;
    return t ? (long long)(GetTickCount64() - t) : -1;
}

/* ---- Guest-PC sampling profiler (PS3_GUEST_PROF=1) -----------------------
 * Samples every guest thread's ctx.cia every ~5ms and dumps the top sites
 * every 5s. cia is refreshed at every syscall, and guest spin loops issue a
 * syscall per iteration (yield/usleep), so a thread stuck in a wait loop
 * shows its loop's PC dominating the histogram. This is the tool that
 * answers "where does thread X spend its wall time" without a debugger. */
#include "../../syscalls/sys_ppu_thread.h"
#include "../../syscalls/sys_cond.h"          /* sync history ring (console synchist) */
#include "../../spu/spu_workload.h"          /* SPU history ring (console spuhist) */
#include "../ppu_waits.h"                     /* console waits */
#include "../../../libs/video/rsx_commands.h"   /* g_rsx_waits (ps3_diag_report's FIFO thread) */
extern "C" void (*volatile g_rsx_trace_mark)(const char*, uint32_t, uint32_t);   /* trace marks */
extern "C" void (*volatile g_spu_trace_mark)(const char*, uint32_t, uint32_t);   /* spu_channels.c */
extern "C" volatile long g_rsx_prof_toggle;   /* F11 profile sessions (profile_thread) */
static DWORD WINAPI guest_prof_thread(LPVOID)
{
    struct Site { uint32_t tid, cia; uint32_t hits; };
    static Site sites[256];
    int nsites = 0;
    ULONGLONG t0 = GetTickCount64();
    unsigned total = 0;
    for (;;) {
        Sleep(5);
        for (int i = 0; i < PPU_THREAD_MAX; i++) {
            ppu_thread_info* t = &g_ppu_threads[i];
            if (t->state != 1 /*RUNNING-ish; harmless if enum differs*/ && t->state != 2) continue;
            uint32_t cia = (uint32_t)t->ctx.cia;
            if (!cia) continue;
            uint32_t tid = (uint32_t)(i + 1);
            total++;
            int f = -1;
            for (int k = 0; k < nsites; k++)
                if (sites[k].tid == tid && sites[k].cia == cia) { f = k; break; }
            if (f < 0 && nsites < 256) { f = nsites++; sites[f].tid = tid; sites[f].cia = cia; sites[f].hits = 0; }
            if (f >= 0) sites[f].hits++;
        }
        ULONGLONG now = GetTickCount64();
        if (now - t0 >= 5000) {
            /* top 10 by hits */
            fprintf(stderr, "[gprof] %u samples/5s; top sites:\n", total);
            for (int rank = 0; rank < 10; rank++) {
                int best = -1; uint32_t bh = 0;
                for (int k = 0; k < nsites; k++)
                    if (sites[k].hits > bh) { bh = sites[k].hits; best = k; }
                if (best < 0 || bh == 0) break;
                fprintf(stderr, "[gprof]   tid=%-3u cia=0x%08X  %5.1f%%  (%s)\n",
                        sites[best].tid, sites[best].cia,
                        100.0 * sites[best].hits / (total ? total : 1),
                        g_ppu_threads[sites[best].tid - 1].name);
                sites[best].hits = 0;   /* consume */
            }
            fflush(stderr);
            nsites = 0; total = 0; t0 = now;
        }
    }
}

/* PPU_TRACE_AT=<s>[,<len>]: the debug console's `trace` where there is no console (a phone): <s> seconds after
 * the boot, every guest syscall and HLE call, with the RSX and SPU marks, for <len> seconds (default 4), written
 * to PPU_TRACE_FILE (default trace.txt in the working directory). Diagnostic only. */
static DWORD WINAPI trace_at_thread(LPVOID)
{
    unsigned at = 0, len = 4;
    sscanf(getenv("PPU_TRACE_AT"), "%u,%u", &at, &len);
    const char* path = getenv("PPU_TRACE_FILE");
    if (!path || !*path) path = "trace.txt";
    Sleep(at * 1000u);
    g_rsx_trace_mark = ppu_trace_mark;
    g_spu_trace_mark = ppu_trace_mark;
    const int n = ppu_trace_run(len ? len : 4, path);
    g_rsx_trace_mark = nullptr;
    g_spu_trace_mark = nullptr;
    fprintf(stderr, "[trace] PPU_TRACE_AT: %d records -> %s\n", n, path);
    return 0;
}

extern "C" const char* cellGame_get_title(void);   /* PARAM.SFO TITLE, for the caption */

/* GCM_VBLANK_THREAD (default 1): vblanks come from a thread of their own,
 * which also runs the game's vblank and flip handlers, the way libgcm's
 * interrupt thread does on hardware.
 *
 * The ticks used to be marked by the render loop below, between drains and
 * presents, and the handlers ran at the next HLE call of whichever guest
 * thread made one. Both added delay: a 15 ms render_frame held the tick, and
 * delivery waited for a guest thread to call into the runtime. Demon's Souls
 * flips from HighGraphics after its vblank handler posts a semaphore; the
 * posts came 7-25 ms apart instead of every 16.7, each late one pushed a frame
 * past the game's 36.3 ms limit, and its pacer fell back to 15 fps (the
 * Boletarian Palace render/skip alternation, the Tutorial micro-stutter).
 *
 * The handlers run on a guest stack of their own, with a host-thread identity
 * (ppu_guest_call). The HLE-boundary pump stays as a fallback for a tick this
 * thread could not deliver (another thread was mid-pump). */
extern "C" uint32_t sys_ppu_thread_alloc_host_stack(uint32_t size);
extern "C" void ppu_guest_call_set_stack(uint32_t sp);
extern "C" void ppu_gcm_pump(void);
static int vblank_thread_on(void)
{
    static int on = -1;
    if (on < 0) on = ps3_env_int("GCM_VBLANK_THREAD", 1) ? 1 : 0;
    return on;
}

/* ps3_vblank_set_mhz: change the vblank rate while the title runs
 * (millihertz; 0 goes back to VBLANK_MHZ). A title option can run the clock
 * fast for an unlocked frame rate and slow it again for a scene the game
 * paces by vblanks. The clock picks the new rate up at its next tick. */
#include <atomic>
static std::atomic<int> s_vblank_live_mhz{0};
extern "C" void ps3_vblank_set_mhz(int mhz) { s_vblank_live_mhz.store(mhz, std::memory_order_relaxed); }
static int vblank_rate_mhz(void)
{
    const int live = s_vblank_live_mhz.load(std::memory_order_relaxed);
    if (live > 1000) return live;
    static const int env = ps3_env_int("VBLANK_MHZ", 59940);
    return env > 1000 ? env : 59940;
}

/* ps3_vblank_lock_display(n): from the next tick, a vblank every n of the
 * display's refreshes, on its vblanks (n from 1 to 8; 0 goes back to the
 * rate above). The clock's timer drifts against the display: a title with a
 * frame every n refreshes then has one shown for n + 1 refreshes and the
 * next for n - 1 each time its frames cross a refresh, and a timer that
 * wakes a little early or late near one does it for a run of frames. On the
 * display's own vblanks every frame keeps the same place in its refresh.
 * While the backend cannot say when the display's vblanks are, the clock
 * keeps the display's period and its own phase; while it cannot say the
 * period either, the rate above (a title sets it to the display's rate over n
 * too). Thread-safe; GCM_VBLANK_THREAD=0 (the ticker's ticks) ignores it. */
static std::atomic<int> s_vblank_lock{0};
extern "C" void ps3_vblank_lock_display(int n)
{
    s_vblank_lock.store(n < 0 ? 0 : n > 8 ? 8 : n, std::memory_order_relaxed);
}

static DWORD WINAPI vblank_clock(LPVOID)
{
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "vblank clock");   /* the report's CPU table */
#elif defined(__APPLE__)
    pthread_setname_np("vblank clock");   /* (Darwin names only the calling thread) */
#endif
    if (uint32_t sp = sys_ppu_thread_alloc_host_stack(0x10000u)) ppu_guest_call_set_stack(sp);
    else fprintf(stderr, "[vblank] no guest stack for the clock thread; sharing the callback stack%c", 10);
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+); a plain timer
     * rounds to the scheduler tick. */
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002u, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(NULL, TRUE, NULL);
#endif
    LARGE_INTEGER qpf, qpc;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc);
    int vblank_mhz = vblank_rate_mhz();
    long long tick_qpc = qpf.QuadPart * 1000 / vblank_mhz;
    long long next_tick = qpc.QuadPart + tick_qpc;
    int lock = 0;              /* ps3_vblank_lock_display's n as applied */
    long long lock_said = 0;   /* the display period last logged */
    fprintf(stderr, "[vblank] clock thread at %.3f Hz%c", vblank_mhz / 1000.0, 10);
    for (;;) {
        QueryPerformanceCounter(&qpc);
        const int m = vblank_rate_mhz();
        const int n = s_vblank_lock.load(std::memory_order_relaxed);
        long long vb = 0;
        const long long period = n ? rsx_backend_display_timing(&vb) : 0;
        const long long want = period ? period * n : qpf.QuadPart * 1000 / m;
        if (want != tick_qpc || m != vblank_mhz || n != lock) {
            /* The next tick is one new period after the last one. */
            next_tick += want - tick_qpc;
            tick_qpc = want;
            if (n != lock || (period && (period > lock_said ? period - lock_said : lock_said - period) * 200 > period)) {
                if (period) fprintf(stderr, "[vblank] clock on the display's vblanks: every %d of %.3f Hz%c", n,
                                    (double)qpf.QuadPart / (double)period, 10);
                else fprintf(stderr, "[vblank] clock now at %.3f Hz%s%c", m / 1000.0,
                             n ? " (the display's timing is not known yet)" : "", 10);
                lock_said = period;
            } else if (!period && m != vblank_mhz) {
                fprintf(stderr, "[vblank] clock now at %.3f Hz%c", m / 1000.0, 10);
            }
            vblank_mhz = m;
            lock = n;
        }
        if (period && vb) {
            /* On the display's grid: the nearest of its vblanks to the tick due. */
            const long long d = next_tick - vb + period / 2;
            next_tick = vb + (d >= 0 ? d / period : -((-d + period - 1) / period)) * period;
        }
        long long wait_qpc = next_tick - qpc.QuadPart;
        if (wait_qpc > 0) {
            const long long us = wait_qpc * 1000000 / qpf.QuadPart;
#ifdef _WIN32
            if (timer) {
                LARGE_INTEGER due; due.QuadPart = -(us * 10);
                SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
                WaitForSingleObject(timer, INFINITE);
            } else Sleep((DWORD)(us / 1000));
#else
            usleep((useconds_t)us);
#endif
            continue;   /* re-check: a timer can wake a little early */
        }
        /* Far behind (the machine stalled): resync rather than burst. */
        if (-wait_qpc > tick_qpc * 8) next_tick = qpc.QuadPart;
        next_tick += tick_qpc;
        cellGcmTickVBlank();
        cellGcmTickFlip();
        ppu_gcm_pump();
    }
    return 0;
}

/* The ticker's waits for the title's next commands (cellGcm_fifo_kick_wait),
 * in performance-counter ticks since the start: ps3_diag_report's "waiting
 * for the game's commands". Only the ticker writes it. */
static volatile long long s_kick_wait_qpc = 0;

static DWORD WINAPI vblank_ticker(LPVOID)
{
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "RSX");   /* the report's CPU table */
#elif defined(__APPLE__)
    pthread_setname_np("RSX");
#endif
    /* RSX_FAST_CPUS: on a CPU with big and little cores (a phone), this thread, which walks the FIFO and
     * renders, kept off the little ones (plat_thread_fast_cpus). Threads it starts go back to every CPU
     * (plat_fast_keep). 0 = the system places it. */
    {
        const int fast = ps3_env_int("RSX_FAST_CPUS", 0);
        const int n = fast > 0 ? plat_thread_fast_cpus() : 0;
        if (n) fprintf(stderr, "[RSX] the RSX thread kept on the %d fastest CPUs (RSX_FAST_CPUS=%d)\n", n, fast);
    }
    /* Window caption: $PS3_TITLE wins, else the TITLE field PARAM.SFO already
     * gave cellGame, else a neutral name. It used to fall back to a specific
     * other title, so every port announced itself as that game. */
    const char* _title = getenv("PS3_TITLE");
    if (!_title || !*_title) {
        const char* sfo = cellGame_get_title();
        if (sfo && *sfo && strcmp(sfo, "Unknown Title") != 0) _title = sfo;
    }
    if (!_title || !*_title) _title = "ps3recomp";
    /* The live engine's RT-as-backbuffer rescue only treats a surface as the
     * backbuffer when its clip EQUALS the backend size, so a title that renders
     * into something other than 1280x720 must say so: RSX_W / RSX_H. */
    uint32_t rsx_w = 1280, rsx_h = 720;
    if (const char* e = getenv("RSX_W")) rsx_w = (uint32_t)strtoul(e, 0, 0);
    if (const char* e = getenv("RSX_H")) rsx_h = (uint32_t)strtoul(e, 0, 0);
    int rsx_ok;
    if (rsx_live_draw_enabled()) {
        rsx_ok = (rsx_null_backend_init(rsx_w, rsx_h, _title) == 0);
        if (rsx_ok && rsx_live_draw_init(rsx_null_backend_get_hwnd(), rsx_w, rsx_h,
                                         rsx_live_guest_ptr, nullptr) == 0) {
            s_rsx_live = 1;
            rsx_null_backend_suppress_present(1);
            fprintf(stderr, "[rsx] live-draw engine up (D3D12); GDI present suppressed\n");
        } else {
            fprintf(stderr, "[rsx] live-draw init FAILED -- falling back to the D3D12 backend\n");
            rsx_ok = (rsx_backend_init(rsx_w, rsx_h, _title) == 0);
        }
    } else {
        rsx_ok = (rsx_backend_init(rsx_w, rsx_h, _title) == 0);
    }
    fprintf(stderr, "[rsx] backend init %s\n", rsx_ok ? "OK -- window open" : "FAILED");
#if defined(__ANDROID__)
    /* The app's progress screen waits for the renderer's hold, which a renderer that did not start never sets: it
     * says the game could not start, and why, instead (plat.h). */
    if (!rsx_ok) plat_android_hold_set(3, 0, 0);
#endif
    /* RSX_CORE: this thread, which runs the FIFO and draws, alone on one CPU
     * of a core, and the rest of the process off that core, its second
     * hardware thread included (plat_core_reserve). 1: on; auto: only with
     * SMT and at least 6 cores; 0 or unset: where the system puts it. Linux
     * only for now. On a Steam Deck this thread holds the frame, and it ran
     * 4-8% faster so (RSX_CORE=1 there: auto leaves 4 cores alone, as a
     * 4-core laptop's sound fell behind with only 3 for the rest).
     * It starts at the guest's first flip, not here: until then this thread
     * starts the pipeline builders the title's startup work feeds, and a
     * thread starts on its starter's CPUs, so they would all have shared its
     * one CPU. Threads it starts later are moved off the core every 256
     * passes of this loop (plat_core_keep). */
    int core_mode = 0, core_on = 0;
    unsigned core_pass = 0;
    const char* const core_env = getenv("RSX_CORE");
    if (core_env) core_mode = !strcmp(core_env, "auto") ? 2 : atoi(core_env) > 0 ? 1 : 0;
    unsigned last_flip = 0;
    /* The game's frame pacing (vblank/flip handlers -> display frame counter) must
     * advance at ~60Hz regardless of how long present() blocks. On a hidden/occluded
     * window DXGI Present throttles hard, which previously stalled these ticks and
     * paced the game's main loop to ~0.5fps. Drive the ticks off REAL elapsed time
     * and catch up in a bounded burst so present latency never slows the game. */
    /* Vblanks on the performance counter at the PS3's 59.94 Hz. They were
     * GetTickCount64 + 16 ms: 62.5 Hz, so a title flipping every other
     * vblank ran at 31.25/s and a 29.97 fps movie showed a frame twice
     * about once a second; and GetTickCount64 moves in ~15.6 ms steps, so
     * ticks came in uneven bursts. VBLANK_MHZ (millihertz, default 59940)
     * sets the rate; 60000 is NTSC-exact 60 Hz. */
    LARGE_INTEGER qpf, qpc;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&qpc);
    long long tick_qpc = qpf.QuadPart * 1000 / vblank_rate_mhz();
    long long next_tick = qpc.QuadPart;
    for (;;) {
        /* The window alone: every pass presents (no flip ever comes), paced by
         * Present under vsync. Without vsync (or with presents off) a pass is
         * only the 1 ms wait below, so a pass that took under 2 ms sleeps 4 more:
         * the overlay at most ~200 frames a second, not a core spent drawing it. */
        if (s_window_only) {
            static LARGE_INTEGER s_pass;
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            if (s_pass.QuadPart && (t.QuadPart - s_pass.QuadPart) * 1000 < qpf.QuadPart * 2) {
                Sleep(4);
                QueryPerformanceCounter(&t);
            }
            s_pass = t;
        }
        tick_qpc = qpf.QuadPart * 1000 / vblank_rate_mhz();   /* ps3_vblank_set_mhz */
        /* Was Sleep(4). The FIFO kick event existed, was signalled on a dry
         * fence queue, and had no waiter -- so a guest starved for `get` or a
         * fence still paid the whole tick. Waiting on it drains on demand
         * when something kicks. FIFO_KICK_MS (live) is the ceiling when
         * nothing does: a title that writes `put` directly never kicks, and
         * each wait is latency on its frame's critical path (the real RSX
         * fetches continuously). 4 -> 1 took Demon's Souls from ~13.7 to
         * ~15.8 presents/s for ~15% of a core on this thread. */
        { static int kms = -1;
          PS3_KNOB(kms, ps3_env_int("FIFO_KICK_MS", 1));
          LARGE_INTEGER k0, k1;
          QueryPerformanceCounter(&k0);
          cellGcm_fifo_kick_wait(kms >= 1 ? (unsigned)kms : 1u);
          QueryPerformanceCounter(&k1);
          s_kick_wait_qpc = s_kick_wait_qpc + (k1.QuadPart - k0.QuadPart); }
        ULONGLONG now = GetTickCount64();
        QueryPerformanceCounter(&qpc);
        int fired = 0;
        while (!vblank_thread_on() && qpc.QuadPart - next_tick >= 0 && fired < 240) {
            cellGcmTickVBlank();
            cellGcmTickFlip();
            /* Present a pending flip BEFORE draining further: the flip fires
             * at a get==put frame boundary (guest thread), so the batch held
             * right now is exactly the completed frame. Presenting on a raw
             * flip-count change after the drain raced the guest's next-frame
             * writes and showed empty or mixed batches. */
            {
                if (rsx_ok && cellGcm_take_flip_pending()) {
                    present_guest_frame();
                    last_flip = cellGcm_flip_request_count();
                }
            }
            /* Drain the game's GCM FIFO every tick -- this writes the RSX sync-fence
             * labels (e.g. @0x03000410) that the game's per-frame logic blocks on.
             * Doing it here (not after present) keeps those fences advancing at 60Hz
             * even when present() throttles on a hidden/occluded window. */
            if (rsx_ok) cellGcm_rsx_process_fifo();
            next_tick += tick_qpc;
            fired++;
        }
        if (fired >= 240) next_tick = qpc.QuadPart;   /* fell too far behind -> resync */
        /* Drain at the outer ~4ms cadence too (not just the 16ms tick):
         * titles fence EVERY render pass on an RSX label the drain writes;
         * at 16ms per fence wave's six passes paced the guest to ~7 fps.
         * The real RSX writes those fences in microseconds. */
        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();
        }
        /* YDKJ_INJECT_Q3: the main thread polls q3 (load/state-complete) each frame but
         * it's never posted (producer signals a condvar, never enqueues). Inject a q3
         * event periodically to test whether delivering the completion advances the
         * game's state machine to instantiate + display the (force-parsed) menu movie. */
        if (getenv("YDKJ_INJECT_Q3")) {
            static int s_q3=0; const char* qe=getenv("YDKJ_INJECT_Q3"); uint32_t qid=(uint32_t)strtoul(qe,0,0); if(qid==0||qid==1) qid=3;
            if(++s_q3 % 8 == 0){ int r=sys_event_queue_inject(qid, 0x1234, 0, 0, 0);
              static int _n=0; if(_n<12 && ++_n) fprintf(stderr,"[INJQ3] injected q%u event rc=%d\n",qid,r); } }
        if (rsx_ok) {
            /* The player closed the window: that is quitting the game. Only
             * stopping the presents left the title running headless, a
             * process with no window that never ended. Terminate rather than
             * ExitProcess: guest threads are still running and may hold CRT
             * locks the DLL-detach path would wait on. */
            if (rsx_pump_messages() != 0) {
                printf("[boot] window closed -- exiting%c", 10);
                /* A router forward the game asked for (net_upnp, a hosted game's port):
                 * removed now, as TerminateProcess runs no atexit handlers. A router that
                 * doesn't answer within 1.5 s keeps it until its lease ends. Nothing to do
                 * without one. A room a hosted game registered with the endpoint (seamless
                 * co-op without a port forward) is unregistered first: two datagrams, at once,
                 * so its room code finds nothing (otherwise the endpoint forgets it in 60 s). */
                psnr_host_unregister_all();
                net_upnp_unmap_bounded(1500);
                fflush(stdout); fflush(stderr);
                TerminateProcess(GetCurrentProcess(), 0);
            }
            if (getenv("YDKJ_PACETRACE")) {
                static ULONGLONG s_win=0; static int s_pf=0, s_pres=0; static ULONGLONG s_presms=0;
                s_pf += fired; s_pres++;
                ULONGLONG t0=GetTickCount64(); rsx_present_frame(); ULONGLONG t1=GetTickCount64();
                s_presms += (t1-t0);
                if (s_win==0) s_win=now;
                if (now - s_win >= 1000) {
                    fprintf(stderr,"[PACE] process_fifo=%d/s  present=%d/s  present_total=%llums/s (avg %llums)\n",
                            s_pf, s_pres, s_presms, s_pres? s_presms/s_pres:0);
                    s_pf=0; s_pres=0; s_presms=0; s_win=now;
                }
            } else {
                /* Present only on a guest flip (frame boundary). A fixed-clock
                 * present can catch the drain mid-frame -- notably while the
                 * guest is blocked in the FIFO-wrap recycle callback -- and
                 * flash a partial frame (clear + a few draws). Before the
                 * first flip present freely so the window isn't stuck white
                 * during boot. */
                unsigned fc = cellGcm_flip_request_count();
                if (fc != last_flip || fc == 0) {
                    if (fc) present_guest_frame(); else rsx_present_frame();
                    last_flip = fc;
                } else if (fc == 0) {
                    rsx_backend_present();
                }
            }
            /* Between the game's frames: an overlay that asked to move at
             * the display's rate shows the last frame again (a menu over a
             * 30 fps game, or through a hitch). */
            if (!s_rsx_live) rsx_backend_idle();
        }
        /* (PPU_FAST_CPUS: the threads the main thread starts get every CPU
         * again; a quick check unless the thread count changed) */
        static unsigned fast_pass;
        if (!(++fast_pass & 15u)) plat_fast_keep();
        if (core_on) {
            if (!(++core_pass & 255u)) plat_core_keep();
        } else if (core_mode && cellGcm_flip_request_count()) {
            const int cpu = plat_core_reserve(core_mode);
            core_on = cpu >= 0;
            core_mode = 0;
            if (core_on) fprintf(stderr, "[rsx] RSX_CORE=%s: this thread on CPU %d, the rest off its core%c", core_env, cpu, 10);
            else fprintf(stderr, "[rsx] RSX_CORE=%s: not used here (Linux with SMT and 6 cores for auto)%c", core_env, 10);
        }
    }
    return 0;
}

extern "C" uint32_t    g_last_hle_nid;
extern "C" const char* g_last_hle_name;
extern "C" const char* g_hle_inflight[];   /* ppu_hle.cpp; 64 entries */
extern "C" volatile unsigned long long g_spu_image_runs[64];  /* spu_workload.c */
extern "C" ppu_context* volatile g_ppu_main_ctx;            /* ppu_loader.cpp: main thread ctx */

/* What the debug console and ps3_diag_report (the runtime's part of a problem
 * report) print, on every platform: the console and most of its commands are
 * Windows-only (below); the report is not. Off Windows, dbg_printf only
 * writes the report. */
#ifndef _WIN32
extern "C" { extern char** environ; }
static FILE* s_dbg_redirect = NULL;   /* set: dbg_printf writes only here */
static void dbg_printf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(s_dbg_redirect ? s_dbg_redirect : stderr, fmt, ap);
    va_end(ap);
}
#endif

/* A NAME=value of the environment that is one of the runtime's knobs (its own
 * namespaces, not the whole shell environment), and under `prefix` if one is
 * given: the console's `knobs` and the report's last part. */
static int dbg_knob_shown(const char* kv, const char* prefix)
{
    const char* eq = strchr(kv, '=');
    if (!eq || eq == kv) return 0;
    static const char* known[] = {
        "PS3_", "SPU_", "SPURS_", "GCM_", "RSX_", "LD_", "YZ_", "YDKJ_",
        "LBP_", "FLOW_", "RD_", "TEX_", "FP_", "VP_", "PPU_", "PS1_",
        "CELLMARK_", "RTT_", "PAD_", "FS_", "WATCHDOG_", "SYNC_", NULL };
    int match = 0;
    for (int k = 0; known[k]; k++)
        if (strncmp(kv, known[k], strlen(known[k])) == 0) { match = 1; break; }
    if (!match) return 0;
    return !(prefix && *prefix && strncmp(kv, prefix, strlen(prefix)) != 0);
}

/* Windows-only from here to the end of hang_watchdog. Snapshotting every
 * OTHER thread and reading its instruction pointer needs tlhelp32 plus
 * SuspendThread/GetThreadContext; POSIX has no equivalent that does not
 * amount to writing a debugger. The vblank ticker above, which is what the
 * frame loop actually depends on, is deliberately outside this. */
extern "C" void (*g_ds_register_shadow_hook)(unsigned long long);
extern "C" void ps3_exit_now(const char* tag);   /* ppu_hle.cpp */
#ifdef _WIN32
#include <tlhelp32.h>
/* When the boot wedges, snapshot every other thread's instruction pointer as a
 * module RVA (symbolize with llvm-symbolizer) so a guest spin/wait is pinned to
 * an exact lifted function -- the HLE breadcrumb only covers HLE calls. */
/* Snapshot every other thread's RIP. For threads in the boot module (lifted
 * guest code) print the RVA (symbolizable) + a couple of stack-return RVAs;
 * for threads parked in a DLL (OS waits / FMOD) print the module name so they
 * are not mistaken for guest spins. Called twice so the caller can diff which
 * guest thread is genuinely parked (same RIP) vs. still progressing. */
/* Defined with the debug console below; writes to stderr and, when the
 * console is servicing a command, also to its response file. */
static void dbg_printf(const char* fmt, ...);
extern "C" void ds_print_all_shadows(void (*)(const char*, ...), unsigned) __attribute__((weak));
extern "C" void ppu_guard_page_rearm(uint32_t guest_ea, int noaccess);   /* ppu_loader.cpp */
/* While dump_threads holds a thread suspended, dbg_printf formats into this
 * buffer instead of a stream: the suspended thread may own stderr's CRT lock,
 * and writing then deadlocks the watchdog -- and with it every thread that
 * logs. GH3 froze solid (0% CPU, log silent mid-boot) exactly that way. */
static __declspec(thread) char   s_dbg_capbuf[16384];
static __declspec(thread) char*  s_dbg_cap = NULL;
static __declspec(thread) size_t s_dbg_capn = 0;

extern "C" const char* g_hle_inflight[];   /* ppu_hle.cpp; 64 entries */
extern "C" void ppu_report_guest_lrs(void); /* ppu_loader.cpp */

static void dump_threads(const char* label, HMODULE self, int guest_lrs)
{
    dbg_printf( "[WATCHDOG] %s; last HLE call = 0x%08X (%s)\n",
            label, g_last_hle_nid, g_last_hle_name ? g_last_hle_name : "");

    /* Which HLE each guest thread is INSIDE right now.
     *
     * ppu_hle.cpp has maintained this array for a while and nothing ever read
     * it. It is the only way to see a thread parked in an HLE wait:
     * sys_lwmutex_lock and sys_lwcond_wait are sysPrxForUser handlers, not lv2
     * syscalls, so PS3_SCBLOCK_PROF cannot see them block, the usleep
     * histogram cannot see them (they do not usleep), and the sampler just
     * reports ntdll. A thread stuck and invisible to all three is exactly the
     * case this answers. */
    { int any = 0;
      for (unsigned t = 0; t < 64u; t++) {
          const char* n = g_hle_inflight[t];
          if (!n) continue;
          if (!any) { dbg_printf("[WATCHDOG] guest threads inside an HLE:\n"); any = 1; }
          dbg_printf("[WATCHDOG]   guest-tid %-3u in %s\n", t, n);
      }
      if (!any) dbg_printf("[WATCHDOG] no guest thread is inside an HLE\n"); }
    if (guest_lrs) {   /* (stderr only: ps3_diag_report prints its own table) */
        dbg_printf("[WATCHDOG] guest threads, by guest lr:\n");
        ppu_report_guest_lrs();
    }
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
            HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME,
                                   FALSE, te.th32ThreadID);
            if (!th) continue;
            s_dbg_capn = 0; s_dbg_capbuf[0] = 0; s_dbg_cap = s_dbg_capbuf;
            SuspendThread(th);
            CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(th, &ctx)) {
                HMODULE m = NULL;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)ctx.Rip, &m);
                if (m == self) {
                    dbg_printf( "[WATCHDOG]   tid %5lu BOOT rip rva=0x%llX\n",
                            (unsigned long)te.th32ThreadID,
                            (unsigned long long)((char*)ctx.Rip - (char*)self));
                } else {
                    char path[MAX_PATH] = "?";
                    if (m) GetModuleFileNameA(m, path, sizeof path);
                    const char* base = strrchr(path, '\\');
                    dbg_printf( "[WATCHDOG]   tid %5lu in %s\n",
                            (unsigned long)te.th32ThreadID, base ? base + 1 : path);
                }
                /* Scan the suspended thread's stack for boot-module return
                 * addresses to reconstruct the lifted call chain — done for ALL
                 * threads (even when RIP is parked in ntdll inside a CriticalSection
                 * call), since that's exactly where the busy-spin's lwmutex churn
                 * lands the main thread. Map RVAs -> func_ names via flow.map.
                 * (some false positives expected — these are stack-scan hits.) */
                {
                    uint64_t* sp = (uint64_t*)ctx.Rsp;
                    /* Bound the scan to the committed stack region so we never read
                     * past the guard page. If the query fails or the region is not
                     * committed+readable (thread mid-create, guard page, garbage
                     * Rsp), skip the scan entirely -- a diagnostic AV here gets
                     * caught by the crash filter and kills the whole run. */
                    MEMORY_BASIC_INFORMATION mbi;
                    uint64_t region_end = (uint64_t)sp;
                    if (VirtualQuery((LPCVOID)sp, &mbi, sizeof mbi) &&
                        mbi.State == MEM_COMMIT &&
                        !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                        (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE |
                                        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
                        region_end = (uint64_t)mbi.BaseAddress + mbi.RegionSize;
                    int maxk = (int)((region_end - (uint64_t)sp) / 8);
                    if (maxk > 0x200000 / 8) maxk = 0x200000 / 8;   /* lifted SPU frames are big */
                    int found = 0;
                    for (int k = 0; k < maxk && found < 40; k++) {
                        uint64_t v = sp[k];
                        if (v < (uint64_t)self) continue;
                        HMODULE mm = NULL;
                        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           (LPCSTR)v, &mm);
                        if (mm == self) {
                            /* Resolve to the guest function containing this return
                             * address: the function_table entry with the largest host
                             * pointer <= it. A raw RVA needs symbols a release build
                             * does not have, and "ret rva=0x519F66" says nothing about
                             * where a hung title actually is. Same mapping the
                             * unresolved-call dump uses. */
                            uint32_t bestGuest = 0;
                            uintptr_t bestHost = 0, nextHost = 0, maxHost = 0;
                            for (uint64_t q = 0; q < function_table_count; q++) {
                                uintptr_t h = (uintptr_t)function_table[q].func;
                                if (h > maxHost) maxHost = h;
                                if (h <= (uintptr_t)v && h > bestHost) {
                                    bestHost = h; bestGuest = function_table[q].addr;
                                }
                            }
                            for (uint64_t q = 0; q < function_table_count; q++) {
                                uintptr_t h = (uintptr_t)function_table[q].func;
                                if (h > bestHost && (nextHost == 0 || h < nextHost)) nextHost = h;
                            }
                            /* The highest-addressed lifted function has no next, so its
                             * extent is unknown -- and EVERY runtime/CRT address above it
                             * was attributed to it. Refuse to guess there. A confident
                             * wrong frame is worse than no frame. */
                            if (bestHost == maxHost ||
                                (uintptr_t)v - bestHost > 0x4000u) bestGuest = 0;
                            dbg_printf( bestGuest
                                    ? "[WATCHDOG]       tid %5lu ret rva=0x%llX  func_%08X+0x%llX\n"
                                    : "[WATCHDOG]       tid %5lu ret rva=0x%llX\n",
                                    (unsigned long)te.th32ThreadID,
                                    (unsigned long long)(v - (uint64_t)self),
                                    bestGuest, (unsigned long long)((uintptr_t)v - bestHost));
                            found++;
                        }
                    }
                }
            }
            ResumeThread(th);
            s_dbg_cap = NULL;
            if (s_dbg_capn) dbg_printf("%s", s_dbg_capbuf);
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
    fflush(stderr);
}

/* ── Debug console ───────────────────────────────────────────────────────────
 * PS3_DEBUG=<path> opens a file-based command channel, so a title that is
 * already running can be asked what it is doing without a rebuild.
 *
 * Write one command into <path>; the console executes it, appends the answer
 * to <path>.out, and truncates <path> ready for the next one.
 *
 *     echo threads    > dbg.txt     # symbolised stack of every guest thread
 *     echo "mem 10200 64" > dbg.txt # hexdump of guest memory
 *     echo stat       > dbg.txt     # flips, HLE breadcrumb, uptime
 *
 * A file and not a socket on purpose: no listening port inside a game
 * process, nothing for a firewall to prompt about, and it drives from a shell
 * script exactly the way PAD_FILE already does.
 *
 * Read-only by design apart from poke32. Changing a diagnostic knob while the
 * title runs is NOT possible here: the large majority are read once at first
 * use and cached in a function-local static (see docs/DIAGNOSTICS.md), so they
 * are launch-time settings. `knobs` reports which ones this run was started
 * with, which is the useful half of that.
 */
static FILE* s_dbg_out = NULL;
static FILE* s_dbg_redirect = NULL;   /* set: dbg_printf writes only here */

static void dbg_printf(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (s_dbg_cap) {             /* a thread is suspended: format only, no stream lock */
        int n = vsnprintf(s_dbg_cap + s_dbg_capn, sizeof s_dbg_capbuf - s_dbg_capn, fmt, ap);
        if (n > 0) s_dbg_capn += (size_t)n;
        if (s_dbg_capn >= sizeof s_dbg_capbuf) s_dbg_capn = sizeof s_dbg_capbuf - 1;
        va_end(ap);
        return;
    }
    if (s_dbg_redirect) { vfprintf(s_dbg_redirect, fmt, ap); va_end(ap); return; }
    if (s_dbg_out) { va_list c; va_copy(c, ap); vfprintf(s_dbg_out, fmt, c); va_end(c); }
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void dbg_mem(uint32_t ea, uint32_t len)
{
    if (!vm_base) { dbg_printf("  vm_base not live yet%c", 10); return; }
    if (len == 0 || len > 4096) len = 64;
    for (uint32_t off = 0; off < len; off += 16) {
        char asc[17];
        dbg_printf("  0x%08X ", ea + off);
        for (uint32_t i = 0; i < 16; i++) {
            if (off + i < len) {
                uint8_t b = vm_base[(size_t)(ea + off + i)];
                dbg_printf("%02X ", b);
                asc[i] = (b >= 32 && b < 127) ? (char)b : '.';
            } else { dbg_printf("   "); asc[i] = ' '; }
        }
        asc[16] = 0;
        dbg_printf(" |%s|%c", asc, 10);
    }
}

/* find <start> <len> <hex bytes>: every place a byte pattern sits in guest
 * memory (capped at 32), e.g. the source of a value the title copies into a
 * GPU buffer. Only committed host pages are read, so a sparse range is safe. */
static void dbg_find(uint32_t ea, uint32_t len, const char* hex)
{
    if (!vm_base) { dbg_printf("  vm_base not live yet%c", 10); return; }
    uint8_t pat[64]; size_t pn = 0;
    for (const char* h = hex; h[0] && h[1] && pn < sizeof pat; h += 2) {
        unsigned v; if (sscanf(h, "%2x", &v) != 1) break; pat[pn++] = (uint8_t)v;
    }
    if (!pn) { dbg_printf("  usage: find <start> <len> <hexbytes>%c", 10); return; }
    int hits = 0;
    uint64_t end = (uint64_t)ea + len;
    for (uint64_t at = ea; at < end && hits < 32; ) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(vm_base + at, &mi, sizeof mi)) break;
        uint64_t rend = (uint64_t)((uint8_t*)mi.BaseAddress + mi.RegionSize - vm_base);
        if (rend > end) rend = end;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            for (uint64_t i = at; i + pn <= rend && hits < 32; i += 4)
                if (!memcmp(vm_base + i, pat, pn)) {
                    dbg_printf("  hit 0x%08X%c", (uint32_t)i, 10); hits++;
                }
        }
        at = rend;
    }
    dbg_printf("  %d hit(s)%c", hits, 10);
}

static void dbg_knobs(const char* prefix)
{
    /* Which diagnostics this run was actually started with. */
    LPCH env = GetEnvironmentStringsA();
    if (!env) return;
    int n = 0;
    for (LPCH p = env; *p; p += strlen(p) + 1) {
        if (!dbg_knob_shown(p, prefix)) continue;
        dbg_printf("  %s%c", p, 10);
        n++;
    }
    FreeEnvironmentStringsA(env);
    dbg_printf("  (%d set; docs/DIAGNOSTICS.md lists all of them)%c", n, 10);
}

/* "prof <host-tid> [sec]": sample ONE thread at ~1 kHz and unwind it through
 * .pdata (exact, unlike dump_threads' stack scan), then print the hottest
 * functions exclusive (leaf) and inclusive (anywhere on the stack), keyed by
 * function start. exe entries print as rva=; resolve against the link map.
 * Only lock-free work happens while the thread is suspended.
 * "profrip" adds a fourth table, the leaf by instruction address, for a hot
 * function too big to read whole (a lifted SPU region is thousands of lines):
 * disassemble the exe at those rvas to see which guest instructions they are.
 * ponytail: fixed 4096-slot tables; a thread touching more functions drops the rest. */
#define PROF_SLOTS 4096
static uint64_t s_prof_key[4][PROF_SLOTS];
static uint32_t s_prof_ct[4][PROF_SLOTS];
static void prof_hit(int tab, uint64_t key)
{
    for (uint32_t i = (uint32_t)((key >> 4) * 2654435761u) % PROF_SLOTS, n = 0; n < PROF_SLOTS;
         n++, i = (i + 1) % PROF_SLOTS) {
        if (s_prof_key[tab][i] == key) { s_prof_ct[tab][i]++; return; }
        if (!s_prof_key[tab][i]) { s_prof_key[tab][i] = key; s_prof_ct[tab][i] = 1; return; }
    }
}
/* Name exe RVAs from the link map beside the exe (des_boot.map): the nearest
 * symbol at or below each. One pass over the map, only when asked. */
static void map_names(const uint64_t* rva, int n, char (*name)[48])
{
    uint64_t best[64] = {0};
    for (int i = 0; i < n; i++) snprintf(name[i], 48, "rva=0x%llX", (unsigned long long)rva[i]);
    char path[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, path, sizeof path);
    if (!len || len < 4 || len >= sizeof path) return;
    memcpy(path + len - 4, ".map", 5);
    FILE* f = fopen(path, "r");
    if (!f) return;
    char ln[512], sym[256];
    unsigned long long va, base = 0x140000000ull;
    while (fgets(ln, sizeof ln, f)) {
        if (strstr(ln, "Preferred load address is")) { sscanf(strstr(ln, "is") + 2, "%llx", &base); continue; }
        if (sscanf(ln, " %*x:%*x %255s %llx", sym, &va) != 2 || va < base) continue;
        const uint64_t r = va - base;
        for (int i = 0; i < n && i < 64; i++)
            if (r <= rva[i] && r >= best[i]) {
                best[i] = r;
                if (rva[i] - r < 0x100000)
                    snprintf(name[i], 48, "%.40s%s", sym, rva[i] == r ? "" : "+");
            }
    }
    fclose(f);
}

/* cpu [sec]: CPU per host thread over the last sec seconds (default 5), with
 * the guest thread name (or the host thread's start function), split by where
 * the time went:
 *   app  the exe: lifted guest code and the runtime
 *   os   ntdll/kernel32/KernelBase: yields, spin-waits and syscalls -- time a
 *        waiting thread burns instead of blocking shows up here
 *   dll  everything else (graphics driver, D3D12, audio)
 * and the exe function with the most time ("hot"; for an os/dll sample, the
 * exe function that called out, so a spin-wait names its caller). Each thread
 * is sampled every ~5 ms and the cycles it ran since the last sample are
 * credited to where it is now, so a blocked thread costs nothing.
 * ponytail: at most 256 threads; 16 hot functions per thread. */
static void dbg_cpu(unsigned sec)
{
    enum { MAXT = 256, HOT = 16 };
    struct T {
        DWORD tid; HANDLE h; ULONG64 cyc, cat[3]; FILETIME k0, u0; double ms;
        uint64_t hk[HOT]; ULONG64 hc[HOT]; uint64_t start;
    };
    static T t[MAXT];
    int nt = 0;
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    const uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
    typedef LONG (WINAPI *NtQIT)(HANDLE, int, PVOID, ULONG, PULONG);
    NtQIT qit = (NtQIT)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || nt >= MAXT) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                  FALSE, te.th32ThreadID);
            if (!h) continue;
            T* x = &t[nt++]; memset(x, 0, sizeof *x);
            x->tid = te.th32ThreadID; x->h = h;
            QueryThreadCycleTime(h, &x->cyc);
            FILETIME c0, e0; GetThreadTimes(h, &c0, &e0, &x->k0, &x->u0);
            PVOID sa = NULL;
            if (qit) qit(h, 9 /* ThreadQuerySetWin32StartAddress */, &sa, sizeof sa, NULL);
            x->start = (uint64_t)(uintptr_t)sa;
        } while (Thread32Next(snap, &te));
    }
    if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);

    HMODULE os[3] = { GetModuleHandleA("ntdll.dll"), GetModuleHandleA("kernel32.dll"),
                      GetModuleHandleA("KernelBase.dll") };
    const ULONGLONG t0 = GetTickCount64(), end = t0 + sec * 1000ull;
    while (GetTickCount64() < end) {
        for (int i = 0; i < nt; i++) {
            T* x = &t[i];
            ULONG64 c = 0;
            if (!QueryThreadCycleTime(x->h, &c)) continue;
            const ULONG64 d = c - x->cyc; x->cyc = c;
            if (d < 1000) continue;                      /* did not run */
            if (SuspendThread(x->h) == (DWORD)-1) continue;
            CONTEXT ctx; ctx.ContextFlags = CONTEXT_FULL;
            int cat = 2; uint64_t hot = 0;
            if (GetThreadContext(x->h, &ctx)) {
                HMODULE m = NULL;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ctx.Rip, &m);
                cat = (uintptr_t)m == exe ? 0 : (m && (m == os[0] || m == os[1] || m == os[2])) ? 1 : 2;
                /* first exe frame: the leaf itself, or who called out of the exe */
                for (int dpt = 0; dpt < 16 && ctx.Rip; dpt++) {
                    DWORD64 base = 0;
                    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
                    if ((uintptr_t)(ctx.Rip - exe) < 0x40000000u) {
                        hot = rf ? base + rf->BeginAddress - exe : ctx.Rip - exe; break;
                    }
                    if (!rf) break;
                    void* hd; DWORD64 ef;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, rf, &ctx, &hd, &ef, NULL);
                }
            }
            ResumeThread(x->h);
            x->cat[cat] += d;
            if (hot) {
                int k = 0;
                while (k < HOT && x->hk[k] && x->hk[k] != hot) k++;
                if (k < HOT) { x->hk[k] = hot; x->hc[k] += d; }
            }
        }
        Sleep(5);
    }
    const double wall = (double)(GetTickCount64() - t0);
    for (int i = 0; i < nt; i++) {
        FILETIME c1, e1, k1, u1; GetThreadTimes(t[i].h, &c1, &e1, &k1, &u1);
        ULONGLONG a = ((ULONGLONG)k1.dwHighDateTime << 32 | k1.dwLowDateTime) +
                      ((ULONGLONG)u1.dwHighDateTime << 32 | u1.dwLowDateTime);
        ULONGLONG b = ((ULONGLONG)t[i].k0.dwHighDateTime << 32 | t[i].k0.dwLowDateTime) +
                      ((ULONGLONG)t[i].u0.dwHighDateTime << 32 | t[i].u0.dwLowDateTime);
        t[i].ms = (double)(a - b) / 10000.0;
        CloseHandle(t[i].h);
    }
    /* busiest first; name the top 24 threads' start and hot functions */
    int ord[MAXT]; for (int i = 0; i < nt; i++) ord[i] = i;
    for (int i = 1; i < nt; i++) for (int j = i; j > 0 && t[ord[j]].ms > t[ord[j - 1]].ms; j--)
        { int s = ord[j]; ord[j] = ord[j - 1]; ord[j - 1] = s; }
    const int show = nt < 24 ? nt : 24;
    uint64_t rv[64]; char nm[64][48]; int nr = 0;
    int hot_of[24], start_of[24];
    for (int r = 0; r < show; r++) {
        T* x = &t[ord[r]];
        int hb = -1; for (int k = 0; k < HOT; k++) if (x->hk[k] && (hb < 0 || x->hc[k] > x->hc[hb])) hb = k;
        hot_of[r] = hb >= 0 ? nr : -1; if (hb >= 0) rv[nr++] = x->hk[hb];
        start_of[r] = (uintptr_t)(x->start - exe) < 0x40000000u ? nr : -1;
        if (start_of[r] >= 0) rv[nr++] = x->start - exe;
    }
    map_names(rv, nr, nm);
    double tot = 0; for (int i = 0; i < nt; i++) tot += t[i].ms;
    dbg_printf("  %u threads, %.2f cores busy over %.1f s (cpu%% = of one core)%c", (unsigned)nt,
               tot / wall, wall / 1000.0, 10);
    dbg_printf("  %-6s %6s %5s %5s %5s  %-28s %s%c", "host", "cpu%", "app", "os", "dll", "thread", "hot", 10);
    for (int r = 0; r < show; r++) {
        T* x = &t[ord[r]];
        if (x->ms < wall * 0.005) break;
        const ULONG64 cs = x->cat[0] + x->cat[1] + x->cat[2];
        char who[64] = "";
        for (int g = 0; g < PPU_THREAD_MAX; g++)
            if (g_ppu_threads[g].state != PPU_THREAD_STATE_FREE && g_ppu_threads[g].host_tid == x->tid)
                snprintf(who, sizeof who, "ppu %d \"%.20s\"", g + 1, g_ppu_threads[g].name);
        if (!who[0]) snprintf(who, sizeof who, "%s", start_of[r] >= 0 ? nm[start_of[r]] : "(dll thread)");
        dbg_printf("  %-6lu %6.1f %4.0f%% %4.0f%% %4.0f%%  %-28.28s %s%c", (unsigned long)x->tid,
                   100.0 * x->ms / wall,
                   cs ? 100.0 * x->cat[0] / cs : 0.0, cs ? 100.0 * x->cat[1] / cs : 0.0,
                   cs ? 100.0 * x->cat[2] / cs : 0.0, who, hot_of[r] >= 0 ? nm[hot_of[r]] : "-", 10);
    }
}

/* profimg's raw mode: every sample's stack (function starts, leaf first),
 * kept in a buffer allocated before sampling -- nothing that can take a lock
 * runs while a thread is suspended -- and written out afterwards. */
enum { PROF_RAW_DEPTH = 24 };
struct ProfRaw { uint32_t tid, depth; uint64_t key[PROF_RAW_DEPTH]; };
static ProfRaw* s_prof_raw;
static unsigned s_prof_raw_n, s_prof_raw_cap;

/* One sample of a suspended thread into the four tables. */
static void prof_sample(HANDLE h, uintptr_t exe, int by_rip, DWORD tid = 0)
{
    CONTEXT c; c.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(h, &c)) return;
    uint64_t seen[24]; int ns = 0, got = 0;
    ProfRaw* raw = s_prof_raw && s_prof_raw_n < s_prof_raw_cap ? &s_prof_raw[s_prof_raw_n++] : NULL;
    if (raw) { raw->tid = (uint32_t)tid; raw->depth = 0; }
    for (int d = 0; d < 24 && c.Rip; d++) {
        DWORD64 base = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(c.Rip, &base, NULL);
        uint64_t key = rf ? base + rf->BeginAddress : c.Rip;
        if (raw && d < PROF_RAW_DEPTH) raw->key[raw->depth++] = key;
        if (d == 0) { prof_hit(0, key); if (by_rip) prof_hit(3, c.Rip); }
        /* first exe frame of a sample whose leaf is in a DLL: who called out */
        if (!got && (uintptr_t)(key - exe) < 0x40000000u) { got = 1; if (d > 0) prof_hit(2, key); }
        int dup = 0; for (int k = 0; k < ns; k++) dup |= seen[k] == key;
        if (!dup) { seen[ns++] = key; prof_hit(1, key); }
        if (!rf) break;                       /* leaf without unwind data: stop */
        void* hd; DWORD64 ef;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, rf, &c, &hd, &ef, NULL);
    }
}

static void prof_print(unsigned samples, int by_rip);

static void dbg_prof(DWORD tid, unsigned sec, int by_rip)
{
    /* Suspending ourselves never resumes: the console would hang for good. */
    if (tid == GetCurrentThreadId()) { dbg_printf("  tid %lu is the console%c", (unsigned long)tid, 10); return; }
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) { dbg_printf("  cannot open tid %lu%c", (unsigned long)tid, 10); return; }
    memset(s_prof_key, 0, sizeof s_prof_key); memset(s_prof_ct, 0, sizeof s_prof_ct);
    const uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
    unsigned samples = 0;
    const ULONGLONG end = GetTickCount64() + sec * 1000ull;
    while (GetTickCount64() < end) {
        if (SuspendThread(h) == (DWORD)-1) break;
        prof_sample(h, exe, by_rip);
        samples++;
        ResumeThread(h);
        Sleep(1);
    }
    CloseHandle(h);
    dbg_printf("  prof tid %lu: %u samples over %us%c", (unsigned long)tid, samples, sec, 10);
    prof_print(samples, by_rip);
}

/* "profimg <image> [sec]": as prof, but over every host thread while it runs
 * one SPURS task image (spu_workload.c publishes each thread's), so the pool
 * threads' other images stay out of it. Each round looks at every thread and
 * samples the ones in the image, then sleeps 1 ms. */
extern "C" volatile unsigned char g_spu_thread_image[1024];
static void dbg_profimg(int image, unsigned sec, int by_rip, const char* raw_path)
{
    enum { MAXT = 256 };
    static HANDLE hs[MAXT]; static DWORD ids[MAXT]; static unsigned per[MAXT];
    int nt = 0;
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || nt >= MAXT) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                  FALSE, te.th32ThreadID);
            if (h) { hs[nt] = h; ids[nt] = te.th32ThreadID; per[nt] = 0; nt++; }
        } while (Thread32Next(snap, &te));
    }
    if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
    memset(s_prof_key, 0, sizeof s_prof_key); memset(s_prof_ct, 0, sizeof s_prof_ct);
    const uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
    unsigned samples = 0, rounds = 0;
    if (raw_path) {
        s_prof_raw_cap = 4000u * (sec ? sec : 1) * 8u;
        s_prof_raw = (ProfRaw*)calloc(s_prof_raw_cap, sizeof(ProfRaw));
        s_prof_raw_n = 0;
    }
    const ULONGLONG end = GetTickCount64() + sec * 1000ull;
    while (GetTickCount64() < end) {
        rounds++;
        for (int i = 0; i < nt; i++) {
            volatile unsigned char* slot = &g_spu_thread_image[(ids[i] >> 2) & 1023u];
            if (*slot != image) continue;
            if (SuspendThread(hs[i]) == (DWORD)-1) continue;
            if (*slot == image) { prof_sample(hs[i], exe, by_rip, ids[i]); samples++; per[i]++; }
            ResumeThread(hs[i]);
        }
        Sleep(1);
    }
    dbg_printf("  profimg %d: %u samples in %u rounds over %us (%.2f threads in the image on average)%c",
               image, samples, rounds, sec, rounds ? (double)samples / rounds : 0.0, 10);
    for (int i = 0; i < nt; i++) {
        if (per[i]) dbg_printf("    tid %lu: %u%c", (unsigned long)ids[i], per[i], 10);
        CloseHandle(hs[i]);
    }
    if (s_prof_raw) {
        /* One line per sample: the thread, then each frame's function start
         * (exe frames as rva, others as absolute addresses with an x). */
        FILE* f = fopen(raw_path, "a");
        for (unsigned k = 0; f && k < s_prof_raw_n; k++) {
            fprintf(f, "%u", s_prof_raw[k].tid);
            for (uint32_t d = 0; d < s_prof_raw[k].depth; d++) {
                const uint64_t a = s_prof_raw[k].key[d];
                if ((uintptr_t)(a - exe) < 0x40000000u) fprintf(f, " %llX", (unsigned long long)(a - exe));
                else fprintf(f, " x%llX", (unsigned long long)a);
            }
            fputc(10, f);
        }
        if (f) fclose(f);
        dbg_printf("  %u stacks -> %s%c", s_prof_raw_n, raw_path, 10);
        free(s_prof_raw); s_prof_raw = NULL;
    }
    prof_print(samples, by_rip);
}

static void prof_print(unsigned samples, int by_rip)
{
    const uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
    for (int tab = 0; tab < (by_rip ? 4 : 3); tab++) {
        static const char* tn[4] = { "exclusive", "inclusive", "exe caller of DLL leaf",
                                     "exclusive by address" };
        dbg_printf("  --- %s ---%c", tn[tab], 10);
        /* PROF_RIP_ROWS=<n>: rows of the by-address table (default 40), for
         * a breakdown of one hot function. */
        const char* rr = tab == 3 ? getenv("PROF_RIP_ROWS") : NULL;
        const int rows = rr && atoi(rr) > 0 ? atoi(rr) : 40;
        for (int rank = 0; rank < rows; rank++) {
            uint32_t best = 0; int bi = -1;
            for (int k = 0; k < PROF_SLOTS; k++) if (s_prof_ct[tab][k] > best) { best = s_prof_ct[tab][k]; bi = k; }
            if (bi < 0) break;
            uint64_t key = s_prof_key[tab][bi];
            HMODULE m = NULL; char path[MAX_PATH] = "?";
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)key, &m);
            if (m) GetModuleFileNameA(m, path, sizeof path);
            const char* b = strrchr(path, 92); b = b ? b + 1 : path;
            if ((uintptr_t)m == exe) dbg_printf("  %5.1f%%  rva=0x%llX%c", 100.0 * best / (samples ? samples : 1),
                                                (unsigned long long)(key - exe), 10);
            else dbg_printf("  %5.1f%%  %s+0x%llX%c", 100.0 * best / (samples ? samples : 1), b,
                            (unsigned long long)(key - (uintptr_t)m), 10);
            s_prof_ct[tab][bi] = 0;
        }
    }
}
#endif /* _WIN32: the console's Windows half, so far */

/* From here to dbg_report_head: every platform (ps3_diag_report). */

/* waits [s]: what guest threads spend their time inside, over s seconds.
 * Every lv2 syscall and HLE call is timed per (thread, call, r3); r3 is
 * usually the object waited on. A call already running when the window opens
 * is not seen, so a thread parked the whole time shows nothing: ctx/gstacks
 * answer that one. HLE handlers that make syscalls count at both levels. */
static const char* sc_name(uint32_t n)
{
    /* Numbers from lv2_syscall_table.h, so the labels cannot drift. */
    switch (n) {
    case SYS_EVENT_FLAG_WAIT:     return "event_flag_wait";
    case SYS_SEMAPHORE_WAIT:      return "semaphore_wait";
    case SYS_SEMAPHORE_TRYWAIT:   return "semaphore_trywait";
    case SYS_SEMAPHORE_POST:      return "semaphore_post";
    case SYS_LWMUTEX_LOCK:        return "lwmutex_lock";
    case SYS_LWMUTEX_UNLOCK:      return "lwmutex_unlock";
    case SYS_MUTEX_LOCK:          return "mutex_lock";
    case SYS_MUTEX_UNLOCK:        return "mutex_unlock";
    case SYS_COND_WAIT:           return "cond_wait";
    case SYS_COND_SIGNAL:         return "cond_signal";
    case SYS_COND_SIGNAL_ALL:     return "cond_signal_all";
    case SYS_LWCOND_WAIT:         return "lwcond_queue_wait";
    case SYS_EVENT_QUEUE_RECEIVE: return "event_queue_receive";
    case SYS_EVENT_PORT_SEND:     return "event_port_send";
    case SYS_TIMER_USLEEP:        return "timer_usleep";
    case SYS_TIMER_SLEEP:         return "timer_sleep";
    case SYS_PPU_THREAD_YIELD:    return "ppu_thread_yield";
    case SYS_PPU_THREAD_JOIN:     return "ppu_thread_join";
    case SYS_RWLOCK_RLOCK:        return "rwlock_rlock";
    case SYS_RWLOCK_WLOCK:        return "rwlock_wlock";
    case SYS_FS_OPEN:             return "fs_open";
    case SYS_FS_READ:             return "fs_read";
    case SYS_FS_LSEEK:            return "fs_lseek";
    default: return "";
    }
}

static void dbg_waits_report(double win_ms, unsigned rows)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const double tms = 1000.0 / (double)f.QuadPart;
    static ppu_waits_ent e[PPU_WAITS_N];
    memcpy(e, g_waits, sizeof e);
    unsigned used = 0;
    for (unsigned i = 0; i < PPU_WAITS_N; i++) used += e[i].n != 0;
    dbg_printf("  %u distinct (thread, call, r3)%c", used, 10);

    dbg_printf("  waits over %.0f ms (%% = share of the window), %u calls dropped (table full)%c",
               win_ms, (unsigned)g_waits_dropped, 10);
    /* per thread: time inside syscalls and inside HLE calls */
    for (uint32_t tid = 0; tid < 256; tid++) {
        double sc = 0, hl = 0; unsigned n = 0;
        for (unsigned i = 0; i < PPU_WAITS_N; i++)
            if (e[i].n && e[i].tid == tid) { (e[i].hle ? hl : sc) += e[i].ticks * tms; n += e[i].n; }
        if (!n) continue;
        const char* tn = tid >= 1 && tid <= PPU_THREAD_MAX ? g_ppu_threads[tid - 1].name : "?";
        dbg_printf("  tid %-3u %-28s syscalls %5.1f%%  hle %5.1f%%  %u calls%c", tid, tn,
                   100.0 * sc / win_ms, 100.0 * hl / win_ms, n, 10);
    }
    /* by (thread, call), r3 folded: HLE calls often take a different pointer each time */
    { static ppu_waits_ent g[4096]; unsigned ng = 0;
      for (unsigned i = 0; i < PPU_WAITS_N; i++) {
          if (!e[i].n) continue;
          unsigned k = 0;
          while (k < ng && (g[k].tid != e[i].tid || g[k].hle != e[i].hle || g[k].key != e[i].key)) k++;
          if (k == ng) { if (ng == 4096) continue; g[ng] = e[i]; g[ng].n = 0; g[ng].ticks = 0; g[ng].obj = 0; ng++; }
          g[k].n += e[i].n; g[k].ticks += e[i].ticks; g[k].obj++;
      }
      dbg_printf("  --- by thread and call (r3 folded; objs = distinct r3) ---%c", 10);
      for (unsigned rank = 0; rank < rows; rank++) {
          uint64_t best = 0; int bi = -1;
          for (unsigned i = 0; i < ng; i++) if (g[i].n && g[i].ticks > best) { best = g[i].ticks; bi = (int)i; }
          if (bi < 0) break;
          const ppu_waits_ent* w = &g[bi];
          const char* tn = w->tid >= 1 && w->tid <= PPU_THREAD_MAX ? g_ppu_threads[w->tid - 1].name : "?";
          char what[64];
          if (w->hle) snprintf(what, sizeof what, "%s", w->name ? w->name : "?");
          else snprintf(what, sizeof what, "sc%u %s", w->key, sc_name(w->key));
          const double ms = w->ticks * tms;
          dbg_printf("  %5.1f%% %8.1fms n=%-6u avg=%7.0fus  tid %-3u %-22.22s %-26.26s objs=%u%c",
                     100.0 * ms / win_ms, ms, w->n, 1000.0 * ms / w->n, w->tid, tn, what, w->obj, 10);
          g[bi].n = 0;
      } }
    dbg_printf("  --- top calls ---%c", 10);
    for (unsigned rank = 0; rank < rows + rows / 2; rank++) {
        uint64_t best = 0; int bi = -1;
        for (unsigned i = 0; i < PPU_WAITS_N; i++)
            if (e[i].n && e[i].ticks > best) { best = e[i].ticks; bi = (int)i; }
        if (bi < 0) break;
        const ppu_waits_ent* w = &e[bi];
        const char* tn = w->tid >= 1 && w->tid <= PPU_THREAD_MAX ? g_ppu_threads[w->tid - 1].name : "?";
        char what[64];
        if (w->hle) snprintf(what, sizeof what, "%s", w->name ? w->name : "?");
        else snprintf(what, sizeof what, "sc%u %s", w->key, sc_name(w->key));
        const double ms = w->ticks * tms;
        dbg_printf("  %5.1f%% %8.1fms n=%-6u avg=%7.0fus  tid %-3u %-22.22s %-26.26s r3=0x%08X%c",
                   100.0 * ms / win_ms, ms, w->n, 1000.0 * ms / w->n, w->tid, tn, what, w->obj, 10);
        e[bi].n = 0;
    }
}

/* spuhist [image] [n]: the last n (default 60) SPU history events, oldest
 * first, for one lifted image (0 = all). Ops: D dispatched, N not started,
 * S started, R entry returned (c=rc), X thread done, G signalled, W/w
 * WAIT_SIGNAL enter/resume, P user event (a=port | data0<<8, b=queue | bit31
 * if the queue refused it, c=data1). */
static void dbg_spuhist(unsigned img, unsigned want)
{
    const long n = g_spu_hist_n;
    const long lo = n > SPU_HIST_N ? n - SPU_HIST_N : 0;
    static long hits[4096]; unsigned nh = 0;
    for (long i = n - 1; i >= lo && nh < want && nh < 4096; i--)
        if (!img || g_spu_hist[i & (SPU_HIST_N - 1)].image == img) hits[nh++] = i;
    while (nh--) {
        const spu_hist_ent* e = &g_spu_hist[hits[nh] & (SPU_HIST_N - 1)];
        dbg_printf("  t=%u %c img=%u a=0x%08X b=0x%08X c=0x%08X htid=%u%c", e->t_ms, e->op,
                   e->image, e->a, e->b, e->c, e->htid, 10);
    }
}

/* ps3_diag_report's first parts: frames, the last HLE call, every guest
 * thread's state and last call, and the SPU programs' runs. */
static void dbg_report_head(void)
{
    const long long since = ps3_ms_since_frame();
    dbg_printf("frames %u (flip requests %u); ", (unsigned)g_frames_presented, cellGcm_flip_request_count());
    if (since < 0) dbg_printf("no frame yet%c", 10);
    else dbg_printf("the last frame %.1f s ago%c", (double)since / 1000.0, 10);
    dbg_printf("last HLE call 0x%08X (%s)%c", g_last_hle_nid, g_last_hle_name ? g_last_hle_name : "", 10);

    dbg_printf("%c--- guest threads (lr: the last direct call; r11: the last syscall's number) ---%c", 10, 10);
    for (int g = 0; g < PPU_THREAD_MAX; g++) {
        const ppu_thread_info* t = &g_ppu_threads[g];
        if (t->state == PPU_THREAD_STATE_FREE) continue;
        const ppu_context* c = (g == 0 && g_ppu_main_ctx) ? g_ppu_main_ctx : &t->ctx;
        const unsigned tid = (unsigned)c->thread_id;
        const char* hle = tid < 64 ? g_hle_inflight[tid] : NULL;
        const uint32_t sc = (uint32_t)c->gpr[11];
        const char* scn = sc < 1024 ? sc_name(sc) : "";
#ifdef _WIN32
        char host[24];
        snprintf(host, sizeof host, " host %-6lu", (unsigned long)t->host_tid);
#else
        const char* host = "";   /* the CPU table names host threads after their guest threads */
#endif
        dbg_printf("  %-3u %-28.28s %-8s%s cia=0x%08X lr=0x%08X r3=0x%08X r11=%u%s%s%s%s%c",
                   tid, t->name,
                   t->state == PPU_THREAD_STATE_RUNNING ? "running" :
                   t->state == PPU_THREAD_STATE_FINISHED ? "finished" : "detached",
                   host, (unsigned)c->cia, (unsigned)c->lr, (unsigned)c->gpr[3],
                   (unsigned)sc, scn[0] ? " " : "", scn, hle ? "  in HLE " : "", hle ? hle : "", 10);
    }

    dbg_printf("%c--- SPU program runs per lifted image ---%c", 10, 10);
    for (int k = 0; k < 64; k++)
        if (g_spu_image_runs[k]) dbg_printf("  image %2d: %llu run(s)%c", k, g_spu_image_runs[k], 10);
}

/* ps3_diag_report's part on the FIFO thread, for every platform: the
 * counters are the portable renderer's own (rsx_commands.h) and the ticker's
 * wait for commands, so the Windows report and the other one share it and
 * say the same. Take a snapshot before the CPU sample and another after, then
 * print the difference. */
struct dbg_fifo_snap {
    rsx_waits rw, rf;   /* the FIFO thread's and the replay thread's */
    long long kick;     /* s_kick_wait_qpc */
    long long t;        /* QueryPerformanceCounter at the snapshot */
};

static dbg_fifo_snap dbg_fifo_snapshot(void)
{
    dbg_fifo_snap s;
    s.rw = g_rsx_waits;
    s.rf = g_rsx_waits_rf;
    s.kick = s_kick_wait_qpc;
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    s.t = q.QuadPart;
    return s;
}

/* Before the first snapshot: ask the renderer for the GPU's own time (its
 * timestamps are on only while g_rsx_gpu_times_want is set), and wait, up to
 * 300 ms, until it has timed a few recordings. A renderer that does not count,
 * or a device with no timestamps, just times out. */
static void dbg_gpu_times_start(void)
{
    const unsigned long long n0 = g_rsx_waits.gpu_busy_n + g_rsx_waits_rf.gpu_busy_n;
    g_rsx_gpu_times_want = 1;
    for (int i = 0; i < 60; i++) {
        if (g_rsx_waits.gpu_busy_n + g_rsx_waits_rf.gpu_busy_n >= n0 + 4) break;
        Sleep(5);
    }
}

/* Where the FIFO thread's time went in the window: the waits the
 * new path's renderer counts (rsx_commands.h) and the ticker's own wait
 * for commands. The rest is its work: the FIFO's commands, recording
 * the draws. Most of the window in the GPU waits says the GPU's side
 * holds the frame (its work, the bus to it, or a present held back);
 * most of it waiting for commands says the game's side does. The GPU's
 * own time comes from timestamps the report turns on for its window
 * (dbg_gpu_times_start): near 100% busy says the GPU's work holds the frame. */
static void dbg_fifo_report(const dbg_fifo_snap& a, const dbg_fifo_snap& b)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    dbg_printf("%c--- the FIFO thread in that time (it reads the game's commands, draws and presents) ---%c", 10, 10);
    dbg_printf("  waiting for the game's commands: %.1f ms%c",
               (double)(b.kick - a.kick) * 1000.0 / (double)f.QuadPart, 10);
    const double win_ns = (double)(b.t - a.t) * 1e9 / (double)f.QuadPart;
    auto rsx_waits_say = [win_ns](const rsx_waits& x, const rsx_waits& y) {
        dbg_printf("  waiting for the GPU to finish work: %.1f ms in %llu waits%c",
                   (double)(y.gpu_us - x.gpu_us) / 1000.0, (unsigned long long)(y.gpu_n - x.gpu_n), 10);
        dbg_printf("  presenting: %.1f ms in %llu presents%c",
                   (double)(y.present_us - x.present_us) / 1000.0,
                   (unsigned long long)(y.present_n - x.present_n), 10);
        dbg_printf("  getting the window's next image: %.1f ms in %llu%c",
                   (double)(y.acquire_us - x.acquire_us) / 1000.0,
                   (unsigned long long)(y.acquire_n - x.acquire_n), 10);
        dbg_printf("  batches drawn: %llu%c", (unsigned long long)(y.batches - x.batches), 10);
        if (y.gpu_busy_n > x.gpu_busy_n) {
            const double ns = (double)(y.gpu_busy_ns - x.gpu_busy_ns);
            const double nb = (double)(y.batches - x.batches);
            dbg_printf("  the GPU's own work: %.1f ms a batch drawn, busy %.0f%% of the time (%llu recordings timed)%c",
                       ns / 1e6 / (nb > 1.0 ? nb : 1.0), win_ns > 0.0 ? ns / win_ns * 100.0 : 0.0,
                       (unsigned long long)(y.gpu_busy_n - x.gpu_busy_n), 10);
        } else {
            dbg_printf("  the GPU's own work: not timed in this window (no GPU timestamps, or another thread drew)%c", 10);
        }
    };
    if (b.rw.measured || b.rf.measured) {
        rsx_waits_say(a.rw, b.rw);
    } else {
        dbg_printf("  (this renderer does not count its waits)%c", 10);
    }
    if (b.rf.measured) {   /* RSX_RF_THREAD: what that thread waited on, apart from the FIFO thread's */
        dbg_printf("%c--- the replay thread in that time (RSX_RF_THREAD: it draws and presents the frames the FIFO"
                   " thread recorded) ---%c", 10, 10);
        rsx_waits_say(a.rf, b.rf);
    }
}

#ifdef _WIN32   /* the console's Windows half, again: to the end of hang_watchdog */
static void dbg_waits(unsigned sec, unsigned rows)
{
    memset(g_waits, 0, sizeof(ppu_waits_ent) * PPU_WAITS_N);
    g_waits_dropped = 0;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const uint64_t a = ppu_waits_now();
    g_waits_armed = 1;
    Sleep(sec * 1000u);
    g_waits_armed = 0;
    const double win_ms = (double)(ppu_waits_now() - a) * 1000.0 / (double)f.QuadPart;
    Sleep(100);   /* calls in flight at the close land */
    dbg_waits_report(win_ms, rows);
}

static DWORD WINAPI debug_console(LPVOID param)
{
    const char* path = (const char*)param;
    char outpath[1024];
    snprintf(outpath, sizeof outpath, "%s.out", path);

    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&debug_console, &self);
    const DWORD t0 = GetTickCount();
    fprintf(stderr, "[dbg] console on '%s' -- write a command, read '%s'%c",
            path, outpath, 10);

    for (;;) {
        Sleep(100);
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        char cmd[512] = {0};
        if (!fgets(cmd, sizeof cmd, f)) { fclose(f); continue; }
        fclose(f);
        char* nl = strpbrk(cmd, "\r\n"); if (nl) *nl = 0;
        if (!cmd[0]) continue;
        FILE* t = fopen(path, "wb"); if (t) fclose(t);   /* consume it */

        s_dbg_out = fopen(outpath, "ab");
        dbg_printf("%c[dbg] > %s%c", 10, cmd, 10);

        char verb[64] = {0};
        unsigned a = 0, b = 0;
        sscanf(cmd, "%63s", verb);

        if (!strcmp(verb, "help")) {
            dbg_printf("  threads          stacks of every guest thread, symbolised%c", 10);
            dbg_printf("  gstacks [n]      guest shadow stack of every thread, n frames%c", 10);
            dbg_printf("  prof <tid> [s]   sample one host thread ~1kHz, hottest functions%c", 10);
            dbg_printf("  profrip <tid> [s] the same, plus the hottest instruction addresses%c", 10);
            dbg_printf("  profimg <image> [s] [rip] [raw] every host thread while it runs that SPURS task image (raw: stacks to <console>.stacks)%c", 10);
            dbg_printf("  affin <tid> <hexmask> pin a host thread to those logical CPUs (0 = the process mask)%c", 10);
            dbg_printf("  cpu [s]          CPU per host thread over s seconds: app/os(spin, yield)/dll split%c", 10);
            dbg_printf("  waits [s] [rows] time per guest thread inside each syscall/HLE call (+r3) over s seconds%c", 10);
            dbg_printf("  profile          start/stop a profile session, like F11 in the game window%c", 10);
            dbg_printf("  trace [s] [file] every syscall/HLE call and render mark as a timeline (default <console>.trace)%c", 10);
            dbg_printf("  hle              last HLE call the runtime dispatched%c", 10);
            dbg_printf("  stat             flips, HLE breadcrumb, uptime%c", 10);
            dbg_printf("  spu              SPU program runs per lifted image id%c", 10);
            dbg_printf("  ctx <tid>        a guest thread's live registers (lr = where it is parked)%c", 10);
            dbg_printf("  synchist <id> [n] cond/mutex history for an id (create, wait, signal, destroy)%c", 10);
            dbg_printf("  synctop [n]       the busiest (id, op, thread, caller) in that history%c", 10);
            dbg_printf("  spuhist [img] [n] SPU task history (dispatch, start, end, signal, user events)%c", 10);
            dbg_printf("  mem <hex> [len]  hexdump guest memory%c", 10);
            dbg_printf("  poke32 <hex> <v> write a guest u32%c", 10);
            dbg_printf("  knobs [prefix]   diagnostics this run was started with%c", 10);
            dbg_printf("  setenv K=V       set a diagnostic knob now (K= clears it)%c", 10);
            dbg_printf("  guard <hex> [rw] arm the page guard on a guest word now%c", 10);
        } else if (!strcmp(verb, "gstacks")) {
            /* Guest shadow stacks of every registered thread, innermost first
             * (needs a --shadow-stack lift and a title that registers them). */
            sscanf(cmd, "%*s %u", &a);
            if (ds_print_all_shadows) ds_print_all_shadows(dbg_printf, a ? a : 14);
            else dbg_printf("  no shadow stacks in this build%c", 10);
        } else if (!strcmp(verb, "threads")) {
            dump_threads("console", self, 1);
        } else if (!strcmp(verb, "find32") && sscanf(cmd, "%*s %x", &a) == 1) {
            /* find32 <hex>: every aligned big-endian u32 equal to <hex> in committed
             * guest memory below 0xC0000000 (first 4096 hits). */
            const uint32_t be = ((a & 0xFF) << 24) | ((a & 0xFF00) << 8) | ((a >> 8) & 0xFF00) | (a >> 24);
            int hits = 0;
            for (uintptr_t p = 0; p < 0xC0000000u && hits < 4096 && vm_base; ) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(vm_base + p, &mi, sizeof mi)) break;
                const uintptr_t end = (uintptr_t)((uint8_t*)mi.BaseAddress + mi.RegionSize) - (uintptr_t)vm_base;
                if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    for (uintptr_t q = p & ~3u; q + 4 <= end && q < 0xC0000000u && hits < 4096; q += 4)
                        if (*(const uint32_t*)(vm_base + q) == be) { dbg_printf("  0x%08X%c", (unsigned)q, 10); hits++; }
                p = end;
            }
            dbg_printf("  %d hit(s)%c", hits, 10);
        } else if (!strcmp(verb, "nzmap") && sscanf(cmd, "%*s %x %x", &a, &b) == 2) {
            /* nzmap <hex start> <hex len>: the runs of 64KB pages in the range
             * that hold any nonzero byte -- where data actually landed. */
            uint32_t run0 = 0; int in = 0, runs = 0;
            for (uint64_t p = a; p <= (uint64_t)a + b && vm_base && runs < 200; p += 0x10000) {
                int nz = 0;
                if (p < (uint64_t)a + b) {
                    MEMORY_BASIC_INFORMATION mi;
                    if (VirtualQuery(vm_base + p, &mi, sizeof mi) && mi.State == MEM_COMMIT &&
                        !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                        const uint64_t* w = (const uint64_t*)(vm_base + p);
                        for (int i = 0; i < 0x10000 / 8; i++) if (w[i]) { nz = 1 + i; break; }
                    }
                }
                if (nz && !in) {
                    run0 = (uint32_t)p; in = 1;
                    const uint8_t* f = vm_base + p + (nz - 1) * 8;
                    dbg_printf("  first nz 0x%08X:", (unsigned)(p + (nz - 1) * 8));
                    for (int i = 0; i < 32; i++) dbg_printf(" %02X", f[i]);
                    dbg_printf("%c", 10);
                }
                if (!nz && in) { dbg_printf("  0x%08X-0x%08X%c", run0, (unsigned)p, 10); in = 0; runs++; }
            }
            dbg_printf("  %d run(s)%c", runs, 10);
        } else if (!strcmp(verb, "dumpbin") && sscanf(cmd, "%*s %x %x", &a, &b) == 2) {
            /* dumpbin <hex ea> <hex len> <file>: raw guest bytes to a host file
             * (uncommitted pages are written as zeros). */
            char path[260] = {0};
            sscanf(cmd, "%*s %*x %*x %259s", path);
            FILE* f = path[0] ? fopen(path, "wb") : NULL;
            uint32_t done = 0;
            for (uint32_t p = a; f && vm_base && p < a + b; ) {
                MEMORY_BASIC_INFORMATION mi;
                const uint32_t chunk_end = (p | 0xFFFu) + 1u;
                const uint32_t n2 = (chunk_end < a + b ? chunk_end : a + b) - p;
                static const uint8_t zeros[0x1000] = {0};
                const int ok = VirtualQuery(vm_base + p, &mi, sizeof mi) && mi.State == MEM_COMMIT &&
                               !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
                fwrite(ok ? vm_base + p : zeros, 1, n2, f);
                done += n2; p += n2;
            }
            if (f) fclose(f);
            dbg_printf("  dumpbin 0x%08X +0x%X -> %s (%u bytes)%c", a, b, path[0] ? path : "(no file)", done, 10);
        } else if (!strcmp(verb, "findhex")) {
            /* findhex <hexbytes>: every 4-aligned occurrence of a byte string in
             * committed guest memory, RSX local memory (0xC0000000+) included
             * (first 256 hits). */
            uint8_t pat[64]; size_t n = 0;
            const char* h = cmd + 7;
            while (*h == ' ') h++;
            for (; h[0] && h[1] && n < sizeof pat; h += 2) {
                unsigned v; if (sscanf(h, "%2x", &v) != 1) break; pat[n++] = (uint8_t)v; }
            int hits = 0;
            for (uint64_t p = 0; n && p < 0x100000000ull && hits < 256 && vm_base; ) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(vm_base + p, &mi, sizeof mi)) break;
                const uint64_t end = (uint64_t)((uint8_t*)mi.BaseAddress + mi.RegionSize - vm_base);
                if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    for (uint64_t q = (p + 3) & ~3ull; q + n <= end && hits < 256; q += 4)
                        if (!memcmp(vm_base + q, pat, n)) { dbg_printf("  0x%08X%c", (unsigned)q, 10); hits++; }
                p = end;
            }
            dbg_printf("  %d hit(s) for %u byte(s)%c", hits, (unsigned)n, 10);
        } else if (!strcmp(verb, "qbset") && sscanf(cmd, "%*s %x %x", &a, &b) == 2) {
            /* qbset <name-crc> <value>: set every integer QB struct member with
             * that name. A member is 16 bytes: xx 01|81 00 00 | name | value | next,
             * big-endian (GH3: bot_play, unlocked). Prints how many it set. */
            const uint32_t be_name = ((a & 0xFF) << 24) | ((a & 0xFF00) << 8) | ((a >> 8) & 0xFF00) | (a >> 24);
            const uint32_t be_val  = ((b & 0xFF) << 24) | ((b & 0xFF00) << 8) | ((b >> 8) & 0xFF00) | (b >> 24);
            unsigned n = 0;
            for (uintptr_t p = 0; p < 0xC0000000u && vm_base; ) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(vm_base + p, &mi, sizeof mi)) break;
                const uintptr_t end = (uintptr_t)((uint8_t*)mi.BaseAddress + mi.RegionSize) - (uintptr_t)vm_base;
                if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))
                    for (uintptr_t q = (p + 4) & ~3u; q + 8 <= end; q += 4)
                        if (*(const uint32_t*)(vm_base + q) == be_name) {
                            /* type word: any flags byte, then 0x01 or 0x81 (integer), 00 00;
                             * only 0/1 values change -- an unlocked tag is a flag. */
                            const uint8_t* t = vm_base + q - 4;
                            const uint32_t v = *(const uint32_t*)(vm_base + q + 4);
                            if ((t[1] == 0x01 || t[1] == 0x81) && !t[2] && !t[3] &&
                                (v == 0 || v == 0x01000000u)) {
                                *(uint32_t*)(vm_base + q + 4) = be_val; n++;
                            }
                        }
                p = end;
            }
            dbg_printf("  qbset 0x%08X = %u: %u member(s)%c", a, b, n, 10);
        } else if (!strcmp(verb, "cpu")) {
            sscanf(cmd, "%*s %u", &a);
            dbg_cpu(a ? a : 5);
        } else if (!strcmp(verb, "waits")) {
            sscanf(cmd, "%*s %u %u", &a, &b);
            dbg_waits(a ? a : 3, b ? b : 40);
        } else if (!strcmp(verb, "profile")) {
            InterlockedIncrement(&g_rsx_prof_toggle);
            dbg_printf("  profile toggled (same as F11)%c", 10);
        } else if (!strcmp(verb, "trace")) {
            char tp[MAX_PATH] = {0};
            sscanf(cmd, "%*s %u %259s", &a, tp);
            if (!tp[0]) snprintf(tp, sizeof tp, "%s.trace", path);
            g_rsx_trace_mark = ppu_trace_mark;
            g_spu_trace_mark = ppu_trace_mark;
            const int n = ppu_trace_run(a ? a : 2, tp);
            g_rsx_trace_mark = nullptr;
            g_spu_trace_mark = nullptr;
            dbg_printf("  %d records -> %s%c", n, tp, 10);
        } else if ((!strcmp(verb, "prof") || !strcmp(verb, "profrip")) &&
                   sscanf(cmd, "%*s %u %u", &a, &b) >= 1) {
            dbg_prof((DWORD)a, b ? b : 5, !strcmp(verb, "profrip"));
        } else if (!strcmp(verb, "profimg") && sscanf(cmd, "%*s %u %u", &a, &b) >= 1) {
            char rawp[MAX_PATH + 8];
            snprintf(rawp, sizeof rawp, "%s.stacks", path);
            dbg_profimg((int)a, b ? b : 5, strstr(cmd, "rip") != NULL, strstr(cmd, "raw") ? rawp : NULL);
        } else if (!strcmp(verb, "affin") && sscanf(cmd, "%*s %u %x", &a, &b) == 2) {
            /* affin <host tid> <mask>: where a thread runs, for placement
             * experiments (a producer and its consumer on one core's two SMT
             * threads share its L1). 0 puts it back on the process mask. */
            DWORD_PTR pm = 0, sm = 0;
            GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm);
            HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, (DWORD)a);
            if (!h) dbg_printf("  no thread %u%c", a, 10);
            else {
                const DWORD_PTR prev = SetThreadAffinityMask(h, b ? (DWORD_PTR)b : pm);
                dbg_printf("  tid %u: mask 0x%llX (was 0x%llX)%c", a,
                           (unsigned long long)(b ? (DWORD_PTR)b : pm), (unsigned long long)prev, 10);
                CloseHandle(h);
            }
        } else if (!strcmp(verb, "ctx") && sscanf(cmd, "%*s %u", &a) == 1) {
            /* ctx <tid>: that guest thread's live registers. Read unlocked from
             * the thread's own context, so a running thread gives a torn view;
             * a parked one (the usual question) gives where it is parked: lr is
             * the return address into the function that made the blocking call. */
            if (a >= 1 && a <= PPU_THREAD_MAX && g_ppu_threads[a - 1].state != PPU_THREAD_STATE_FREE) {
                /* the main thread's context lives on the loader's frame */
                const ppu_context* c = (a == 1 && g_ppu_main_ctx) ? g_ppu_main_ctx : &g_ppu_threads[a - 1].ctx;
                dbg_printf("  tid %u \"%s\" cia=0x%08X lr=0x%08X ctr=0x%08X r1=0x%08X r2=0x%08X%c", a,
                           g_ppu_threads[a - 1].name, (unsigned)c->cia, (unsigned)c->lr, (unsigned)c->ctr,
                           (unsigned)c->gpr[1], (unsigned)c->gpr[2], 10);
                for (int r = 0; r < 32; r += 8)
                    dbg_printf("  r%-2d %08X %08X %08X %08X %08X %08X %08X %08X%c", r,
                               (unsigned)c->gpr[r], (unsigned)c->gpr[r + 1], (unsigned)c->gpr[r + 2],
                               (unsigned)c->gpr[r + 3], (unsigned)c->gpr[r + 4], (unsigned)c->gpr[r + 5],
                               (unsigned)c->gpr[r + 6], (unsigned)c->gpr[r + 7], 10);
            } else dbg_printf("  no thread %u%c", a, 10);
        } else if (!strcmp(verb, "synchist") && sscanf(cmd, "%*s %x", &a) == 1) {
            /* synchist <hex id> [n]: the last n (default 40) sync-history events
             * for that id, oldest first. Cond ops: C create (x=mutex, r=id
             * address), D destroy, W/w wait enter/return (x=mutex), S/A signal
             * (x=waiters then). Mutex ops (same id space, separate objects):
             * M create (x=id address), X destroy (x=owner, r=lock count). */
            unsigned want = 40; sscanf(cmd, "%*s %*x %u", &want);
            const long n = g_sync_hist_n;
            const long lo = n > SYNC_HIST_N ? n - SYNC_HIST_N : 0;
            static long hits[4096]; unsigned nh = 0;
            for (long i = n - 1; i >= lo && nh < want && nh < 4096; i--)
                if (g_sync_hist[i & (SYNC_HIST_N - 1)].id == a) hits[nh++] = i;
            while (nh--) {
                const sync_hist_ent* e = &g_sync_hist[hits[nh] & (SYNC_HIST_N - 1)];
                dbg_printf("  t=%u %c id=0x%X tid=%u lr=0x%08X x=0x%X r=0x%08X%c", e->t_ms, e->op,
                           e->id, e->tid, e->lr, e->extra, (unsigned)e->res, 10);
            }
        } else if (!strcmp(verb, "synctop")) {
            /* synctop [n]: the n (default 12) busiest (id, op, tid, lr) tuples
             * in the sync-history ring, with the span it covers: which cond a
             * thread waits on most, and who signals it, without knowing the id. */
            unsigned want = 12; sscanf(cmd, "%*s %u", &want);
            const long n = g_sync_hist_n;
            const long lo = n > SYNC_HIST_N ? n - SYNC_HIST_N : 0;
            enum { TN = 256 };
            static struct { uint32_t id, tid, lr; uint8_t op; unsigned c; } t[TN];
            unsigned nt = 0;
            for (long i = lo; i < n; i++) {
                const sync_hist_ent* e = &g_sync_hist[i & (SYNC_HIST_N - 1)];
                unsigned k = 0;
                while (k < nt && !(t[k].id == e->id && t[k].op == e->op && t[k].tid == e->tid && t[k].lr == e->lr)) k++;
                if (k == nt) { if (nt == TN) continue; t[nt].id = e->id; t[nt].op = e->op;
                               t[nt].tid = e->tid; t[nt].lr = e->lr; t[nt].c = 0; nt++; }
                t[k].c++;
            }
            const uint32_t t0 = n > lo ? g_sync_hist[lo & (SYNC_HIST_N - 1)].t_ms : 0;
            const uint32_t t1 = n > lo ? g_sync_hist[(n - 1) & (SYNC_HIST_N - 1)].t_ms : 0;
            dbg_printf("  %ld events over %u ms%c", n - lo, t1 - t0, 10);
            for (unsigned r = 0; r < want && r < nt; r++) {
                unsigned b = r;
                for (unsigned k = r + 1; k < nt; k++) if (t[k].c > t[b].c) b = k;
                if (b != r) { const auto s = t[r]; t[r] = t[b]; t[b] = s; }
                dbg_printf("  %7u %c id=0x%X tid=%u lr=0x%08X%c", t[r].c, t[r].op, t[r].id, t[r].tid, t[r].lr, 10);
            }
        } else if (!strcmp(verb, "spuhist")) {
            unsigned img = 0, want = 60;
            sscanf(cmd, "%*s %u %u", &img, &want);
            dbg_spuhist(img, want);
        } else if (!strcmp(verb, "spu")) {
            /* SPU program runs per lifted image id since start (dispatch HITs). */
            for (int k = 0; k < 64; k++)
                if (g_spu_image_runs[k])
                    dbg_printf("  image %2d: %llu run(s)%c", k, g_spu_image_runs[k], 10);
        } else if (!strcmp(verb, "hle")) {
            dbg_printf("  last HLE = 0x%08X (%s)%c", g_last_hle_nid,
                       g_last_hle_name ? g_last_hle_name : "", 10);
        } else if (!strcmp(verb, "stat")) {
            dbg_printf("  uptime   %.1f s%c", (GetTickCount() - t0) / 1000.0, 10);
            dbg_printf("  flips    %u%c", cellGcm_flip_request_count(), 10);
            dbg_printf("  last HLE 0x%08X (%s)%c", g_last_hle_nid,
                       g_last_hle_name ? g_last_hle_name : "", 10);
            dbg_printf("  vm_base  %s%c", vm_base ? "live" : "not mapped", 10);
        } else if (!strcmp(verb, "mem") && sscanf(cmd, "%*s %x %u", &a, &b) >= 1) {
            dbg_mem(a, b);
        } else if (!strcmp(verb, "find")) {
            char hx[160] = {0};
            if (sscanf(cmd, "%*s %x %x %159s", &a, &b, hx) == 3) dbg_find(a, b, hx);
            else dbg_printf("  usage: find <start> <len> <hexbytes>%c", 10);
        } else if (!strcmp(verb, "poke32") && sscanf(cmd, "%*s %x %x", &a, &b) == 2) {
            if (vm_base) {
                uint32_t be = ((b & 0xFF) << 24) | ((b & 0xFF00) << 8) |
                              ((b >> 8) & 0xFF00) | ((b >> 24) & 0xFF);
                memcpy(vm_base + a, &be, 4);
                dbg_printf("  [0x%08X] = 0x%08X%c", a, b, 10);
            } else dbg_printf("  vm_base not live yet%c", 10);
        } else if (!strcmp(verb, "guard") && sscanf(cmd, "%*s %x", &a) == 1) {
            /* The PPU_GUARD_EA knob arms at load, which is too early for heap
             * memory the title allocates later. Arm it once the object exists. */
            ppu_guard_page_rearm(a, strstr(cmd, " rw") != NULL);
            dbg_printf("  guard on 0x%08X%c", a, 10);
        } else if (!strcmp(verb, "setenv")) {
            /* Turn a diagnostic on mid-run, e.g. a frame dump once a level is
             * up. Only knobs the code re-reads with getenv() see the change. */
            char kv[256] = {0};
            sscanf(cmd, "%*s %255s", kv);
            char* eq = strchr(kv, '=');
            if (eq) { *eq = 0; cached_setenv(kv, eq + 1); dbg_printf("  %s=%s%c", kv, eq + 1, 10); }
            else dbg_printf("  usage: setenv K=V%c", 10);
        } else if (!strcmp(verb, "knobs")) {
            char pfx[64] = {0};
            sscanf(cmd, "%*s %63s", pfx);
            dbg_knobs(pfx);
        } else {
            dbg_printf("  ? '%s' -- try 'help'%c", verb, 10);
        }

        /* End marker: a driver script waits for this rather than sleeping. */
        if (s_dbg_out) { fprintf(s_dbg_out, "[dbg] done%c", 10); fclose(s_dbg_out); s_dbg_out = NULL; }
    }
    return 0;
}

/* Profile sessions: F11 in the game window (or the console's `profile`)
 * starts one, the next press stops it. Files go to PROF_DIR (default
 * RSX_HOTKEY_DIR, else the current directory) as prof_NNN_*:
 *   _frames.txt   one line per present: interval, render_frame and its
 *                 phases, draws, texture uploads, pipelines, shader compiles
 *   _summary.txt  fps, 1% low, intervals over the game's 36.3 ms limit, skip
 *                 frames, and the worst presents with where their time went
 *   _threads.txt  CPU per thread every second and over the session, and the
 *                 console `waits` report (what each guest thread waited on)
 * The window caption says when a session is recording. */
extern "C" volatile long g_rsx_prof_toggle;
extern "C" void rsx_prof_begin(const char* prefix);
extern "C" int  rsx_prof_end(char* digest, size_t cap);
extern "C" void rsx_prof_title(const char* note);
#if defined(PS3RECOMP_RSX_HAL) && (defined(_WIN32) || defined(PS3RECOMP_RSX_D3D12_VKD3D) || defined(__APPLE__) || defined(__ANDROID__))
/* Built with the portable renderer: the session is the picked renderer's. */
#  define rsx_prof_begin rsx_out_prof_begin
#  define rsx_prof_end   rsx_out_prof_end
#  define rsx_prof_title rsx_out_prof_title
#endif

struct ProfThr { DWORD tid; ULONGLONG t; };
static int prof_threads(ProfThr* a, int max)
{
    int n = 0;
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te; te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != pid || n >= max) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME c, e, k, u;
        if (GetThreadTimes(h, &c, &e, &k, &u)) {
            a[n].tid = te.th32ThreadID;
            a[n].t = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) +
                     ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
            n++;
        }
        CloseHandle(h);
    } while (Thread32Next(snap, &te));
    CloseHandle(snap);
    return n;
}

/* A guest thread's name, else the host thread's start function (cached). */
static void prof_thread_name_uncached(DWORD tid, char* out, size_t cap);
static void prof_thread_name(DWORD tid, char* out, size_t cap)
{
    for (int g = 0; g < PPU_THREAD_MAX; g++)   /* named after it was first seen, too */
        if (g_ppu_threads[g].state != PPU_THREAD_STATE_FREE && g_ppu_threads[g].host_tid == tid) {
            snprintf(out, cap, "ppu %d %.24s", g + 1, g_ppu_threads[g].name); return; }
    /* Resolving a start function reads the link map: once per thread. */
    static struct { DWORD tid; char nm[64]; } c[512]; static int nc = 0;
    for (int i = 0; i < nc; i++)
        if (c[i].tid == tid) { snprintf(out, cap, "%s", c[i].nm); return; }
    prof_thread_name_uncached(tid, out, cap);
    if (nc < 512) { c[nc].tid = tid; snprintf(c[nc].nm, sizeof c[nc].nm, "%s", out); nc++; }
}
static void prof_thread_name_uncached(DWORD tid, char* out, size_t cap)
{
    snprintf(out, cap, "host %lu", (unsigned long)tid);
    typedef LONG (WINAPI *NtQIT)(HANDLE, int, PVOID, ULONG, PULONG);
    static NtQIT qit = (NtQIT)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h || !qit) { if (h) CloseHandle(h); return; }
    PVOID sa = NULL; qit(h, 9 /* ThreadQuerySetWin32StartAddress */, &sa, sizeof sa, NULL);
    CloseHandle(h);
    const uintptr_t exe = (uintptr_t)GetModuleHandleA(NULL);
    if ((uintptr_t)sa - exe < 0x40000000u) {
        uint64_t rv = (uint64_t)((uintptr_t)sa - exe); char nm[1][48];
        map_names(&rv, 1, nm);
        snprintf(out, cap, "%.40s", nm[0]);
    } else {
        HMODULE m = NULL; char mod[MAX_PATH] = "";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)sa, &m) && m)
            GetModuleFileNameA(m, mod, sizeof mod);
        const char* b = strrchr(mod, '\\'); b = b ? b + 1 : mod;
        snprintf(out, cap, "(%s thread)", *b ? b : "dll");
    }
}

/* CPU of each thread between two snapshots, busiest first, as "name cpu%". */
static double prof_cpu_lines(FILE* f, const ProfThr* a, int na, const ProfThr* b, int nb,
                             double wall_ms, int rows, int one_line)
{
    struct D { DWORD tid; double ms; } d[512]; int nd = 0;
    double tot = 0;
    for (int i = 0; i < nb && nd < 512; i++) {
        ULONGLONG t0 = 0;
        for (int j = 0; j < na; j++) if (a[j].tid == b[i].tid) { t0 = a[j].t; break; }
        const double ms = (double)(b[i].t - t0) / 10000.0;
        if (ms <= 0) continue;
        d[nd].tid = b[i].tid; d[nd].ms = ms; nd++; tot += ms;
    }
    for (int i = 1; i < nd; i++) for (int j = i; j > 0 && d[j].ms > d[j - 1].ms; j--)
        { D t = d[j]; d[j] = d[j - 1]; d[j - 1] = t; }
    if (one_line) fprintf(f, "cores %5.2f |", tot / wall_ms);
    for (int i = 0; i < nd && i < rows; i++) {
        if (d[i].ms < wall_ms * 0.01) break;
        char nm[64]; prof_thread_name(d[i].tid, nm, sizeof nm);
        if (one_line) fprintf(f, " %s %.0f%%", nm, 100.0 * d[i].ms / wall_ms);
        else fprintf(f, "  %6.1f%%  %s%c", 100.0 * d[i].ms / wall_ms, nm, 10);
    }
    if (one_line) fprintf(f, "%c", 10);
    return tot / wall_ms;
}

static DWORD WINAPI profile_thread(LPVOID)
{
    enum { MAXT = 512 };
    static ProfThr first[MAXT], prev[MAXT], cur[MAXT];
    int nfirst = 0, nprev = 0;
    long seen = g_rsx_prof_toggle;
    int on = 0, num = 0;
    char prefix[MAX_PATH] = "";
    FILE* tf = NULL;
    ULONGLONG t0 = 0, tlast = 0;
    uint64_t w0 = 0;
    for (;;) {
        Sleep(100);
        const long tg = g_rsx_prof_toggle;
        if (tg != seen) {
            seen = tg;
            if (!on) {
                const char* dir = getenv("PROF_DIR");
                if (!dir || !*dir) dir = getenv("RSX_HOTKEY_DIR");
                if (!dir || !*dir) dir = ".";
                CreateDirectoryA(dir, NULL);
                for (num = 1; num < 1000; num++) {
                    char probe[MAX_PATH + 32];
                    snprintf(probe, sizeof probe, "%s/prof_%03d_summary.txt", dir, num);
                    if (GetFileAttributesA(probe) == INVALID_FILE_ATTRIBUTES) break;
                }
                snprintf(prefix, sizeof prefix, "%s/prof_%03d", dir, num);
                char tp[MAX_PATH + 32]; snprintf(tp, sizeof tp, "%s_threads.txt", prefix);
                tf = fopen(tp, "w");
                if (tf) fprintf(tf, "CPU per thread each second (%% of one core)%c", 10);
                memset(g_waits, 0, sizeof(ppu_waits_ent) * PPU_WAITS_N);
                g_waits_dropped = 0;
                w0 = ppu_waits_now();
                g_waits_armed = 1;
                nfirst = nprev = prof_threads(first, MAXT);
                memcpy(prev, first, sizeof(ProfThr) * nfirst);
                t0 = tlast = GetTickCount64();
                rsx_prof_begin(prefix);
                char note[64]; snprintf(note, sizeof note, "  [profiling #%d - F11 stops]", num);
                rsx_prof_title(note);
                fprintf(stderr, "[prof] #%d started -> %s_*%c", num, prefix, 10);
                on = 1;
            } else {
                g_waits_armed = 0;
                LARGE_INTEGER f; QueryPerformanceFrequency(&f);
                const double win_ms = (double)(ppu_waits_now() - w0) * 1000.0 / (double)f.QuadPart;
                char digest[256] = "";
                const int n = rsx_prof_end(digest, sizeof digest);
                if (tf) {
                    const int nc = prof_threads(cur, MAXT);
                    const double wall = (double)(GetTickCount64() - t0);
                    fprintf(tf, "%cover the session (%.1f s):%c", 10, wall / 1000.0, 10);
                    const double cores = prof_cpu_lines(tf, first, nfirst, cur, nc, wall, 24, 0);
                    fprintf(tf, "  %.2f cores busy on average%c%c", cores, 10, 10);
                    fprintf(tf, "what each guest thread waited on (console `waits`):%c", 10);
                    s_dbg_redirect = tf;
                    dbg_waits_report(win_ms, 40);
                    s_dbg_redirect = NULL;
                    fclose(tf); tf = NULL;
                }
                rsx_prof_title("");
                fprintf(stderr, "[prof] #%d stopped: %d presents; %s -> %s_*%c", num, n, digest, prefix, 10);
                on = 0;
            }
        }
        if (on && tf && GetTickCount64() - tlast >= 1000) {
            const ULONGLONG now = GetTickCount64();
            const int nc = prof_threads(cur, MAXT);
            fprintf(tf, "t=%5.1f ", (now - t0) / 1000.0);
            prof_cpu_lines(tf, prev, nprev, cur, nc, (double)(now - tlast), 6, 1);
            memcpy(prev, cur, sizeof(ProfThr) * nc); nprev = nc;
            tlast = now;
            fflush(tf);
        }
    }
    return 0;
}

/* ---- ps3_diag_report: the runtime's part of a port's problem report ----
 * What the console's stat, cpu, waits, threads, spu, spuhist and knobs would
 * say, in one go, into `out`: mostly for a report of a hang, from a player
 * who has no console. CPU and waits are sampled over the same sample_sec
 * seconds (at least 1), so the call takes that long. Thread names, counters
 * and guest and host addresses only, never guest memory: the report is
 * posted publicly and must hold nothing of the game. One at a time; a
 * console command running meanwhile may print into it. Any thread but a
 * guest one (it suspends threads). */
extern "C" void ps3_diag_report(FILE* out, unsigned sample_sec)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    if (!out) return;
    if (!sample_sec) sample_sec = 1;
    AcquireSRWLockExclusive(&lock);
    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&ps3_diag_report, &self);
    s_dbg_redirect = out;

    dbg_report_head();

    dbg_printf("%c--- CPU per host thread over %u s ---%c", 10, sample_sec, 10);
    memset(g_waits, 0, sizeof(ppu_waits_ent) * PPU_WAITS_N);
    g_waits_dropped = 0;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    dbg_gpu_times_start();
    const dbg_fifo_snap fifo0 = dbg_fifo_snapshot();
    const uint64_t w0 = ppu_waits_now();
    g_waits_armed = 1;
    dbg_cpu(sample_sec);
    g_waits_armed = 0;
    const double win_ms = (double)(ppu_waits_now() - w0) * 1000.0 / (double)f.QuadPart;
    const dbg_fifo_snap fifo1 = dbg_fifo_snapshot();
    g_rsx_gpu_times_want = 0;
    Sleep(100);   /* calls in flight at the close land */
    dbg_printf("%c--- calls each guest thread finished in that time (a call still blocked is not here) ---%c", 10, 10);
    dbg_waits_report(win_ms, 30);

    dbg_fifo_report(fifo0, fifo1);

    dbg_printf("%c--- host threads ---%c", 10, 10);
    dump_threads("report", self, 0);
    dbg_printf("%c--- SPU history, the last 60 events ---%c", 10, 10);
    dbg_spuhist(0, 60);
    dbg_printf("%c--- diagnostic knobs set ---%c", 10, 10);
    dbg_knobs(NULL);

    s_dbg_redirect = NULL;
    fflush(out);
    ReleaseSRWLockExclusive(&lock);
}

static DWORD WINAPI hang_watchdog(LPVOID)
{
    HMODULE self = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&hang_watchdog, &self);
    /* ponytail: two fixed samples cover a boot wedge, but a hang that happens
     * minutes in (e.g. after a level load) needs them moved. WATCHDOG_AT="a,b"
     * gives the two sample times in seconds. */
    int t1 = 8, t2 = 15;
    { const char* e = getenv("WATCHDOG_AT"); int a = 0, b = 0;
      if (e && sscanf(e, "%d,%d", &a, &b) == 2 && a > 0 && b > a) { t1 = a; t2 = b; } }
    char lbl[64];
    Sleep((DWORD)t1 * 1000);
    snprintf(lbl, sizeof lbl, "%ds sample", t1); dump_threads(lbl, self, 1);
    Sleep((DWORD)(t2 - t1) * 1000);
    snprintf(lbl, sizeof lbl, "%ds sample", t2); dump_threads(lbl, self, 1);

    /* A hang after the game's first frame: no new frame for PS3_FREEZE_SNAPSHOT
     * seconds (default 10; 0 = off) puts one ps3_diag_report in the log, so the
     * log of a game the player then closes still says where it stopped. Seconds
     * are counted here, one a second, so a PC that slept does not count. */
    int freeze_s;
    { const char* e = getenv("PS3_FREEZE_SNAPSHOT"); freeze_s = e && *e ? atoi(e) : 10; }
    if (freeze_s <= 0) return 0;
    unsigned seen = (unsigned)g_frames_presented;
    int stuck = 0, reported = 0;
    ULONGLONG prev = GetTickCount64();
    for (;;) {
        Sleep(1000);
        const ULONGLONG now = GetTickCount64();
        const int jumped = now - prev > 5000;   /* (the PC slept, or the process was stopped) */
        prev = now;
        const unsigned frames = (unsigned)g_frames_presented;
        if (frames != seen || !frames || jumped) {
            if (reported && frames != seen)
                fprintf(stderr, "[freeze] new frames again, after about %d s without one%c", stuck, 10);
            seen = frames;
            stuck = 0;
            reported = 0;
            continue;
        }
        if (++stuck < freeze_s || reported) continue;
        reported = 1;
        fprintf(stderr, "[freeze] no new frame for %d s: a snapshot for problem reports follows%c", stuck, 10);
        ps3_diag_report(stderr, 2);
        fprintf(stderr, "[freeze] end of the snapshot%c", 10);
    }
    return 0;
}
#else
/* ---- ps3_diag_report off Windows ----
 * The same report less what needs a debugger's hold on other threads (the
 * host threads' stacks, each thread's hot function). It was one line until
 * the Linux report of Demon's Souls issue #502 (game sounds seconds late):
 * nothing in it could say which thread waited on what. */

/* The CPU table: each thread's time on a CPU over `sec` seconds and its time
 * ready to run with no CPU free (the kernel's own counts, plat_thread_times),
 * the most of both first. A thread that answers late while it waited long for
 * a CPU was held up by the others; one that waited little, by what it waited
 * on. runs/s is how often it was put on a CPU, and wait/run its wait each
 * time: up to a few hundred microseconds is about what a CPU takes to wake;
 * milliseconds, a CPU busy with other work. The line above the table has the
 * whole machine (plat_system_cpu): CPUs busy beyond this process's are other
 * programs'. Each thread by the name the kernel has for it: a guest thread's
 * host thread carries the guest thread's name, an SPU group's its group's,
 * cut to 15 characters (the main thread keeps the program's). On macOS Mach
 * counts only the time on a CPU: waited% and wait/run show "-", runs/s too,
 * and the ids are Mach's thread ids. */
static void dbg_cpu_posix(unsigned sec)
{
    enum { MAXT = 512, ROWS = 32 };
    static long tid[MAXT];
    static uint64_t run0[MAXT], wait0[MAXT], run1[MAXT], wait1[MAXT], runs0[MAXT], runs1[MAXT];
    static int kind[MAXT], ord[MAXT], counted[MAXT];
    const int nt = plat_threads_list(tid, MAXT);
    for (int i = 0; i < nt; i++) {
        kind[i] = plat_thread_times(tid[i], &run0[i], &wait0[i]);
        counted[i] = plat_thread_runs(tid[i], &runs0[i]);
    }
    uint64_t sb0 = 0, st0 = 0, sb1 = 0, st1 = 0;
    const int cpus = plat_system_cpu(&sb0, &st0);
    const int64_t t0 = plat_clock_now();
    plat_sleep_us((uint64_t)sec * 1000000u);
    const double wall_ns = (double)(plat_clock_now() - t0) * 1e9 / (double)plat_clock_freq();
    const int cpus1 = plat_system_cpu(&sb1, &st1);
    if (nt <= 0) { dbg_printf("  (not on this platform yet)%c", 10); return; }
    int n = 0, waits_known = 1;
    double busy = 0;
    for (int i = 0; i < nt; i++) {
        if (!kind[i] || plat_thread_times(tid[i], &run1[i], &wait1[i]) != kind[i]) continue;   /* gone */
        if (counted[i] && !plat_thread_runs(tid[i], &runs1[i])) counted[i] = 0;
        if (kind[i] < 2) waits_known = 0;
        busy += (double)(run1[i] - run0[i]);
        ord[n++] = i;
    }
    for (int a = 1; a < n; a++)   /* most time on a CPU plus waiting for one first */
        for (int b = a; b > 0; b--) {
            const int x = ord[b], y = ord[b - 1];
            if ((run1[x] - run0[x]) + (wait1[x] - wait0[x]) <= (run1[y] - run0[y]) + (wait1[y] - wait0[y])) break;
            ord[b] = y; ord[b - 1] = x;
        }
    dbg_printf("  %d threads, %.2f cores busy over %.1f s (cpu%% and waited%% = of one core)%s%c", n,
               busy / wall_ns, wall_ns / 1e9, waits_known ? "" : "; this kernel does not count waits", 10);
    if (cpus > 0 && cpus1 == cpus && st1 > st0 && sb1 >= sb0) {
        const double all = (double)(sb1 - sb0) / (double)(st1 - st0) * cpus, ours = busy / wall_ns;
        dbg_printf("  the whole machine: %.2f of its %d CPUs busy, so other programs about %.2f%c", all, cpus,
                   all > ours ? all - ours : 0.0, 10);
    }
    dbg_printf("  %-7s %6s %8s %7s %9s  %s%c", "host", "cpu%", "waited%", "runs/s", "wait/run", "thread", 10);
    for (int r = 0; r < n && r < ROWS; r++) {
        const int i = ord[r];
        const double cpu = 100.0 * (double)(run1[i] - run0[i]) / wall_ns;
        const double waited = 100.0 * (double)(wait1[i] - wait0[i]) / wall_ns;
        if (cpu + waited < 0.5) break;
        char nm[32], who[64];
        snprintf(who, sizeof who, "%s%s", plat_thread_name(tid[i], nm, sizeof nm) ? nm : "?",
                 tid[i] == plat_main_thread_id() ? " (the main thread)" : "");
        char wcol[16], rcol[16], pcol[16];
        if (kind[i] == 2) snprintf(wcol, sizeof wcol, "%.1f", waited);
        else snprintf(wcol, sizeof wcol, "-");
        const uint64_t runs = counted[i] && runs1[i] >= runs0[i] ? runs1[i] - runs0[i] : 0;
        if (runs) {
            const double per_us = (double)(wait1[i] - wait0[i]) / (double)runs / 1e3;
            snprintf(rcol, sizeof rcol, "%.0f", (double)runs * 1e9 / wall_ns);
            if (kind[i] != 2) snprintf(pcol, sizeof pcol, "-");
            else if (per_us < 1000.0) snprintf(pcol, sizeof pcol, "%.0f us", per_us);
            else snprintf(pcol, sizeof pcol, "%.1f ms", per_us / 1e3);
        } else {
            snprintf(rcol, sizeof rcol, "-");
            snprintf(pcol, sizeof pcol, "-");
        }
        dbg_printf("  %-7ld %6.1f %8s %7s %9s  %s%c", tid[i], cpu, wcol, rcol, pcol, who, 10);
    }
}

/* As the Windows one above says, with the CPU table above; the calls each
 * guest thread finished are counted over the same seconds. */
extern "C" void ps3_diag_report(FILE* out, unsigned sample_sec)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!out) return;
    if (!sample_sec) sample_sec = 1;
    pthread_mutex_lock(&lock);
    s_dbg_redirect = out;

    dbg_report_head();

    dbg_printf("%c--- CPU per host thread over %u s (waited: ready to run, with no CPU free) ---%c", 10,
               sample_sec, 10);
    memset(g_waits, 0, sizeof(ppu_waits_ent) * PPU_WAITS_N);
    g_waits_dropped = 0;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    dbg_gpu_times_start();
    const dbg_fifo_snap fifo0 = dbg_fifo_snapshot();
    const uint64_t w0 = ppu_waits_now();
    g_waits_armed = 1;
    dbg_cpu_posix(sample_sec);
    g_waits_armed = 0;
    const double win_ms = (double)(ppu_waits_now() - w0) * 1000.0 / (double)f.QuadPart;
    const dbg_fifo_snap fifo1 = dbg_fifo_snapshot();
    g_rsx_gpu_times_want = 0;
    Sleep(100);   /* calls in flight at the close land */
    dbg_printf("%c--- calls each guest thread finished in that time (a call still blocked is not here) ---%c", 10, 10);
    dbg_waits_report(win_ms, 30);
    dbg_fifo_report(fifo0, fifo1);

    dbg_printf("%c--- SPU history, the last 60 events ---%c", 10, 10);
    dbg_spuhist(0, 60);
    dbg_printf("%c--- diagnostic knobs set ---%c", 10, 10);
    int n = 0;
    for (char** e = environ; e && *e; e++)
        if (dbg_knob_shown(*e, NULL)) { dbg_printf("  %s%c", *e, 10); n++; }
    dbg_printf("  (%d set; docs/DIAGNOSTICS.md lists all of them)%c", n, 10);

    s_dbg_redirect = NULL;
    fflush(out);
    pthread_mutex_unlock(&lock);
}
#endif

/* The flat VM treats every address as valid RAM, so it must span every region
 * the PS3 memory map uses. The game's heap maps at 0x20000000+ and reaches
 * ~0x50000000, but sys_ppu_thread_create allocates thread stacks in the PS3
 * stack region at 0xD0000000-0xDFFFFFFF (vm.h: VM_STACK_BASE). Without covering
 * that, every spawned thread's stack access is OOB (reads 0 / writes dropped)
 * and the thread crashes. Size to include the stack region: ~3.75 GB, lazily
 * committed by the OS (only touched pages are backed). */
#define VM_SIZE    0x100010000ull /* full 32-bit guest space + 64K guard (top-edge reads), demand-committed */
#define STACK_TOP  0x0FF00000u   /* main-thread stack, below the 0x10000000 segment */

#ifdef _WIN32
/* Demand-paging for the flat VM: reserve the full 4 GB guest space up front (no
 * commit cost) and commit each 64 KB page on first access. This makes EVERY
 * 32-bit guest offset valid -- a garbage guest pointer reads as zero instead of
 * crashing the process (essential now that the recompiled engine runs deep and
 * worker threads touch incomplete state). Out-of-arena faults fall through to
 * the crash reporter. */
/* Guard-page-violation reporter: STATUS_GUARD_PAGE_VIOLATION (0x80000001)
 * bypasses every ACCESS_VIOLATION-only handler and kills the process SILENTLY
 * (observed the moment the Bink SPU decoder first really ran). Log full context
 * before letting the chain continue. */
static LONG WINAPI guard_report_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == 0x80000001u /*STATUS_GUARD_PAGE_VIOLATION*/) {
        static LONG s_n = 0;
        if (s_n < 8 && InterlockedIncrement(&s_n) <= 8) {
            char* mbase = (char*)GetModuleHandleA(NULL);
            fprintf(stderr, "\n[GUARDVIOLATION] tid=%lu %s fault=0x%llX rip-rva=0x%llX\n",
                    GetCurrentThreadId(),
                    ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read",
                    (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1],
                    (unsigned long long)((char*)ep->ExceptionRecord->ExceptionAddress - mbase));
            void* fr[24]; USHORT n = RtlCaptureStackBackTrace(0, 24, fr, NULL);
            fprintf(stderr, "[GUARDVIOLATION] bt-rva:");
            for (USHORT i = 0; i < n; i++)
                fprintf(stderr, " %llX", (unsigned long long)((char*)fr[i] - mbase));
            fprintf(stderr, "\n"); fflush(stderr);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base  = (uintptr_t)vm_base;
        if (vm_base && fault >= base && fault < base + VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* The 4 GB guest space, reserved with RSX local memory [0xC0000000,
 * 0xD0000000) as an allocation of its own. The D3D12 backend opens a GPU heap
 * on that range (OpenExistingHeapFromAddress maps a whole allocation, all of
 * it committed), so the colour write-back goes straight from the GPU into
 * guest memory. The addresses are the same either way. Without placeholders
 * (VirtualAlloc2: Windows 10 1803 and later) it is one reservation, as before,
 * and the backend stores on the CPU.
 *
 * Either way it goes on a 4 GB boundary, as the POSIX branch in main and
 * vm_init (vm.h) place it. GUEST_EA (libs/guest_struct.h) turns a host
 * pointer back into a guest address by keeping its low 32 bits, and the HLE's
 * string helpers (savedata_host_str and the like) take a value below 4 GB for
 * a guest address. A reservation with no address asked for promises neither.
 * In a test it went at 0x2556BAD0000: above 4 GB, off any boundary. With the
 * process's allocations not randomized (bottom-up ASLR off, for one process
 * or the whole PC), it went at 0x7FFF0000. There a guest string's host
 * address is below 4 GB, so cellSaveDataAutoSave2's name, translated twice,
 * pointed elsewhere, and Demon's Souls could never write a new save. */
extern "C" uint32_t vm_rsx_local_base(void);   /* runtime/memory/vm.h */
extern "C" uint32_t vm_rsx_local_size(void);
extern "C" uint32_t vm_rsx_local_wb_size(void);

static uint8_t* vm_reserve(void)
{
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000
#define MEM_REPLACE_PLACEHOLDER  0x00004000
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
    typedef PVOID (WINAPI *va2_fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
    /* RSX local memory is a reservation of its own: 0xC0000000-0xD0000000, or from lower down with PS3_LOCAL_MB
     * (vm.h). The GPU write-back maps its first part, at most 256 MB (vm_rsx_local_wb_size), which commits every
     * page there, so a bigger local memory is two: that part, and the rest, committed only on first touch. */
    const uint64_t lo = vm_rsx_local_base(), n = vm_rsx_local_size(), A = 0x100000000ull;
    const uint64_t w = vm_rsx_local_wb_size();
    va2_fn va2 = (va2_fn)(void*)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "VirtualAlloc2");
    /* A placeholder 4 GB bigger than needed. The part on the boundary is
     * kept, and the head and the tail go back. A placeholder splits and frees
     * in parts, so nothing else can take the address in between. */
    uint8_t* b = NULL;
    if (uint8_t* raw = va2 ? (uint8_t*)va2(NULL, NULL, VM_SIZE + A, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                           PAGE_NOACCESS, NULL, 0) : NULL) {
        uint8_t* at = (uint8_t*)(((uintptr_t)raw + A - 1u) & ~(uintptr_t)(A - 1u));
        if ((at == raw || (VirtualFree(raw, (SIZE_T)(at - raw), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
                           VirtualFree(raw, 0, MEM_RELEASE))) &&
            VirtualFree(at, VM_SIZE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
            VirtualFree(at + VM_SIZE, 0, MEM_RELEASE))
            b = at;
        else {   /* give back whatever is left (a piece not made fails harmlessly) */
            VirtualFree(raw, 0, MEM_RELEASE);
            VirtualFree(at, 0, MEM_RELEASE);
            VirtualFree(at + VM_SIZE, 0, MEM_RELEASE);
        }
    }
    if (b && VirtualFree(b, lo + n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
        VirtualFree(b, lo, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
        (w == n || VirtualFree(b + lo, w, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) &&
        va2(NULL, b, lo, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) &&
        va2(NULL, b + lo, w, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) &&
        (w == n || va2(NULL, b + lo + w, n - w, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0)) &&
        va2(NULL, b + lo + n, VM_SIZE - lo - n, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0))
        return b;
    if (b) {   /* a step failed: give back the pieces (a base not made yet fails harmlessly) */
        VirtualFree(b, 0, MEM_RELEASE);
        VirtualFree(b + lo, 0, MEM_RELEASE);
        if (w != n) VirtualFree(b + lo + w, 0, MEM_RELEASE);
        VirtualFree(b + lo + n, 0, MEM_RELEASE);
    }
    /* One reservation: see where a 4 GB larger one lands, give it back and
     * take the boundary inside it. Another allocation could take that address
     * in between, hence the tries. Anywhere at all is the last resort. */
    for (int i = 0; i < 8; i++) {
        uint8_t* probe = (uint8_t*)VirtualAlloc(NULL, VM_SIZE + A, MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) break;
        uint8_t* at = (uint8_t*)(((uintptr_t)probe + A - 1u) & ~(uintptr_t)(A - 1u));
        VirtualFree(probe, 0, MEM_RELEASE);
        if (uint8_t* r = (uint8_t*)VirtualAlloc(at, VM_SIZE, MEM_RESERVE, PAGE_READWRITE)) return r;
    }
    return (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
}
#endif

/* PS3_PIDFILE=<path>: append this process id, so a test script can stop
 * the instances it started without touching any other copy running.
 * EXIT_AFTER_MS=<n>: a hard stop for test runs, from inside the process,
 * so a probe does not need an external timeout to end. */
static void start_test_stops(void)
{
    if (const char* pf = getenv("PS3_PIDFILE")) {
        if (FILE* f = fopen(pf, "a")) { fprintf(f, "%lu\n", (unsigned long)GetCurrentProcessId()); fclose(f); }
    }
    if (const char* e = getenv("EXIT_AFTER_MS")) {
        static DWORD s_after; s_after = (DWORD)atoi(e);
        CloseHandle(CreateThread(NULL, 0, [](LPVOID) -> DWORD {
            Sleep(s_after);
            ps3_exit_now("EXIT_AFTER_MS");
            Sleep(INFINITE);
            return 0; }, NULL, 0, NULL));
    }
}

#if defined(__APPLE__)
/* macOS runs windows on the first thread only: the body below goes to a
 * thread of its own, and the first thread runs the game window's (plat.h,
 * plat_main). */
static int boot_main(int argc, char** argv);
int main(int argc, char** argv) { return plat_main(boot_main, argc, argv); }
static int boot_main(int argc, char** argv)
#elif defined(__ANDROID__)
/* The host is libmain.so: SDL's Java glue calls SDL_main on a Java thread (docs/200). The log and the folders'
 * defaults come first; the game's ELF is DES_ANDROID_ELF when no argument names one; then the body goes to a thread
 * with a big stack (plat.h, plat_main). */
static int boot_main(int argc, char** argv);
extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv)
{
    plat_android_start();
    static char* args[3];
    const char* elf = getenv("DES_ANDROID_ELF");
    if (argc <= 1 && elf && *elf) {
        args[0] = argc > 0 ? argv[0] : (char*)"libmain.so";
        args[1] = (char*)elf;
        args[2] = NULL;
        argc = 2;
        argv = args;
    }
    return plat_main(boot_main, argc, argv);
}
static int boot_main(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
#ifdef _WIN32
    /* A DLL loaded by name comes from this program's folder or System32 only, never from the working folder or
     * PATH. First, before the title can load anything. */
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#endif
    /* The title first: it may supply the ELF, want the window alone, or end here. */
    const int launch = ps3_title_launch(&argc, &argv);
    if (launch >= 0) return launch;
    s_window_only = launch == PS3_LAUNCH_WINDOW;
    /* <PPU ELF> [--username NAME] [--psnr host[:port]], flags in any order. */
    const char* elf = NULL;
    const char* username = NULL;
    const char* psnr = NULL;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char** flag = !strncmp(a, "--username", 10) ? &username
                          : !strncmp(a, "--psnr", 6)      ? &psnr : NULL;
        if (!flag) { if (!elf) elf = a; continue; }
        const char* eq = strchr(a, '=');
        if (eq) *flag = eq + 1;
        else if (i + 1 < argc) *flag = argv[++i];
    }
    if (!elf && !s_window_only) {
        printf("usage: %s <PPU ELF> [--username NAME] [--psnr host[:port]]\n", argv[0]);
        return 2;
    }
    if (!s_window_only) np_psnr_setup(username, psnr);

#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
    timeBeginPeriod(1);   /* 1ms timer resolution: the default ~15.6ms granularity
                           * inflates every sub-15ms wait (the game's event polls,
                           * usleeps) and throttled the whole title. */
    /* PS3_PRIORITY=below|idle|normal and PS3_AFFINITY=<hex cpu mask>: keep a
     * spinning or hung title from starving the rest of the machine during
     * test runs. Unset leaves the process as the OS started it. */
    { const char* pr = getenv("PS3_PRIORITY");
      if (pr && *pr) {
          DWORD cls = !_stricmp(pr, "idle")  ? IDLE_PRIORITY_CLASS :
                      !_stricmp(pr, "below") ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
          SetPriorityClass(GetCurrentProcess(), cls);
      }
      const char* af = getenv("PS3_AFFINITY");
      /* "all" is no limit. Parsed as hex it was 0xA (strtoull stops at the
       * 'l'): two logical CPUs, and every sleep in the title overran. */
      if (af && *af && _stricmp(af, "all")) {
          DWORD_PTR want = (DWORD_PTR)strtoull(af, 0, 16), proc = 0, sys = 0;
          if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && (want & sys))
              SetProcessAffinityMask(GetCurrentProcess(), want & sys);
      }
      if ((pr && *pr) || (af && *af))
          fprintf(stderr, "[boot] priority=%s affinity=%s\n", pr ? pr : "-", af ? af : "-"); }
    SetUnhandledExceptionFilter(ydkj_crash_filter);
    AddVectoredExceptionHandler(0 /*last*/, [](EXCEPTION_POINTERS* ep)->LONG{
        if (ep->ExceptionRecord->ExceptionCode == 0xC00000FDu /*STACK_OVERFLOW*/) {
            fprintf(stderr,"\n[STACKOVERFLOW] infinite recursion detected; backtrace (RVAs):\n");
            HMODULE mod=GetModuleHandleA(0); void* fr[62]; USHORT n=RtlCaptureStackBackTrace(0,62,fr,0);
            for(USHORT i=0;i<n;i++) fprintf(stderr," %llX",(unsigned long long)((char*)fr[i]-(char*)mod));
            fprintf(stderr,"\n"); fflush(stderr); ExitProcess(7);
        }
        return EXCEPTION_CONTINUE_SEARCH; });
    { ULONG g=256*1024; SetThreadStackGuarantee(&g); }  /* reserve stack so the SO handler can run */
    signal(SIGABRT, ydkj_abort_handler);
    setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: don't lose prints on kill */
#endif

    /* Flat VM: one host buffer, guest addr -> vm_base + addr. This maps the
     * FULL 32-bit guest space uniformly (page 0, the 0x60000000..0xD0000000
     * range, everything) -- which native-VA mapping can't on Windows, because
     * the OS reserves the low 64 KB and DLLs occupy parts of the mid range.
     * On real PS3 those addresses are RAM, and the game writes to them (its
     * null-object inits land on page 0); calloc backs them so the game runs.
     * HLE functions that take guest pointers must translate via vm_base /
     * vm_write* (which also byte-swap) -- a raw *guest_ptr would deref the host
     * buffer's offset incorrectly. */
#ifdef _WIN32
    /* Reserve the full 4 GB guest space; pages commit on first touch via the VEH. */
    AddVectoredExceptionHandler(1, guard_report_veh);  /* diagnose 0x80000001 silent deaths */
    AddVectoredExceptionHandler(1, vm_commit_veh);
    vm_base = vm_reserve();
    ppu_vm_size = 0;   /* full 32-bit space backed -> OOB guard unnecessary */
#else
    /* The same space, read/write with no swap reserved: the kernel backs a page
     * with zeros when it is first touched, as the handler above commits one on
     * Windows. On a 4 GB boundary, which a host pointer's truncation to a guest
     * address depends on (vm.h), by mapping 4 GB more and giving back both ends.
     * It was calloc'd: no alignment past malloc's own, so the low 32 bits were
     * never zero, and every vm_commit failed (mprotect on an address off a page
     * boundary), so every sys_memory_allocate returned ENOMEM. */
    {
        const size_t align = 0x100000000ull;
        uint8_t* raw = (uint8_t*)mmap(NULL, (size_t)VM_SIZE + align, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (raw != (uint8_t*)MAP_FAILED) {
            uint8_t* at = (uint8_t*)(((uintptr_t)raw + align - 1u) & ~(uintptr_t)(align - 1u));
            uint8_t* end = raw + (size_t)VM_SIZE + align;
            if (at > raw) munmap(raw, (size_t)(at - raw));
            if (end > at + VM_SIZE) munmap(at + VM_SIZE, (size_t)(end - (at + VM_SIZE)));
            vm_base = at;
        }
    }
    ppu_vm_size = 0;   /* full 32-bit space backed, as on Windows */
#endif
    if (!vm_base) { printf("vm alloc failed\n"); return 1; }
    printf("[vm] guest memory at %p%s\n", (void*)vm_base, ((uintptr_t)vm_base & 0xFFFFFFFFu)
           ? ", off a 4 GB boundary: host pointers into it lose their guest address" : "");
    if (s_window_only) {
        /* The window alone (ps3_title_launch): the title's init, then only the
         * present thread, which ends the process when the window closes. The
         * guest space stays reserved, as that thread finds it before a boot. */
        ps3_title_window_only_init();
        CreateThread(NULL, 4u * 1024 * 1024, vblank_ticker, NULL, 0, NULL);
        start_test_stops();
        for (;;) Sleep(INFINITE);
    }
#ifdef PS3_GAME_SPLIT
    /* The lifted code is a DLL (ps3emu/game_module.h): load it before anything
     * reads the function table, once vm_base is set. */
    if (ps3_game_load() != 0) { printf("game module load failed\n"); return 1; }
#endif

    derive_vfs_root(elf);
    printf("[boot] VFS root: %s\n", ppu_vfs_root);

    /* Real title id, from the game's own PARAM.SFO. cellGame has been able to
     * read this since 2026-06-21, but only a title's own main() ever called it,
     * so every port that moved to this harness silently kept the BLES00000
     * placeholder -- and that id is what cellGame / cellSaveData / trophy build
     * their /dev_hdd0/game/<id> paths from, so saves landed in a directory
     * belonging to no title. Same shape as the live-draw engine before 1a050be:
     * a working facility with no caller in the shared harness. Read before the
     * program loads: its patch files (ppu_patch.h) pick patches by the title ID
     * and version. */
    {
        /* PARAM.SFO sits in a different place depending on how the VFS is rooted.
         * A disc-style root has it under PS3_GAME/; a title whose content is
         * opened by RELATIVE path needs the root AT USRDIR, and then PARAM.SFO is
         * one level up instead. Only the first layout was tried, so rooting at
         * USRDIR silently lost the title id and name -- which is how the window
         * caption ended up on its hardcoded fallback. Try each and take the
         * first that exists. */
        static const char* const kSfoLayouts[] = {
            "%s/PS3_GAME/PARAM.SFO",   /* vfs root = disc root      */
            "%s/../PARAM.SFO",         /* vfs root = .../USRDIR     */
            "%s/PARAM.SFO",            /* vfs root = the game dir   */
        };
        char sfo[1100];
        int found = 0;
        for (size_t i = 0; i < sizeof kSfoLayouts / sizeof kSfoLayouts[0]; i++) {
            snprintf(sfo, sizeof sfo, kSfoLayouts[i], ppu_vfs_root);
            FILE* f = ps3_vfs_fopen(sfo, "rb");
            if (f) { fclose(f); found = 1; break; }
        }
        if (!found)
            snprintf(sfo, sizeof sfo, "%s/PS3_GAME/PARAM.SFO", ppu_vfs_root);
        cellGame_init_from_paramsfo(sfo);
        ppu_patch_set_title(found ? cellGame_get_title_id() : "", cellGame_get_app_ver());
    }

    uint32_t entry = ppu_load_elf(elf);
    if (!entry) { printf("load failed\n"); return 1; }

    fprintf(stderr,"[boot-dbg] before ppu_recomp_register\n"); fflush(stderr);
    ppu_recomp_register();   /* lifted function table -> address map */
    ps3_title_options_init(); /* title options (weak no-op by default) */
    fprintf(stderr,"[boot-dbg] after ppu_recomp_register; before ps3_load_prx_modules\n"); fflush(stderr);
#ifndef PS3_GAME_SPLIT
    ps3_load_prx_modules();  /* real system PRX (libsre) -> guest RAM + exports */
#else
    ps3_game_load_prx_modules();   /* the same, from the game module */
#endif
    fprintf(stderr,"[boot-dbg] after prx; before ppu_hle_init\n"); fflush(stderr);
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ppu_sysprx_register();   /* boot-critical CRT (sys_initialize_tls, ...) */
    ppu_fs_register();       /* cellFs VFS over the real game directory */
    fprintf(stderr,"[boot-dbg] before lv2_init_syscalls\n"); fflush(stderr);
    lv2_init_syscalls();     /* real lv2 syscall table (semaphore/memory/fs/...) */

    /* Two scalars that make a milestone diff interpretable: a lift that found
     * fewer functions, or a build that registered fewer HLE handlers, explains
     * a whole run going missing without anyone having to bisect the stream. */
    ps3_ms_kv("load:functions", (long long)function_table_count);
    ps3_ms_kv("load:hle_registered", (long long)ps3_hle_count());
    ps3_ms("boot:init_done");
    fprintf(stderr,"[boot-dbg] after lv2_init_syscalls\n"); fflush(stderr);

    /* Install the guest-callback hook and start the synthetic RSX vblank driver
     * so the game's frame loop advances (it no-ops until the game registers its
     * vblank/flip handlers during init). */
    g_ps3_guest_caller = harness_guest_caller;
    /* CreateThread is a pthread wrapper off Windows (win32_compat.h), so the
     * frame clock now runs everywhere. Without it a POSIX host never ticks
     * vblank or drains the FIFO, and the guest waits on fences forever. */
    CreateThread(NULL, 4u * 1024 * 1024, vblank_ticker, NULL, 0, NULL);
    if (vblank_thread_on()) CreateThread(NULL, 1u * 1024 * 1024, vblank_clock, NULL, 0, NULL);
    if (getenv("PS3_GUEST_PROF"))
        CreateThread(NULL, 0, guest_prof_thread, NULL, 0, NULL);
    if (getenv("PPU_TRACE_AT")) CreateThread(NULL, 0, trace_at_thread, NULL, 0, NULL);
#ifdef _WIN32
    CreateThread(NULL, 0, hang_watchdog, NULL, 0, NULL);
    CreateThread(NULL, 0, profile_thread, NULL, 0, NULL);   /* F11 profile sessions */
    /* PS3_DEBUG=<file>: ask a running title what it is doing. */
    { static char dbgpath[1024];
      const char* dp = getenv("PS3_DEBUG");
      if (dp && *dp) { snprintf(dbgpath, sizeof dbgpath, "%s", dp);
                       CreateThread(NULL, 0, debug_console, dbgpath, 0, NULL); } }   /* tlhelp32-based */
#endif

    ps3_title_prework();   /* the title's startup work, the window open (weak no-op by default) */
    ps3_ms("boot:entry");
#ifdef _WIN32
    { extern void ps3_sampler_start(void); ps3_sampler_start(); } /* PS3_SAMPLE=<ms> */
#endif
    /* PS3_MAIN_STACK_LV2=1: give the main thread its stack where lv2 does, in
     * the 0xD0000000 stack region (the first allocation there, which is also
     * what sys_ppu_thread_get_stack_information already reports for it).
     * Guest code can tell: Tornado Outbreak's SPU memcpy (func_000D60E0) copies
     * on the PPU when the destination shares the stack's top nibble, then waits
     * for an SPU reply only the SPU path sends -- with the stack at 0x0FF00000,
     * every low address "is on the stack" and the boot hangs. Opt-in until the
     * regression gate has run with it on. */
    uint32_t stack_top = STACK_TOP;
    { const char* ms = getenv("PS3_MAIN_STACK_LV2");
      if (ms && *ms && *ms != '0') {
          uint32_t base = vm_stack_allocate(&g_vm_stack_alloc, VM_PPU_STACK_SIZE);
          if (base) stack_top = base + VM_PPU_STACK_SIZE;
      } }
    printf("\n[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n\n", entry, stack_top);
#ifdef _WIN32
    fprintf(stderr, "[boot] MAIN guest thread tid=%lu\n", (unsigned long)GetCurrentThreadId());
#endif
    if (g_ds_register_shadow_hook) g_ds_register_shadow_hook(1);
    start_test_stops();
    int rc = ppu_run(entry, stack_top);
    printf("\n[boot] ppu_run returned %d (entry function unwound)\n", rc);
    /* A guest that called sys_process_exit never reaches this line: that path
     * ends in the host exit(). Getting here means the entry function returned
     * instead, so hand back the status the guest published if it published one
     * -- returning a hardcoded 0 reported success for a run that never got
     * anywhere, which is exactly the kind of green a boot harness must not
     * produce. */
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}

#ifndef _WIN32
/* No getenv cache off Windows: the plain setenv, and the knobs re-read. */
extern "C" void ps3_setenv(const char* name, const char* value)
{
    setenv(name, value, 1);
    ps3_env_bump();
}
#endif

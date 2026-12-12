/*
 * rsx_replay -- play back one captured frame through the D3D12 backend.
 *
 * A capture (RSX_REPLAY_CAP=<file>, see cellGcmSys.c) holds one frame's RSX
 * method stream, the RSX and GCM state at its start, and the guest memory it
 * reads. This replays it through the same method dispatch and the same
 * backend a title runs, with no game, no PPU and no boot: a renderer change
 * is rebuilt and checked against a real in-game frame in seconds.
 *
 *   rsx_replay <capture> [frames]
 *   rsx_replay <capture> <capture> ... [frames]
 *
 * plays the frame `frames` times (default 1; 0 = until the window is
 * closed) and exits. With several captures each is played `frames` times in
 * turn through the same backend, so a frame starts with whatever the earlier
 * ones left on the GPU (targets, depth surfaces, cached textures and
 * pipelines), as a frame in a running game does; a single replay starts
 * with none of it. Guest memory is not cleared between captures: a page the
 * next capture does not hold keeps the previous one's bytes. A capture's
 * first frame shows the picture its snapshot wrote back, so in a chain only
 * the later frames of each capture show what the GPU state did. The
 * backend's own diagnostics work as in a game run, e.g. CELLMARK_DUMP=1
 * CELLMARK_DUMP_DIR=<dir> writes the presented frame as a BMP and RSX_CAP=0
 * RSX_CAP_DIR=<dir> the per-op manifest. The capture and
 * the replayer must come from the same build (raw state structs).
 *
 * After each frame's methods the replayer presents. That present is the
 * boot-time one, which a renderer with frame-boundary presents leaves to
 * its display-clear rule, so a frame can split where a game run's would not
 * (Demon's Souls: the display copy apart from the scene it copies).
 * RSX_REPLAY_FLIP=1 ends each frame with the title's flip instead, through
 * the hook the walker calls when it reaches a flip in the stream (the flip
 * word is not a method, so a capture does not hold it): each frame then
 * presents as one batch, as in the game, from the second frame on (a pass
 * that looks for the scene behind the display copy needs that, as RSX_AO).
 * RSX_REPLAY_HZ=<n> holds each frame to 1/n s from its start (a 30 fps cap's
 * frame time for the passes that measure it, as DLSS's), 0 or unset: as fast
 * as it goes.
 *
 * Each frame's time is printed for frames 0-2 (and every 120th when playing
 * until closed). RSX_REPLAY_TIMES=1 prints every frame instead, with the
 * replaying thread's CPU time beside the wall time, and after each capture
 * the means over its frames after the first:
 *   [replay] frame 7: 5.123 ms, cpu 4.688 ms
 *   [replay] times: 199 frames after the first: wall 5.140 ms, cpu 4.981 ms a frame
 * Windows counts a thread's time in clock ticks (about 15.6 ms), so one
 * frame's cpu figure is coarse; the mean over many frames is not. With
 * RSX_GPU_TIMES=1 too, on a new path's route, the line adds the GPU's own
 * time from timestamps (gpu/gpu_times.h): the recordings' time, not the
 * gaps between them, after a wait for the GPU before frame 1 and at the end:
 *   [replay] times: 199 frames ...: wall 5.140 ms, cpu 4.981 ms a frame, gpu 0.612 ms a frame (398 recordings)
 *
 * The process ends without the renderer's shutdown. RSX_REPLAY_SHUTDOWN=1,
 * on the new path's routes only (RSX_BACKEND=d3d12, null or vulkan), runs it
 * after the last frame first: the GPU idle, every object freed and the
 * device destroyed, which the null backend checks (its last line counts
 * the failed checks; GPU_NULL_DUMP's file ends with the stream's hash).
 *   [replay] shutdown: done
 * It also saves the new path's pipeline stores and prints its "pipelines
 * this run" line. RSX_REPLAY_INDEX=<rows file> hands the renderer pipeline
 * index rows to build (below).
 *
 * RSX_REPLAY_WINDOW=<frame>:<step>[,...] (off by default) drives the
 * renderer's window after the present of each frame named (frames count on
 * across captures, from 0): min (minimized, not activated), restore and show
 * (shown at its last size, not activated), hide, size=<w>x<h> (that client
 * size), border=1|0 (borderless on or off). Each step prints a line, and the
 * last line counts them:
 *   [replay] window at frame 4: min (client 0x0, minimized 1, visible 1)
 *   [replay] window: 6 steps, 0 not understood
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

uint8_t* vm_base = NULL;

#if defined(PS3RECOMP_RSX_HAL)
/* Built with the portable renderer: RSX_BACKEND picks the renderer the
 * capture plays through (rsx_out.h). */
#include "rsx_out.h"
#include "rsx_d3d12_backend.h"   /* (rsx_d3d12_overlay, for RSX_REPLAY_OVERLAY_GPU) */
#define rsx_d3d12_backend_init          rsx_out_backend_init
#define rsx_d3d12_backend_present       rsx_out_backend_present
#define rsx_d3d12_backend_pump_messages rsx_out_backend_pump_messages
#include "gpu/gpu.h"
#include "gpu/gpu_vt_cmd.h"

/* RSX_REPLAY_OVERLAY_GPU=1 on the new path's routes: overlay v2 (rsx_out.h)
 * under test. Each frame's image gets a 64x64 square in its top left corner,
 * its colour by frame, recorded into the core's recorder; every 4th frame the
 * recording is flushed once in between, as a read back does. The last line
 * says how many frames it drew in and what failed. */
static unsigned s_ov_frames, s_ov_flushes, s_ov_failed;
static void ov_overlay_v1(void* user, void* back_buffer, unsigned index, unsigned width, unsigned height)
{
    (void)user; (void)back_buffer; (void)index; (void)width; (void)height;
    s_ov_failed++;   /* (v2 is set: the core must not call v1's frame) */
}
static void ov_frame(void* user, struct gpu_cmd* c, uint32_t target, uint32_t format, unsigned index,
                     unsigned width, unsigned height)
{
    (void)user; (void)format; (void)index;
    gpu_device* const d = rsx_out_gpu_device();
    if (!d || !c || width < 64 || height < 64) { s_ov_failed++; return; }
    const gpu_texture t = {target};
    gpu_view_desc v;
    memset(&v, 0, sizeof v);
    v.texture = t;
    v.kind = GPU_VIEW_RTV;
    v.dim = GPU_DIM_2D;
    const gpu_view rtv = gpu_view_get(d, &v);
    if (!GPU_VALID(rtv)) { s_ov_failed++; return; }
    const float k = (float)(s_ov_frames % 8) / 7.0f;
    const float rgba[4] = {k, 1.0f - k, 0.5f, 1.0f};
    const gpu_rect r = {0, 0, 64, 64};
    gpu_pass pass;
    memset(&pass, 0, sizeof pass);
    pass.nrt = 1;
    pass.rt[0] = rtv;
    gpu_cmd_barrier(c, t, GPU_STATE_PRESENT, GPU_STATE_RENDER_TARGET);
    gpu_cmd_pass_begin(c, &pass);
    gpu_cmd_clear_color(c, rtv, rgba, &r);
    gpu_cmd_pass_end(c);
    gpu_cmd_barrier(c, t, GPU_STATE_RENDER_TARGET, GPU_STATE_PRESENT);
    if (s_ov_frames % 4 == 3) {
        c = rsx_out_overlay_gpu_flush();
        if (!c) { s_ov_failed++; return; }
        s_ov_flushes++;
        gpu_cmd_barrier(c, t, GPU_STATE_PRESENT, GPU_STATE_RENDER_TARGET);
        gpu_cmd_pass_begin(c, &pass);
        const gpu_rect r2 = {64, 0, 128, 64};
        gpu_cmd_clear_color(c, rtv, rgba, &r2);
        gpu_cmd_pass_end(c);
        gpu_cmd_barrier(c, t, GPU_STATE_RENDER_TARGET, GPU_STATE_PRESENT);
    }
    s_ov_frames++;
}
#define rsx_d3d12_hwnd           rsx_out_hwnd
#define rsx_d3d12_set_borderless rsx_out_set_borderless
#define rsx_d3d12_borderless     rsx_out_borderless
#else
int   rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
void  rsx_d3d12_backend_present(void);
int   rsx_d3d12_backend_pump_messages(void);
void* rsx_d3d12_hwnd(void);
void  rsx_d3d12_set_borderless(int on);
int   rsx_d3d12_borderless(void);
#endif

/* RSX_REPLAY_WINDOW: the steps after frame `frame`'s present (see the top). */
static const char* s_win_steps;
static unsigned s_win_done, s_win_bad;
static void window_steps(int frame)
{
    if (!s_win_steps) return;
    HWND w = (HWND)rsx_d3d12_hwnd();
    for (const char* p = s_win_steps; *p;) {
        char* end = NULL;
        const long at = strtol(p, &end, 10);
        const char* step = end && *end == ':' ? end + 1 : NULL;
        const char* next = strchr(p, ',');
        const size_t len = step ? (size_t)((next ? next : step + strlen(step)) - step) : 0;
        p = next ? next + 1 : p + strlen(p);
        if (!step || !len) { if (!frame) s_win_bad++; continue; }   /* (counted once) */
        if (at != frame) continue;
        char* x = NULL;
        const unsigned long sw = len > 5 && !strncmp(step, "size=", 5) ? strtoul(step + 5, &x, 10) : 0;
        const unsigned long sh = sw && x && *x == 'x' ? strtoul(x + 1, NULL, 10) : 0;
        int ok = w != NULL;
        if (!ok) {
        } else if (len == 3 && !strncmp(step, "min", 3)) {
            ShowWindow(w, SW_SHOWMINNOACTIVE);
        } else if ((len == 7 && !strncmp(step, "restore", 7)) || (len == 4 && !strncmp(step, "show", 4))) {
            ShowWindow(w, SW_SHOWNOACTIVATE);
        } else if (len == 4 && !strncmp(step, "hide", 4)) {
            ShowWindow(w, SW_HIDE);
        } else if (sw && sh) {
            RECT r = {0, 0, (LONG)sw, (LONG)sh};
            AdjustWindowRectEx(&r, (DWORD)GetWindowLongA(w, GWL_STYLE), FALSE, (DWORD)GetWindowLongA(w, GWL_EXSTYLE));
            SetWindowPos(w, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        } else if (len == 8 && (!strncmp(step, "border=1", 8) || !strncmp(step, "border=0", 8))) {
            /* (posted to the window's thread, which says it is done once
             * the window has its new place: 2 s at most) */
            const int on = step[7] == '1';
            rsx_d3d12_set_borderless(on);
            for (int t = 0; t < 2000 && rsx_d3d12_borderless() != on; t++) Sleep(1);
            ok = rsx_d3d12_borderless() == on;
        } else {
            ok = 0;
        }
        RECT cr = {0, 0, 0, 0};
        if (w) GetClientRect(w, &cr);
        printf("[replay] window at frame %d: %.*s%s (client %ldx%ld, minimized %d, visible %d)\n", frame, (int)len,
               step, ok ? "" : " (not understood)", cr.right - cr.left, cr.bottom - cr.top, w && IsIconic(w) ? 1 : 0,
               w && IsWindowVisible(w) ? 1 : 0);
        if (ok) s_win_done++;
        else s_win_bad++;
    }
}
int  cellGcm_replay_load(const char* file, uint32_t** methods);
void cellGcm_replay_reset(void);
void cellGcm_replay_method(uint32_t mfull, uint32_t data);

#define VM_SPAN 0x100010000ull   /* the 4 GB guest space plus a guard, as boot_main */

/* What the runtime library expects from a game's loader (ppu_loader.cpp) and
 * runtime/host/host_stubs.c does not cover. No guest code runs here. */
const uint64_t function_table[2] = { 0, 0 };   /* backtrace symbolisation: empty */
const uint64_t function_table_count = 0;

/* Commit guest pages on first touch, as the game's runtime does: the backend
 * may read past what the capture held (it held only non-zero pages), and
 * that memory reads as zero. */
static LONG WINAPI commit_on_touch(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t* a = (uint8_t*)ep->ExceptionRecord->ExceptionInformation[1];
    if (a < vm_base || a >= vm_base + VM_SPAN) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t* page = (uint8_t*)((uintptr_t)a & ~(uintptr_t)0xFFFF);
    return VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE) ? EXCEPTION_CONTINUE_EXECUTION
                                                                   : EXCEPTION_CONTINUE_SEARCH;
}

/* A crash says where, as the game's does (boot_main.cpp): the code, the
 * fault, and the stack as module RVAs, so a gate's "exit 139" can be looked
 * up in the build's map. */
static LONG WINAPI crash_report(EXCEPTION_POINTERS* ep)
{
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    fprintf(stderr, "\n[CRASH] code=0x%08lX thread %lu\n", (unsigned long)er->ExceptionCode,
            (unsigned long)GetCurrentThreadId());
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        fprintf(stderr, "[CRASH] %s fault address 0x%llX\n", er->ExceptionInformation[0] ? "write" : "read",
                (unsigned long long)er->ExceptionInformation[1]);
    void* at[1 + 32];
    at[0] = er->ExceptionAddress;
    const USHORT n = (USHORT)(1 + RtlCaptureStackBackTrace(0, 32, at + 1, NULL));
    for (USHORT i = 0; i < n; i++) {
        HMODULE m = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)at[i], &m);
        char path[MAX_PATH] = "?";
        if (m) GetModuleFileNameA(m, path, sizeof path);
        const char* name = strrchr(path, '\\');
        fprintf(stderr, "[CRASH] %s rva=0x%llX %s\n", i ? "  " : "at", (unsigned long long)((char*)at[i] - (char*)m),
                name ? name + 1 : path);
    }
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

/* The calling thread's CPU time so far (user + kernel), in ms. */
static double thread_cpu_ms(void)
{
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0.0;
    const ULONGLONG t = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) +
                        ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
    return (double)t / 1e4;   /* 100 ns units */
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: rsx_replay <capture> [<capture> ...] [frames]   (0 = until the window closes)\n");
        return 2;
    }
    /* A trailing number is the frame count; every other argument is a capture. */
    setvbuf(stdout, NULL, _IONBF, 0);   /* keep progress lines in order with the backend's stderr */
    int ncaps = argc - 1, frames = 1;
    { char* end = NULL; long v = strtol(argv[argc - 1], &end, 10);
      if (argc > 2 && end && *end == 0) { frames = (int)v; ncaps--; } }
    if (frames == 0 && ncaps > 1) frames = 1;   /* "until closed" only for one capture */
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SPAN, MEM_RESERVE, PAGE_READWRITE);
    if (!vm_base) { fprintf(stderr, "rsx_replay: cannot reserve the guest space\n"); return 1; }
    AddVectoredExceptionHandler(1, commit_on_touch);
    SetUnhandledExceptionFilter(crash_report);

    if (rsx_d3d12_backend_init(1280, 720, "rsx_replay") != 0) {
        fprintf(stderr, "rsx_replay: backend init failed\n"); return 1;
    }
#if defined(PS3RECOMP_RSX_HAL)
    /* RSX_REPLAY_INDEX=<file>: pipeline index rows for the renderer to build,
     * as setup's pass hands them over, from the rows file precompile_compare
     * --rows writes ("add <vfetch> <vs key> <clamp> <ps key> <blend> <nrt>
     * <rtfmt> <cmask> <cull> <depth>", then "ready <hash>"). With
     * PS3_PSO_WAIT=1 and RSX_REPLAY_SHUTDOWN=1 the build runs to its end. */
    { char ip[MAX_PATH] = "";
      const DWORD il = GetEnvironmentVariableA("RSX_REPLAY_INDEX", ip, sizeof ip);
      FILE* fi = il && il < sizeof ip ? fopen(ip, "rb") : NULL;
      if (il && !fi) { fprintf(stderr, "rsx_replay: cannot read %s\n", ip); return 1; }
      if (fi) {
          char line[256];
          unsigned rows = 0, ready = 0;
          unsigned long long hash = 0;
          while (fgets(line, sizeof line, fi)) {
              int fetch, clamp, nrt;
              unsigned long long vk, pk;
              unsigned blend, rtfmt, cmask, cull, depth;
              if (sscanf(line, "add %d %llx %d %llx %x %d %x %x %x %x", &fetch, &vk, &clamp, &pk, &blend, &nrt,
                         &rtfmt, &cmask, &cull, &depth) == 10) {
                  rsx_out_pso_index_add(fetch, vk, clamp, pk, blend, nrt, rtfmt, cmask, cull, depth);
                  rows++;
              } else if (sscanf(line, "ready %llx", &hash) == 1) ready = 1;
          }
          fclose(fi);
          rsx_out_pso_index_ready(ready ? hash : 0);
          printf("[replay] pipeline index: %u rows handed over from %s\n", rows, ip);
      } }
    char ovv[16] = "";
    const int overlay_gpu = GetEnvironmentVariableA("RSX_REPLAY_OVERLAY_GPU", ovv, sizeof ovv) < sizeof ovv &&
                            atoi(ovv) > 0 && strcmp(rsx_out_renderer(), "legacy") != 0;
    if (overlay_gpu) {
        static const rsx_d3d12_overlay v1 = {NULL, NULL, ov_overlay_v1, NULL};   /* (v2 set beside it, as des_ui) */
        static const rsx_out_overlay_gpu v2 = {NULL, ov_frame};
        rsx_out_set_overlay(&v1);
        rsx_out_set_overlay_gpu(&v2);
        if (!rsx_out_gpu_device()) s_ov_failed++;
    }
#endif
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    char tv[16] = "";
    const int times = GetEnvironmentVariableA("RSX_REPLAY_TIMES", tv, sizeof tv) < sizeof tv && atoi(tv) > 0;
    char fpv[8] = "";
    const int flip_end = GetEnvironmentVariableA("RSX_REPLAY_FLIP", fpv, sizeof fpv) && atoi(fpv) > 0;
    char hzv[8] = "";
    const double hz = GetEnvironmentVariableA("RSX_REPLAY_HZ", hzv, sizeof hzv) && atoi(hzv) > 0 ? (double)atoi(hzv) : 0.0;
    extern void (*g_gcm_fifo_flip_hook)(void);
    static char wv[1024] = "";
    const DWORD wn = GetEnvironmentVariableA("RSX_REPLAY_WINDOW", wv, sizeof wv);
    s_win_steps = wn && wn < sizeof wv ? wv : NULL;
    int played = 0;   /* (frames across captures, for RSX_REPLAY_WINDOW) */
#if defined(PS3RECOMP_RSX_HAL)
    char gtv[8] = "";   /* RSX_GPU_TIMES on a new path's route: the times line says the GPU's time too */
    gpu_device* const gt_dev = GetEnvironmentVariableA("RSX_GPU_TIMES", gtv, sizeof gtv) && atoi(gtv) > 0
                                   ? rsx_out_gpu_device() : NULL;
#endif
    for (int c = 0; c < ncaps; c++) {
        uint32_t* m = NULL;
        const int n = cellGcm_replay_load(argv[1 + c], &m);
        if (n < 0) { fprintf(stderr, "rsx_replay: cannot read %s\n", argv[1 + c]); return 1; }
        printf("[replay] %s: %d methods\n", argv[1 + c], n);
        double wall_sum = 0.0, cpu_sum = 0.0;
        int timed = 0;
        uint64_t gns0 = 0, grec0 = 0;   /* RSX_GPU_TIMES: the GPU's sums after the first frame */
        for (int k = 0; frames == 0 || k < frames; k++) {
#if defined(PS3RECOMP_RSX_HAL)
            if (times && k == 1 && gt_dev) {   /* (the wait is before the frame's clock starts) */
                gpu_wait_idle(gt_dev);
                gns0 = gpu_gpu_ns(gt_dev, &grec0);
            }
#endif
            const double cpu0 = times ? thread_cpu_ms() : 0.0;
            QueryPerformanceCounter(&t0);
            cellGcm_replay_reset();
            for (int i = 0; i < n; i++) cellGcm_replay_method(m[2 * i], m[2 * i + 1]);
            if (flip_end && g_gcm_fifo_flip_hook) g_gcm_fifo_flip_hook();
            else rsx_d3d12_backend_present();
            QueryPerformanceCounter(&t1);
            if (times) {
                const double wall = 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart;
                const double cpu = thread_cpu_ms() - cpu0;
                printf("[replay] frame %d: %.3f ms, cpu %.3f ms\n", k, wall, cpu);
                if (k > 0) { wall_sum += wall; cpu_sum += cpu; timed++; }
            } else if (k < 3 || frames == 0 && k % 120 == 0)
                printf("[replay] frame %d: %.1f ms\n", k, 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart);
            window_steps(played++);
            if (hz > 0) {   /* RSX_REPLAY_HZ: hold each frame to its share of the second */
                LARGE_INTEGER t2;
                const double per = (double)f.QuadPart / hz;
                do { QueryPerformanceCounter(&t2); if ((double)(t2.QuadPart - t0.QuadPart) < per - 0.002 * (double)f.QuadPart) Sleep(1); }
                while ((double)(t2.QuadPart - t0.QuadPart) < per);
            }
            if (rsx_d3d12_backend_pump_messages() != 0) { c = ncaps; break; }
        }
        char gpu_txt[96] = "";
#if defined(PS3RECOMP_RSX_HAL)
        if (timed && gt_dev) {
            gpu_wait_idle(gt_dev);
            uint64_t grec = 0;
            const uint64_t gns = gpu_gpu_ns(gt_dev, &grec) - gns0;
            if (grec > grec0)
                snprintf(gpu_txt, sizeof gpu_txt, ", gpu %.3f ms a frame (%llu recordings)", 1e-6 * (double)gns / timed,
                         (unsigned long long)(grec - grec0));
        }
#endif
        if (timed)
            printf("[replay] times: %d frames after the first: wall %.3f ms, cpu %.3f ms a frame%s\n",
                   timed, wall_sum / timed, cpu_sum / timed, gpu_txt);
    }
#if defined(PS3RECOMP_RSX_HAL)
    if (overlay_gpu)
        printf("[replay] overlay v2: %u frames drawn over, %u flushes, %u failed\n", s_ov_frames, s_ov_flushes,
               s_ov_failed);
#endif
    if (s_win_steps) printf("[replay] window: %u steps, %u not understood\n", s_win_done, s_win_bad);
    fflush(stdout);
#if defined(PS3RECOMP_RSX_HAL)
    /* RSX_REPLAY_SHUTDOWN=1 on the new path's routes: its shutdown first. */
    { char sv[16] = "";
      if (GetEnvironmentVariableA("RSX_REPLAY_SHUTDOWN", sv, sizeof sv) < sizeof sv && atoi(sv) > 0 &&
          strcmp(rsx_out_renderer(), "legacy") != 0) {
          rsx_out_backend_shutdown();
          printf("[replay] shutdown: done\n");
          fflush(stdout);
      } }
#endif
    /* The backend's threads and device are torn down with the process. */
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

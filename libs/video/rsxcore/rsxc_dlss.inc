/*
 * ps3recomp rsxcore - DLAA (RSX_AA=5): NVIDIA's DLSS as native AA.
 *
 * The same job as FSR (rsxc_ffx.inc) and TAA (rsxc_taa.inc): the scene is drawn
 * a fraction of a pixel off each frame (RSX_AA=5 turns RSX_JITTER on with 8
 * phases, and RSX_MV, as RSX_AA=3 and 4 do), and DLSS gathers those samples
 * into a picture with smooth edges and no shimmer, at the output size (DLAA:
 * its render size is its output size). It runs at the same split (aa_pick's:
 * after the title's post effects, before its HUD) on the scene target T, with
 * FSR's inputs, and its passes are FSR's: ffx_run's lin pass (T in linear
 * light, RGBA16F) and out pass, its two targets (s_ffx.tex: lin, and out as a
 * storage image), TAA's pass 1 for the motion vectors (flag 4: no nearest-depth
 * search, DLSS dilates them itself; previous UV minus current UV, so the scale
 * to pixels is T's size) and the same reset rule. Three differences:
 *  - DLSS reads its inputs in NON_PIXEL_SHADER_RESOURCE (a compute read) and
 *    writes out in UNORDERED_ACCESS: the barriers are ours, around the call
 *    (Vulkan: every image in GENERAL, as NGX's Vulkan side takes them);
 *  - its depth on D3D12 is T's depth buffer as it is (R24G8 or R32G8X24, typeless, as
 *    ffx_run gives it to FSR): NGX takes it (measured), so no copy pass is needed;
 *    on Vulkan it is FSR's R32F copy of it (s_ffx.tex[2], ffx_run's pass 2b);
 *  - NVIDIA's code is not here: the library "des_dlss_bridge" (dlss_bridge/, ours)
 *    holds all of it, and this file knows only its headers (des_dlss_bridge.h, and
 *    des_dlss_vk.h for the Vulkan renderer: DLSS_VK). Windows: des_dlss_bridge.dll,
 *    with both halves; Linux: des_dlss_bridge.so, the Vulkan half (both built by
 *    setup on the player's PC). It is loaded when RSX_AA=5 first runs, from RSX_DLSS_DIR if that is
 *    set, else the folder "dlss" beside the running executable, and the model
 *    (nvngx_dlss.dll, libnvidia-ngx-dlss.so.<version>) sits beside it. On Vulkan the
 *    device is made with the extensions NGX needs (rc_be_create: GPU_DEVICE_NGX), and the
 *    load checks NGX's own list against them. A bridge of another version, no
 *    files, a GPU or driver without DLSS (it needs an RTX card), a Mac,
 *    or a failing create or call: RSX_AA=5 runs TAA instead (mode 3), one line
 *    saying why, once per reason. Files that were not there are looked for
 *    again after the next setenv (ps3_env_gen), as FSR's are; a bridge that loaded
 *    and was told no (version, NGX start) is not asked again. A feature that
 *    cannot be made is not tried again until T's size or the HDR flag changes,
 *    and a failed call stops DLSS until T's size changes. s_taa.by (5) says
 *    that the history is DLSS's, so TAA and FSR do not follow it.
 *
 * With RSX_UPSCALE (rsxc_up.inc) it is DLSS below native, through bridge API 2:
 * the feature takes the render size, the output size (the UI's) and the quality
 * percent (the knob's; the bridge maps it to Quality, Balanced, Performance or
 * Ultra Performance, or DLAA when the sizes are equal), and the picture is left
 * for up_land (rsxc_ffx.inc) to put into T' after the split. A bridge that says
 * another API number gets one log line and TAA.
 *
 * The order the bridge needs (measured: the other way hangs the GPU,
 * DXGI_ERROR_DEVICE_HUNG): the feature is made on the open command list, and
 * is released only after every list that used it was submitted and the GPU has
 * finished them (a feature made or run in this frame goes in a later one, the
 * batch runs TAA meanwhile; a wait that times out keeps it).
 *
 * The DLSS model (NVIDIA's "render preset") is asked for, the same on every
 * quality mode, so it does not change with NVIDIA's runtime or the mode:
 * RSX_DLSS_PRESET (live) unset or "auto": K, the transformer model, or E, the
 * older CNN model, on a GPU with less than 7 GB of its own memory (K's cost
 * and memory are for the bigger cards); "default" (or 0): none asked for,
 * NVIDIA's own per mode; a letter E, F, J, K, L or M (or NVIDIA's number for
 * it): that one. A change is taken once it has held for 30 DLSS frames
 * (DLSS_PRESET_SETTLE), so stepping through the letters makes one feature,
 * not one per step (each costs tens of ms and memory NGX keeps for a while);
 * the picture of the first frames of a new feature has no history, so it is
 * judged after about 30 frames. The feature's line in the log names the model.
 * A bridge built before the model bits (no des_dlss_preset) is not asked.
 *
 * RSX_DLSS_DIR=<folder> (the bridge's and the model's place); RSX_DLSS_DATA=
 * <folder> (NGX's log and cache; default the same folder); RSX_DLSS_JSIGN=-1
 * (tests: both jitter offsets flipped, 2: x only, 3: y only); RSX_DLSS_LOG=1
 * (every 600 runs, =n: every n: runs, resets, failures); RSX_DLSS_PREWARM=0
 * (dlss_prewarm off: the feature is made at the first DLSS frame); RSX_DLSS_BG (default 1; 0: NVIDIA's start
 * runs on the render thread, where it is first asked for: see dlss_bg_start); RSX_DLSS_LDR (default 1;
 * =0: the old linear colour with IsHDR off; bit 1:
 * an RGBA8 T goes to DLSS as the game wrote it, sRGB encoded, not linear, the
 * guide's LDR input; bit 2: and without AutoExposure, which LDR does not need;
 * bit 4: the linear colour with IsHDR set, the guide's other way for it).
 * On rf_vp_pass's thread.
 */

/* Where it runs: the D3D12 renderer (Windows), and the Vulkan renderer on Windows and on Linux (DLSS_VK: the bridge's
 * Vulkan half, des_dlss_vk.h). Not on a Mac: no NVIDIA card there. */
#if defined(RC_FFX_DX12) || (defined(RC_FFX_VK) && (defined(_WIN32) || defined(__linux__)))
#define DLSS_ON 1
#endif

#if defined(DLSS_ON)   /* (its passes and targets are FSR's: rsxc_ffx.inc) */

#include "dlss_bridge/des_dlss_bridge.h"   /* (the flags, the model bits and the reasons: the Vulkan half's are the same) */
#if defined(RC_FFX_VK)
#define DLSS_VK 1
#include "dlss_bridge/des_dlss_vk.h"
#define DLSS_SYM(n) "des_dlss_vk_" n
#else
#define DLSS_SYM(n) "des_dlss_" n
#endif

#if defined(_WIN32)
#define DLSS_DLL_BRIDGE L"des_dlss_bridge.dll"   /* (one DLL: the D3D12 half and the Vulkan half) */
#define DLSS_BRIDGE_U8  "des_dlss_bridge.dll"
#define DLSS_IEQ        _stricmp
#else
#include <strings.h>
#define DLSS_DLL_BRIDGE "des_dlss_bridge.so"
#define DLSS_BRIDGE_U8  DLSS_DLL_BRIDGE
#define DLSS_IEQ        strcasecmp
#endif
#define DLSS_ST_RUNS    600u

typedef int         (*DlssApiFn)(void);
typedef int         (*DlssCreateFn)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
typedef void        (*DlssReleaseFn)(void);
typedef void        (*DlssShutdownFn)(void*);
typedef const char* (*DlssWhyFn)(void);
typedef int         (*DlssPresetFn)(void);
#if defined(DLSS_VK)
typedef unsigned    (*DlssInitFn)(void*, void*, void*, void*, void*, const wchar_t*, const wchar_t*);
typedef int         (*DlssEvalFn)(const DesDlssVkEval*);
typedef int         (*DlssWhyCodeFn)(unsigned);
typedef int         (*DlssExtFn)(void*, void*, unsigned, const char**, int);
#define DLSS_API_NOW DES_DLSS_VK_API
#else
typedef int         (*DlssInitFn)(void*, const wchar_t*, const wchar_t*);
typedef int         (*DlssEvalFn)(const DesDlssEval*);
typedef int         (*DlssWhyCodeFn)(void);
#define DLSS_API_NOW DES_DLSS_API
#endif

#define DLSS_PRESET_SETTLE 30u          /* DLSS frames a new RSX_DLSS_PRESET must hold before the feature is remade */
#define DLSS_PRESET_K      11u          /* (NVIDIA's numbers for its letters, des_dlss_bridge.h) */
#define DLSS_PRESET_E      5u
#define DLSS_CNN_BELOW     (7ull << 30) /* a GPU with less of its own memory than this gets E for "auto" */

static struct {
    int           load;                /* 0 not tried, 1 ready (bridge loaded, NGX started), -1 no files (looked for
                                        * again after a setenv), -2 the bridge or NGX said no (not again) */
    unsigned      lgen;                /* ps3_env_gen when it was -1 */
    ffx_ch        miss[FFX_PATH_MAX];  /* the bridge the load found missing (up_appeared: looked at again) */
    unsigned      mtick;
    ffx_lib       mod;
    ffx_ch        dir[FFX_PATH_MAX];   /* the bridge's folder, as the system takes paths */
    wchar_t       wdir[FFX_PATH_MAX], wdata[FFX_PATH_MAX];   /* the folders as NGX takes them (it keeps pointers to them) */
    int           up;                  /* NGX was started (the Vulkan half can start for frame generation alone) */
#if defined(DLSS_VK)
    DlssExtFn     dext;
    unsigned      avail;               /* what NGX said can run (DES_DLSS_VK_SR / _FG): frame generation's too */
#endif
    DlssApiFn     api;
    DlssInitFn    init;
    DlssCreateFn  create;
    DlssEvalFn    eval;
    DlssReleaseFn release;
    DlssShutdownFn shutdown;
    DlssWhyFn     why;
    DlssWhyCodeFn why_code;            /* none in a bridge built before it */
    DlssPresetFn  preset;              /* optional: the bridge takes the model bits (DES_DLSS_PRESET) */
    u32           pre, pre_want, pre_held;   /* the model in use (asked for), the one the knob says, its frames held */
    int           pre_set;             /* pre is set (the first one is taken at once) */
    int           feat;               /* a feature is there, made for fw x fh -> fow x foh (fpct: the quality) and ffl */
    u32           fw, fh, fow, foh, fpct, ffl;
    int           used;                /* the feature was made or run on a command list ... */
    gpu_fence     ufence;              /* ... and this was the last frame submitted then (that list is still open
                                        * while it is the last frame's again) */
    int           xfail;               /* a feature could not be made for xw, xh, xow, xoh, xpct, xfl: not again */
    u32           xw, xh, xow, xoh, xpct, xfl;
    int           dfail;               /* a call failed at dw x dh -> dow x doh: TAA until the size changes */
    u32           dw, dh, dow, doh;
    int           lvalid;              /* the last DLSS run's sizes and format are known */
    u32           lw, lh, low, loh, lfmt;
    int           t_valid;
    LARGE_INTEGER t_last;
    u32           runs, resets, fails, lines;
    int           pknown, pfp16;      /* the last run's scene size and HDR (dlss_prewarm's guess) */
    u32           pw, ph;
    int           wtried;             /* dlss_prewarm tried ww x wh -> wow x woh, wpct, wfl */
    u32           ww, wh, wow, woh, wpct, wfl;
} s_dl;

/* UP_WHY_* for a start that the bridge refused: its code (DES_DLSS_WHY_*, -1 from a bridge that has none: its text
 * says, for the one answer the player can do something about). */
static int dlss_why_of(int code, const char* text)
{
    if (code == DES_DLSS_WHY_DRIVER || (code < 0 && text && strstr(text, "too old"))) return UP_WHY_DRIVER;
    if (code == DES_DLSS_WHY_GPU) return UP_WHY_GPU;
    return UP_WHY_START;
}

/* A UTF-8 path as NGX takes it: wide characters (UTF-16 on Windows, UTF-32 elsewhere); "" when it does not fit. */
static void dlss_wide(const char* s, wchar_t* w, size_t cap)
{
    w[0] = 0;
#if defined(_WIN32)
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, (int)cap) <= 0) w[0] = 0;
#else
    size_t o = 0;
    const unsigned char* p = (const unsigned char*)s;
    while (*p) {
        unsigned long c = *p++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (more) c &= 0x3Ful >> more;
        while (more-- > 0 && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3Fu);
        if (o + 1 >= cap) { w[0] = 0; return; }
        w[o++] = (wchar_t)c;
    }
    w[o] = 0;
#endif
}

/* The folder the bridge and the model are in, in s_dl.dir (and s_dl.wdir), and the data folder (s_dl.wdata). */
static void dlss_dirs(void)
{
    ffx_dir_of(s_dl.dir, "RSX_DLSS_DIR", FFX_T("dlss"));
#if defined(_WIN32)
    _snwprintf(s_dl.wdir, FFX_PATH_MAX, L"%ls", s_dl.dir);
    s_dl.wdir[FFX_PATH_MAX - 1] = 0;
#else
    dlss_wide(s_dl.dir, s_dl.wdir, FFX_PATH_MAX);
#endif
    s_dl.wdata[0] = 0;
    const char* e = getenv("RSX_DLSS_DATA");
    if (e && *e) dlss_wide(e, s_dl.wdata, FFX_PATH_MAX);
    if (!s_dl.wdata[0]) memcpy(s_dl.wdata, s_dl.wdir, sizeof s_dl.wdata);
}

/* The bridge, once, and NGX on the device (the body of dlss_load, and the work of dlss_bg_main's thread: it reads
 * no environment, the folders are in s_dl.dir and s_dl.data already). The value s_dl.load takes: 1 ready, -1 no
 * files, -2 the bridge or NGX said no. */
static int dlss_load_work(void* dev)
{
    char u[FFX_PATH_MAX * 3];
    ffx_path_u8(s_dl.dir, u, sizeof u);
    if (!s_dl.mod) {
        ffx_ch path[FFX_PATH_MAX];
        path[0] = 0;
        if (s_dl.dir[0]) {
            ffx_sprint(path, FFX_PATH_MAX, FFX_JOIN, s_dl.dir, DLSS_DLL_BRIDGE);
            path[FFX_PATH_MAX - 1] = 0;
            s_dl.mod = ffx_lib_open(path);
#if defined(_WIN32)
            if (!s_dl.mod && ffx_there(path) && GetLastError() == ERROR_MOD_NOT_FOUND) {
                printf("[DLAA] the DLSS bridge in %s cannot load: it needs the Microsoft Visual C++ 2015-2022 "
                       "runtime (x64): TAA instead\n", u);
                s_up_why_dlss = UP_WHY_RUNTIME;
                return -1;
            }
#else
            if (!s_dl.mod && ffx_there(path)) {   /* (a library it needs is not on this system: the loader says which) */
                const char* why = dlerror();
                printf("[DLAA] the DLSS bridge in %s does not load: %s: TAA instead\n", u, why ? why : "?");
                s_up_why_dlss = UP_WHY_FILES;
                return -2;
            }
#endif
        }
        if (s_dl.mod) {
            s_dl.api     = (DlssApiFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("api"));
            s_dl.init    = (DlssInitFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("init"));
            s_dl.create  = (DlssCreateFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("create"));
            s_dl.eval    = (DlssEvalFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("eval"));
            s_dl.release = (DlssReleaseFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("release"));
            s_dl.shutdown = (DlssShutdownFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("shutdown"));
            s_dl.why     = (DlssWhyFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("why"));
            s_dl.preset  = (DlssPresetFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("preset"));   /* (optional on D3D12) */
#if defined(DLSS_VK)
            s_dl.dext    = (DlssExtFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("device_extensions"));
            s_dl.why_code = (DlssWhyCodeFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("why_code"));
#endif
        }
        if (!s_dl.mod || !s_dl.api || !s_dl.init || !s_dl.create || !s_dl.eval || !s_dl.release || !s_dl.shutdown || !s_dl.why
#if defined(DLSS_VK)
            || !s_dl.dext || !s_dl.why_code   /* (a bridge built before its Vulkan half has none of them) */
#endif
        ) {
            const int had = s_dl.mod != NULL;
            if (s_dl.mod) { ffx_lib_close(s_dl.mod); s_dl.mod = NULL; }
            printf("[DLAA] no DLSS bridge (%s) in %s%s: TAA instead\n", DLSS_BRIDGE_U8, u,
                   had ? " (this one was built before DLSS on Vulkan)" : "");
            s_up_why_dlss = UP_WHY_FILES;
            memcpy(s_dl.miss, path, sizeof s_dl.miss);
            if (!s_dl.dir[0] || ffx_there(s_dl.miss)) s_dl.miss[0] = 0;
            s_dl.mtick = (unsigned)GetTickCount() | 1u;
            return -1;
        }
        if (s_dl.api() != DLSS_API_NOW) {
            printf("[DLAA] the DLSS bridge in %s is version %d, not %d: TAA instead\n", u, s_dl.api(), DLSS_API_NOW);
            ffx_lib_close(s_dl.mod);
            s_dl.mod = NULL;
            s_up_why_dlss = UP_WHY_FILES;
            return -2;
        }
#if !defined(DLSS_VK)
        s_dl.why_code = (DlssWhyCodeFn)ffx_lib_sym(s_dl.mod, DLSS_SYM("why_code"));   /* (optional: an older bridge has none) */
#endif
    }
#if defined(DLSS_VK)
    /* NGX on the renderer's device: made with what NGX asks for (gpu_vk's GPU_DEVICE_NGX), or it cannot run. */
    (void)dev;
    void* const inst = gpu_native(s_rc_dev, GPU_NATIVE_INSTANCE, 0);
    void* const pd = gpu_native(s_rc_dev, GPU_NATIVE_ADAPTER, 0);
    void* const vdev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    void* const gdpa = gpu_native(s_rc_dev, GPU_NATIVE_PROC, 0);
    if (!inst || !pd || !vdev || !gdpa) return -2;
    {
        const char* need[32];
        const int nn = s_dl.dext(inst, pd, DES_DLSS_VK_SR, need, 32);
        if (nn < 0) {
            printf("[DLAA] DLSS is not available here: %s: TAA instead\n", s_dl.why());
            s_up_why_dlss = UP_WHY_START;
            return -2;
        }
        for (int i = 0; i < nn; i++)
            if (!gpu_native(s_rc_dev, GPU_NATIVE_EXTENSION, (uintptr_t)need[i])) {
                printf("[DLAA] the Vulkan device was made without %s, which DLSS needs: TAA instead\n", need[i]);
                s_up_why_dlss = UP_WHY_GPU;
                return -2;
            }
    }
    const unsigned av = s_dl.init(inst, pd, vdev, (void*)(uintptr_t)vkGetInstanceProcAddr, gdpa, s_dl.wdir, s_dl.wdata);
    s_dl.avail = av;
    if (av) s_dl.up = 1;
    if (!(av & DES_DLSS_VK_SR)) {
        printf("[DLAA] DLSS is not available here: %s: TAA instead\n", s_dl.why());
        s_up_why_dlss = dlss_why_of(s_dl.why_code(DES_DLSS_VK_SR), s_dl.why());
        return -2;
    }
    printf("[DLAA] using NVIDIA DLSS (DLAA) on Vulkan through the bridge in %s\n", u);
#else
    if (!s_dl.init(dev, s_dl.wdir, s_dl.wdata)) {
        printf("[DLAA] DLSS is not available here: %s: TAA instead\n", s_dl.why());
        s_up_why_dlss = dlss_why_of(s_dl.why_code ? s_dl.why_code() : -1, s_dl.why());
        return -2;
    }
    s_dl.up = 1;
    printf("[DLAA] using NVIDIA DLSS (DLAA) through the bridge in %s\n", u);
#endif
    return 1;
}

static int dlss_bg_settle(int wait);   /* (below: DLSS's start on its own thread) */

/* The bridge, once, and NGX on the device: 1 when DLSS can run. While RSX_DLSS_BG's thread is still on it: 0, and
 * nothing is marked (the caller asks again). */
static int dlss_load(void* dev)
{
    if (!dlss_bg_settle(0)) return 0;
    if (s_dl.load == -1 && s_dl.lgen != ps3_env_gen) s_dl.load = 0;   /* a setenv since: look again */
    if (s_dl.load == -1 && up_appeared(s_dl.miss, &s_dl.mtick)) s_dl.load = 0;   /* the files came */
    if (s_dl.load) return s_dl.load > 0;
    s_dl.load = -1;
    s_dl.lgen = ps3_env_gen;
    dlss_dirs();
    s_dl.load = dlss_load_work(dev);
    return s_dl.load > 0;
}

/* RSX_DLSS_BG (default 1; 0: the start runs on the render thread, where it is first asked for, as it always did).
 * NVIDIA's start (the bridge's load and NGX's init: about 2.3 s on the test PC, and RSX_FG=2's Streamline start the
 * same kind) is slow and needs only the device, so a thread begins it as soon as the device exists (dlss_bg_start,
 * from init_d3d12) and it overlaps the game's own start. The render thread never calls into NGX or Streamline while
 * the thread runs (they must not be called from two threads at once, and the thread does the two in a row, DLSS's first):
 * dlss_load says "not yet" (0, nothing marked) and dlss_prewarm asks again at the next batch; the first frame that
 * really runs DLSS (dlss_run) waits for the thread, so the picture is never TAA instead. The thread reads no
 * environment: the folders and options are read here, before it starts. Streamline's part ends in the plain swap
 * chain standing until fg_switch makes the Streamline one (rsxc_fg.inc). */
static struct {
    HANDLE   th;               /* the thread (NULL: none); it ends when both jobs are done */
    int      dl, sl;           /* the jobs not taken yet: DLSS's load, Streamline's prepare */
    void*    dev;
    unsigned gen;              /* ps3_env_gen when the DLSS job started */
    int      dl_res, sl_res;   /* the results: s_dl.load's value; 1 when Streamline is up */
    double   dl_ms, sl_ms;     /* what each took on the thread */
#if defined(RC_FG_D3D12)
    SlArgs   sla;
#endif
} s_bg;

static double bg_ms(LARGE_INTEGER a, LARGE_INTEGER b)
{
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    return fq.QuadPart > 0 ? (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)fq.QuadPart : 0.0;
}

static DWORD WINAPI dlss_bg_main(LPVOID unused)
{
    (void)unused;
    LARGE_INTEGER a, b;
    /* DLSS first: NGX started after Streamline's start (before Streamline has the device) does not find
     * nvngx_dlss.dll (FeatureInitResult 0xBAD00004, "feature not found"), and DLSS chosen with DLSS frame generation
     * was TAA at every start (issue #979). In this order both run, as when DLSS is on before frame generation is
     * switched on in the menu. */
    if (s_bg.dl) {
        QueryPerformanceCounter(&a);
        s_bg.dl_res = dlss_load_work(s_bg.dev);
        QueryPerformanceCounter(&b);
        s_bg.dl_ms = bg_ms(a, b);
    }
#if defined(RC_FG_D3D12)
    if (s_bg.sl) {
        QueryPerformanceCounter(&a);
        s_bg.sl_res = sl_prepare_run(&s_bg.sla, s_bg.dev);
        QueryPerformanceCounter(&b);
        s_bg.sl_ms = bg_ms(a, b);
    }
#endif
    return 0;
}

/* Waits for the thread when wait (else: 1 when it has ended, 0 while it runs); the time the caller waited, in ms
 * (-1: it had not run to the end yet and the caller did not wait). */
static double bg_join(int wait)
{
    if (WaitForSingleObject(s_bg.th, 0) == WAIT_OBJECT_0) return 0.0;
    if (!wait) return -1.0;
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    WaitForSingleObject(s_bg.th, INFINITE);
    QueryPerformanceCounter(&b);
    return bg_ms(a, b);
}

static void bg_reap(void)
{
    if (s_bg.th && !s_bg.dl && !s_bg.sl) {
        WaitForSingleObject(s_bg.th, INFINITE);
        CloseHandle(s_bg.th);
        s_bg.th = NULL;
    }
}

/* DLSS's part of the thread is taken: s_dl.load is its result (a setenv since the start can still look again
 * for missing files, as dlss_load has it). 1 when there is none or it is taken, 0 while the thread runs and not
 * wait. wait: at the first frame that runs DLSS. */
static int dlss_bg_settle(int wait)
{
    if (!s_bg.dl) {   /* (Streamline's job alone: NGX is not started beside it either, from this thread) */
        if (!s_bg.th) return 1;
        return bg_join(wait) >= 0.0;
    }
    const double w = bg_join(wait);
    if (w < 0.0) return 0;
    s_bg.dl = 0;
    s_dl.load = s_bg.dl_res;
    s_dl.lgen = s_bg.gen;
    if (w >= 1.0)
        printf("[DLAA] DLSS's start on its own thread: %.0f ms, waited %.0f ms at the first DLSS frame\n", s_bg.dl_ms, w);
    else
        printf("[DLAA] DLSS's start on its own thread: %.0f ms (the render thread did not wait)\n", s_bg.dl_ms);
    bg_reap();
    return 1;
}

#if defined(RC_FG_D3D12)
/* Streamline's part, for sl_prepare and fg_switch: 0 none (not started on the thread, or taken), 1 up, 2 it said
 * no (it printed why). Waits for the thread. */
static int dlss_bg_sl_take(void)
{
    if (!s_bg.sl) return 0;
    const double w = bg_join(1);
    s_bg.sl = 0;
    if (w >= 1.0)
        printf("[FG] Streamline's start on its own thread: %.0f ms, waited %.0f ms at the switch\n", s_bg.sl_ms, w);
    else
        printf("[FG] Streamline's start on its own thread: %.0f ms (the render thread did not wait)\n", s_bg.sl_ms);
    const int r = s_bg.sl_res ? 1 : 2;
    bg_reap();
    return r;
}
static int dlss_bg_sl_running(void) { return s_bg.th && WaitForSingleObject(s_bg.th, 0) != WAIT_OBJECT_0; }
static void dlss_bg_sl_idle(void) { if (s_bg.th) bg_join(1); }   /* (nothing of NVIDIA's runs on another thread now) */
static int dlss_bg_sl_pending(void) { return s_bg.sl; }
#endif

/* init_d3d12, the device stands: starts the thread for what is chosen now (RSX_AA=5: DLSS; RSX_FG=2: Streamline).
 * Nothing else is chosen, or the knob is 0, or no thread: nothing changes. */
static void dlss_bg_start(void)
{
    if (s_bg.th || s_bg.dl || s_bg.sl || !ps3_env_int("RSX_DLSS_BG", 1)) return;
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    if (!dev) return;
    int dl = rc_be_dlss && aa_mode() == 5 && !s_dl.load;
#if defined(RC_FG_VK)
    if (rc_be_dlss && ps3_env_int("RSX_FG", 0) >= 2 && !s_dl.load) dl = 1;   /* (DLSS frame generation starts NGX too) */
#endif
    int sl = 0;
#if defined(RC_FG_D3D12)
    sl = rc_be_ffx && fg_engine() == 2 && !s_sl.mod && !s_fgsw.sl_dead;
#endif
    if (!dl && !sl) return;
    s_bg.dev = dev;
    s_bg.dl_res = s_bg.sl_res = 0;
    s_bg.dl_ms = s_bg.sl_ms = 0.0;
    s_bg.gen = ps3_env_gen;
    if (dl) dlss_dirs();
#if defined(RC_FG_D3D12)
    if (sl) sl_args(&s_bg.sla);
#endif
    s_bg.dl = dl;
    s_bg.sl = sl;
    s_bg.th = CreateThread(NULL, 0, dlss_bg_main, NULL, 0, NULL);
    if (!s_bg.th) s_bg.dl = s_bg.sl = 0;   /* (the old way: where it is first asked for) */
}

/* NVIDIA's letter for a model number ("default" for 0). */
static const char* dlss_preset_name(u32 p)
{
    static const char* const n[16] = { "default", "A", "B", "C", "D", "E (CNN)", "F (CNN)", "G", "H", "I",
                                       "J (transformer)", "K (transformer)", "L (transformer)", "M (transformer)", "N", "O" };
    return p < 16 ? n[p] : "?";
}

/* RSX_DLSS_PRESET's model: K, or E on a GPU with under 7 GB of its own memory, for "auto" (unset); 0 for "default". */
static u32 dlss_preset_knob(void)
{
    static unsigned gen;
    static int known;
    static u32 v;
    if (known && gen == ps3_env_gen) return v;
    known = 1;
    gen = ps3_env_gen;
    const char* e = getenv("RSX_DLSS_PRESET");
    v = ~0u;   /* auto */
    if (e && *e) {
        const char c = (char)(e[0] & ~0x20);
        if (e[0] >= '0' && e[0] <= '9') v = (u32)atoi(e) & 0xFFu;
        else if (!DLSS_IEQ(e, "default")) v = 0;
        else if (!e[1] && (c == 'E' || c == 'F' || c == 'J' || c == 'K' || c == 'L' || c == 'M')) v = (u32)(c - 'A' + 1);
    }
    if (v == ~0u) {
        static u64 vram = ~0ull;
        if (vram == ~0ull) {
            gpu_adapter_info ai;
            memset(&ai, 0, sizeof ai);
            if (s_rc_dev) gpu_adapter(s_rc_dev, &ai);
            vram = ai.vram;
        }
        v = vram && vram < DLSS_CNN_BELOW ? DLSS_PRESET_E : DLSS_PRESET_K;
    }
    return v;
}

/* The model to ask for now: the knob's once it has held DLSS_PRESET_SETTLE DLSS frames (at once the first time). */
static u32 dlss_preset_now(void)
{
    const u32 want = dlss_preset_knob();
    if (!s_dl.pre_set) {
        s_dl.pre_set = 1;
        s_dl.pre = s_dl.pre_want = want;
        s_dl.pre_held = 0;
    } else if (want != s_dl.pre) {
        if (want != s_dl.pre_want) { s_dl.pre_want = want; s_dl.pre_held = 0; }
        if (++s_dl.pre_held >= DLSS_PRESET_SETTLE) { s_dl.pre = want; s_dl.pre_held = 0; }
    } else {
        s_dl.pre_want = want;
        s_dl.pre_held = 0;
    }
    return s_dl.pre;
}

/* The model bits of the feature's flags (none when the bridge cannot ask for one): dlss_run's and dlss_prewarm's. */
static u32 dlss_preset_bits(void)
{
    return s_dl.preset ? DES_DLSS_PRESET(dlss_preset_now()) : 0u;
}

/* The feature for the render size w x h, the output size ow x oh (the same
 * for DLAA, pct 100; the UI's below it with RSX_UPSCALE, pct the knob's, which
 * the bridge takes to DLSS's nearest quality value) and flags fl, made on the
 * open list (again when they change). 1 when it is there. A feature goes only
 * when no open list has used it and the GPU has finished with the lists that
 * did; until then (0) the batch runs TAA. */
static int dlss_feature(void* cmdl, u32 w, u32 h, u32 ow, u32 oh, u32 pct, u32 fl)
{
    static int ae = 1;
    PS3_KNOB(ae, ps3_env_int("RSX_DLSS_AUTOEXP", 1));
    if (!ae) fl &= ~DES_DLSS_AUTO_EXPOSURE;   /* (a diagnostic: DLSS with no exposure of its own) */
    if (s_dl.feat) {
        if (s_dl.fw == w && s_dl.fh == h && s_dl.fow == ow && s_dl.foh == oh && s_dl.fpct == pct && s_dl.ffl == fl) return 1;
        const gpu_fence last = rc_last_frame_fence();
        if (s_dl.used && s_dl.ufence == last) return 0;   /* its list is still being recorded */
        if (last && gpu_fence_wait(s_rc_dev, last, 2000)) {
            printf("[DLAA] the GPU has not finished its work after 2 s: the DLSS feature stays\n");
            return 0;
        }
        s_dl.release();
        s_dl.feat = 0;
        s_dl.used = 0;
        s_dl.lvalid = 0;
    }
    if (s_dl.xfail && s_dl.xw == w && s_dl.xh == h && s_dl.xow == ow && s_dl.xoh == oh && s_dl.xpct == pct && s_dl.xfl == fl)
        return 0;
    s_dl.xfail = 1;   /* until it is made */
    s_dl.xw = w; s_dl.xh = h; s_dl.xow = ow; s_dl.xoh = oh; s_dl.xpct = pct; s_dl.xfl = fl;
#if defined(DLSS_VK)
    cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);   /* (asked again right before: no pass open) */
#endif
    const int ok = s_dl.create(cmdl, w, h, ow, oh, pct, fl);
    /* NGX set its own descriptor heaps on the list: ours again at once, for whatever follows */
    gpu_cmd_set_table_pools(s_rc_cmd, s_rc_srv_pool, s_rc_samp_pool);
    if (!ok) {
        static int said;
        if (said++ < 4)   /* (each failure is for its own sizes, and the next size change tries again) */
            printf("[DLAA] the DLSS feature could not be made at %ux%u -> %ux%u: %s: TAA instead\n", w, h, ow, oh, s_dl.why());
        s_up_why_dlss = UP_WHY_START;
        return 0;
    }
    {
        static u32 said;
        if (said++ < 20) {
            const u32 p = (fl & DES_DLSS_PRESET_MASK) >> DES_DLSS_PRESET_SHIFT;
            printf("[DLAA] DLSS feature %ux%u -> %ux%u (%u%%), model %s asked for%s%c", w, h, ow, oh, pct, dlss_preset_name(p),
                   s_dl.preset ? "" : " (this bridge cannot ask for one: NVIDIA's default)", 10);
        }
    }
    s_dl.feat = 1;
    s_dl.fw = w; s_dl.fh = h; s_dl.fow = ow; s_dl.foh = oh; s_dl.fpct = pct; s_dl.ffl = fl;
    s_dl.used = 1;
    s_dl.ufence = rc_last_frame_fence();
    s_dl.lvalid = 0;   /* no history yet */
    s_dl.xfail = 0;
    return 1;
}

/* The feature's flags for a scene target in RGBA16F (fp16) or not: dlss_run's
 * and dlss_prewarm's, which must agree or the first run remakes the feature. */
static u32 dlss_flags(int fp16)
{
    static int ldrk = 1;
    PS3_KNOB(ldrk, ps3_env_int("RSX_DLSS_LDR", 1));
    /* RGBA8 T: the guide's LDR input is the colour as the game wrote it (perceptual, sRGB), with IsHDR off */
    const int pq = !fp16 && (ldrk & 1);
    u32 fl = (pq && (ldrk & 2)) ? 0u : DES_DLSS_AUTO_EXPOSURE;
    if (fp16 || (!pq && (ldrk & 4))) fl |= DES_DLSS_HDR;   /* (4: linear RGBA8 in HDR mode, the guide's other way) */
    return fl;
}

/* RSX_DLSS_PREWARM (default 1; 0 off): NVIDIA's start (dlss_load) and the
 * feature are made in a presented batch with no 3D scene (a loading screen, a
 * menu, the title's one-op copy batch) while RSX_AA=5 has no feature yet, so
 * the first DLSS frame does not wait for them. The sizes are the last run's,
 * or else the scene target's from the display buffer's size and the scale
 * the targets are made at (rsx_scale_wanted): a guess that turns out wrong costs
 * only the remake the first run would have done anyway. Each guess is tried
 * once. Live. 1 when NGX made the feature on the open list (it sets its own
 * heaps and state there: the caller binds the batch's again). */
static int dlss_prewarm(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_DLSS_PREWARM", 1));
    if (!on || !rc_be_dlss || s_dl.feat || s_dl.load == -2 || !s_d3d.width || !s_d3d.height) return 0;
    if (!dlss_bg_settle(0)) return 0;   /* (RSX_DLSS_BG: NVIDIA's start is still on its thread: the next batch asks again) */
    u32 w = s_dl.pw, h = s_dl.ph;
    int fp16 = s_dl.pfp16;
    if (!s_dl.pknown) {
        const u32 k = rsx_scale_wanted();   /* (the scale the targets are remade at, RSX_UPSCALE's) */
        w = k == 100 ? s_d3d.width : (u32)(((u64)s_d3d.width * k + 50) / 100);
        h = k == 100 ? s_d3d.height : (u32)(((u64)s_d3d.height * k + 50) / 100);
        fp16 = s_hdr.active;
    }
    const int up = up_on() && s_up_ui_w && s_up_ui_h;
    const u32 ow = up ? s_up_ui_w : w, oh = up ? s_up_ui_h : h, pct = up ? (u32)up_pct() : 100u;
    const u32 fl = dlss_flags(fp16);
    if (s_dl.wtried && s_dl.ww == w && s_dl.wh == h && s_dl.wow == ow && s_dl.woh == oh && s_dl.wpct == pct &&
        s_dl.wfl == fl)
        return 0;
    s_dl.wtried = 1;
    s_dl.ww = w; s_dl.wh = h; s_dl.wow = ow; s_dl.woh = oh; s_dl.wpct = pct; s_dl.wfl = fl;
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    if (!dev || !cmdl) return 0;
    LARGE_INTEGER t0, t1, t2, fq;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    const int was = s_dl.load;
    if (!dlss_load(dev)) return 0;
    QueryPerformanceCounter(&t1);
    const int ok = dlss_feature(cmdl, w, h, ow, oh, pct, fl | dlss_preset_bits());   /* (after the load: the bridge says if it takes a model) */
    QueryPerformanceCounter(&t2);
    static u32 lines;
    if (lines < 10 && fq.QuadPart > 0) {
        lines++;
        printf("[DLAA] made ahead in a frame with no 3D scene: %s%.0f ms, the feature %ux%u -> %ux%u %.0f ms%s%c",
               was == 1 ? "" : "DLSS's start ", was == 1 ? 0.0 : (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart,
               w, h, ow, oh, (double)(t2.QuadPart - t1.QuadPart) * 1000.0 / (double)fq.QuadPart, ok ? "" : " (failed)", 10);
    }
    return 1;
}

static void dlss_count(int reset, int failed)
{
    s_dl.runs++;
    if (reset) s_dl.resets++;
    if (failed) s_dl.fails++;
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_DLSS_LOG", 0));
    if (s_dl.runs < (lg > 1 ? (u32)lg : DLSS_ST_RUNS)) return;
    if (lg > 0 && s_dl.lines < 50) {
        s_dl.lines++;
        printf("[DLAA] %u runs: %u started again (a history of its own was not there, or a camera cut), %u failed%c",
               s_dl.runs, s_dl.resets, s_dl.fails, 10);
    }
    s_dl.runs = s_dl.resets = s_dl.fails = 0;
}

#if defined(DLSS_VK)
/* A texture as NGX's Vulkan side takes it (w x h: the part it reads or writes). 0 when the renderer cannot say. */
static int dlss_vk_image(DesVkImage* o, gpu_texture t, u32 w, u32 h)
{
    o->image = (unsigned long long)(uintptr_t)gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, t.id);
    o->view = (unsigned long long)(uintptr_t)gpu_native(s_rc_dev, GPU_NATIVE_VIEW, t.id);
    o->format = (unsigned)(uintptr_t)gpu_native(s_rc_dev, GPU_NATIVE_FORMAT, t.id);
    o->w = w;
    o->h = h;
    return o->image && o->view && o->format;
}
#endif

/* DLAA on T (sc->t, aa_pick's target), at the split: the arguments are ffx_run's,
 * and jit this batch's jitter in T's pixels (RfJob's jit: positive x right,
 * positive y down). Leaves T in RENDER_TARGET, its depth and the velocity target
 * as they were; the caller binds the batch's state again. 1 when it ran (0: the
 * caller runs TAA). ow x oh: ffx_run's (0: DLAA into T; else the UI's size
 * with RSX_UPSCALE: the picture is left in s_ffx.tex[1] for up_land). */
static int dlss_run(const SceneCam* sc, u32 par, const float* jit, const float* mv_m, int mv_far, int vel, int hok,
                    u32 ow, u32 oh)
{
    (void)par;
    if (!rc_be_dlss) return 0;
    s_taa.hok = hok;
    OffRT* r = &s_d3d.off_rt[sc->t];
    const int fp16 = r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT;
    if (!GPU_VALID(r->tex) || (r->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && !fp16) || r->hw != sc->w || r->hh != sc->h ||
        sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) || s_zeta[sc->z].hw != r->hw || s_zeta[sc->z].hh != r->hh ||
        !taa_ready() || !taa_targets(r->hw, r->hh))
        return 0;
    const u32 w = r->hw, h = r->hh;
    const int up = ow && oh;   /* RSX_UPSCALE */
    const u32 uw = up ? ow : w, uh = up ? oh : h;
    if (!up_rule_sizes_ok(w, h, uw, uh)) return 0;   /* (a render size past the output: DLSS makes none; TAA runs, no failure kept) */
    if (s_dl.dfail && (s_dl.dw != w || s_dl.dh != h || s_dl.dow != uw || s_dl.doh != uh)) s_dl.dfail = 0;
    if (s_dl.dfail) return 0;
    static unsigned gen;
    static int jsign = 1, ldrk = 0;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        jsign = ps3_env_int("RSX_DLSS_JSIGN", 1);
        ldrk = ps3_env_int("RSX_DLSS_LDR", 1);
    }
    /* RGBA8 T: the guide's LDR input is the colour as the game wrote it (perceptual, sRGB), with IsHDR off */
    const int pq = !fp16 && (ldrk & 1);
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    dlss_bg_settle(1);   /* (RSX_DLSS_BG: the first DLSS frame waits for NVIDIA's start rather than run TAA) */
    if (!dev || !cmdl || !dlss_load(dev) || !ffx_ready() || !ffx_targets(w, h, uw, uh)) return 0;
    const u32 fl = dlss_flags(fp16) | dlss_preset_bits();   /* (RSX_DLSS_PRESET: a change remakes the feature) */
    if (!dlss_feature(cmdl, w, h, uw, uh, up ? (u32)up_pct() : 100u, fl)) return 0;
    if (!GPU_VALID(off_rt_snapshot(sc->t))) return 0;
#if defined(DLSS_VK)
    /* The images as NGX's Vulkan side takes them: image, view and format (the depth is FSR's R32F copy of it). */
    DesDlssVkEval e;
    memset(&e, 0, sizeof e);
    if (!dlss_vk_image(&e.color, s_ffx.tex[0], w, h) || !dlss_vk_image(&e.out, s_ffx.tex[1], uw, uh) ||
        !dlss_vk_image(&e.motion, s_taa.tex[0], w, h) || !dlss_vk_image(&e.depth, s_ffx.tex[2], w, h))
        return 0;
#else
    void* const res_lin = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_ffx.tex[0].id);
    void* const res_out = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_ffx.tex[1].id);
    void* const res_mot = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_taa.tex[0].id);
    void* const res_dep = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_zeta[sc->z].tex.id);
    if (!res_lin || !res_out || !res_mot || !res_dep) return 0;
#endif

    gpu_cmd* const c = s_rc_cmd;
    vel = vel && GPU_VALID(s_mvt.tex) && s_mvt.w == w && s_mvt.h == h;
    if (mvs_novel()) vel = 0;   /* (RSX_FG_MVSTAT_NOVEL, a diagnostic) */
    const int reset = !(s_taa.hok && mv_far && s_taa.by == 5 && s_dl.lvalid && s_dl.lw == w && s_dl.lh == h &&
                        s_dl.low == uw && s_dl.loh == uh && s_dl.lfmt == r->dxgi);
    const u32 at3 = smaa_srv(), at1 = aa_srv();   /* (s_rf_par's: this batch's half) */
    const gpu_state zst = s_zeta[sc->z].st, vst = s_mvt.st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    if (vel) mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
    taa_state(c, 3, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* Every slot written, as ffx_run's. */
    taa_motion_in(sc, vel, at3);
    srv_write(at3 + 3, r->snap_tex, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 4, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 5, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at1, s_ffx.tex[1], TAA_FMT, GPU_SWIZZLE_IDENTITY);

    /* 1. lin (FSR's pass) */
    float k[32];
    memset(k, 0, sizeof k);
    k[16] = (float)w; k[17] = (float)h;
    k[18] = pq ? 1.0f : 0.0f;
    k[19] = fp16 ? 1.0f : 0.0f;
    ffx_state(c, 0, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_ffx.lin_rtv, w, h, s_taa.lay3, s_ffx.lin, at3 + 3, k);
    /* 2. motion (no history to follow after a reset: no motion then) */
    float km[32];
    memset(km, 0, sizeof km);
    taa_motion_pass(sc, r, !reset, vel, 4u, mv_m, at3, km);
    mvs_note(w, h, reset, vel);
#if defined(DLSS_VK)
    /* 2b. the depth's copy (FSR's pass: pass 1's table, t0 the depth). 3. DLSS: every image in GENERAL (COMMON is
     * GENERAL for a target; out, a storage image, is GENERAL in every state), as NGX's Vulkan side takes them. */
    ffx_state(c, 2, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_ffx.dep_rtv, w, h, s_taa.lay3, s_ffx.dep, at3, k);
    ffx_state(c, 0, GPU_STATE_COMMON);
    ffx_state(c, 2, GPU_STATE_COMMON);
    taa_state(c, 0, GPU_STATE_COMMON);
    ffx_state(c, 1, GPU_STATE_UNORDERED_ACCESS);
#else
    zeta_transition(sc->z, GPU_STATE_NON_PIXEL_SHADER_RESOURCE);

    /* 3. DLSS: its inputs are compute reads, its output a storage image. */
    ffx_state(c, 0, GPU_STATE_NON_PIXEL_SHADER_RESOURCE);
    taa_state(c, 0, GPU_STATE_NON_PIXEL_SHADER_RESOURCE);
    ffx_state(c, 1, GPU_STATE_UNORDERED_ACCESS);
#endif
    static const float zero2[2] = {0.0f, 0.0f};
    const float* const jo = jit ? jit : zero2;
    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    float dt = 33.3f;
    if (s_dl.t_valid && fq.QuadPart > 0) dt = (float)((double)(now.QuadPart - s_dl.t_last.QuadPart) * 1000.0 / (double)fq.QuadPart);
    dt = dt < 1.0f ? 1.0f : dt > 100.0f ? 100.0f : dt;
    s_dl.t_last = now;
    s_dl.t_valid = 1;
#if defined(DLSS_VK)
    e.size = sizeof e;
    e.cmd = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)c);   /* (last: the pass ends, the held barriers go) */
    e.w = w; e.h = h;
#else
    DesDlssEval e;
    memset(&e, 0, sizeof e);
    e.size = sizeof e;
    e.cmd = cmdl;
    e.color = res_lin;
    e.depth = res_dep;
    e.motion = res_mot;
    e.out = res_out;
    e.w = w; e.h = h;
    e.out_w = uw; e.out_h = uh;
#endif
    e.jit_x = jo[0] * (jsign == -1 || jsign == 2 ? -1.0f : 1.0f);
    e.jit_y = jo[1] * (jsign == -1 || jsign == 3 ? -1.0f : 1.0f);
    e.mv_x = (float)w; e.mv_y = (float)h;
    e.frame_ms = dt;
    e.reset = reset;
    s_ffx.last_jit[0] = e.jit_x;   /* (RSX_FG=2's inputs get the same: rsxc_fg.inc) */
    s_ffx.last_jit[1] = e.jit_y;
    s_ffx.last_reset = reset;
    const int ok = s_dl.eval(&e);
    s_dl.used = 1;
    s_dl.ufence = rc_last_frame_fence();
    dlss_count(reset, !ok);
    /* DLSS set its own descriptor heaps and pipeline state. */
    gpu_cmd_set_table_pools(c, s_rc_srv_pool, s_rc_samp_pool);
    ffx_state(c, 1, GPU_STATE_PIXEL_SHADER_RESOURCE);
    zeta_transition(sc->z, zst);
    if (!ok) {
        static int said;
        if (!said) {
            said = 1;
            printf("[DLAA] the DLSS call failed at %ux%u -> %ux%u: %s: TAA instead\n", w, h, uw, uh, s_dl.why());
        }
        s_dl.dfail = 1;
        s_up_why_dlss = UP_WHY_START;
        s_dl.dw = w; s_dl.dh = h; s_dl.dow = uw; s_dl.doh = uh;
        if (vel) mvt_state(c, vst);
        s_dl.lvalid = 0;
        return 0;
    }
    if (up) {   /* 4. out: later, into T' (up_land, rsxc_ffx.inc) */
        s_up.pend = 1; s_up.pq = pq; s_up.fp16 = fp16; s_up.ow = uw; s_up.oh = uh;
    } else {
        /* 4. out, into T (RGB only; FSR's pass) */
        off_rt_transition(sc->t, GPU_STATE_RENDER_TARGET);
        taa_draw(c, r->rtv, w, h, s_taa.lay1, s_ffx.out[fp16], at1, k);
    }
    if (vel) mvt_state(c, vst);
    s_taa.hok = 1;
    s_taa.by = 5;
    s_up_why_dlss = UP_WHY_NONE;
    s_dl.lvalid = 1;
    s_dl.lw = w; s_dl.lh = h; s_dl.low = uw; s_dl.loh = uh; s_dl.lfmt = r->dxgi;
    s_dl.pknown = 1; s_dl.pw = w; s_dl.ph = h; s_dl.pfp16 = fp16;
    return 1;
}

/* RSX_UPSCALE: whether the upscaler RSX_AA names (4 FSR, 5 DLSS) can run now:
 * loaded, with no failed context, feature or call. jit_apply's long sequence
 * (up_phases) is for it only; TAA, which runs where it cannot, keeps its 8. */
static int up_engine_ok(void)
{
    if (aa_mode() == 4) return ffx_engine_ok();
    if (aa_mode() == 5) return rc_be_dlss && s_dl.load == 1 && !s_dl.dfail && !s_dl.xfail;
    return 0;
}

/* RSX_UPSCALE's line: whether the load of the upscaler RSX_AA names has been tried. */
static int up_engine_tried(void)
{
    if (aa_mode() == 4) return ffx_engine_tried();
    if (aa_mode() == 5) return s_dl.load != 0;
    return 1;
}

/* The history of both starts again (a split that failed after one ran). */
static void up_forget(void) { ffx_forget(); s_dl.lvalid = 0; }

/* The renderer's teardown (rc_backend_shutdown), after the GPU wait and before
 * the device goes: the feature and NGX end, and a restart starts them again. */
static void dlss_shutdown(void)
{
    dlss_bg_settle(1);   /* (RSX_DLSS_BG: the thread ends first, and its start is taken, so NGX is shut down below) */
#if defined(RC_FG_D3D12)
    if (s_bg.sl) { dlss_bg_sl_take(); }
#endif
    if (s_dl.up && s_dl.mod) {
        s_dl.release();
        s_dl.shutdown(gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0));
    }
    s_dl.up = 0;
    s_dl.feat = s_dl.used = s_dl.xfail = s_dl.dfail = s_dl.lvalid = s_dl.t_valid = s_dl.pre_set = 0;
    s_dl.wtried = 0;
    if (s_dl.load == 1) s_dl.load = 0;
}

#else  /* a Mac, or no FSR backend */

static void dlss_shutdown(void) {}
static void dlss_bg_start(void) {}
static int dlss_prewarm(void) { return 0; }
static int up_engine_ok(void) { return aa_mode() == 4 && ffx_engine_ok(); }
static int up_engine_tried(void) { return aa_mode() == 4 ? ffx_engine_tried() : 1; }
static void up_forget(void) { ffx_forget(); (void)s_up_why_fsr; (void)s_up_why_dlss; }

static int dlss_run(const SceneCam* sc, u32 par, const float* jit, const float* mv_m, int mv_far, int vel, int hok,
                    u32 ow, u32 oh)
{
    (void)sc; (void)par; (void)jit; (void)mv_m; (void)mv_far; (void)vel; (void)hok; (void)ow; (void)oh;
    return rc_be_dlss && 0;   /* (NVIDIA's DLSS: D3D12, and Vulkan on Windows and Linux) */
}

#endif

#if defined(RC_UP_NAME)
/* For a menu, through rsxc_up_why (rsx_out.c), which asks the renderer that runs (each one's copy is
 * rsxc_up_why_<backend>): why the upscaler RSX_AA names (4 FSR 3.1, 5 DLSS) is not running, as UP_WHY_* (rsxc_up.inc):
 * 0 when it is, when none is named, or before it was first asked for (TAA runs in its place while it is not). On every
 * platform: a Mac's Vulkan answers UP_WHY_BACKEND for DLSS. */
int RC_UP_NAME(rsxc_up_why)(void);
int RC_UP_NAME(rsxc_up_why)(void)
{
    const int m = aa_mode();
    if (m != 4 && m != 5) return UP_WHY_NONE;
    if (m == 4 ? !rc_be_ffx : !rc_be_dlss) return UP_WHY_BACKEND;
    return m == 4 ? s_up_why_fsr : s_up_why_dlss;
}
#endif

#if defined(RC_UP_D3D12) || (defined(RC_UP_NAME) && !defined(_WIN32))
/* The words for a code, plain, to read after "<engine> is not running: " ("" for none). One copy, as the words are the
 * same for every renderer: the D3D12 renderer's on Windows, the Vulkan renderer's elsewhere (no D3D12 one there). */
const char* rsxc_up_why_text(int why);
const char* rsxc_up_why_text(int why) { return upr_why_text(why); }   /* (rsxc_up_rules.h) */
#endif

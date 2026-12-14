/*
 * ps3recomp rsxcore - FSR (RSX_AA=4): AMD's FidelityFX upscaler as native AA.
 *
 * The same job as TAA (rsxc_taa.inc), done by AMD's FSR 3.1 with the render
 * size equal to the output size (its "native AA" mode): the scene is drawn a
 * fraction of a pixel off each frame (RSX_AA=4 turns RSX_JITTER on with 8
 * phases, and RSX_MV, as RSX_AA=3 does), and FSR gathers those samples into a
 * picture with smooth edges and no shimmer. It runs at the same split as TAA
 * (aa_pick's: after the title's post effects, before its HUD) on the scene
 * target T, with TAA's inputs: the jitter this batch was drawn with, the scene
 * camera (SceneCam), T, T's depth, and TAA's pass 1 (motion) for the motion
 * vectors. Four passes of ours around one dispatch of AMD's:
 *  1. lin (RGBA16F at T's size): T's copy in linear light, which is what FSR
 *     wants. An RGBA8 T holds sRGB (the exact piecewise curve takes it to
 *     linear); an FP16 T is linear already (NaN becomes 0, and 0..65000);
 *  2. motion: TAA's pass 1 with its flag 4. FSR dilates the depth by itself,
 *     so the nearest-depth search is left out, and a pixel without motion gets
 *     0 (TAA marks it 4096). The motion is previous UV minus current UV;
 *  3. FSR (ffxDispatch, AMD's upscaler DLL): colour lin, T's depth, the motion,
 *     jitter and camera, into out (RGBA16F, a storage image). FSR sets its own
 *     descriptor heap and compute pipeline, so the heaps are set again after;
 *  4. out (T's RGB, whose alpha keeps what the title keeps there, the depth of
 *     field's mask): out back to T, in sRGB again for an RGBA8 T.
 *
 * AMD's DLLs are not part of this build: nothing of AMD's is linked, and the
 * headers in ffx/ only describe the calls. They are loaded when RSX_AA=4 first
 * runs, from RSX_FFX_DIR if that is set, else the folder "ffx" beside the
 * running executable: amd_fidelityfx_upscaler_dx12.dll (loaded first, so the
 * loader finds it already there) and amd_fidelityfx_loader_dx12.dll, whose
 * ffxCreateContext, ffxDestroyContext, ffxQuery and ffxDispatch are used. The
 * Vulkan renderer (RC_FFX_VK) loads the _vk DLLs of the same names on Windows;
 * on Linux and the Mac libamd_fidelityfx_upscaler_vk.so / .dylib (AMD's MIT
 * source built by tools/ffx), which has the five calls itself (no loader). The
 * upscaler's version is asked for (ffxQuery) and the one named "3.1." chosen,
 * the highest if there are several: RSX_FFX_VERSION=<name prefix> takes
 * another (4. tries FSR 4, which needs an RDNA 4 GPU). With RSX_FG
 * (rsxc_fg.inc) amd_fidelityfx_framegeneration_dx12.dll is loaded from the same
 * folder too, before the loader, and ffxConfigure is taken from it. On Linux and
 * the Mac the frame generation library's own calls serve its contexts
 * (ffx_fg_calls): there is no loader there to hand them over.
 *
 * Where FSR cannot run (no DLLs, a version that is not there, the null
 * renderer, the context or a dispatch failing) RSX_AA=4 runs TAA instead (mode 3), with
 * one line saying why, once per reason. DLLs that were not there are looked
 * for again after the next setenv (ps3_env_gen), so files fetched while the
 * game runs are taken once the menu sets RSX_FFX_DIR. A context that cannot be
 * made is not tried again until T's size, the HDR flag or the infinite-far flag changes,
 * and a failed dispatch stops FSR until T's size changes. The history is
 * FSR's own: it starts again (FSR's reset) when the last presented scene did
 * not run FSR, T's size or format changed, or RSX_MV has no far-point matrix
 * (a camera cut). s_taa.by says who made the history last, so TAA does not
 * follow FSR's, nor FSR TAA's.
 *
 * On Vulkan FSR gets a copy of the depth in an R32F target (a pass of ours
 * after pass 1): AMD's Vulkan code moves only the depth plane of a
 * depth-stencil image and views the depth as D32, which does not fit D24S8.
 * Its inputs are left readable by every shader (compute too) and out in
 * UNORDERED_ACCESS for the dispatch, the states whose layouts both sides
 * agree on (gpu_vk_state_layout; AMD's getVKImageLayoutFromResourceState).
 *
 * The depth is not inverted. A far plane at infinity (SceneCam's zfar 0) is
 * told to FSR with its infinite flag. The game's units are metres. The tables
 * are TAA's: pass 1 and the lin pass use SMAA's two 3-wide tables of the
 * batch's half (every slot written, see taa_run) and the out pass the AA
 * table. With RSX_AA other than 4 nothing here runs.
 *
 * With RSX_UPSCALE (rsxc_up.inc) the render size is T's and the output size
 * the UI's (the split's target T', rsxc_ui.inc): the context takes both
 * (maxRenderSize, maxUpscaleSize; it is made again when either moves), out is
 * made at the output size, and the dispatch gets renderSize and upscaleSize
 * (the jitter's length is FSR's phase count, jit_apply). Pass 4 is then up_land,
 * after the split, into T' (RGB), not into T.
 *
 * RSX_FFX_DIR=<folder> (the DLLs' place); RSX_FFX_VERSION=<name prefix>;
 * RSX_FFX_SHARP=<0..1> (default 0.5; off or 0: no sharpening; FSR's RCAS pass);
 * RSX_FFX_JSIGN=-1 (tests: both jitter offsets flipped, if a picture shimmers);
 * RSX_FFX_LOG=1 (every 600 runs, =n: every n: runs, resets, failures). On
 * rf_vp_pass's thread.
 */

#define FFX_ST_RUNS 600u

/* The backend says which of AMD's backends it can hand FSR (rsxc_d3d12.c: RC_FFX_DX12, rsxc_vk.c: RC_FFX_VK). */
#if defined(RC_FFX_DX12) || defined(RC_FFX_VK)
#define RC_FFX_ON 1

/* AMD's headers, as they are (they use a C23 attribute spelling for one deprecation) */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#endif
#include "ffx/api/include/ffx_api.h"
#include "ffx/api/include/ffx_api_types.h"
#if defined(RC_FFX_DX12)
#include "ffx/api/include/dx12/ffx_api_dx12.h"
#else
#include "ffx/api/include/vk/ffx_api_vk.h"
#endif
#include "ffx/upscalers/include/ffx_upscale.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

/* Paths and libraries: wide paths and LoadLibraryW on Windows, UTF-8 and dlopen elsewhere. */
#if defined(_WIN32)
typedef wchar_t ffx_ch;
typedef HMODULE ffx_lib;
#define FFX_JOIN            L"%ls\\%ls"
#define ffx_sprint          _snwprintf
#define ffx_lib_open(p)     LoadLibraryW(p)
#define ffx_lib_sym(l, n)   ((void*)GetProcAddress((l), (n)))
#define ffx_lib_close(l)    FreeLibrary(l)
#define ffx_there(p)        (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES)
#else
#include <dlfcn.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
typedef char ffx_ch;
typedef void* ffx_lib;
#define FFX_JOIN            "%s/%s"
#define ffx_sprint          snprintf
#define ffx_lib_open(p)     dlopen((p), RTLD_NOW | RTLD_LOCAL)
#define ffx_lib_sym(l, n)   dlsym((l), (n))
#define ffx_lib_close(l)    dlclose(l)
#define ffx_there(p)        (access((p), F_OK) == 0)
#endif

#if defined(RC_FFX_DX12)
#define FFX_DLL_UPSCALER L"amd_fidelityfx_upscaler_dx12.dll"
#define FFX_DLL_LOADER   L"amd_fidelityfx_loader_dx12.dll"
#define FFX_DLL_FRAMEGEN L"amd_fidelityfx_framegeneration_dx12.dll"
#elif defined(_WIN32)
#define FFX_DLL_UPSCALER L"amd_fidelityfx_upscaler_vk.dll"
#define FFX_DLL_LOADER   L"amd_fidelityfx_loader_vk.dll"
#define FFX_DLL_FRAMEGEN L"amd_fidelityfx_framegeneration_vk.dll"
#elif defined(__APPLE__)   /* (ours: the upscaler has the five calls itself, so it is its own loader) */
#define FFX_DLL_UPSCALER "libamd_fidelityfx_upscaler_vk.dylib"
#define FFX_DLL_LOADER   FFX_DLL_UPSCALER
#define FFX_DLL_FRAMEGEN "libamd_fidelityfx_framegeneration_vk.dylib"
#define FFX_OWN_CALLS    1   /* (each library has only its own providers: ffx_fg_calls) */
#else
#define FFX_DLL_UPSCALER "libamd_fidelityfx_upscaler_vk.so"
#define FFX_DLL_LOADER   FFX_DLL_UPSCALER
#define FFX_DLL_FRAMEGEN "libamd_fidelityfx_framegeneration_vk.so"
#define FFX_OWN_CALLS    1
#endif
#define FFX_PATH_MAX     1024

static struct {
    int                  load;                /* 0 not tried, 1 loaded, -1 no files */
    unsigned             lgen;                /* ps3_env_gen when the files were not there */
    ffx_ch               miss[FFX_PATH_MAX];  /* the file the load found missing (looked at again, up_appeared) */
    unsigned             mtick;
    PfnFfxCreateContext  create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery          query;
    PfnFfxDispatch       dispatch;
    PfnFfxConfigure      configure;           /* (RSX_FG's) */
    int                  fg_want;             /* RSX_FG: load the frame generation DLL too (rsxc_fg.inc) */
    ffx_lib              fg_dll;              /* it, or NULL when it was not there */
    PfnFfxCreateContext  fg_create;           /* the calls a frame generation context takes (ffx_fg_calls) */
    PfnFfxDestroyContext fg_destroy;
    PfnFfxConfigure      fg_configure;
    PfnFfxDispatch       fg_dispatch;
    char                 dir_u8[FFX_PATH_MAX * 3];   /* the DLLs' folder, as the lines say it */
    int                  last_reset;          /* the last run's reset and jitter offset, as FSR got them */
    float                last_jit[2];         /* (RSX_FG's prepare gets the same) */
    int                  ver;                 /* 0 not asked, 1 chosen, -1 none */
    uint64_t             ver_id;
    char                 ver_name[64];
    ffxContext           ctx;
    u32                  cw, ch, cow, coh, cfl;   /* the context's render size, output size and flags */
    int                  xfail;               /* a context could not be made for xw, xh, xow, xoh, xfl: not again */
    u32                  xw, xh, xow, xoh, xfl;
    int                  dfail;               /* a dispatch failed at dw x dh (into dow x doh): TAA until the size changes */
    u32                  dw, dh, dow, doh;
    /* the creation descriptions stay alive as long as the context does */
    struct ffxCreateContextDescUpscale        cd;
    struct ffxCreateContextDescUpscaleVersion vd;
#if defined(RC_FFX_DX12)
    struct ffxCreateBackendDX12Desc           bd;
#else
    struct ffxCreateBackendVKDesc             bd;
    VkDeviceContext      vdc;                 /* the device as AMD's Vulkan backend takes it (ffx_vk_dev) */
#endif
    struct ffxOverrideVersion                 ov;
    gpu_pipeline         lin, out[2];         /* out: RGBA8 and FP16 T */
    gpu_pipeline         dep;                 /* (Vulkan: the depth's copy) */
    int                  pfail;
    gpu_texture          tex[3];              /* lin (a target, the render size), out (a storage image, the output size);
                                               * Vulkan: the depth's copy (R32F, the render size) */
    gpu_view             lin_rtv, dep_rtv;
    gpu_state            st[3];
    u32                  tw, th, tow, toh;
    int                  tmade;
    int                  lvalid;              /* the last FSR run's sizes and format are known */
    u32                  lw, lh, low, loh, lfmt;
    int                  t_valid;
    LARGE_INTEGER        t_last;
    int                  msgs;                /* AMD's messages printed */
    u32                  runs, resets, fails, lines;
} s_ffx;

/* Pass 1's shader is TAA's (ps_motion, flag 4); these two are FSR's own. */
static const char rsx_ffx_src[] =
    "cbuffer K : register(b0) { float4 kp[4]; float4 sz; };\n"   /* sz: T's w, h, 0, FP16 T */
    "Texture2D<float4> t0 : register(t0);\n"
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float3 srgb_to_lin(float3 c)\n"
    "{\n"
    "    const float3 lo = c / 12.92;\n"
    "    const float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n"
    "    return lerp(lo, hi, step(0.04045, c));\n"
    "}\n"
    "float3 lin_to_srgb(float3 c)\n"
    "{\n"
    "    const float3 lo = c * 12.92;\n"
    "    const float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;\n"
    "    return lerp(lo, hi, step(0.0031308, c));\n"
    "}\n"
    /* 1. lin: t0 T's copy */
    "float4 ps_lin(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    float3 c = t0.Load(int3(int2(pos.xy), 0)).rgb;\n"
    "    if (sz.w > 0.5) { c = any(isnan(c)) ? 0.0 : clamp(c, 0.0, 65000.0); }\n"
    "    else if (sz.z > 0.5) c = saturate(c);\n"   /* (DLSS's LDR: the game's own, sRGB encoded, colour) */
    "    else c = srgb_to_lin(saturate(c));\n"
    "    return float4(c, 1.0);\n"
    "}\n"
    /* 4. out: t0 FSR's output */
    "float4 ps_out(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    float3 c = t0.Load(int3(int2(pos.xy), 0)).rgb;\n"
    "    if (sz.w > 0.5) return float4(c, 1.0);\n"
    "    if (sz.z > 0.5) return float4(saturate(c), 1.0);\n"
    "    return float4(lin_to_srgb(saturate(c)), 1.0);\n"
    "}\n";

#if defined(RC_FFX_VK)
/* Vulkan's depth copy: t0 the depth (pass 1's table), into an R32F target. */
static const char rsx_ffx_dep_src[] =
    "Texture2D<float4> t0 : register(t0);\n"
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float4 ps_dep(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    return t0.Load(int3(int2(pos.xy), 0)).rrrr;\n"
    "}\n";
#endif

#if defined(_WIN32)
static void ffx_utf8(const wchar_t* w, char* out, size_t cap)
{
    out[0] = 0;
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) <= 0) out[0] = 0;
}
#define ffx_path_u8 ffx_utf8
#else
/* AMD's messages are wide strings everywhere (UTF-32 here). */
static void ffx_utf8(const wchar_t* w, char* out, size_t cap)
{
    size_t o = 0;
    for (; w && *w; w++) {
        const unsigned long c = (unsigned long)*w;
        unsigned char u[4];
        size_t n;
        if (c < 0x80ul) { u[0] = (unsigned char)c; n = 1; }
        else if (c < 0x800ul) { u[0] = (unsigned char)(0xC0 | (c >> 6)); u[1] = (unsigned char)(0x80 | (c & 0x3F)); n = 2; }
        else if (c < 0x10000ul) {
            u[0] = (unsigned char)(0xE0 | (c >> 12)); u[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
            u[2] = (unsigned char)(0x80 | (c & 0x3F)); n = 3;
        } else if (c < 0x110000ul) {
            u[0] = (unsigned char)(0xF0 | (c >> 18)); u[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3F));
            u[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3F)); u[3] = (unsigned char)(0x80 | (c & 0x3F)); n = 4;
        } else continue;
        if (o + n >= cap) break;
        memcpy(out + o, u, n);
        o += n;
    }
    out[o] = 0;
}
static void ffx_path_u8(const char* p, char* out, size_t cap) { snprintf(out, cap, "%s", p); }
#endif

/* AMD's own messages (warnings and errors from its runtime), at most 20 lines. */
static void ffx_msg(uint32_t type, const wchar_t* m)
{
    if (s_ffx.msgs >= 20) return;
    s_ffx.msgs++;
    char u[1024];
    ffx_utf8(m ? m : L"", u, sizeof u);
    printf("[FSR] AMD %s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", u);
}

/* A file a load found missing, now there (looked at once a second at most): a download that finished moves the
 * engine on without a setenv, and the reason the menu shows (FILES) goes with the load that works. Cleared when it
 * says yes, so a file that is there but does not load is not tried again every second. */
static int up_appeared(ffx_ch* path, unsigned* tick)
{
    if (!path[0]) return 0;
    const unsigned now = (unsigned)GetTickCount();
    if (*tick && (unsigned)(now - *tick) < 1000u) return 0;
    *tick = now | 1u;
    if (!ffx_there(path)) return 0;
    path[0] = 0;
    return 1;
}

/* A folder of libraries: the knob's (RSX_FFX_DIR, RSX_DLSS_DIR), or sub ("ffx", "dlss") beside the executable (no
 * trailing slash; empty when there is none). */
#if defined(_WIN32)
#define FFX_T(s) L##s
static void ffx_dir_of(wchar_t* dir, const char* knob, const wchar_t* sub)
{
    dir[0] = 0;
    const char* e = getenv(knob);
    if (e && *e) {
        if (MultiByteToWideChar(CP_UTF8, 0, e, -1, dir, FFX_PATH_MAX) <= 0) dir[0] = 0;
    } else {
        wchar_t exe[FFX_PATH_MAX];
        const DWORD n = GetModuleFileNameW(NULL, exe, FFX_PATH_MAX);
        wchar_t* sl = n > 0 && n < FFX_PATH_MAX ? wcsrchr(exe, L'\\') : NULL;
        if (sl) {
            *sl = 0;
            _snwprintf(dir, FFX_PATH_MAX, L"%ls\\%ls", exe, sub);
            dir[FFX_PATH_MAX - 1] = 0;
        }
    }
    for (size_t n = wcslen(dir); n > 1 && (dir[n - 1] == L'\\' || dir[n - 1] == L'/'); n--) dir[n - 1] = 0;
}
#else
#define FFX_T(s) s
static void ffx_dir_of(char* dir, const char* knob, const char* sub)
{
    dir[0] = 0;
    const char* e = getenv(knob);
    if (e && *e) {
        snprintf(dir, FFX_PATH_MAX, "%s", e);
    } else {
        char exe[FFX_PATH_MAX];
        int ok = 0;
#if defined(__APPLE__)
        uint32_t sz = (uint32_t)sizeof exe;
        ok = _NSGetExecutablePath(exe, &sz) == 0;
#else
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) { exe[n] = 0; ok = 1; }
#endif
        char* sl = ok ? strrchr(exe, '/') : NULL;
        if (sl) {
            *sl = 0;
            if (strlen(exe) + strlen(sub) + 2 < FFX_PATH_MAX) snprintf(dir, FFX_PATH_MAX, "%s/%s", exe, sub);
        }
    }
    for (size_t n = strlen(dir); n > 1 && dir[n - 1] == '/'; n--) dir[n - 1] = 0;
}
#endif
static void ffx_dir(ffx_ch* dir) { ffx_dir_of(dir, "RSX_FFX_DIR", FFX_T("ffx")); }

/* The frame generation DLL, when it is not loaded yet (RSX_FG). ffx_load has it loaded before the loader (the
 * loader finds a module already there); a start with RSX_FG off loads the loader without it, and a later
 * RSX_FG comes here (rsxc_fg.inc: fg_ffx_ready). */
static void ffx_fg_load(void)
{
    if (s_ffx.fg_dll) return;
    ffx_ch dir[FFX_PATH_MAX], path[FFX_PATH_MAX];
    ffx_dir(dir);
    if (!dir[0]) return;
    ffx_sprint(path, FFX_PATH_MAX, FFX_JOIN, dir, FFX_DLL_FRAMEGEN);
    path[FFX_PATH_MAX - 1] = 0;
    s_ffx.fg_dll = ffx_lib_open(path);
}

/* The calls for a frame generation context, after ffx_load and ffx_fg_load: 1 when they are all there. AMD's
 * loader (Windows) finds the frame generation DLL loaded and hands such a context to it, so its calls serve both.
 * Ours (Linux, the Mac) have no loader: each library knows only its own providers, and the upscaler's answers a
 * frame generation context with FFX_API_RETURN_NO_PROVIDER, so the frame generation library's own calls are
 * taken. (The Vulkan renderer's: D3D12's is Windows only.) */
#if defined(RC_FFX_VK)
static int ffx_fg_calls(void)
{
#if defined(FFX_OWN_CALLS)
    const ffx_lib l = s_ffx.fg_dll;
    s_ffx.fg_create    = l ? (PfnFfxCreateContext)ffx_lib_sym(l, "ffxCreateContext") : NULL;
    s_ffx.fg_destroy   = l ? (PfnFfxDestroyContext)ffx_lib_sym(l, "ffxDestroyContext") : NULL;
    s_ffx.fg_configure = l ? (PfnFfxConfigure)ffx_lib_sym(l, "ffxConfigure") : NULL;
    s_ffx.fg_dispatch  = l ? (PfnFfxDispatch)ffx_lib_sym(l, "ffxDispatch") : NULL;
#else
    s_ffx.fg_create    = s_ffx.create;
    s_ffx.fg_destroy   = s_ffx.destroy;
    s_ffx.fg_configure = s_ffx.configure;
    s_ffx.fg_dispatch  = s_ffx.dispatch;
#endif
    return s_ffx.fg_create && s_ffx.fg_destroy && s_ffx.fg_configure && s_ffx.fg_dispatch;
}
#endif

/* The DLLs, once: 1 when the four calls are there. */
static int ffx_load(void)
{
    if (s_ffx.load < 0 && s_ffx.lgen != ps3_env_gen) s_ffx.load = 0;   /* a setenv since: look again */
    if (s_ffx.load < 0 && up_appeared(s_ffx.miss, &s_ffx.mtick)) s_ffx.load = 0;   /* the files came */
    if (s_ffx.load) return s_ffx.load > 0;
    s_ffx.load = -1;
    s_ffx.lgen = ps3_env_gen;
    ffx_ch dir[FFX_PATH_MAX];
    ffx_dir(dir);
    ffx_lib ld = NULL;
    ffx_path_u8(dir, s_ffx.dir_u8, sizeof s_ffx.dir_u8);
    if (dir[0]) {
        ffx_ch path[FFX_PATH_MAX];
        ffx_sprint(path, FFX_PATH_MAX, FFX_JOIN, dir, FFX_DLL_UPSCALER);
        path[FFX_PATH_MAX - 1] = 0;
        const ffx_lib up = ffx_lib_open(path);   /* first: the loader then finds the module loaded */
        if (up && s_ffx.fg_want) ffx_fg_load();   /* (RSX_FG: the same, for frame generation) */
        ffx_sprint(path, FFX_PATH_MAX, FFX_JOIN, dir, FFX_DLL_LOADER);
        path[FFX_PATH_MAX - 1] = 0;
        if (up) ld = ffx_lib_open(path);
    }
    if (ld) {
        s_ffx.create   = (PfnFfxCreateContext)ffx_lib_sym(ld, "ffxCreateContext");
        s_ffx.destroy  = (PfnFfxDestroyContext)ffx_lib_sym(ld, "ffxDestroyContext");
        s_ffx.query    = (PfnFfxQuery)ffx_lib_sym(ld, "ffxQuery");
        s_ffx.dispatch = (PfnFfxDispatch)ffx_lib_sym(ld, "ffxDispatch");
        s_ffx.configure = (PfnFfxConfigure)ffx_lib_sym(ld, "ffxConfigure");
    }
    if (!ld || !s_ffx.create || !s_ffx.destroy || !s_ffx.query || !s_ffx.dispatch) {
        char u[FFX_PATH_MAX * 3];
        ffx_path_u8(dir, u, sizeof u);
        printf("[FSR] no AMD FidelityFX files in %s: TAA instead\n", u);
        s_up_why_fsr = UP_WHY_FILES;
        ffx_sprint(s_ffx.miss, FFX_PATH_MAX, FFX_JOIN, dir, FFX_DLL_LOADER);
        s_ffx.miss[FFX_PATH_MAX - 1] = 0;
        if (ffx_there(s_ffx.miss)) s_ffx.miss[0] = 0;   /* there, but not loading */
        s_ffx.mtick = (unsigned)GetTickCount() | 1u;
        return 0;
    }
    s_ffx.load = 1;
    return 1;
}

/* Dotted version names compared by number ("3.1.10" is above "3.1.9"). */
static int ffx_vercmp(const char* a, const char* b)
{
    for (;;) {
        char *ea, *eb;
        const unsigned long x = strtoul(a, &ea, 10), y = strtoul(b, &eb, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*ea != '.' || *eb != '.') return (*ea == '.') - (*eb == '.');
        a = ea + 1; b = eb + 1;
    }
}

/* The upscaler version to use, once: the highest whose name starts with
 * "3.1." (RSX_FFX_VERSION's prefix instead). 1 when there is one. */
static int ffx_version(void* dev)
{
    if (s_ffx.ver) return s_ffx.ver > 0;
    s_ffx.ver = -1;
    const char* want = getenv("RSX_FFX_VERSION");
    if (!want || !*want) want = "3.1.";
    uint64_t n = 0;
    struct ffxQueryDescGetVersions q;
    memset(&q, 0, sizeof q);
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = dev;
    q.outputCount = &n;
    ffxReturnCode_t rc = s_ffx.query(NULL, &q.header);   /* the count first */
    uint64_t* ids = NULL;
    const char** names = NULL;
    if (rc == FFX_API_RETURN_OK && n > 0 && n < 4096) {
        ids = (uint64_t*)calloc((size_t)n, sizeof *ids);
        names = (const char**)calloc((size_t)n, sizeof *names);
    }
    if (ids && names) {
        q.versionIds = ids;
        q.versionNames = names;
        rc = s_ffx.query(NULL, &q.header);   /* then the ids and names together */
    } else if (rc == FFX_API_RETURN_OK) {
        rc = FFX_API_RETURN_ERROR_MEMORY;
    }
    int best = -1;
    if (rc == FFX_API_RETURN_OK && ids && names)
        for (uint64_t i = 0; i < n; i++)
            if (names[i] && !strncmp(names[i], want, strlen(want)) && (best < 0 || ffx_vercmp(names[i], names[best]) > 0))
                best = (int)i;
    if (best < 0) {
        printf("[FSR] the FidelityFX upscaler has no version %s* (query code %u, %u listed): TAA instead\n",
               want, (unsigned)rc, (unsigned)n);
        s_up_why_fsr = UP_WHY_FILES;
    } else {
        s_ffx.ver_id = ids[best];
        snprintf(s_ffx.ver_name, sizeof s_ffx.ver_name, "%s", names[best]);
        s_ffx.ver = 1;
        printf("[FSR] using FidelityFX upscaler %s\n", s_ffx.ver_name);
    }
    free(ids);
    free(names);
    return s_ffx.ver > 0;
}

/* FSR's own resources may still be in use by the frames in flight: they are
 * waited for before the context goes (the frame being recorded has not
 * submitted any). */
static void ffx_idle(void)
{
    const gpu_fence f = rc_last_frame_fence();
    if (f && gpu_fence_wait(s_rc_dev, f, 2000)) printf("[FSR] the GPU has not finished its work after 2 s\n");
}

static u32 ffx_ctx_flags(const SceneCam* sc, int fp16)
{
    u32 f = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    if (fp16) f |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
    if (!(sc->zfar > 0.0f)) f |= FFX_UPSCALE_ENABLE_DEPTH_INFINITE;   /* (not inverted) */
    return f;
}

/* The context for the render size w x h, the output size ow x oh (the same for
 * native AA; the UI's with RSX_UPSCALE) and flags fl (made again when they
 * change). 1 when it is there. */
static int ffx_context(void* dev, u32 w, u32 h, u32 ow, u32 oh, u32 fl)
{
    if (s_ffx.ctx) {
        if (s_ffx.cw == w && s_ffx.ch == h && s_ffx.cow == ow && s_ffx.coh == oh && s_ffx.cfl == fl) return 1;
        ffx_idle();
        s_ffx.destroy(&s_ffx.ctx, NULL);
        s_ffx.ctx = NULL;
        s_ffx.lvalid = 0;
    }
    if (s_ffx.xfail && s_ffx.xw == w && s_ffx.xh == h && s_ffx.xow == ow && s_ffx.xoh == oh && s_ffx.xfl == fl) return 0;
    s_ffx.xfail = 1;   /* until it is made */
    s_ffx.xw = w; s_ffx.xh = h; s_ffx.xow = ow; s_ffx.xoh = oh; s_ffx.xfl = fl;
    memset(&s_ffx.cd, 0, sizeof s_ffx.cd);
    memset(&s_ffx.vd, 0, sizeof s_ffx.vd);
    memset(&s_ffx.bd, 0, sizeof s_ffx.bd);
    memset(&s_ffx.ov, 0, sizeof s_ffx.ov);
    s_ffx.cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    s_ffx.cd.header.pNext = &s_ffx.vd.header;
    s_ffx.cd.flags = fl;
    s_ffx.cd.maxRenderSize.width = w;
    s_ffx.cd.maxRenderSize.height = h;
    s_ffx.cd.maxUpscaleSize.width = ow;
    s_ffx.cd.maxUpscaleSize.height = oh;
    s_ffx.cd.fpMessage = ffx_msg;
    s_ffx.vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    s_ffx.vd.header.pNext = &s_ffx.bd.header;
    s_ffx.vd.version = FFX_UPSCALER_VERSION;
#if defined(RC_FFX_DX12)
    s_ffx.bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    s_ffx.bd.header.pNext = &s_ffx.ov.header;
    s_ffx.bd.device = (ID3D12Device*)dev;
#else
    s_ffx.bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    s_ffx.bd.header.pNext = &s_ffx.ov.header;
    s_ffx.bd.deviceContext = *(const VkDeviceContext*)dev;
#endif
    s_ffx.ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    s_ffx.ov.versionId = s_ffx.ver_id;
    ffxContext ctx = NULL;
    const ffxReturnCode_t rc = s_ffx.create(&ctx, &s_ffx.cd.header, NULL);
    if (rc != FFX_API_RETURN_OK || !ctx) {
        static int said;
        if (!said) {
            said = 1;
            printf("[FSR] the FidelityFX context could not be made (code %u) at %ux%u -> %ux%u: TAA instead\n",
                   (unsigned)rc, w, h, ow, oh);
        }
        s_up_why_fsr = UP_WHY_START;
        return 0;
    }
    s_ffx.ctx = ctx;
    s_ffx.cw = w; s_ffx.ch = h; s_ffx.cow = ow; s_ffx.coh = oh; s_ffx.cfl = fl;
    s_ffx.xfail = 0;
    return 1;
}

/* Pass 1 and the lin pass's pipelines are TAA's (taa_ready made its layouts);
 * these are FSR's: lin, and out for an RGBA8 and an FP16 T. */
static int ffx_ready(void)
{
#if defined(RC_FFX_VK)
    if (s_ffx.lin.v && s_ffx.out[0].v && s_ffx.out[1].v && s_ffx.dep.v) return 1;
#else
    if (s_ffx.lin.v && s_ffx.out[0].v && s_ffx.out[1].v) return 1;
#endif
    if (s_ffx.pfail || !s_rc_dev || !GPU_VALID(s_taa.lay3) || !GPU_VALID(s_taa.lay1)) return 0;
    s_ffx.pfail = 1;   /* until it is made */
    gpu_layout_desc l3, l1;
    taa_lay_descs(&l3, &l1);
    const size_t n = sizeof rsx_ffx_src - 1;
    const u32 fl = GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE;
    gpu_shader vs3 = sc_shader_for(&l3, GPU_SC_VS, rsx_ffx_src, n, "rsx_ffx", "vs_main", fl);
    gpu_shader vs1 = sc_shader_for(&l1, GPU_SC_VS, rsx_ffx_src, n, "rsx_ffx", "vs_main", fl);
    gpu_shader pl = {0}, po = {0};
    int ok = GPU_VALID(vs3) && GPU_VALID(vs1);
    if (ok) ok = GPU_VALID(pl = sc_shader_for(&l3, GPU_SC_PS, rsx_ffx_src, n, "rsx_ffx", "ps_lin", fl));
    if (ok) ok = GPU_VALID(po = sc_shader_for(&l1, GPU_SC_PS, rsx_ffx_src, n, "rsx_ffx", "ps_out", fl));
    if (!ok) printf("[FSR] shader compile failed: %s\n", sc_msg("?"));
    if (ok) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_taa.lay3, vs3, pl, TAA_FMT, GPU_WRITE_ALL, 1);
        s_ffx.lin = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_taa.lay1, vs1, po, GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_ffx.out[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_ffx.out[1] = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs3); sc_shader_drop(&vs1);
    sc_shader_drop(&pl); sc_shader_drop(&po);
#if defined(RC_FFX_VK)
    if (ok && !s_ffx.dep.v) {
        const size_t nd = sizeof rsx_ffx_dep_src - 1;
        gpu_shader dv = sc_shader_for(&l3, GPU_SC_VS, rsx_ffx_dep_src, nd, "rsx_ffx_dep", "vs_main", fl);
        gpu_shader dp = {0};
        if (GPU_VALID(dv)) dp = sc_shader_for(&l3, GPU_SC_PS, rsx_ffx_dep_src, nd, "rsx_ffx_dep", "ps_dep", fl);
        if (GPU_VALID(dv) && GPU_VALID(dp)) {
            gpu_pipeline_desc pd;
            pass_desc(&pd, s_taa.lay3, dv, dp, GPU_FORMAT_R32_FLOAT, GPU_WRITE_ALL, 1);
            s_ffx.dep = rc_pipeline(&pd, NULL);
        } else {
            printf("[FSR] shader compile failed: %s\n", sc_msg("?"));
        }
        sc_shader_drop(&dv); sc_shader_drop(&dp);
    }
    if (!s_ffx.dep.v) ok = 0;
#endif
    if (!ok || !s_ffx.lin.v || !s_ffx.out[0].v || !s_ffx.out[1].v) {
        printf("[FSR] the passes could not be made: TAA instead\n");
        s_up_why_fsr = UP_WHY_START;
        return 0;
    }
    s_ffx.pfail = 0;
    return 1;
}

/* lin (colour in, a target) or out (FSR's output, a storage image, which
 * starts as a shader resource: the state FSR is told it is in and gives back). */
static int ffx_tex_make(int i, u32 w, u32 h)
{
    rc_grave_tex(&s_ffx.tex[i]);   /* the open list may still use it (its view goes with it) */
    if (i == 0) s_ffx.lin_rtv.id = 0;
    if (i == 2) s_ffx.dep_rtv.id = 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1;
    td.format = i == 2 ? GPU_FORMAT_R32_FLOAT : TAA_FMT;
    td.samples = 1;
    if (i != 1) {
        td.use = GPU_USE_RT | GPU_USE_SAMPLED;
        td.state = GPU_STATE_RENDER_TARGET;
        td.clear_format = td.format;
    } else {
        td.use = GPU_USE_STORAGE | GPU_USE_SAMPLED;
        td.state = GPU_STATE_PIXEL_SHADER_RESOURCE;
    }
    s_ffx.tex[i] = gpu_texture_create(s_rc_dev, &td);
    if (!GPU_VALID(s_ffx.tex[i])) return 0;
    s_ffx.st[i] = td.state;
    if (i != 1) {
        gpu_view_desc rv;
        memset(&rv, 0, sizeof rv);
        rv.texture = s_ffx.tex[i];
        rv.kind = GPU_VIEW_RTV;
        gpu_view* const v = i == 0 ? &s_ffx.lin_rtv : &s_ffx.dep_rtv;
        *v = gpu_view_get(s_rc_dev, &rv);
        return v->id != 0;
    }
    return 1;
}

/* lin at w x h (the render size) and out at ow x oh (the output size; made
 * again when a size changes). */
static int ffx_targets(u32 w, u32 h, u32 ow, u32 oh)
{
    if (s_ffx.tw == w && s_ffx.th == h && s_ffx.tow == ow && s_ffx.toh == oh) return s_ffx.tmade;
    s_ffx.tw = w; s_ffx.th = h; s_ffx.tow = ow; s_ffx.toh = oh;
    s_ffx.lvalid = 0;
    s_ffx.tmade = ffx_tex_make(0, w, h) && ffx_tex_make(1, ow, oh);
#if defined(RC_FFX_VK)
    if (s_ffx.tmade) s_ffx.tmade = ffx_tex_make(2, w, h);
#endif
    if (!s_ffx.tmade) { printf("[FSR] no %ux%u -> %ux%u targets: TAA instead\n", w, h, ow, oh); s_up_why_fsr = UP_WHY_START; }
    return s_ffx.tmade;
}

static void ffx_state(gpu_cmd* c, int i, gpu_state to)
{
    if (s_ffx.st[i] == to) return;
    gpu_cmd_barrier(c, s_ffx.tex[i], s_ffx.st[i], to);
    s_ffx.st[i] = to;
}

/* A resource's state as FSR's enum (the ones this file leaves a resource in). */
static u32 ffx_state_of(gpu_state s)
{
    switch (s) {
    case GPU_STATE_PIXEL_SHADER_RESOURCE:     return FFX_API_RESOURCE_STATE_PIXEL_READ;
    case GPU_STATE_NON_PIXEL_SHADER_RESOURCE: return FFX_API_RESOURCE_STATE_COMPUTE_READ;
    case GPU_STATE_RENDER_TARGET:             return FFX_API_RESOURCE_STATE_RENDER_TARGET;
    case GPU_STATE_UNORDERED_ACCESS:          return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    case GPU_STATE_DEPTH_WRITE:
    case GPU_STATE_DEPTH_READ:                return FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT;
    case GPU_STATE_COPY_DEST:                 return FFX_API_RESOURCE_STATE_COPY_DEST;
    case GPU_STATE_COPY_SOURCE:               return FFX_API_RESOURCE_STATE_COPY_SRC;
    default:                                  return FFX_API_RESOURCE_STATE_COMMON;
    }
}

/* A 2D texture as FSR takes it (what ffxApiGetResourceDX12 fills from the
 * resource, by hand: that helper is C++). fmt is the FFX surface format of
 * what we made; FSR's D3D12 backend takes the real one from the resource
 * (patchDxgiFormatWithFfxUsage), so a typeless depth may say R32_FLOAT. */
static struct FfxApiResource ffx_res_as(void* res, u32 fmt, u32 w, u32 h, u32 usage, u32 ffx_st)
{
    struct FfxApiResource r;
    memset(&r, 0, sizeof r);
    r.resource = res;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = fmt;
    r.description.width = w;
    r.description.height = h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    r.state = ffx_st;
    return r;
}

static struct FfxApiResource ffx_res(void* res, u32 fmt, u32 w, u32 h, u32 usage, gpu_state st)
{
    return ffx_res_as(res, fmt, w, h, usage, ffx_state_of(st));
}

#if defined(RC_FFX_VK)
/* The device as AMD's Vulkan backend takes it; NULL when the renderer cannot say. */
static void* ffx_vk_dev(void)
{
    s_ffx.vdc.vkDevice = (VkDevice)gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    s_ffx.vdc.vkPhysicalDevice = (VkPhysicalDevice)gpu_native(s_rc_dev, GPU_NATIVE_ADAPTER, 0);
    s_ffx.vdc.vkDeviceProcAddr = (PFN_vkGetDeviceProcAddr)(uintptr_t)gpu_native(s_rc_dev, GPU_NATIVE_PROC, 0);
    return s_ffx.vdc.vkDevice && s_ffx.vdc.vkPhysicalDevice && s_ffx.vdc.vkDeviceProcAddr ? (void*)&s_ffx.vdc : NULL;
}
#endif

static float ffx_knob_sharp(void)
{
    const char* e = getenv("RSX_FFX_SHARP");
    if (!e || !*e) return 0.5f;
    if (!strcmp(e, "off")) return 0.0f;
    const float v = (float)atof(e);
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static void ffx_count(int reset, int failed)
{
    s_ffx.runs++;
    if (reset) s_ffx.resets++;
    if (failed) s_ffx.fails++;
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_FFX_LOG", 0));
    if (s_ffx.runs < (lg > 1 ? (u32)lg : FFX_ST_RUNS)) return;
    if (lg > 0 && s_ffx.lines < 50) {
        s_ffx.lines++;
        printf("[FSR] %u runs: %u started again (a history of its own was not there, or a camera cut), %u failed%c",
               s_ffx.runs, s_ffx.resets, s_ffx.fails, 10);
    }
    s_ffx.runs = s_ffx.resets = s_ffx.fails = 0;
}

static void mvs_note(u32 w, u32 h, int reset, int vel);
static int mvs_novel(void);   /* (RSX_FG_MVSTAT, rsxc_fg.inc) */

/* FSR on T (sc->t, aa_pick's target), at the split: the arguments are taa_run's,
 * and jit this batch's jitter in T's pixels (RfJob's jit: positive x right,
 * positive y down, as rsxc_jit.inc moves the draws). Leaves T in
 * RENDER_TARGET, its depth and the velocity target as they were; the caller
 * binds the batch's state again. 1 when it ran (0: the caller runs TAA).
 * ow x oh: 0 for native AA (the output is T's size and the out pass writes
 * into T), else the UI's size (RSX_UPSCALE): FSR upscales T's picture into
 * s_ffx.tex[1] at that size, nothing is written into T, and s_up.pend is set
 * for up_land to put it into T' after the split. */
static int ffx_run(const SceneCam* sc, u32 par, const float* jit, const float* mv_m, int mv_far, int vel, int hok,
                   u32 ow, u32 oh)
{
    (void)par;
    if (!rc_be_ffx || !ffx_load()) return 0;
    s_taa.hok = hok;
    OffRT* r = &s_d3d.off_rt[sc->t];
    const int fp16 = r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT;
    if (!GPU_VALID(r->tex) || (r->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && !fp16) || r->hw != sc->w || r->hh != sc->h ||
        sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) || s_zeta[sc->z].hw != r->hw || s_zeta[sc->z].hh != r->hh ||
        !taa_ready() || !taa_targets(r->hw, r->hh))
        return 0;
    const u32 w = r->hw, h = r->hh;
    const int up = ow && oh;   /* RSX_UPSCALE: the output at the UI's size, not into T */
    const u32 uw = up ? ow : w, uh = up ? oh : h;
    if (!up_rule_sizes_ok(w, h, uw, uh)) return 0;   /* (a render size past the output: none is made; TAA runs, no failure kept) */
    if (s_ffx.dfail && (s_ffx.dw != w || s_ffx.dh != h || s_ffx.dow != uw || s_ffx.doh != uh)) s_ffx.dfail = 0;
    if (s_ffx.dfail) return 0;
#if defined(RC_FFX_DX12)
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
#else
    void* const dev = ffx_vk_dev();
#endif
    if (!dev || !ffx_version(dev) || !ffx_ready() || !ffx_targets(w, h, uw, uh) ||
        !ffx_context(dev, w, h, uw, uh, ffx_ctx_flags(sc, fp16)))
        return 0;
    if (!GPU_VALID(off_rt_snapshot(sc->t))) return 0;
    void* const res_lin = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_ffx.tex[0].id);
    void* const res_out = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_ffx.tex[1].id);
    void* const res_mot = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_taa.tex[0].id);
#if defined(RC_FFX_DX12)
    void* const res_dep = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_zeta[sc->z].tex.id);
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    if (!res_lin || !res_out || !res_mot || !res_dep || !cmdl) return 0;
#else
    void* const res_dep = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_ffx.tex[2].id);   /* (the depth's copy) */
    if (!res_lin || !res_out || !res_mot || !res_dep || !s_rc_cmd) return 0;
#endif

    static unsigned gen;
    static float sharp = 0.5f, jsign = 1.0f;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        sharp = ffx_knob_sharp();
        jsign = ps3_env_int("RSX_FFX_JSIGN", 1) < 0 ? -1.0f : 1.0f;
    }
    gpu_cmd* const c = s_rc_cmd;
    vel = vel && GPU_VALID(s_mvt.tex) && s_mvt.w == w && s_mvt.h == h;
    if (mvs_novel()) vel = 0;   /* (RSX_FG_MVSTAT_NOVEL, a diagnostic) */
    const int reset = !(s_taa.hok && mv_far && s_taa.by == 4 && s_ffx.lvalid && s_ffx.lw == w && s_ffx.lh == h &&
                        s_ffx.low == uw && s_ffx.loh == uh && s_ffx.lfmt == r->dxgi);
    const u32 at3 = smaa_srv(), at1 = aa_srv();   /* (s_rf_par's: this batch's half) */
    const gpu_state zst = s_zeta[sc->z].st, vst = s_mvt.st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    if (vel) mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
    taa_state(c, 3, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* Every slot written (as taa_run's): pass 1's three, then the lin pass's
     * three (the copy of T, then the 1 x 1 twice), and the out pass's one. */
    taa_motion_in(sc, vel, at3);
    srv_write(at3 + 3, r->snap_tex, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 4, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 5, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at1, s_ffx.tex[1], TAA_FMT, GPU_SWIZZLE_IDENTITY);

    /* 1. lin */
    float k[32];
    memset(k, 0, sizeof k);
    k[16] = (float)w; k[17] = (float)h;
    k[19] = fp16 ? 1.0f : 0.0f;
    ffx_state(c, 0, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_ffx.lin_rtv, w, h, s_taa.lay3, s_ffx.lin, at3 + 3, k);
    ffx_state(c, 0, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* 2. motion (no history to follow after a reset: no motion then) */
    float km[32];
    memset(km, 0, sizeof km);
    taa_motion_pass(sc, r, !reset, vel, 4u, mv_m, at3, km);
    mvs_note(w, h, reset, vel);
#if defined(RC_FFX_VK)
    /* 2b. the depth's copy (pass 1's table: t0 the depth), then every input readable by FSR's compute shaders and
     * out writable (layouts both sides agree on). */
    ffx_state(c, 2, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_ffx.dep_rtv, w, h, s_taa.lay3, s_ffx.dep, at3, k);
    {
        const gpu_state rd = GPU_STATE_NON_PIXEL_SHADER_RESOURCE | GPU_STATE_PIXEL_SHADER_RESOURCE;
        ffx_state(c, 0, rd);
        ffx_state(c, 2, rd);
        taa_state(c, 0, rd);
        ffx_state(c, 1, GPU_STATE_UNORDERED_ACCESS);
    }
#endif

    /* 3. FSR. lin, the motion, the depth and out are shader resources now (out
     * always is: FSR gives it back as it takes it). */
    static const float zero2[2] = {0.0f, 0.0f};
    const float* const jo = jit ? jit : zero2;
    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    float dt = 33.3f;
    if (s_ffx.t_valid && fq.QuadPart > 0) dt = (float)((double)(now.QuadPart - s_ffx.t_last.QuadPart) * 1000.0 / (double)fq.QuadPart);
    dt = dt < 1.0f ? 1.0f : dt > 100.0f ? 100.0f : dt;
    s_ffx.t_last = now;
    s_ffx.t_valid = 1;
    struct ffxDispatchDescUpscale dd;
    memset(&dd, 0, sizeof dd);
    dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
#if defined(RC_FFX_DX12)
    dd.commandList = cmdl;
    dd.color = ffx_res(res_lin, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, w, h, FFX_API_RESOURCE_USAGE_READ_ONLY,
                       s_ffx.st[0]);
    dd.depth = ffx_res(res_dep, FFX_API_SURFACE_FORMAT_R32_FLOAT, w, h, FFX_API_RESOURCE_USAGE_DEPTHTARGET,
                       s_zeta[sc->z].st);
    dd.motionVectors = ffx_res(res_mot, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, w, h,
                               FFX_API_RESOURCE_USAGE_READ_ONLY, s_taa.st[0]);
    dd.output = ffx_res(res_out, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, uw, uh, FFX_API_RESOURCE_USAGE_UAV,
                        s_ffx.st[1]);
#else
    dd.color = ffx_res_as(res_lin, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, w, h, FFX_API_RESOURCE_USAGE_READ_ONLY,
                          FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dd.depth = ffx_res_as(res_dep, FFX_API_SURFACE_FORMAT_R32_FLOAT, w, h, FFX_API_RESOURCE_USAGE_READ_ONLY,
                          FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dd.motionVectors = ffx_res_as(res_mot, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, w, h,
                                  FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dd.output = ffx_res_as(res_out, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, uw, uh, FFX_API_RESOURCE_USAGE_UAV,
                           FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
#endif
    dd.jitterOffset.x = jo[0] * jsign;
    dd.jitterOffset.y = jo[1] * jsign;
    s_ffx.last_jit[0] = dd.jitterOffset.x;
    s_ffx.last_jit[1] = dd.jitterOffset.y;
    s_ffx.last_reset = reset;
    dd.motionVectorScale.x = (float)w;
    dd.motionVectorScale.y = (float)h;
    dd.renderSize.width = w;
    dd.renderSize.height = h;
    dd.upscaleSize.width = uw;
    dd.upscaleSize.height = uh;
    const float own = s_shp_go ? 0.0f : sharp;   /* (RSX_SHARPEN sharpens once, rsxc_sharp.inc) */
    dd.enableSharpening = own > 0.0f;
    dd.sharpness = own;
    dd.frameTimeDelta = dt;
    dd.preExposure = 1.0f;
    dd.reset = reset ? true : false;
    dd.cameraNear = sc->znear;
    dd.cameraFar = sc->zfar > 0.0f ? sc->zfar : 1.0e9f;
    dd.cameraFovAngleVertical = sc->fy > 0.0f ? 2.0f * atanf(1.0f / sc->fy) : 1.0f;
    dd.viewSpaceToMetersFactor = 1.0f;
    dd.flags = 0;
#if defined(RC_FFX_VK)
    dd.commandList = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)c);   /* (last: the pass ends, held barriers go) */
#endif
    const ffxReturnCode_t rc = s_ffx.dispatch(&s_ffx.ctx, &dd.header);
#if defined(RC_FFX_VK)
    ffx_state(c, 1, GPU_STATE_PIXEL_SHADER_RESOURCE);   /* (FSR's writes, for the out pass) */
#endif
    ffx_count(reset, rc != FFX_API_RETURN_OK);
    if (rc != FFX_API_RETURN_OK) {
        static int said;
        if (!said) {
            said = 1;
            printf("[FSR] the FidelityFX dispatch failed (code %u) at %ux%u -> %ux%u: TAA instead\n", (unsigned)rc, w, h, uw, uh);
        }
        s_ffx.dfail = 1;
        s_up_why_fsr = UP_WHY_START;
        s_ffx.dw = w; s_ffx.dh = h; s_ffx.dow = uw; s_ffx.doh = uh;
        zeta_transition(sc->z, zst);
        if (vel) mvt_state(c, vst);
        s_ffx.lvalid = 0;
        return 0;
    }
    /* FSR set its own descriptor heap, compute root signature and pipeline. */
    gpu_cmd_set_table_pools(c, s_rc_srv_pool, s_rc_samp_pool);
    if (up) {   /* 4. out: later, into T' (up_land); T is left as it is */
        s_up.pend = 1; s_up.pq = 0; s_up.fp16 = fp16; s_up.ow = uw; s_up.oh = uh;
    } else {
        /* 4. out, into T (RGB only) */
        off_rt_transition(sc->t, GPU_STATE_RENDER_TARGET);
        taa_draw(c, r->rtv, w, h, s_taa.lay1, s_ffx.out[fp16], at1, k);
    }
    zeta_transition(sc->z, zst);
    if (vel) mvt_state(c, vst);
    s_taa.hok = 1;
    s_taa.by = 4;
    s_up_why_fsr = UP_WHY_NONE;
    s_ffx.lvalid = 1;
    s_ffx.lw = w; s_ffx.lh = h; s_ffx.low = uw; s_ffx.loh = uh; s_ffx.lfmt = r->dxgi;
    return 1;
}

/* RSX_UPSCALE, after the split (ui_split made T' and the slot t points at it):
 * the upscaler's picture (s_ffx.tex[1], at the UI's size, in sRGB again for an
 * RGBA8 T) into T''s RGB. The split's own scale of T stays under it as the
 * fallback and gives T' its alpha (what the title keeps there, the depth of
 * field's mask), which the pass leaves alone. Why here, and not at the AA
 * op: T is untouched by the upscaler, and everything drawn into T up to the
 * split went into what it upscaled (rf_vp_pass moves the upscaler's op to the
 * split's). The caller binds the batch's state again. */
static void up_land(gpu_cmd* c, int t)
{
    s_up.pend = 0;
    OffRT* r = &s_d3d.off_rt[t];
    if (!r->ui_in || r->hw != s_up.ow || r->hh != s_up.oh) {   /* (the split did not give the slot a T' of that size) */
        static int said;
        if (!said) { said = 1; printf("[UPSCALE] the split's target is not %ux%u: the plain scale stays\n", s_up.ow, s_up.oh); }
        return;
    }
    gpu_cmd_set_table_pools(c, s_rc_srv_pool, s_rc_samp_pool);   /* (the split pass had its own) */
    const u32 at1 = aa_srv();
    srv_write(at1, s_ffx.tex[1], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    float k[32];
    memset(k, 0, sizeof k);
    k[18] = s_up.pq ? 1.0f : 0.0f;
    k[19] = s_up.fp16 ? 1.0f : 0.0f;
    off_rt_transition(t, GPU_STATE_RENDER_TARGET);
    taa_draw(c, r->rtv, r->hw, r->hh, s_taa.lay1, s_ffx.out[s_up.fp16], at1, k);
}

/* RSX_UPSCALE: FSR loaded, with no failed context, dispatch or pass (up_engine_ok, rsxc_dlss.inc). */
static int ffx_engine_ok(void)
{
    return rc_be_ffx && s_ffx.load > 0 && s_ffx.ver >= 0 && !s_ffx.dfail && !s_ffx.xfail && !s_ffx.pfail &&
           (!s_ffx.tw || s_ffx.tmade);
}
static int ffx_engine_tried(void) { return s_ffx.load != 0; }
static void ffx_forget(void) { s_ffx.lvalid = 0; }

#else  /* neither RC_FFX_DX12 nor RC_FFX_VK */

static int ffx_engine_ok(void) { return 0; }
static int ffx_engine_tried(void) { return 1; }
static void ffx_forget(void) {}

static int ffx_run(const SceneCam* sc, u32 par, const float* jit, const float* mv_m, int mv_far, int vel, int hok,
                   u32 ow, u32 oh)
{
    (void)sc; (void)par; (void)jit; (void)mv_m; (void)mv_far; (void)vel; (void)hok; (void)ow; (void)oh;
    return rc_be_ffx && 0;   /* (no FidelityFX backend for this renderer) */
}

static void up_land(gpu_cmd* c, int t) { (void)c; (void)t; s_up.pend = 0; }

#endif

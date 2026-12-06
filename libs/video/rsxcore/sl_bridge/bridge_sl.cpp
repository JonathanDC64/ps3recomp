/*
 * bridge_sl.cpp: the Streamline bridge DLL (des_sl_bridge.dll). This source is
 * ours (MIT). A built DLL is built on the player's PC (or a dev PC) against
 * NVIDIA's Streamline headers and never shipped; it loads NVIDIA's
 * sl.interposer.dll at run time from the folder it is given.
 *
 * The one place that includes NVIDIA's Streamline headers. Those files are
 * NVIDIA's, under their own licence, and are not in this repository: they are
 * read from the SDK folder at build time (build_sl_bridge.cmake). The renderer
 * (rsxc_fg.inc) knows only des_sl_bridge.h, loads this DLL at run time and calls
 * it by name.
 *
 * C++ with no windows.h and no C++ or C runtime of its own (see shims.c, and
 * inc/ for the stand-in headers): Streamline is called through the function
 * pointers of sl.interposer.dll (manual hooking, D3D12), found by name.
 */
#include <stddef.h>
#include <stdint.h>

#include "des_sl_bridge.h"
#include "sl.h"
#include "sl_dlss_g.h"
#include "sl_pcl.h"
#include "sl_reflex.h"

#define EXPORT extern "C" __declspec(dllexport)

/* the few kernel32 calls (kernel32.def) */
extern "C" {
__declspec(dllimport) void* __stdcall LoadLibraryW(const wchar_t*);
__declspec(dllimport) void* __stdcall GetProcAddress(void*, const char*);
__declspec(dllimport) int __stdcall FreeLibrary(void*);
}

/* Streamline wants a project id and an engine version; the id is ours alone. */
#define BRIDGE_PROJECT_ID "5f0e7c2a-9b31-4d86-a7c4-3e18d2b60f95"
#define BRIDGE_VERSION    "0.2.2"

static void*    g_dll;      /* sl.interposer.dll */
static int      g_up;       /* slInit done */
static DesSlLog g_log;
static char     g_why[128];
static wchar_t  g_dir[520];
static wchar_t  g_logdir[520];
static unsigned g_maxframes = 1;

static PFun_slInit*                 p_init;
static PFun_slShutdown*             p_shutdown;
static PFun_slSetD3DDevice*         p_set_device;
static PFun_slIsFeatureSupported*   p_supported;
static PFun_slIsFeatureLoaded*      p_loaded;
static PFun_slSetFeatureLoaded*     p_set_loaded;   /* (optional: des_sl_feature) */
static PFun_slUpgradeInterface*     p_upgrade;
static PFun_slGetNativeInterface*   p_native;
static PFun_slGetNewFrameToken*     p_frame;
static PFun_slSetConstants*         p_constants;
static PFun_slSetTagForFrame*       p_tag;
static PFun_slGetFeatureFunction*   p_feature;
static PFun_slDLSSGSetOptions*      p_dlssg_set;
static PFun_slDLSSGGetState*        p_dlssg_get;
static PFun_slReflexSetOptions*     p_reflex_set;
static PFun_slReflexSleep*          p_reflex_sleep;
static PFun_slReflexGetState*       p_reflex_get;
static PFun_slPCLSetMarker*         p_marker;

static sl::DLSSGOptions g_opt;      /* the last options set (for the state query) */
static int              g_opt_set;
static sl::ReflexState  g_rstate;   /* big: kept off the stack */

/* "<what>" into g_why. */
static void why_only(const char* what)
{
    unsigned n = 0;
    while (what[n] && n < sizeof g_why - 1) { g_why[n] = what[n]; n++; }
    g_why[n] = 0;
}

/* "<what> (sl 0x<code>)" into g_why, by hand: there is no C runtime here. */
static void why(const char* what, unsigned code)
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned n = 0;
    while (what[n] && n < sizeof g_why - 20) { g_why[n] = what[n]; n++; }
    const char* tail = " (sl 0x";
    for (unsigned i = 0; tail[i]; i++) g_why[n++] = tail[i];
    for (int s = 28; s >= 0; s -= 4) g_why[n++] = hex[(code >> s) & 15];
    g_why[n++] = ')';
    g_why[n] = 0;
}

static void why_res(const char* what, sl::Result r) { why(what, (unsigned)r); }

/* copies a wide string; 0 when it does not fit */
static int copy_w(wchar_t* dst, unsigned cap, const wchar_t* src)
{
    unsigned n = 0;
    while (src[n]) {
        if (n + 1 >= cap) return 0;
        dst[n] = src[n];
        n++;
    }
    dst[n] = 0;
    return 1;
}

static void sl_log(sl::LogType type, const char* msg)
{
    if (!g_log) return;
    int level = type == sl::LogType::eError ? 2 : type == sl::LogType::eWarn ? 1 : 0;
    g_log(level, msg);
}

static void clear_fns()
{
    p_init = 0; p_shutdown = 0; p_set_device = 0; p_supported = 0; p_loaded = 0; p_set_loaded = 0;
    p_upgrade = 0; p_native = 0; p_frame = 0; p_constants = 0; p_tag = 0; p_feature = 0;
    p_dlssg_set = 0; p_dlssg_get = 0; p_reflex_set = 0; p_reflex_sleep = 0; p_reflex_get = 0;
    p_marker = 0;
}

template <class F> static F* find(const char* name)
{
    return reinterpret_cast<F*>(GetProcAddress(g_dll, name));
}

static void unload()
{
    if (g_dll) FreeLibrary(g_dll);
    g_dll = 0;
    g_up = 0;
    g_log = 0;
    g_opt_set = 0;
    g_maxframes = 1;
    clear_fns();
}

static const sl::Feature kFeatures[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };

static const wchar_t* g_plugin_paths[1];

EXPORT int des_sl_api(void) { return DES_SL_API; }

EXPORT int des_sl_init(const wchar_t* dir, const wchar_t* log_dir, int verbose, DesSlLog log)
{
    if (g_dll) unload();
    why_only("");
    if (!dir || !copy_w(g_dir, 520, dir)) { why_only("Streamline folder missing or too long"); return 0; }
    g_logdir[0] = 0;
    if (log_dir && !copy_w(g_logdir, 520, log_dir)) { why_only("Streamline log folder too long"); return 0; }
    g_log = log;

    wchar_t path[560];
    static const wchar_t kName[] = L"\\sl.interposer.dll";
    unsigned n = 0;
    while (g_dir[n]) { path[n] = g_dir[n]; n++; }
    for (unsigned i = 0; i < sizeof kName / sizeof kName[0]; i++) path[n + i] = kName[i];
    g_dll = LoadLibraryW(path);
    if (!g_dll) { why_only("sl.interposer.dll not found or not loadable"); unload(); return 0; }

    p_init = find<PFun_slInit>("slInit");
    p_shutdown = find<PFun_slShutdown>("slShutdown");
    p_set_device = find<PFun_slSetD3DDevice>("slSetD3DDevice");
    p_supported = find<PFun_slIsFeatureSupported>("slIsFeatureSupported");
    p_loaded = find<PFun_slIsFeatureLoaded>("slIsFeatureLoaded");
    p_set_loaded = find<PFun_slSetFeatureLoaded>("slSetFeatureLoaded");
    p_upgrade = find<PFun_slUpgradeInterface>("slUpgradeInterface");
    p_native = find<PFun_slGetNativeInterface>("slGetNativeInterface");
    p_frame = find<PFun_slGetNewFrameToken>("slGetNewFrameToken");
    p_constants = find<PFun_slSetConstants>("slSetConstants");
    p_tag = find<PFun_slSetTagForFrame>("slSetTagForFrame");
    p_feature = find<PFun_slGetFeatureFunction>("slGetFeatureFunction");
    if (!p_init || !p_shutdown || !p_set_device || !p_supported || !p_loaded || !p_upgrade || !p_native || !p_frame ||
        !p_constants || !p_tag || !p_feature) {
        why_only("sl.interposer.dll lacks a Streamline call (wrong version?)");
        unload();
        return 0;
    }

    g_plugin_paths[0] = g_dir;
    sl::Preferences pref;
    pref.showConsole = false;
    pref.logLevel = verbose ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    pref.pathsToPlugins = g_plugin_paths;
    pref.numPathsToPlugins = 1;
    pref.pathToLogsAndData = g_logdir[0] ? g_logdir : nullptr;
    pref.logMessageCallback = sl_log;
    pref.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging |
                 sl::PreferenceFlags::eDisableCLStateTracking;
    pref.featuresToLoad = kFeatures;
    pref.numFeaturesToLoad = sizeof kFeatures / sizeof kFeatures[0];
    pref.applicationId = 0;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = BRIDGE_VERSION;
    pref.projectId = BRIDGE_PROJECT_ID;
    pref.renderAPI = sl::RenderAPI::eD3D12;
    sl::Result r = p_init(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) { why_res("Streamline did not start", r); unload(); return 0; }
    g_up = 1;
    return 1;
}

EXPORT int des_sl_device(void* d3d12_device, const void* luid, unsigned luid_size)
{
    if (!g_up) { why_only("Streamline is not started"); return 0; }
    sl::Result r = p_set_device(d3d12_device);
    if (r != sl::Result::eOk) { why_res("Streamline refused the D3D12 device", r); return 0; }

    sl::AdapterInfo ai;
    ai.deviceLUID = (uint8_t*)luid;
    ai.deviceLUIDSizeInBytes = luid_size;
    bool loaded = false;
    r = p_loaded(sl::kFeatureDLSS_G, loaded);
    if (r == sl::Result::eOk && !loaded) { why_only("DLSS frame generation plugin did not load (driver or GPU too old?)"); return 0; }
    r = p_supported(sl::kFeatureDLSS_G, ai);
    if (r != sl::Result::eOk) { why_res("DLSS frame generation not supported on this GPU or driver", r); return 0; }
    r = p_supported(sl::kFeatureReflex, ai);
    if (r != sl::Result::eOk) { why_res("Reflex not supported on this GPU or driver", r); return 0; }

    if (p_feature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void*&)p_dlssg_set) != sl::Result::eOk || !p_dlssg_set ||
        p_feature(sl::kFeatureDLSS_G, "slDLSSGGetState", (void*&)p_dlssg_get) != sl::Result::eOk || !p_dlssg_get) {
        why_only("Streamline has no DLSS frame generation calls");
        return 0;
    }
    if (p_feature(sl::kFeatureReflex, "slReflexSetOptions", (void*&)p_reflex_set) != sl::Result::eOk || !p_reflex_set ||
        p_feature(sl::kFeatureReflex, "slReflexSleep", (void*&)p_reflex_sleep) != sl::Result::eOk || !p_reflex_sleep ||
        p_feature(sl::kFeatureReflex, "slReflexGetState", (void*&)p_reflex_get) != sl::Result::eOk || !p_reflex_get) {
        why_only("Streamline has no Reflex calls");
        return 0;
    }
    if (p_feature(sl::kFeaturePCL, "slPCLSetMarker", (void*&)p_marker) != sl::Result::eOk || !p_marker) {
        why_only("Streamline has no PCL marker call");
        return 0;
    }

    /* the most made frames per rendered frame, read once with the default options */
    sl::DLSSGState st;
    sl::DLSSGOptions def;
    sl::ViewportHandle vp(0u);
    r = p_dlssg_get(vp, st, &def);
    g_maxframes = (r == sl::Result::eOk && st.numFramesToGenerateMax >= 1) ? st.numFramesToGenerateMax : 1;
    return 1;
}

/* Loads or unloads the DLSS frame generation plugin (slSetFeatureLoaded), for a swap chain that is made again
 * (Streamline's guide, "how to avoid unnecessary overhead when DLSS-G is turned off"): unloaded, the DXGI factory
 * proxy makes plain swap chains; loaded, proxy ones. The plugin's calls are looked up again when it is loaded. */
EXPORT int des_sl_feature(int loaded)
{
    if (!g_up || !p_set_loaded) { why_only("this Streamline cannot load or unload a feature"); return 0; }
    g_opt_set = 0;
    if (!loaded) {
        p_dlssg_set = 0;
        p_dlssg_get = 0;
    }
    sl::Result r = p_set_loaded(sl::kFeatureDLSS_G, loaded != 0);
    if (r != sl::Result::eOk) { why_res(loaded ? "DLSS frame generation did not load" : "DLSS frame generation did not unload", r); return 0; }
    if (loaded) {
        if (p_feature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void*&)p_dlssg_set) != sl::Result::eOk || !p_dlssg_set ||
            p_feature(sl::kFeatureDLSS_G, "slDLSSGGetState", (void*&)p_dlssg_get) != sl::Result::eOk || !p_dlssg_get) {
            p_dlssg_set = 0;
            p_dlssg_get = 0;
            why_only("Streamline has no DLSS frame generation calls");
            return 0;
        }
    }
    return 1;
}

EXPORT int des_sl_upgrade(void** iface)
{
    if (!g_up || !iface) { why_only("Streamline is not started"); return 0; }
    sl::Result r = p_upgrade(iface);
    if (r != sl::Result::eOk) { why_res("Streamline could not wrap the DXGI factory", r); return 0; }
    return 1;
}

EXPORT int des_sl_native(void* proxy, void** native)
{
    if (!g_up || !native) { why_only("Streamline is not started"); return 0; }
    sl::Result r = p_native(proxy, native);
    if (r != sl::Result::eOk) { why_res("Streamline gave no native interface", r); return 0; }
    return 1;
}

EXPORT int des_sl_reflex(int mode, unsigned frame_limit_us)
{
    if (!g_up || !p_reflex_set) { why_only("Reflex is not available"); return 0; }
    sl::ReflexOptions o;
    o.mode = mode == 2 ? sl::ReflexMode::eLowLatencyWithBoost : mode == 1 ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
    o.frameLimitUs = frame_limit_us;
    sl::Result r = p_reflex_set(o);
    if (r != sl::Result::eOk) { why_res("Reflex options refused", r); return 0; }
    return 1;
}

EXPORT void* des_sl_frame(unsigned frame_index)
{
    if (!g_up) return nullptr;
    sl::FrameToken* t = nullptr;
    uint32_t idx = frame_index;
    if (p_frame(t, &idx) != sl::Result::eOk) return nullptr;
    return t;
}

EXPORT void des_sl_sleep(void* token)
{
    if (g_up && token && p_reflex_sleep) p_reflex_sleep(*(sl::FrameToken*)token);
}

EXPORT void des_sl_marker(void* token, int marker)
{
    if (!g_up || !token || !p_marker) return;
    sl::PCLMarker m;
    switch (marker) {
    case DES_SL_SIM_START:     m = sl::PCLMarker::eSimulationStart; break;
    case DES_SL_SIM_END:       m = sl::PCLMarker::eSimulationEnd; break;
    case DES_SL_RENDER_START:  m = sl::PCLMarker::eRenderSubmitStart; break;
    case DES_SL_RENDER_END:    m = sl::PCLMarker::eRenderSubmitEnd; break;
    case DES_SL_PRESENT_START: m = sl::PCLMarker::ePresentStart; break;
    case DES_SL_PRESENT_END:   m = sl::PCLMarker::ePresentEnd; break;
    default: return;
    }
    p_marker(m, *(sl::FrameToken*)token);
}

static void set_mat(sl::float4x4& m, const float* f)
{
    for (uint32_t r = 0; r < 4; r++) m[r] = sl::float4(f[r * 4], f[r * 4 + 1], f[r * 4 + 2], f[r * 4 + 3]);
}

EXPORT int des_sl_inputs(void* token, const DesSlInputs* in)
{
    if (!g_up || !token || !in || in->size < sizeof(DesSlInputs)) { why_only("bad inputs"); return 0; }
    sl::FrameToken& tok = *(sl::FrameToken*)token;
    sl::ViewportHandle vp(0u);

    sl::Constants c;
    set_mat(c.cameraViewToClip, in->view_to_clip);
    set_mat(c.clipToCameraView, in->clip_to_view);
    set_mat(c.clipToPrevClip, in->clip_to_prev_clip);
    set_mat(c.prevClipToClip, in->prev_clip_to_clip);
    c.jitterOffset = sl::float2(in->jit_x, in->jit_y);
    c.mvecScale = sl::float2(in->mv_x, in->mv_y);
    c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    c.cameraPos = sl::float3(in->pos[0], in->pos[1], in->pos[2]);
    c.cameraUp = sl::float3(in->up[0], in->up[1], in->up[2]);
    c.cameraRight = sl::float3(in->right[0], in->right[1], in->right[2]);
    c.cameraFwd = sl::float3(in->fwd[0], in->fwd[1], in->fwd[2]);
    c.cameraNear = in->znear;
    c.cameraFar = in->zfar;
    c.cameraFOV = in->fov_v;
    c.cameraAspectRatio = in->aspect;
    c.depthInverted = in->depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = in->reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    sl::Result r = p_constants(c, tok, vp);
    if (r != sl::Result::eOk) { why_res("Streamline refused the frame constants", r); return 0; }

    sl::Resource depth(sl::ResourceType::eTex2d, in->depth, in->depth_state);
    sl::Resource motion(sl::ResourceType::eTex2d, in->motion, in->motion_state);
    depth.flags = 0;
    motion.flags = 0;
    sl::Extent ext;
    ext.top = 0;
    ext.left = 0;
    ext.width = in->rw;
    ext.height = in->rh;
    sl::ResourceTag tags[2] = {
        sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::eOnlyValidNow, &ext),
        sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::eOnlyValidNow, &ext),
    };
    r = p_tag(tok, vp, tags, 2, in->cmd);
    if (r != sl::Result::eOk) { why_res("Streamline refused the depth and motion tags", r); return 0; }
    return 1;
}

EXPORT int des_sl_hudless(void* token, void* cmd, void* hudless, unsigned state, unsigned x, unsigned y, unsigned w,
                          unsigned h, unsigned bw, unsigned bh)
{
    (void)bw; (void)bh;   /* (the back buffer's size: Streamline knows it from the swap chain) */
    if (!g_up || !token) { why_only("bad hudless"); return 0; }
    sl::FrameToken& tok = *(sl::FrameToken*)token;
    sl::ViewportHandle vp(0u);

    sl::Resource hl(sl::ResourceType::eTex2d, hudless, state);
    hl.flags = 0;
    sl::Extent ext;
    ext.top = y;
    ext.left = x;
    ext.width = w;
    ext.height = h;
    sl::ResourceTag tags[2] = {
        sl::ResourceTag(&hl, sl::kBufferTypeHUDLessColor, sl::eValidUntilPresent, &ext),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::eValidUntilPresent, &ext),
    };
    /* the HUD-less picture (when given), then the back buffer's extent: always, so DLSS frame
     * generation knows where the picture is (without it, it warns and takes the whole buffer) */
    uint32_t n = hudless ? 2u : 1u;
    const sl::ResourceTag* list = hudless ? tags : tags + 1;
    sl::Result r = p_tag(tok, vp, list, n, cmd);
    if (r != sl::Result::eOk) { why_res("Streamline refused the HUD-less tags", r); return 0; }
    return 1;
}

EXPORT int des_sl_options(int mode, unsigned frames, unsigned flags)
{
    if (!g_up || !p_dlssg_set) { why_only("DLSS frame generation is not available"); return 0; }
    sl::DLSSGOptions o;
    o.mode = mode ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
    unsigned f = frames < 1 ? 1 : frames;
    if (f > g_maxframes) f = g_maxframes;
    o.numFramesToGenerate = f;
    if (flags & 1) o.flags = o.flags | sl::DLSSGFlags::eRetainResourcesWhenOff;
    sl::ViewportHandle vp(0u);
    sl::Result r = p_dlssg_set(vp, o);
    if (r != sl::Result::eOk) { why_res("DLSS frame generation options refused", r); return 0; }
    g_opt = o;
    g_opt_set = 1;
    return 1;
}

EXPORT int des_sl_state(DesSlState* s)
{
    if (!g_up || !p_dlssg_get || !s || s->size < sizeof(DesSlState)) return 0;
    sl::DLSSGState st;
    sl::ViewportHandle vp(0u);
    sl::Result r = p_dlssg_get(vp, st, g_opt_set ? &g_opt : nullptr);
    if (r != sl::Result::eOk) { why_res("DLSS frame generation state not readable", r); return 0; }
    s->status = (unsigned)st.status;
    s->max_frames = st.numFramesToGenerateMax;
    if (st.numFramesToGenerateMax >= 1) g_maxframes = st.numFramesToGenerateMax;   /* (known for sure once it generates) */
    s->presented = st.numFramesActuallyPresented;
    s->min_wh = st.minWidthOrHeight;
    s->vram = st.estimatedVRAMUsageInBytes;
    return 1;
}

EXPORT int des_sl_latency(DesSlLatency* l)
{
    if (!g_up || !p_reflex_get || !l || l->size < sizeof(DesSlLatency)) return 0;
    l->frame = 0;
    l->sim_us = l->render_us = l->present_us = l->gpu_us = l->total_us = 0.0;
    if (p_reflex_get(g_rstate) != sl::Result::eOk || !g_rstate.latencyReportAvailable) return 0;
    /* the newest report that is complete (the last frames' are still being filled in) */
    const sl::ReflexReport* best = nullptr;
    for (int i = 0; i < sl::kReflexFrameReportCount; i++) {
        const sl::ReflexReport& f = g_rstate.frameReport[i];
        if (!f.simStartTime || !f.simEndTime || !f.renderSubmitStartTime || !f.renderSubmitEndTime ||
            !f.presentStartTime || !f.presentEndTime || !f.gpuRenderEndTime)
            continue;
        if (!best || f.frameID > best->frameID) best = &f;
    }
    if (!best) return 0;
    /* the times are microseconds (the driver's latency report) */
    l->frame = best->frameID;
    l->sim_us = (double)(int64_t)(best->simEndTime - best->simStartTime);
    l->render_us = (double)(int64_t)(best->renderSubmitEndTime - best->renderSubmitStartTime);
    l->present_us = (double)(int64_t)(best->presentEndTime - best->presentStartTime);
    l->gpu_us = (double)best->gpuActiveRenderTimeUs;
    l->total_us = (double)(int64_t)(best->gpuRenderEndTime - best->simStartTime);
    return 1;
}

EXPORT void des_sl_shutdown(void)
{
    if (g_up && p_shutdown) p_shutdown();
    unload();
}

EXPORT const char* des_sl_why(void) { return g_why; }

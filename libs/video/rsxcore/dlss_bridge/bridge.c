/*
 * bridge.c: the DLSS bridge DLL (des_dlss_bridge.dll). This source is ours (MIT).
 * A built DLL also contains NVIDIA's NGX library, under NVIDIA's licence, so it
 * is built on the player's PC and never shipped.
 *
 * The one place that includes NVIDIA's NGX headers and links NVIDIA's NGX
 * library. Those files are NVIDIA's, under their own licence, and are not in
 * this repository: they are read from the SDK folder at build time
 * (build_bridge.cmake), and nvngx_dlss.dll, the model, is fetched on the
 * player's PC and sits beside this DLL. The renderer (rsxc_dlss.inc) knows only
 * des_dlss_bridge.h, loads this DLL at run time and calls it by name.
 *
 * Plain C with no windows.h and no C runtime of its own (see shims.c): the NGX
 * headers need only stddef/stdbool/wchar. DLAA (the render size is the output
 * size) and DLSS below it (RSX_UPSCALE): the feature takes both sizes.
 */
#include <stdbool.h>

#include "des_dlss_bridge.h"
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers_d3d.h"

#define EXPORT __declspec(dllexport)

/* NGX wants a project id and an engine version; the id is ours alone. */
#define BRIDGE_PROJECT_ID "836a4d61-640b-4675-9564-f18bf09a241d"
#define BRIDGE_VERSION    "0.2.2"

static int                  g_up;       /* NGX started */
static NVSDK_NGX_Handle*    g_feat;
static NVSDK_NGX_Parameter* g_params;
static char                 g_why[96];
static int                  g_code;     /* DES_DLSS_WHY_* of the last start that failed */
static unsigned             g_preset;   /* the model the last create asked for (0: NVIDIA's default) */

/* "<what> (NGX 0x<code>)" into g_why, by hand: there is no C runtime here. */
static void why(const char* what, unsigned code)
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned n = 0;
    while (what[n] && n < sizeof g_why - 20) { g_why[n] = what[n]; n++; }
    const char* tail = " (NGX 0x";
    for (unsigned i = 0; tail[i]; i++) g_why[n++] = tail[i];
    for (int s = 28; s >= 0; s -= 4) g_why[n++] = hex[(code >> s) & 15];
    g_why[n++] = ')';
    g_why[n] = 0;
}

static void why_only(const char* what)
{
    unsigned n = 0;
    while (what[n] && n < sizeof g_why - 1) { g_why[n] = what[n]; n++; }
    g_why[n] = 0;
}

static void zero(void* p, unsigned n)
{
    unsigned char* b = (unsigned char*)p;
    for (unsigned i = 0; i < n; ++i) b[i] = 0;
}

EXPORT int des_dlss_api(void) { return DES_DLSS_API; }

EXPORT const char* des_dlss_why(void) { return g_why; }

EXPORT int des_dlss_why_code(void) { return g_code; }
EXPORT int des_dlss_preset(void) { return (int)g_preset; }

EXPORT int des_dlss_init(void* dev, const wchar_t* ngx_dir, const wchar_t* data_dir)
{
    if (g_up) return 1;
    /* static: NGX may keep the pointers past the call */
    static const wchar_t* paths[1];
    static NVSDK_NGX_FeatureCommonInfo info;
    paths[0] = ngx_dir;   /* where nvngx_dlss.dll is looked for */
    zero(&info, sizeof info);
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID(BRIDGE_PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, BRIDGE_VERSION,
                                                             data_dir ? data_dir : ngx_dir, (ID3D12Device*)dev, &info,
                                                             NVSDK_NGX_Version_API);
    if (r != NVSDK_NGX_Result_Success) {
        why("NGX did not start", (unsigned)r);
        g_code = DES_DLSS_WHY_START;
        return 0;
    }
    NVSDK_NGX_Parameter* caps = 0;
    r = NVSDK_NGX_D3D12_GetCapabilityParameters(&caps);
    if (r != NVSDK_NGX_Result_Success || !caps) {
        why("NGX has no capability list", (unsigned)r);
        g_code = DES_DLSS_WHY_START;
        NVSDK_NGX_D3D12_Shutdown1((ID3D12Device*)dev);
        return 0;
    }
    int avail = 0, need = 0, init = 0;
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &need);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init);
    NVSDK_NGX_D3D12_DestroyParameters(caps);
    if (need) {
        why_only("the graphics driver is too old for DLSS");
        g_code = DES_DLSS_WHY_DRIVER;
    } else if (!avail) {
        /* Available is 0 for more than a card without DLSS (NGX could not load its feature, or it could not start it):
         * only NGX's own "not supported" says the card, anything else is a start that failed */
        why("DLSS is not available", (unsigned)init);
        g_code = init == (int)NVSDK_NGX_Result_FAIL_FeatureNotSupported ? DES_DLSS_WHY_GPU : DES_DLSS_WHY_START;
    } else {
        g_up = 1;
        g_code = DES_DLSS_WHY_NONE;
        return 1;
    }
    NVSDK_NGX_D3D12_Shutdown1((ID3D12Device*)dev);
    return 0;
}

/* The quality value for a render size of pct percent of the output's: the
 * nearest of the ones DLSS names (their ratios 1, 0.667, 0.58, 0.5, 0.333). */
static NVSDK_NGX_PerfQuality_Value quality_of(unsigned pct)
{
    static const struct { unsigned pct; NVSDK_NGX_PerfQuality_Value q; } t[] = {
        {100, NVSDK_NGX_PerfQuality_Value_DLAA},
        {67,  NVSDK_NGX_PerfQuality_Value_MaxQuality},
        {58,  NVSDK_NGX_PerfQuality_Value_Balanced},
        {50,  NVSDK_NGX_PerfQuality_Value_MaxPerf},
        {33,  NVSDK_NGX_PerfQuality_Value_UltraPerformance},
    };
    unsigned best = 0, bd = ~0u;
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        const unsigned d = pct > t[i].pct ? pct - t[i].pct : t[i].pct - pct;
        if (d < bd) { bd = d; best = i; }
    }
    return t[best].q;
}

EXPORT int des_dlss_create(void* cmd, unsigned w, unsigned h, unsigned out_w, unsigned out_h, unsigned pct, unsigned flags)
{
    if (!g_up) { why_only("NGX is not started"); return 0; }
    if (g_feat) { why_only("a feature is already there"); return 0; }
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_AllocateParameters(&g_params);
    if (r != NVSDK_NGX_Result_Success || !g_params) {
        why("NGX has no parameter list", (unsigned)r);
        g_params = 0;
        return 0;
    }
    NVSDK_NGX_DLSS_Create_Params cp;
    zero(&cp, sizeof cp);
    cp.Feature.InWidth = w;
    cp.Feature.InHeight = h;
    cp.Feature.InTargetWidth = out_w;
    cp.Feature.InTargetHeight = out_h;
    /* equal sizes are DLAA whatever the percent says */
    cp.Feature.InPerfQualityValue = (w == out_w && h == out_h) ? NVSDK_NGX_PerfQuality_Value_DLAA : quality_of(pct);
    /* our motion vectors are at the render size (DLSS dilates them itself) */
    int f = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (flags & DES_DLSS_HDR) f |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    if (flags & DES_DLSS_AUTO_EXPOSURE) f |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    if (flags & DES_DLSS_DEPTH_INVERTED) f |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (flags & DES_DLSS_MV_JITTERED) f |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    /* The model, the same on every quality mode (a hint NGX reads at create; one it does not know is its default) */
    g_preset = (flags & DES_DLSS_PRESET_MASK) >> DES_DLSS_PRESET_SHIFT;
    if (g_preset) {
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, g_preset);
    }
    cp.InFeatureCreateFlags = f;
    r = NGX_D3D12_CREATE_DLSS_EXT((ID3D12GraphicsCommandList*)cmd, 1, 1, &g_feat, g_params, &cp);
    if (r != NVSDK_NGX_Result_Success || !g_feat) {
        why("the DLSS feature could not be made", (unsigned)r);
        g_feat = 0;
        NVSDK_NGX_D3D12_DestroyParameters(g_params);
        g_params = 0;
        return 0;
    }
    return 1;
}

EXPORT int des_dlss_eval(const DesDlssEval* e)
{
    if (!g_feat || !g_params) { why_only("no feature"); return 0; }
    if (e->size < sizeof(DesDlssEval)) { why_only("DesDlssEval is the wrong size"); return 0; }
    NVSDK_NGX_D3D12_DLSS_Eval_Params ep;
    zero(&ep, sizeof ep);
    ep.Feature.pInColor = (ID3D12Resource*)e->color;
    ep.Feature.pInOutput = (ID3D12Resource*)e->out;
    ep.pInDepth = (ID3D12Resource*)e->depth;
    ep.pInMotionVectors = (ID3D12Resource*)e->motion;
    ep.InJitterOffsetX = e->jit_x;
    ep.InJitterOffsetY = e->jit_y;
    ep.InRenderSubrectDimensions.Width = e->w;
    ep.InRenderSubrectDimensions.Height = e->h;
    ep.InReset = e->reset ? 1 : 0;
    ep.InMVScaleX = e->mv_x;
    ep.InMVScaleY = e->mv_y;
    ep.InPreExposure = 1.0f;
    ep.InExposureScale = 1.0f;
    ep.InFrameTimeDeltaInMsec = e->frame_ms;
    const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT((ID3D12GraphicsCommandList*)e->cmd, g_feat, g_params, &ep);
    if (r != NVSDK_NGX_Result_Success) {
        why("DLSS did not run", (unsigned)r);
        return 0;
    }
    return 1;
}

EXPORT void des_dlss_release(void)
{
    if (g_feat) NVSDK_NGX_D3D12_ReleaseFeature(g_feat);
    g_feat = 0;
    if (g_params) NVSDK_NGX_D3D12_DestroyParameters(g_params);
    g_params = 0;
}

EXPORT void des_dlss_shutdown(void* dev)
{
    des_dlss_release();
    if (g_up) NVSDK_NGX_D3D12_Shutdown1((ID3D12Device*)dev);
    g_up = 0;
}

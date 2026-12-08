/*
 * bridge_vk.c: the DLSS bridge's Vulkan half (des_dlss_vk.h). This source is ours (MIT). A built bridge also
 * contains NVIDIA's NGX library, under NVIDIA's licence, so it is built on the player's PC and never shipped
 * (build_bridge.cmake): on Windows into des_dlss_bridge.dll beside bridge.c, on Linux into des_dlss_bridge.so.
 *
 * NVIDIA's NGX headers and the Khronos Vulkan headers are read from folders given at build time; nothing of
 * NVIDIA's is in this repository. Plain C with no C runtime calls of its own (on Windows the DLL has none, see
 * shims.c), so strings and memory are handled by hand here.
 *
 * DLSS upscaling / DLAA (NGX_VULKAN_CREATE_DLSS_EXT1, NGX_VULKAN_EVALUATE_DLSS_EXT) and DLSS frame generation
 * (NVIDIA's DLSS-G through NGX directly, no Streamline). NVIDIA's frame generation helper header is C++ only (its
 * optional parameters have default member values), so its two calls are written out below with the same
 * parameters, in the same order, with NVIDIA's defaults.
 */
#include <stdbool.h>

#include "des_dlss_vk.h"

#include <vulkan/vulkan.h>
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers_vk.h"
#include "nvsdk_ngx_defs_dlssg.h"

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
/* What crtbeginS.o would give a shared library: the handle C++ code in NGX's library registers its static
 * destructors against. The bridge is linked without the C runtime's start files (build_bridge.cmake). */
__attribute__((visibility("hidden"))) void* __dso_handle = &__dso_handle;
#endif

/* The D3D12 half's project id and engine version (bridge.c): ours alone. */
#define BRIDGE_PROJECT_ID "836a4d61-640b-4675-9564-f18bf09a241d"
#define BRIDGE_VERSION    "0.2.2"

static int                  g_up;       /* NGX started */
static unsigned             g_avail;    /* DES_DLSS_VK_* that can run */
static int                  g_code[2];  /* DES_DLSS_VK_WHY_* per feature (SR, FG) */
static VkDevice             g_dev;
static NVSDK_NGX_Handle*    g_sr;
static NVSDK_NGX_Parameter* g_sr_params;
static unsigned             g_preset;
static NVSDK_NGX_Handle*    g_fg;
static NVSDK_NGX_Parameter* g_fg_params;
static unsigned             g_fg_count; /* the frames made between two backbuffers at most (NGX's MultiFrameCountMax) */
static char                 g_why[128];

static void zero(void* p, unsigned n)
{
    unsigned char* b = (unsigned char*)p;
    for (unsigned i = 0; i < n; ++i) b[i] = 0;
}

static void copy(void* d, const void* s, unsigned n)
{
    unsigned char* o = (unsigned char*)d;
    const unsigned char* i = (const unsigned char*)s;
    while (n--) *o++ = *i++;
}

static int same(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* "<what> (NGX 0x<code>)" into g_why */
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

EXPORT int des_dlss_vk_api(void) { return DES_DLSS_VK_API; }
EXPORT const char* des_dlss_vk_why(void) { return g_why; }
EXPORT int des_dlss_vk_why_code(unsigned feature) { return feature == DES_DLSS_VK_FG ? g_code[1] : g_code[0]; }
EXPORT int des_dlss_vk_preset(void) { return (int)g_preset; }

/* static: NGX may keep the pointers past the calls */
static NVSDK_NGX_FeatureCommonInfo g_info;
static const wchar_t*              g_paths[1];

static void discovery(NVSDK_NGX_FeatureDiscoveryInfo* di, NVSDK_NGX_Feature f)
{
    zero(di, sizeof *di);
    di->SDKVersion = NVSDK_NGX_Version_API;
    di->FeatureID = f;
    di->Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    di->Identifier.v.ProjectDesc.ProjectId = BRIDGE_PROJECT_ID;
    di->Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
    di->Identifier.v.ProjectDesc.EngineVersion = BRIDGE_VERSION;
    di->ApplicationDataPath = L".";
    di->FeatureInfo = &g_info;
}

/* The extension names handed out, kept for the bridge's life. */
static char g_names[64][VK_MAX_EXTENSION_NAME_SIZE];
static int  g_count;

static int add_names(const VkExtensionProperties* p, uint32_t n, const char** names, int cap, int have)
{
    for (uint32_t i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < have; j++)
            if (same(names[j], p[i].extensionName)) dup = 1;
        if (dup) continue;
        if (have >= cap || g_count >= 64) return -1;
        char* d = g_names[g_count++];
        unsigned k = 0;
        for (; k < VK_MAX_EXTENSION_NAME_SIZE - 1 && p[i].extensionName[k]; k++) d[k] = p[i].extensionName[k];
        d[k] = 0;
        names[have++] = d;
    }
    return have;
}

static const NVSDK_NGX_Feature k_features[2] = {NVSDK_NGX_Feature_SuperSampling, NVSDK_NGX_Feature_FrameGeneration};

EXPORT int des_dlss_vk_instance_extensions(unsigned features, const char** names, int cap)
{
    int have = 0;
    for (int b = 0; b < 2; b++) {
        if (!(features & (1u << b))) continue;
        NVSDK_NGX_FeatureDiscoveryInfo di;
        discovery(&di, k_features[b]);
        uint32_t n = 0;
        VkExtensionProperties* p = 0;
        const NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&di, &n, &p);
        if (NVSDK_NGX_FAILED(r)) { why("NGX has no instance extension list", (unsigned)r); return -1; }
        have = add_names(p, n, names, cap, have);
        if (have < 0) { why_only("too many extensions"); return -1; }
    }
    return have;
}

EXPORT int des_dlss_vk_device_extensions(void* instance, void* pd, unsigned features, const char** names, int cap)
{
    int have = 0;
    for (int b = 0; b < 2; b++) {
        if (!(features & (1u << b))) continue;
        NVSDK_NGX_FeatureDiscoveryInfo di;
        discovery(&di, k_features[b]);
        uint32_t n = 0;
        VkExtensionProperties* p = 0;
        const NVSDK_NGX_Result r =
            NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements((VkInstance)instance, (VkPhysicalDevice)pd, &di, &n, &p);
        if (NVSDK_NGX_FAILED(r)) { why("NGX has no device extension list", (unsigned)r); return -1; }
        have = add_names(p, n, names, cap, have);
        if (have < 0) { why_only("too many extensions"); return -1; }
    }
    return have;
}

/* A feature's state from NGX's capability list into g_code[slot]; 1: it can run. */
static int feature_ok(int slot, int avail, int need, int init)
{
    if (need) {
        g_code[slot] = DES_DLSS_VK_WHY_DRIVER;
        return 0;
    }
    if (!avail) {
        /* as on D3D12: only NGX's own "not supported" says the card, anything else is a start that failed */
        g_code[slot] = init == (int)NVSDK_NGX_Result_FAIL_FeatureNotSupported ? DES_DLSS_VK_WHY_GPU : DES_DLSS_VK_WHY_START;
        return 0;
    }
    g_code[slot] = DES_DLSS_VK_WHY_NONE;
    return 1;
}

EXPORT unsigned des_dlss_vk_init(void* instance, void* pd, void* device, void* gipa, void* gdpa, const wchar_t* ngx_dir,
                                 const wchar_t* data_dir)
{
    if (g_up) return g_avail;
    g_paths[0] = ngx_dir;   /* where NVIDIA's model files are looked for */
    zero(&g_info, sizeof g_info);
    g_info.PathListInfo.Path = g_paths;
    g_info.PathListInfo.Length = 1;
    g_code[0] = g_code[1] = DES_DLSS_VK_WHY_START;
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_Init_with_ProjectID(
        BRIDGE_PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, BRIDGE_VERSION, data_dir ? data_dir : ngx_dir,
        (VkInstance)instance, (VkPhysicalDevice)pd, (VkDevice)device, (PFN_vkGetInstanceProcAddr)gipa,
        (PFN_vkGetDeviceProcAddr)gdpa, &g_info, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(r)) { why("NGX did not start", (unsigned)r); return 0; }
    NVSDK_NGX_Parameter* caps = 0;
    r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&caps);
    if (NVSDK_NGX_FAILED(r) || !caps) {
        why("NGX has no capability list", (unsigned)r);
        NVSDK_NGX_VULKAN_Shutdown1((VkDevice)device);
        return 0;
    }
    int sr = 0, sr_need = 0, sr_init = 0, fg = 0, fg_need = 0, fg_init = 0;
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_Available, &sr);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &sr_need);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &sr_init);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_Available, &fg);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &fg_need);
    NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &fg_init);
    /* (NVIDIA's guide: not set, or under 1, is 1; 3 is 4x) */
    unsigned fg_count = 0;
    if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetUI(caps, NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &fg_count)))
        fg_count = 0;
    g_fg_count = fg_count > 1 ? fg_count : 1;
    NVSDK_NGX_VULKAN_DestroyParameters(caps);
    g_avail = (feature_ok(0, sr, sr_need, sr_init) ? DES_DLSS_VK_SR : 0u) |
              (feature_ok(1, fg, fg_need, fg_init) ? DES_DLSS_VK_FG : 0u);
    if (!(g_avail & DES_DLSS_VK_SR))
        why(sr_need ? "the graphics driver is too old for DLSS" : "DLSS is not available", (unsigned)sr_init);
    else if (!(g_avail & DES_DLSS_VK_FG))
        why(fg_need ? "the graphics driver is too old for DLSS frame generation"
                    : "DLSS frame generation is not available", (unsigned)fg_init);
    if (!g_avail) {
        NVSDK_NGX_VULKAN_Shutdown1((VkDevice)device);
        return 0;
    }
    g_up = 1;
    g_dev = (VkDevice)device;
    return g_avail;
}

/* The quality value for a render size of pct percent of the output's: the nearest of the ones DLSS names. */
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

EXPORT int des_dlss_vk_create(void* cmd, unsigned w, unsigned h, unsigned out_w, unsigned out_h, unsigned pct,
                              unsigned flags)
{
    if (!(g_avail & DES_DLSS_VK_SR)) { why_only("DLSS is not started"); return 0; }
    if (g_sr) { why_only("a DLSS feature is already there"); return 0; }
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_AllocateParameters(&g_sr_params);
    if (NVSDK_NGX_FAILED(r) || !g_sr_params) {
        why("NGX has no parameter list", (unsigned)r);
        g_sr_params = 0;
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
    /* the motion vectors are at the render size (DLSS dilates them itself) */
    int f = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (flags & DES_DLSS_VK_HDR) f |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    if (flags & DES_DLSS_VK_AUTO_EXPOSURE) f |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    if (flags & DES_DLSS_VK_DEPTH_INVERTED) f |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (flags & DES_DLSS_VK_MV_JITTERED) f |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    cp.InFeatureCreateFlags = f;
    /* the model, the same on every quality mode (a hint NGX reads at create), as on D3D12 */
    g_preset = (flags & DES_DLSS_VK_PRESET_MASK) >> DES_DLSS_VK_PRESET_SHIFT;
    if (g_preset) {
        NVSDK_NGX_Parameter_SetUI(g_sr_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_sr_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_sr_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_sr_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_sr_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, g_preset);
        NVSDK_NGX_Parameter_SetUI(g_sr_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, g_preset);
    }
    r = NGX_VULKAN_CREATE_DLSS_EXT1(g_dev, (VkCommandBuffer)cmd, 1, 1, &g_sr, g_sr_params, &cp);
    if (NVSDK_NGX_FAILED(r) || !g_sr) {
        why("the DLSS feature could not be made", (unsigned)r);
        g_sr = 0;
        NVSDK_NGX_VULKAN_DestroyParameters(g_sr_params);
        g_sr_params = 0;
        return 0;
    }
    return 1;
}

static NVSDK_NGX_Resource_VK res(const DesVkImage* i, bool rw)
{
    VkImageSubresourceRange sr;
    zero(&sr, sizeof sr);
    sr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    sr.levelCount = 1;
    sr.layerCount = 1;
    return NVSDK_NGX_Create_ImageView_Resource_VK((VkImageView)(uintptr_t)i->view, (VkImage)(uintptr_t)i->image, sr,
                                                  (VkFormat)i->format, i->w, i->h, rw);
}

EXPORT int des_dlss_vk_eval(const DesDlssVkEval* e)
{
    if (!g_sr || !g_sr_params) { why_only("no DLSS feature"); return 0; }
    if (e->size < sizeof(DesDlssVkEval)) { why_only("DesDlssVkEval is the wrong size"); return 0; }
    NVSDK_NGX_Resource_VK color = res(&e->color, false), depth = res(&e->depth, false), mv = res(&e->motion, false),
                          out = res(&e->out, true);
    NVSDK_NGX_VK_DLSS_Eval_Params ep;
    zero(&ep, sizeof ep);
    ep.Feature.pInColor = &color;
    ep.Feature.pInOutput = &out;
    ep.pInDepth = &depth;
    ep.pInMotionVectors = &mv;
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
    const NVSDK_NGX_Result r = NGX_VULKAN_EVALUATE_DLSS_EXT((VkCommandBuffer)e->cmd, g_sr, g_sr_params, &ep);
    if (NVSDK_NGX_FAILED(r)) { why("DLSS did not run", (unsigned)r); return 0; }
    return 1;
}

EXPORT void des_dlss_vk_release(void)
{
    if (g_sr) NVSDK_NGX_VULKAN_ReleaseFeature(g_sr);
    g_sr = 0;
    if (g_sr_params) NVSDK_NGX_VULKAN_DestroyParameters(g_sr_params);
    g_sr_params = 0;
}

/* ---- frame generation: NVIDIA's NGX_VK_CREATE_DLSSG / NGX_VK_EVALUATE_DLSSG (nvsdk_ngx_helpers_dlssg_vk.h),
 *      written out in C ---- */

EXPORT int des_dlssg_vk_create(void* cmd, unsigned w, unsigned h, unsigned backbuffer_format)
{
    if (!(g_avail & DES_DLSS_VK_FG)) { why_only("DLSS frame generation is not started"); return 0; }
    if (g_fg) { why_only("a frame generation feature is already there"); return 0; }
    NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_AllocateParameters(&g_fg_params);
    if (NVSDK_NGX_FAILED(r) || !g_fg_params) {
        why("NGX has no parameter list", (unsigned)r);
        g_fg_params = 0;
        return 0;
    }
    NVSDK_NGX_Parameter* p = g_fg_params;
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_Parameter_CreationNodeMask, 1);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_Parameter_VisibilityNodeMask, 1);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_Parameter_Width, w);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_Parameter_Height, h);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, backbuffer_format);
    r = NVSDK_NGX_VULKAN_CreateFeature((VkCommandBuffer)cmd, NVSDK_NGX_Feature_FrameGeneration, p, &g_fg);
    if (NVSDK_NGX_FAILED(r) || !g_fg) {
        why("the frame generation feature could not be made", (unsigned)r);
        g_fg = 0;
        NVSDK_NGX_VULKAN_DestroyParameters(g_fg_params);
        g_fg_params = 0;
        return 0;
    }
    return 1;
}

/* NGX keeps the matrices' addresses until the work is recorded: static, one frame at a time. */
static float g_view_to_clip[16], g_clip_to_view[16], g_clip_to_lens[16], g_clip_to_prev[16], g_prev_to_clip[16];

static void set_xy(NVSDK_NGX_Parameter* p, const char* x, const char* y, const char* w, const char* h, unsigned bx,
                   unsigned by, unsigned sw, unsigned sh)
{
    NVSDK_NGX_Parameter_SetUI(p, x, bx);
    NVSDK_NGX_Parameter_SetUI(p, y, by);
    NVSDK_NGX_Parameter_SetUI(p, w, sw);
    NVSDK_NGX_Parameter_SetUI(p, h, sh);
}

EXPORT int des_dlssg_vk_most(void)
{
    return (g_avail & DES_DLSS_VK_FG) ? (int)g_fg_count + 1 : 0;
}

EXPORT int des_dlssg_vk_eval(const DesDlssgVkEval* e)
{
    if (!g_fg || !g_fg_params) { why_only("no frame generation feature"); return 0; }
    /* (a caller from before multi_count has the struct up to it: one made frame) */
    if (e->size < offsetof(DesDlssgVkEval, multi_count)) { why_only("DesDlssgVkEval is the wrong size"); return 0; }
    const int multi = e->size >= sizeof(DesDlssgVkEval);
    const unsigned count = multi && e->multi_count ? e->multi_count : 1u;
    const unsigned index = multi && e->multi_index ? e->multi_index : 1u;
    if (count > g_fg_count || index > count) { why_only("more made frames asked for than the card makes"); return 0; }
    NVSDK_NGX_Resource_VK bb = res(&e->backbuffer, false), depth = res(&e->depth, false), mv = res(&e->motion, false),
                          out = res(&e->out, true), hl = res(&e->hudless, false);
    const int has_hl = e->hudless.image != 0;
    const int rect = e->rect_w && e->rect_h;   /* (the picture's rectangle, else the whole back buffer) */
    const unsigned rx = rect ? e->rect_x : 0, ry = rect ? e->rect_y : 0;
    const unsigned rw = rect ? e->rect_w : e->backbuffer.w, rh = rect ? e->rect_h : e->backbuffer.h;
    NVSDK_NGX_Parameter* p = g_fg_params;
    /* the resources (the helper's required and optional ones; ours are the first four) */
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_Backbuffer, &bb);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_MVecs, &mv);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_Depth, &depth);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_HUDLess, has_hl ? &hl : 0);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_UI, 0);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_UIAlpha, 0);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, 0);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, &out);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputReal, 0);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, 0);

    /* the optional parameters: which made frame of how many, our camera, NVIDIA's defaults for the rest */
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, count);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, index);
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    copy(g_view_to_clip, e->view_to_clip, sizeof g_view_to_clip);
    copy(g_clip_to_view, e->clip_to_view, sizeof g_clip_to_view);
    copy(g_clip_to_lens, ident, sizeof g_clip_to_lens);
    copy(g_clip_to_prev, e->clip_to_prev_clip, sizeof g_clip_to_prev);
    copy(g_prev_to_clip, e->prev_clip_to_clip, sizeof g_prev_to_clip);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, g_view_to_clip);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, g_clip_to_view);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, g_clip_to_lens);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, g_clip_to_prev);
    NVSDK_NGX_Parameter_SetVoidPointer(p, NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, g_prev_to_clip);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, e->jit_x);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, e->jit_y);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleX, e->mv_x);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_MvecScaleY, e->mv_y);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, 0.0f);
    /* the camera's frame: at the origin, looking down +z (the matrices carry the real camera) */
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosX, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosY, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraPosZ, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpX, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpY, 1.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraUpZ, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightX, 1.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightY, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraRightZ, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdX, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdY, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, 1.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraNear, e->near_z);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraFar, e->far_z);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraFOV, e->fov_y);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, e->aspect);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, e->hdr ? 1u : 0u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_DepthInverted, e->depth_inverted ? 1u : 0u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_Reset, e->reset ? 1u : 0u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, 0u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, 0u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_OrthoProjection, 0u);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 0.0f);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_MvecDilated, 0u);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, 0u);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, 0, 0,
           e->motion.w, e->motion.h);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, 0, 0,
           e->depth.w, e->depth.h);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectWidth, NVSDK_NGX_DLSSG_Parameter_HUDLessSubrectHeight,
           has_hl ? rx : 0, has_hl ? ry : 0, has_hl ? rw : 0, has_hl ? rh : 0);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UISubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_UISubrectWidth, NVSDK_NGX_DLSSG_Parameter_UISubrectHeight, 0, 0, 0, 0);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectWidth, NVSDK_NGX_DLSSG_Parameter_UIAlphaSubrectHeight, 0, 0, 0, 0);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseX,
           NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectWidth,
           NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionFieldSubrectHeight, 0, 0, 0, 0);
    NVSDK_NGX_Parameter_SetUI(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_IsLowPrecision, 0u);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Bias, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField_LowPrecision_Scale, 0.0f);
    NVSDK_NGX_Parameter_SetF(p, NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation, 40.0f);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectWidth, NVSDK_NGX_DLSSG_Parameter_InputBackbufferSubrectHeight,
           rx, ry, rw, rh);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseX,
           NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectBaseY, NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectWidth,
           NVSDK_NGX_DLSSG_Parameter_OutputInterpolatedSubrectHeight, rx, ry, rw, rh);
    set_xy(p, NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseX, NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectBaseY,
           NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectWidth, NVSDK_NGX_DLSSG_Parameter_OutputRealSubrectHeight, 0, 0, 0, 0);

    const NVSDK_NGX_Result r = NVSDK_NGX_VULKAN_EvaluateFeature_C((VkCommandBuffer)e->cmd, g_fg, p, 0);
    if (NVSDK_NGX_FAILED(r)) { why("frame generation did not run", (unsigned)r); return 0; }
    return 1;
}

EXPORT void des_dlssg_vk_release(void)
{
    if (g_fg) NVSDK_NGX_VULKAN_ReleaseFeature(g_fg);
    g_fg = 0;
    if (g_fg_params) NVSDK_NGX_VULKAN_DestroyParameters(g_fg_params);
    g_fg_params = 0;
}

EXPORT void des_dlss_vk_shutdown(void* device)
{
    des_dlss_vk_release();
    des_dlssg_vk_release();
    if (g_up) NVSDK_NGX_VULKAN_Shutdown1((VkDevice)device);
    g_up = 0;
    g_avail = 0;
}

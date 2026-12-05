/*
 * ps3recomp rsxcore - FSR frame generation (RSX_FG=1): AMD's FidelityFX frame
 * generation, through AMD's frame-generation swap chain.
 *
 * One made frame between two rendered ones (2x), D3D12 on Windows only. The
 * window's swap chain is replaced at the start by AMD's (a proxy
 * IDXGISwapChain4, which AMD's runtime paces and presents from its own
 * threads: gpu_d3d12_swap_replace), and each Present of ours then tells it, by
 * ffxConfigure on the frame generation context, whether to make a frame from
 * the last two and what the frame looked like without the HUD. Everything of
 * AMD's is loaded as rsxc_ffx.inc loads it (RSX_FFX_DIR, or the folder "ffx"
 * beside the executable), with amd_fidelityfx_framegeneration_dx12.dll from
 * the same folder (loaded before the loader, which has to find it already
 * there); RSX_FG_VERSION=<name prefix> takes another frame generation version
 * than the highest "3.1." (the swap chain's is the highest "3.1." too). Nothing
 * of AMD's is linked or in the repository: the headers in ffx/ only describe
 * the calls.
 *
 * The inputs are FSR's (RSX_AA=4, rsxc_ffx.inc): the depth, the motion
 * vectors (previous UV minus current UV), the jitter, the camera, and the
 * frame time, which ffx_run has at its op in rf_vp_pass, on the batches where
 * it ran. fg_prepare then records AMD's prepare dispatch (depth and motion in
 * the form frame generation wants) on the frame's list.
 *
 * The HUD: frame generation takes the HUD out of the picture it makes frames
 * from only when it is told what the picture looks like without it (AMD's
 * HUD-less colour; the other ways, a UI texture or a UI composition callback,
 * need the HUD drawn apart from the scene, which this title does not: it draws
 * the HUD over the scene in place). So RSX_FG turns the UI split on, as
 * RSX_UPSCALE does (rsxc_ui.inc: window mode, or RSX_UI_RES's fixed size), and
 * fg_split draws the HUD-less picture right after the split, from T' (the
 * scene at the display buffers' size, with the upscaler's picture in it when
 * RSX_UPSCALE ran: up_land comes first), before any HUD draw lands in T': one
 * pass, T' scaled into a window-sized target exactly as the frame is scaled
 * into the window (blit_draw). What the port draws after the title (its fps
 * counter) is HUD too, so it stays still on the generated frames.
 *
 * AMD's context is told what to do with each Present (ffxConfigure: enabled
 * or not, the HUD-less target, the picture's rectangle in the window, the
 * frame number), once per frame number. fg_prepare takes the next number and
 * configures it before the prepare dispatch (AMD: configure, then prepare);
 * fg_present_begin does the same for a Present that has no prepare waiting.
 * The Present is made under the lock that the context's other calls take
 * (AMD's Present runs the generation through our callback, fg_cb, and the
 * context is not thread-safe).
 * Every Present, a repaint's too, moves the frame number by one: a made frame
 * only follows a game frame that was prepared (the repaint of the overlay
 * and a frame whose scene did not run FSR are shown as they are).
 *
 * Where it does not generate: other AA than RSX_AA=4 (one line, once), HDR
 * output (the swap chain is FP16; one line, once: SDR only for now), the
 * context failing (one line, and not tried again until a size changes), the
 * frame generation DLL not there (the start goes on without it). A frame whose
 * batch had no split on an RGBA8 T (or an FP16 T) has no HUD-less picture: it
 * is generated from the whole picture, HUD included (counted).
 *
 * The context is made for the window's size (the swap chain's: the picture
 * sits in it with bars when the shapes differ, and generationRect says where)
 * and the render size, and again when they or the infinite-far flag change
 * (the frame generation first told not to generate, and the GPU waited for).
 * A resize of the window is the proxy's own (ResizeBuffers goes through it).
 *
 * RSX_FG=1 (on; live: 0 turns generating off, the swap chain stays AMD's);
 * RSX_FG_VERSION=<name prefix>; RSX_FG_DEBUG=<bits> (1 tear lines, 2 reset
 * indicators, 4 debug view); RSX_FG_LOG=1 (every 600 presents: how many were
 * generated, why the others were not, and DXGI's own count of the frames
 * presented and refreshes in that time; the context's GPU memory once).
 * On rf_vp_pass's thread and the thread that presents.
 */

#if defined(RC_FG_D3D12)

/* AMD's headers, as they are (see rsxc_ffx.inc) */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#pragma clang diagnostic ignored "-Wunknown-pragmas"   /* (its warning push and pop are macros that the pragma does not expand) */
#endif
#include "ffx/framegeneration/include/ffx_framegeneration.h"
#include "ffx/framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#define FG_ST_PRESENTS 600u
/* What the HUD-less target is left in between Presents: AMD reads it in pixel and compute shaders. */
#define FG_HL_STATE ((gpu_state)(GPU_STATE_PIXEL_SHADER_RESOURCE | GPU_STATE_NON_PIXEL_SHADER_RESOURCE))

static struct {
    int         on;                  /* AMD's swap chain stands in the window's place */
    ffxContext  sctx, fctx;          /* the swap chain's, the frame generation's */
    u32         sw, sh;              /* the swap chain's size when it was made */
    /* the creation descriptions (they stay as long as the contexts do) */
    struct ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 sd;
    struct ffxCreateContextDescFrameGenerationSwapChainVersionDX12 svd;
    struct ffxOverrideVersion          sov;
    DXGI_SWAP_CHAIN_DESC1              sdesc;   /* the descriptions sd points at while the swap chain is made */
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC    sfs;
    struct ffxCreateContextDescFrameGeneration        cd;
    struct ffxCreateContextDescFrameGenerationVersion vd;
    struct ffxCreateContextDescFrameGenerationHudless hd;
    struct ffxCreateBackendDX12Desc                   bd;
    struct ffxOverrideVersion                         ov;
    int         fv, sv;              /* 1: a "3.1." version chosen (the ids below), else the default */
    uint64_t    fv_id, sv_id;
    char        fv_name[64], sv_name[64];
    int         ver;                 /* the versions were asked for */
    u32         fw, fh, fmw, fmh, ffl;   /* the context's display size, largest render size and flags */
    int         xfail;               /* a context could not be made for xw x xh, xmw x xmh, xfl: not again */
    u32         xw, xh, xmw, xmh, xfl;
    uint64_t    fid;                 /* the frame number of the last Present, or of the prepare waiting */
    int         prepared;            /* a prepare was recorded for the next Present */
    int         pending;             /* fid was taken by fg_prepare, configured and prepared: the next Present uses it */
    int         pend_gen, pend_hl;   /* it was configured to generate, with the HUD-less target */
    int         hl_want;             /* this batch's split comes, on an RGBA8 T: the HUD-less target is drawn there */
    gpu_texture hl;                  /* the HUD-less target (window size, RGBA8) */
    gpu_state   hl_st;
    gpu_view    hl_rtv;
    u32         hl_w, hl_h;
    int         hl_fail;             /* the target could not be made at hl_fw x hl_fh */
    u32         hl_fw, hl_fh;
    gpu_table_pool pool;             /* the HUD-less pass's table: T' at 0, nothing at 1 */
    int         pool_fail;
    u32         pool_src;            /* the texture the table holds at 0 (T''s id) */
    int         hl_ok;               /* the HUD-less target was drawn for the next Present */
    LARGE_INTEGER t_last;
    int         t_valid;
    SRWLOCK     lock;                /* the frame generation context's calls, and Present */
    int         locked;              /* fg_present_begin holds it, until fg_present_end */
    int         said_aa, said_hdr, said_hl, said_cfg, said_prep;
    u32         presents, made, sk_fsr, sk_hl, sk_hdr, sk_off;   /* sk_hl: made from the whole picture */
    volatile uint64_t made_total;    /* every made frame since the start (rsxc_fg_generated_count) */
    u32         st_present, st_sync;   /* DXGI's counts at the last line */
    int         st_valid;
    u32         lines;
} s_fg;

/* The frames frame generation has made since the start: the game's frame rate
 * counter adds the change in this to its rendered frames for the presented
 * rate (about 2x with RSX_FG=1). 0 without RSX_FG. Any thread; Windows only
 * (the port declares it under _WIN32). */
uint64_t rsxc_fg_generated_count(void) { return s_fg.made_total; }

static void fg_lock(void)   { AcquireSRWLockExclusive(&s_fg.lock); }
static void fg_unlock(void) { ReleaseSRWLockExclusive(&s_fg.lock); }

/* AMD's calls into us: the made frame (the frame generation DLL asks for it
 * from inside Present). */
static ffxReturnCode_t fg_cb(ffxDispatchDescFrameGeneration* p, void* user)
{
    (void)user;
    return s_ffx.dispatch(&s_fg.fctx, &p->header);
}

/* The highest version of the effect created by `type` whose name starts with
 * `want`. 1 when there is one (id and name). */
static int fg_pick(void* dev, uint64_t type, const char* want, uint64_t* id, char* name, size_t cap)
{
    uint64_t n = 0;
    struct ffxQueryDescGetVersions q;
    memset(&q, 0, sizeof q);
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = type;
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
    } else {
        rc = FFX_API_RETURN_ERROR_MEMORY;
    }
    int best = -1;
    if (rc == FFX_API_RETURN_OK)
        for (uint64_t i = 0; i < n; i++)
            if (names[i] && !strncmp(names[i], want, strlen(want)) && (best < 0 || ffx_vercmp(names[i], names[best]) > 0))
                best = (int)i;
    if (best >= 0) {
        *id = ids[best];
        snprintf(name, cap, "%s", names[best]);
    }
    free(ids);
    free(names);
    return best >= 0;
}

/* The two versions, once, and the line that says which. */
static void fg_versions(void* dev)
{
    if (s_fg.ver) return;
    s_fg.ver = 1;
    const char* want = getenv("RSX_FG_VERSION");
    if (!want || !*want) want = "3.1.";
    s_fg.fv = fg_pick(dev, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, want, &s_fg.fv_id, s_fg.fv_name,
                      sizeof s_fg.fv_name);
    s_fg.sv = fg_pick(dev, FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, "3.1.", &s_fg.sv_id,
                      s_fg.sv_name, sizeof s_fg.sv_name);
    printf("[FG] using FidelityFX frame generation %s, swap chain %s\n",
           s_fg.fv ? s_fg.fv_name : "(the default: no version named as asked is listed)",
           s_fg.sv ? s_fg.sv_name : "(the default: no 3.1. version is listed)");
}

/* gpu_d3d12_swap_replace's make: AMD's swap chain, for the window and the
 * description the old one had. */
static int fg_make(void* user, HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                   IDXGIFactory* factory, ID3D12CommandQueue* queue, IDXGISwapChain4** out)
{
    (void)user;
    s_fg.sdesc = *desc;   /* (the caller's are on its stack, and gone after) */
    s_fg.sfs = *fs;
    memset(&s_fg.sd, 0, sizeof s_fg.sd);
    memset(&s_fg.svd, 0, sizeof s_fg.svd);
    memset(&s_fg.sov, 0, sizeof s_fg.sov);
    s_fg.sd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    s_fg.sd.header.pNext = &s_fg.svd.header;
    s_fg.sd.swapchain = out;
    s_fg.sd.hwnd = hwnd;
    s_fg.sd.desc = &s_fg.sdesc;
    s_fg.sd.fullscreenDesc = &s_fg.sfs;
    s_fg.sd.dxgiFactory = factory;
    s_fg.sd.gameQueue = queue;
    s_fg.svd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    s_fg.svd.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    if (s_fg.sv) {
        s_fg.svd.header.pNext = &s_fg.sov.header;
        s_fg.sov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        s_fg.sov.versionId = s_fg.sv_id;
    }
    ffxContext ctx = NULL;
    const ffxReturnCode_t rc = s_ffx.create(&ctx, &s_fg.sd.header, NULL);
    s_fg.sd.swapchain = NULL;   /* (the caller's local, and its factory: not kept) */
    s_fg.sd.desc = NULL;
    s_fg.sd.fullscreenDesc = NULL;
    s_fg.sd.dxgiFactory = NULL;
    if (rc != FFX_API_RETURN_OK || !ctx || !*out) {
        printf("[FG] AMD's swap chain could not be made (code %u)\n", (unsigned)rc);
        if (ctx) s_ffx.destroy(&ctx, NULL);
        return -1;
    }
    s_fg.sctx = ctx;
    s_fg.sw = desc->Width;
    s_fg.sh = desc->Height;
    return 0;
}

/* init_d3d12, once the window's swap chain stands: AMD's in its place when
 * RSX_FG asks for it. Any trouble leaves the swap chain as it is today (a
 * plain one) and RSX_FG off, with a line; -1 only when no swap chain is left. */
static int fg_start(void)
{
    if (ps3_env_int("RSX_FG", 0) < 1) return 0;
    if (!rc_be_ffx) {
        printf("[FG] frame generation needs D3D12 on Windows: off\n");
        return 0;
    }
    s_ffx.fg_want = 1;
    if (!ffx_load()) {
        printf("[FG] no FidelityFX files: frame generation off\n");
        return 0;
    }
    if (!s_ffx.fg_dll || !s_ffx.configure) {
        printf("[FG] no amd_fidelityfx_framegeneration_dx12.dll in %s: frame generation off\n", s_ffx.dir_u8);
        return 0;
    }
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    if (!dev) return 0;
    fg_versions(dev);
    const int r = gpu_d3d12_swap_replace(s_rc_dev, s_rc_swap, fg_make, NULL);
    for (u32 i = 0; i < RC_SWAP_MAX; i++) s_rc_swap_image[i].id = 0;   /* (new images: taken by swap_buffers_get) */
    if (r < 0) {
        printf("[FG] the swap chain could not be made again\n");
        return -1;
    }
    if (r > 0) {   /* a plain swap chain stands again */
        if (s_fg.sctx) s_ffx.destroy(&s_fg.sctx, NULL);
        s_fg.sctx = NULL;
        printf("[FG] AMD's swap chain was not made: frame generation off\n");
        return 0;
    }
    s_fg.on = 1;
    printf("[FG] FSR 3.1 frame generation x2: AMD's swap chain made (%ux%u)\n", s_fg.sw, s_fg.sh);
    if (aa_mode() != 4) {   /* (the mode can change while running: the swap chain stays) */
        printf("[FG] frame generation needs RSX_AA=4 (FSR 3.1); not generating until it is\n");
        s_fg.said_aa = 1;
    }
    return 0;
}

static u32 fg_dbg_flags(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_DEBUG", 0));
    return (u32)v & 7u;
}

/* The frame generation told not to generate, with no HUD-less target and no
 * callback into a target that goes: before the context or the target goes.
 * With the lock held. */
static void fg_disable(void)
{
    void* const swp = gpu_native(s_rc_dev, GPU_NATIVE_SWAPCHAIN, s_rc_swap.id);
    if (!s_fg.fctx || !swp) return;
    struct ffxConfigureDescFrameGeneration cf;
    memset(&cf, 0, sizeof cf);
    cf.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cf.swapChain = swp;
    cf.frameGenerationCallback = fg_cb;
    cf.frameGenerationEnabled = false;
    cf.frameID = s_fg.fid;
    s_ffx.configure(&s_fg.fctx, &cf.header);
}

/* The frame generation context goes (the lock held; the GPU waited for). */
static void fg_ctx_drop(void)
{
    if (!s_fg.fctx) return;
    fg_disable();
    ffx_idle();
    s_ffx.destroy(&s_fg.fctx, NULL);
    s_fg.fctx = NULL;
}

/* RSX_FG, live: 0 turns generating off while the swap chain stays AMD's. */
static int fg_live(void)
{
    static int knob = -1;
    PS3_KNOB(knob, ps3_env_int("RSX_FG", 0));
    return knob;
}

/* ui_mode (rsxc_ui.inc): the UI split is on while frame generation can run, as
 * RSX_UPSCALE has it: window mode, or RSX_UI_RES's fixed size when it gives one.
 * The HUD-less picture is T' at the split, at the display size, before any HUD
 * draw (fg_split). Not when the knob went to 0 while running, or FSR is not
 * the AA (RSX_AA=4: the only mode that generates). */
static int fg_ui_wants(void)
{
    return s_fg.on && fg_live() >= 1 && aa_mode() == 4;
}

/* ffxConfigure for frame number s_fg.fid (the lock held): generate or not,
 * with the HUD-less target when hl. Once per frame number, but for the rare
 * cases that turn generation off for one that was configured on. 1 when
 * generation is on for it (not when the call failed). */
static int fg_configure(int gen, int hl)
{
    void* const swp = gpu_native(s_rc_dev, GPU_NATIVE_SWAPCHAIN, s_rc_swap.id);
    if (!s_fg.fctx || !swp) return 0;
    struct ffxConfigureDescFrameGeneration cf;
    memset(&cf, 0, sizeof cf);
    cf.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cf.swapChain = swp;
    cf.frameGenerationCallback = fg_cb;
    cf.frameGenerationEnabled = gen ? true : false;
    cf.allowAsyncWorkloads = false;
    if (gen && hl) {
        void* const res = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_fg.hl.id);
        cf.HUDLessColor = ffx_res(res, FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, s_fg.hl_w, s_fg.hl_h,
                                  FFX_API_RESOURCE_USAGE_READ_ONLY, FG_HL_STATE);
        cf.HUDLessColor.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
    }
    cf.flags = fg_dbg_flags();
    cf.onlyPresentGenerated = false;
    const gpu_viewport vp = blit_viewport();
    cf.generationRect.left = (int32_t)vp.x;
    cf.generationRect.top = (int32_t)vp.y;
    cf.generationRect.width = (int32_t)vp.width;
    cf.generationRect.height = (int32_t)vp.height;
    cf.frameID = s_fg.fid;
    const ffxReturnCode_t rc = s_ffx.configure(&s_fg.fctx, &cf.header);
    if (rc != FFX_API_RETURN_OK) {
        if (!s_fg.said_cfg++) printf("[FG] configuring frame generation failed (code %u)\n", (unsigned)rc);
        return 0;
    }
    return gen ? 1 : 0;
}

/* The context for the window's size and T's (made again when they or the
 * flags change). 1 when it is there, *fresh when it was made now. With the
 * lock held. */
static int fg_context(void* dev, const SceneCam* sc, u32 tw, u32 th, int* fresh)
{
    const u32 dw = s_d3d.win_w, dh = s_d3d.win_h;
    const u32 mw = tw, mh = th;
    const u32 fl = sc->zfar > 0.0f ? 0u : FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;   /* (not inverted) */
    if (s_fg.fctx) {
        if (s_fg.fw == dw && s_fg.fh == dh && s_fg.fmw == mw && s_fg.fmh == mh && s_fg.ffl == fl) return 1;
        fg_ctx_drop();
    }
    if (s_fg.xfail && s_fg.xw == dw && s_fg.xh == dh && s_fg.xmw == mw && s_fg.xmh == mh && s_fg.xfl == fl) return 0;
    s_fg.xfail = 1;   /* until it is made */
    s_fg.xw = dw; s_fg.xh = dh; s_fg.xmw = mw; s_fg.xmh = mh; s_fg.xfl = fl;
    memset(&s_fg.cd, 0, sizeof s_fg.cd);
    memset(&s_fg.vd, 0, sizeof s_fg.vd);
    memset(&s_fg.hd, 0, sizeof s_fg.hd);
    memset(&s_fg.bd, 0, sizeof s_fg.bd);
    memset(&s_fg.ov, 0, sizeof s_fg.ov);
    s_fg.cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    s_fg.cd.header.pNext = &s_fg.vd.header;
    s_fg.cd.flags = fl;
    s_fg.cd.displaySize.width = dw;
    s_fg.cd.displaySize.height = dh;
    s_fg.cd.maxRenderSize.width = mw;
    s_fg.cd.maxRenderSize.height = mh;
    s_fg.cd.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    s_fg.vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    s_fg.vd.header.pNext = &s_fg.hd.header;
    s_fg.vd.version = FFX_FRAMEGENERATION_VERSION;
    s_fg.hd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    s_fg.hd.header.pNext = &s_fg.bd.header;
    s_fg.hd.hudlessBackBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    s_fg.bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    s_fg.bd.device = (ID3D12Device*)dev;
    if (s_fg.fv) {
        s_fg.bd.header.pNext = &s_fg.ov.header;
        s_fg.ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        s_fg.ov.versionId = s_fg.fv_id;
    }
    ffxContext ctx = NULL;
    const ffxReturnCode_t rc = s_ffx.create(&ctx, &s_fg.cd.header, NULL);
    if (rc != FFX_API_RETURN_OK || !ctx) {
        printf("[FG] the frame generation context could not be made (code %u) for %ux%u, render size up to %ux%u\n",
               (unsigned)rc, dw, dh, mw, mh);
        return 0;
    }
    s_fg.fctx = ctx;
    s_fg.fw = dw; s_fg.fh = dh; s_fg.fmw = mw; s_fg.fmh = mh; s_fg.ffl = fl;
    s_fg.xfail = 0;
    *fresh = 1;
    printf("[FG] frame generation context made: display %ux%u, render size up to %ux%u%s\n", dw, dh, mw, mh,
           fl ? ", infinite far plane" : "");
    static int lg = -1, said_mem;
    PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
    if (lg > 0 && !said_mem) {
        said_mem = 1;
        struct FfxApiEffectMemoryUsage mu;
        struct ffxQueryDescFrameGenerationGetGPUMemoryUsage q;
        memset(&mu, 0, sizeof mu);
        memset(&q, 0, sizeof q);
        q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
        q.gpuMemoryUsageFrameGeneration = &mu;
        if (s_ffx.query(&s_fg.fctx, &q.header) == FFX_API_RETURN_OK)
            printf("[FG] frame generation GPU memory: %.1f MB (%.1f MB of it aliasable)\n",
                   (double)mu.totalUsageInBytes / 1048576.0, (double)mu.aliasableUsageInBytes / 1048576.0);
    }
    return 1;
}

/* A normalized vector of v minus its part along f. */
static void fg_perp(const float* v, const float* f, float* out)
{
    const float d = v[0] * f[0] + v[1] * f[1] + v[2] * f[2];
    float a[3] = {v[0] - d * f[0], v[1] - d * f[1], v[2] - d * f[2]};
    const float l = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (l > 1.0e-9f) { a[0] /= l; a[1] /= l; a[2] /= l; }
    out[0] = a[0]; out[1] = a[1]; out[2] = a[2];
}

/* After ffx_run ran (the arguments are its own): the frame generation context
 * for this size, the frame number's ffxConfigure and AMD's prepare, on the
 * frame's recorder. split: the batch's UI split comes later (fg_split draws
 * the HUD-less picture there), so the frame is configured with the HUD-less
 * target. Leaves T as it was and the batch's descriptor heaps set again;
 * pending and prepared are set for the Present that follows. jo and reset are
 * what FSR got. */
static void fg_prepare(const SceneCam* sc, const float* jo, int reset, int split)
{
    s_fg.prepared = 0;
    s_fg.hl_ok = 0;
    s_fg.hl_want = 0;
    if (s_hdr.active) return;   /* (counted at the present) */
    OffRT* const r = &s_d3d.off_rt[sc->t];
    const u32 w = r->hw, h = r->hh;
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    void* const res_mot = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_taa.tex[0].id);
    void* const res_dep = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_zeta[sc->z].tex.id);
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    if (!dev || !res_mot || !res_dep || !cmdl) return;

    fg_lock();
    int fresh = 0;
    if (!fg_context(dev, sc, w, h, &fresh)) {
        fg_unlock();
        return;
    }
    gpu_cmd* const c = s_rc_cmd;
    /* The HUD-less picture is T' at the split (RGBA8, window picture's size): not for an FP16 T. */
    s_fg.hl_want = split && r->dxgi == GPU_FORMAT_R8G8B8A8_UNORM && GPU_VALID(s_d3d.off_rt[sc->t].tex);

    /* The frame number of the Present that follows, and its ffxConfigure (AMD:
     * configure, then prepare). A second prepare before that Present (another
     * batch) keeps the number, and configures only a context that is new. */
    if (!s_fg.pending) s_fg.fid++;
    if (!s_fg.pending || fresh) {
        int gen = 1;
        if (fg_live() < 1 || s_fg.fw != s_d3d.win_w || s_fg.fh != s_d3d.win_h) {
            gen = 0;
            s_fg.sk_off++;
        }
        const int hl = gen && s_fg.hl_want;
        s_fg.pend_gen = fg_configure(gen, hl);
        s_fg.pend_hl = s_fg.pend_gen && hl;
    }
    s_fg.pending = 1;

    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    float dt = 33.3f;
    if (s_fg.t_valid && fq.QuadPart > 0) dt = (float)((double)(now.QuadPart - s_fg.t_last.QuadPart) * 1000.0 / (double)fq.QuadPart);
    dt = dt < 1.0f ? 1.0f : dt > 100.0f ? 100.0f : dt;
    s_fg.t_last = now;
    s_fg.t_valid = 1;

    struct ffxDispatchDescFrameGenerationPrepareV2 pd;
    memset(&pd, 0, sizeof pd);
    pd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    pd.frameID = s_fg.fid;   /* (the Present that follows takes it) */
    pd.flags = fg_dbg_flags();
    pd.commandList = cmdl;
    pd.renderSize.width = w;
    pd.renderSize.height = h;
    pd.jitterOffset.x = jo[0];
    pd.jitterOffset.y = jo[1];
    pd.motionVectorScale.x = (float)w;
    pd.motionVectorScale.y = (float)h;
    pd.frameTimeDelta = dt;
    pd.reset = (reset || fresh) ? true : false;
    pd.cameraNear = sc->znear;
    pd.cameraFar = sc->zfar > 0.0f ? sc->zfar : 1.0e9f;
    pd.cameraFovAngleVertical = sc->fy > 0.0f ? 2.0f * atanf(1.0f / sc->fy) : 1.0f;
    pd.viewSpaceToMetersFactor = 1.0f;
    pd.depth = ffx_res(res_dep, FFX_API_SURFACE_FORMAT_R32_FLOAT, w, h, FFX_API_RESOURCE_USAGE_DEPTHTARGET,
                       s_zeta[sc->z].st);
    pd.motionVectors = ffx_res(res_mot, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, w, h,
                               FFX_API_RESOURCE_USAGE_READ_ONLY, s_taa.st[0]);
    memcpy(pd.cameraPosition, sc->pos, sizeof pd.cameraPosition);
    memcpy(pd.cameraForward, sc->fwd, sizeof pd.cameraForward);
    fg_perp(sc->m + 0, sc->fwd, pd.cameraRight);
    fg_perp(sc->m + 4, sc->fwd, pd.cameraUp);
    const ffxReturnCode_t rc = s_ffx.dispatch(&s_fg.fctx, &pd.header);
    fg_unlock();
    /* AMD set its own descriptor heap, compute root signature and pipeline. */
    gpu_cmd_set_table_pools(c, s_rc_srv_pool, s_rc_samp_pool);
    if (rc != FFX_API_RETURN_OK) {
        if (!s_fg.said_prep++) printf("[FG] the prepare dispatch failed (code %u): no generated frame for it\n", (unsigned)rc);
        return;
    }
    s_fg.prepared = 1;
}

/* rf_vp_pass: ffx_run's answer, passed on; the prepare is recorded when it ran
 * (split: the batch's UI split follows, fg_split). */
static int fg_ran(int ran, const SceneCam* sc, int split)
{
    if (ran && s_fg.on) fg_prepare(sc, s_ffx.last_jit, s_ffx.last_reset, split);
    return ran;
}

/* The HUD-less target and its table, for the window's size. 1 when they are there. */
static int fg_hl_make(void)
{
    const u32 w = s_d3d.win_w, h = s_d3d.win_h;
    if (!GPU_VALID(s_fg.pool)) {
        if (s_fg.pool_fail) return 0;
        s_fg.pool_fail = 1;
        gpu_table_pool_desc pd;
        memset(&pd, 0, sizeof pd);
        pd.kind = GPU_TABLE_TEX;
        pd.count = 2;   /* the copy, and nothing (the blit's layout binds two) */
        pd.nregions = 1;
        pd.region[0].first = 0; pd.region[0].tables = 1; pd.region[0].size = 2;
        s_fg.pool = gpu_table_pool_create(s_rc_dev, &pd);
        if (!GPU_VALID(s_fg.pool)) return 0;
        s_fg.pool_fail = 0;
        gpu_view_desc none;
        blit_srv_none(&none);
        gpu_table_write_tex(s_rc_dev, s_fg.pool, 1, &none);
    }
    if (!GPU_VALID(s_fg.hl) || s_fg.hl_w != w || s_fg.hl_h != h) {
        if (s_fg.hl_fail && s_fg.hl_fw == w && s_fg.hl_fh == h) return 0;
        rc_grave_tex(&s_fg.hl);
        s_fg.hl_rtv.id = 0;
        s_fg.hl_fail = 1;
        s_fg.hl_fw = w; s_fg.hl_fh = h;
        gpu_texture_desc td;
        memset(&td, 0, sizeof td);
        td.width = w; td.height = h; td.layers = 1; td.mips = 1;
        td.format = GPU_FORMAT_R8G8B8A8_UNORM; td.samples = 1;
        td.use = GPU_USE_RT | GPU_USE_SAMPLED;
        td.state = FG_HL_STATE;
        td.clear_format = GPU_FORMAT_R8G8B8A8_UNORM;
        s_fg.hl = gpu_texture_create(s_rc_dev, &td);
        if (!GPU_VALID(s_fg.hl)) return 0;
        s_fg.hl_rtv = rc_target_view(s_fg.hl, GPU_VIEW_RTV, 0, 0);
        if (!s_fg.hl_rtv.id) {
            rc_grave_tex(&s_fg.hl);
            return 0;
        }
        s_fg.hl_w = w; s_fg.hl_h = h;
        s_fg.hl_st = FG_HL_STATE;
        s_fg.hl_fail = 0;
        printf("[FG] HUD-less target made: %ux%u\n", w, h);
    }
    return 1;
}

/* After the UI split of a batch that was prepared (and up_land, with RSX_UPSCALE:
 * the upscaled picture is in T' by now), before any HUD draw lands: T' (the
 * scene, at the display buffers' size) is scaled into the HUD-less target
 * exactly as the frame is scaled into the window (blit_draw), so the generated
 * frame can tell the HUD from the scene and leave the HUD where it is. What
 * the port draws after the title (its fps counter) is HUD too. One pass, T'
 * read where it is. The caller binds the batch's state again. */
static void fg_split(int slot)
{
    if (!s_fg.on || !s_fg.prepared || !s_fg.hl_want || !s_rc_have_image || s_hdr.active) return;
    s_fg.hl_want = 0;
    OffRT* const r = &s_d3d.off_rt[slot];
    if (!r->ui_in || !GPU_VALID(r->tex) || r->dxgi != GPU_FORMAT_R8G8B8A8_UNORM || r->hw != s_d3d.host_w ||
        r->hh != s_d3d.host_h) {
        if (!s_fg.said_hl++)
            printf("[FG] no HUD-less picture (the split's target is %ux%u, RGBA8 needed, at the display buffers' %ux%u): "
                   "the generated frame is made from the whole picture\n",
                   r->hw, r->hh, s_d3d.host_w, s_d3d.host_h);
        return;
    }
    if (!fg_hl_make()) return;
    if (s_fg.pool_src != r->tex.id) {   /* T' is another texture: the table follows */
        if (s_fg.pool_src) ffx_idle();  /* (frames in flight may be sampling the old one) */
        gpu_view_desc fr;
        memset(&fr, 0, sizeof fr);
        fr.kind = GPU_VIEW_SRV;
        fr.texture = r->tex;
        gpu_table_write_tex(s_rc_dev, s_fg.pool, 0, &fr);
        s_fg.pool_src = r->tex.id;
    }
    gpu_cmd* const c = s_rc_cmd;
    const gpu_state back = r->st;
    off_rt_transition(slot, GPU_STATE_PIXEL_SHADER_RESOURCE);
    if (s_fg.hl_st != GPU_STATE_RENDER_TARGET) gpu_cmd_barrier(c, s_fg.hl, s_fg.hl_st, GPU_STATE_RENDER_TARGET);
    blit_draw(c, s_fg.hl_rtv, s_fg.pool, 0);
    gpu_cmd_barrier(c, s_fg.hl, GPU_STATE_RENDER_TARGET, FG_HL_STATE);
    s_fg.hl_st = FG_HL_STATE;
    off_rt_transition(slot, back);
    s_fg.hl_ok = 1;
}

/* swap_present, before the Present: AMD's context told what this Present is
 * (and the lock taken, until fg_present_end: Present runs the generation
 * through fg_cb). Every Present moves the frame number by one. */
static void fg_present_begin(int game_frame)
{
    if (!s_fg.on) return;
    fg_lock();
    s_fg.locked = 1;
    s_fg.presents++;
    int gen = 0;
    if (s_fg.pending) {   /* fg_prepare took the frame number and configured it */
        s_fg.pending = 0;
        if (!game_frame) {
            /* The rare case: a repaint comes while a prepare waits. The repaint
             * takes that frame number, and generation for it is off. */
            s_fg.sk_off++;
            if (s_fg.pend_gen) fg_configure(0, 0);
        } else if (s_fg.pend_gen) {
            if (s_hdr.active) {
                s_fg.sk_hdr++;
            } else if (!s_fg.prepared || !s_fg.fctx) {   /* (the prepare failed, or the size changed since) */
                s_fg.sk_fsr++;
            } else if (s_fg.fw != s_d3d.win_w || s_fg.fh != s_d3d.win_h) {
                s_fg.sk_off++;
            } else {
                gen = 1;
                if (s_fg.pend_hl && !s_fg.hl_ok) {   /* (no HUD-less target drawn: made from the whole picture) */
                    s_fg.sk_hl++;
                    if (!fg_configure(1, 0)) gen = 0;
                }
            }
            if (!gen) fg_configure(0, 0);   /* (the same frame number, generation off) */
        }
    } else {   /* no prepare for this Present, or a repaint's: its own frame number, generation off */
        s_fg.fid++;
        if (s_hdr.active) {
            s_fg.sk_hdr++;
            if (!s_fg.said_hdr++) printf("[FG] HDR output: frame generation off (SDR only for now)\n");
        } else if (!game_frame || fg_live() < 1) {
            s_fg.sk_off++;
        } else {
            s_fg.sk_fsr++;
            if (aa_mode() != 4 && !s_fg.said_aa++) printf("[FG] frame generation needs RSX_AA=4 (FSR 3.1); not generating\n");
        }
        fg_configure(0, 0);
    }
    if (gen) {
        s_fg.made++;
        s_fg.made_total++;
    }
    s_fg.pend_gen = s_fg.pend_hl = 0;
    s_fg.prepared = 0;
    s_fg.hl_ok = 0;
}

/* swap_present, after the Present: the lock goes; and every 600 Presents the
 * counts (RSX_FG_LOG=1). */
static void fg_present_end(void)
{
    if (!s_fg.locked) return;
    s_fg.locked = 0;
    fg_unlock();
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
    if (s_fg.presents < FG_ST_PRESENTS) return;
    if (lg > 0 && s_fg.lines < 50) {
        s_fg.lines++;
        char dx[96];
        dx[0] = 0;
        gpu_present_stats st;
        memset(&st, 0, sizeof st);
        if (gpu_swap_stats(s_rc_dev, s_rc_swap, &st) == 0) {   /* (the proxy's own presents, and the display's refreshes) */
            if (s_fg.st_valid)
                snprintf(dx, sizeof dx, ", DXGI presents +%u, refreshes +%u", (unsigned)(st.present_count - s_fg.st_present),
                         (unsigned)(st.sync_refresh_count - s_fg.st_sync));
            s_fg.st_present = st.present_count;
            s_fg.st_sync = st.sync_refresh_count;
            s_fg.st_valid = 1;
        }
        printf("[FG] presents %u, generating %u (of them from the whole picture, no HUD-less: %u), skipped: no FSR %u, HDR %u, off %u%s%c", s_fg.presents,
               s_fg.made, s_fg.sk_hl, s_fg.sk_fsr, s_fg.sk_hdr, s_fg.sk_off, dx, 10);
    }
    s_fg.presents = s_fg.made = s_fg.sk_fsr = s_fg.sk_hl = s_fg.sk_hdr = s_fg.sk_off = 0;
}

/* swap_resize, once the buffers have their new size (the proxy took the
 * ResizeBuffers itself): what was prepared was for the old size, and the
 * context and the HUD-less target are made again at the next prepare. */
static void fg_resized(void)
{
    if (!s_fg.on) return;
    s_fg.prepared = 0;
    s_fg.hl_ok = 0;
}

/* Before gpu_destroy: the GPU idle, generating off, the contexts gone, and
 * the swap chain released last (its last reference ends AMD's proxy). The
 * textures and the table pool go with the device. */
static void fg_stop(void)
{
    if (!s_fg.on && !s_fg.fctx && !s_fg.sctx) return;
    if (s_rc_dev) wait_for_gpu();
    fg_lock();   /* (kept until the swap chain is gone: its destructor takes the context's mutex, as Present does) */
    if (s_rc_dev) fg_ctx_drop();
    if (s_fg.sctx) s_ffx.destroy(&s_fg.sctx, NULL);
    if (s_rc_dev) gpu_d3d12_swap_release(s_rc_dev, s_rc_swap);
    fg_unlock();
    memset(&s_fg, 0, sizeof s_fg);
}

#else  /* !RC_FG_D3D12 */

static int fg_ran(int ran, const SceneCam* sc, int split)
{
    (void)sc; (void)split;
    return ran;
}
static void fg_split(int slot) { (void)slot; }
static int fg_ui_wants(void) { return 0; }
static void fg_stop(void) {}
static int fg_start(void)
{
    static int said;
    if (ps3_env_int("RSX_FG", 0) >= 1 && !said++) printf("[FG] frame generation needs D3D12 on Windows: off\n");
    return 0;
}
static void fg_present_begin(int game_frame) { (void)game_frame; }
static void fg_present_end(void) {}
static void fg_resized(void) {}

#endif

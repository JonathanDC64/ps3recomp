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
 * The inputs are the temporal AA's, whichever it is (RSX_AA=3 TAA, 4 FSR, 5 DLSS/DLAA): the depth, the motion
 * vectors (previous UV minus current UV), the jitter, the camera, and the
 * frame time, which the upscaler (ffx_run or dlss_run; TAA's own taa_fg_motion
 * makes the vectors in FSR's form) has at its op in rf_vp_pass, on the batches
 * where it ran. fg_prepare then records AMD's prepare dispatch (depth and motion in
 * the form frame generation wants) on the frame's list. So FSR 3.1 frame generation is a
 * choice of its own, with any of the three; with no temporal AA (Off, FXAA, SMAA) there are no
 * vectors, and it does not generate (FG_WHY_NO_AA).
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
 * HDR output (RSX_HDR, rsxc_hdr.inc): the swap chain is FP16 scRGB (HDR10 with RSX_HDR_PQ=1), and AMD's
 * context and HUD-less target are made in its format; fg_cb tells AMD the back buffer's transfer function
 * (scRGB or PQ) and the luminance its 1.0 stands for, the display's peak. The HUD-less picture goes through the
 * same HDR blit as the frame (blit_draw), so both have one encoding. RSX_FG_HDR=0: off with HDR, as before.
 *
 * Where it does not generate: no temporal AA (RSX_AA under 3: one line, once), HDR
 * output with RSX_FG_HDR=0 (one line, once), the
 * context failing (one line, and not tried again until a size changes), the
 * frame generation DLL not there (the start goes on without it). A frame whose
 * batch had no split on an RGBA8 T (or an FP16 T, with HDR output on) has no HUD-less picture: it
 * is generated from the whole picture, HUD included (counted).
 *
 * The context is made for the window's size (the swap chain's: the picture
 * sits in it with bars when the shapes differ, and generationRect says where)
 * and the render size, and again when they or the infinite-far flag change
 * (the frame generation first told not to generate, and the GPU waited for).
 * A resize of the window is the proxy's own (ResizeBuffers goes through it).
 *
 * RSX_FG=1 (on; live, see "Switching while running" below; the amount: RSX_FG_MULT below);
 * RSX_FG_VERSION=<name prefix>; RSX_FG_DEBUG=<bits> (1 tear lines, 2 reset
 * indicators, 4 debug view); RSX_FG_LOG=1 (every 600 presents: how many were
 * generated, why the others were not, and DXGI's own count of the frames
 * presented and refreshes in that time; the context's GPU memory once).
 * On rf_vp_pass's thread and the thread that presents.
 *
 * RSX_FG=2: NVIDIA's DLSS frame generation (x2 and more: RSX_FG_MULT below, at
 * most what the GPU makes; an RTX 40 makes one made frame), through Streamline,
 * in the same places as the FSR one above. Nothing
 * of NVIDIA's is linked or in the repository: the bridge DLL des_sl_bridge.dll
 * (sl_bridge/, ours; built on the PC that has the SDK) holds all of it, and
 * this code knows only sl_bridge/des_sl_bridge.h. The files (the bridge,
 * sl.interposer.dll, sl.common.dll, sl.dlss_g.dll, sl.reflex.dll, sl.pcl.dll,
 * nvngx_dlssg.dll) are in RSX_SL_DIR, or the folder "streamline" beside the
 * executable. The order (sl_start): the bridge loaded, Streamline started, the
 * device told, the swap chain made through Streamline's DXGI factory proxy
 * (gpu_d3d12_swap_replace, as above), Reflex set. Per frame: a frame token (at
 * the start and after each Present), Reflex's sleep (RSX_FG_SLEEP=0: not),
 * the markers, then at the AA split (RSX_AA=4 or 5: the same inputs the
 * upscaler has) sl_inputs gives the constants, the depth and the motion
 * vectors, and at the UI split fg_split draws the HUD-less picture (the same
 * target as above: T' before any HUD draw) and gives it to Streamline with
 * its rectangle (fg_tail, at the present, gives the rectangle alone when there
 * is no picture), and fg_present_begin sets the mode and
 * count when they change and the Present is made through the proxy. A
 * Present without inputs, with HDR on and a swap chain that is not HDR10
 * (DLSS frame generation takes no scRGB: while it runs, rsxc_hdr.inc makes
 * the swap chain HDR10 instead, and the HUD-less picture is encoded so too;
 * when the display refuses HDR10, or RSX_HDR_PQ=2 or RSX_FG_HDR=0: one line,
 * once), or with RSX_FG off makes no frame. RSX_FG (live, below)
 * picks the engine: 1 FSR 3.1, 2 DLSS. RSX_FG_REFLEX=0 (the menu's Off), 1 (default:
 * low latency) or 2 (with boost), live; while DLSS frame generation runs Reflex is never
 * off (it needs it): 0 acts as 1, and the line says so.
 * RSX_SL_LOG=1: Streamline's own
 * log lines (all of them); RSX_SL_LOGDIR=<folder>: its own sl.log there too.
 * RSX_FG_LOG=1 adds DLSS-G's status, the frames it presented per rendered one,
 * the rendered frames' spacing, the Presents the window was not in front for (DLSS-G makes
 * no frame then) and Reflex's latency to the line every 600 presents.
 *
 * RSX_FG_MULT, live: the amount. 0 Auto (the default) or 2, 3, 4...: shown frames per
 * drawn one (FSR makes 2 at most; DLSS up to what the GPU says, rsxc_fg_dlss_most). A fixed
 * number is made as it is. Auto (rsxc_fg_auto.h) takes the highest multiplier M with the
 * game's frame rate cap x M within the display's refresh (x 1.005), once that has held for 2 s
 * (at once when chosen, at the start, and when the engine's most changes), and none when 2x
 * does not fit; 3x and more only while the game DRAWS 45 fps or more (back to 2x under 42): the rate
 * counted is the lower of the cap and the one measured (scene frames over windows of 1 s);
 * with no cap (DES_FPS=unlocked) 2x from a 120 Hz display, nothing measured; with V-Sync on the drawn rate is held
 * to (refresh - refresh^2 / 3600) / M: Reflex's frame limit with DLSS, our own wait before the
 * Present with FSR; with V-Sync off (DES_VSYNC=0) there is no hold, and frames above the refresh show. The display is the one the window is on (read again twice a second); the cap
 * is the port's DES_FPS and DES_VSYNC from the shared environment, as its frame pacing applies
 * them. Getters for a menu: rsxc_fg_dlss_most, rsxc_fg_auto_pick, rsxc_fg_why (a code) and
 * rsxc_fg_why_text. One line when Auto's pick changes.
 */

#if defined(RC_FG_D3D12)

/*
 * Switching while running (RSX_FG is live: 0 none, 1 FSR 3.1, 2 DLSS; fg_switch, from swap_resize, between frames):
 * the swap chain is made again for the engine asked, as Streamline's guide has it for DLSS-G off and on (an
 * engine's swap chain renders off-screen and costs a copy when nothing is generated, so none keeps a plain one).
 * The order: the new engine's files checked first (a failure leaves everything as it was, one line, not tried
 * again until RSX_FG changes); generation off, the GPU idle, the overlay's views and the swap chain's images
 * dropped, exclusive fullscreen given up (exclusive_step takes it back); the running engine's contexts and
 * HUD-less picture gone (DLSS: DLSS-G off, Reflex off); AMD's swap chain context ends under the lock while its swap
 * chain still stands, as fg_stop has it (the swap chain's destructor takes the context's mutex); then
 * gpu_d3d12_swap_replace releases the old swap chain and makes the new one (a plain one for none), and in that call,
 * between the two, DLSS-G's plugin unloads (fg_old_drop); the engine's run state starts again as at a fresh
 * start; the colour space, the images and the first image taken again. One line: "[FG] switched to <engine>
 * (<ms> ms)". The files of an engine are loaded when it is first asked for and stay loaded (Streamline is never
 * shut down and started again in a run); a run that never asks loads none of them.
 */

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

/* Streamline's bridge (RSX_FG=2): the calls only; nothing of NVIDIA's */
#include "sl_bridge/des_sl_bridge.h"

/* For the signature check of sl.interposer.dll (sl_signature): Windows' own headers; wintrust.dll
 * and crypt32.dll are looked up when the check runs (RSX_FG=2), never linked or loaded otherwise. */
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

#include "rsxc_fg_auto.h"
#include "rsxc_up_rules.h"

static int rc_display_refresh_mhz(void);   /* (rsxc_api.inc: the window's display) */
static int rc_display_mode_mhz(void);

#define FG_ST_PRESENTS 600u
/* What the HUD-less target is left in between Presents: AMD reads it in pixel and compute shaders. */
#define FG_HL_STATE ((gpu_state)(GPU_STATE_PIXEL_SHADER_RESOURCE | GPU_STATE_NON_PIXEL_SHADER_RESOURCE))

enum { FG_NONE, FG_FSR, FG_DLSS };   /* s_fg.kind: whose swap chain stands */

static int sl_start(void);   /* (RSX_FG=2, below) */
static void sl_begin(void);

static struct {
    int         on;                  /* AMD's (or Streamline's) swap chain stands in the window's place */
    int         kind;                /* FG_FSR (RSX_FG=1) or FG_DLSS (2) */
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
    uint32_t    ffmt;                /* and the back buffer's format (fg_ffx_back_format: HDR output's) */
    int         xfail;               /* a context could not be made for xw x xh, xmw x xmh, xfl, xfmt: not again */
    u32         xw, xh, xmw, xmh, xfl;
    uint32_t    xfmt;
    uint64_t    fid;                 /* the frame number of the last Present, or of the prepare waiting */
    int         prepared;            /* a prepare was recorded for the next Present */
    int         skipped;             /* a frame went by with no prepare (no frames made then): the next one starts the history again */
    int         pending;             /* fid was taken by fg_prepare, configured and prepared: the next Present uses it */
    int         pend_gen, pend_hl;   /* it was configured to generate, with the HUD-less target */
    int         hl_want;             /* this batch's split comes, on an RGBA8 T: the HUD-less target is drawn there */
    gpu_texture hl;                  /* the HUD-less target (window size, RGBA8) */
    gpu_state   hl_st;
    gpu_view    hl_rtv;
    u32         hl_w, hl_h;
    int         hl_fail;             /* the target could not be made at hl_fw x hl_fh */
    u32         hl_fw, hl_fh;
    gpu_format  hl_fmt, hl_ffmt;     /* its format (the swap chain's: RGBA8, FP16 scRGB, HDR10), and the failed one's */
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
    u32         sk_mult;             /* skipped: Auto picked none (2x does not fit the display) */
    volatile uint64_t made_total;    /* every made frame since the start (rsxc_fg_generated_count) */
    volatile uint64_t shown_total;   /* DXGI's presents since the start (rsxc_fg_shown_count) */
    u32         sh_last;             /* DXGI's present count at the last sample */
    int         sh_valid;
    u32         st_present, st_sync;   /* DXGI's counts at the last line */
    int         st_valid;
    u32         lines;
} s_fg;

/* RSX_FG as set at the start: 0 off, 1 FSR 3.1, 2 DLSS (the swap chain is made for it; any higher value is DLSS). */
static int fg_engine(void)
{
    const int v = ps3_env_int("RSX_FG", 0);
    return v < 1 ? 0 : v > 2 ? 2 : v;
}

static int s_fg_asked;   /* RSX_FG asks for an engine (at the start, or now) and it is not stopped: the getters say "engine" when it is not on */

/* Switching the engine while running (fg_switch, below) */
static struct {
    int        failed;     /* the RSX_FG value the last try could not make: not tried again until RSX_FG changes (-1: none) */
    int        retry;      /* ... it was the files that were missing (nothing was touched): tried again after any setenv, as a
                              download that ends or a folder RSX_SL_DIR names comes with one */
    unsigned   failed_gen; /* ps3_env_gen then */
    int        pre;        /* the start's try ended in the files check (nothing was touched) */
    int        sl_dead;    /* Streamline started in this run and was shut down by a failure: it cannot start again */
    int        sl_feat;    /* the DLSS-G plugin is loaded (Streamline's start loads it; des_sl_feature) */
    int        old_kind;   /* the engine going (FG_*): DLSS-G's plugin unloads once its swap chain is released */
    int        made;       /* a make function ran in this replace: the old swap chain is gone */
    int        bg_said;    /* RSX_DLSS_BG: the thread's Streamline start failed and said why: the switch adds no line */
} s_fgsw = { -1 };

/* The frames frame generation has made since the start: the game's frame rate
 * counter adds the change in this to its rendered frames for the presented
 * rate (about 2x with RSX_FG=1). 0 without RSX_FG. Any thread; Windows only
 * (the port declares it under _WIN32). */
/* (RC_FG_NAME: rsxc_fg_*_d3d12; rsx_out.c asks the renderer that runs) */
uint64_t RC_FG_NAME(rsxc_fg_generated_count)(void);
uint64_t RC_FG_NAME(rsxc_fg_shown_count)(void);
int RC_FG_NAME(rsxc_fg_dlss_most)(void);
int RC_FG_NAME(rsxc_fg_auto_pick)(void);
int RC_FG_NAME(rsxc_fg_why)(void);
int RC_FG_NAME(rsxc_fg_maker)(void);
int RC_FG_NAME(rsxc_fg_counter_line)(char* out, int n, int base_fps);
uint64_t RC_FG_NAME(rsxc_fg_generated_count)(void) { return s_fg.made_total; }

/* The frames really presented to the display since the start: DXGI's own
 * present count (the proxy's, so the frames frame generation made are in it;
 * frames we only asked for are not), added up after each Present. The game's
 * frame rate counter takes the change over a second against the frames the game
 * drew: more than the drawn ones means frames are being generated now (it is
 * not when HDR, a window not in front or a missing input turned it off). 0
 * without RSX_FG. Any thread; Windows only (the port declares it under _WIN32). */
uint64_t RC_FG_NAME(rsxc_fg_shown_count)(void) { return s_fg.shown_total; }

/* After a Present: DXGI's presents since the last one, added to shown_total. */
static void fg_shown_sample(void)
{
    gpu_present_stats ps;
    memset(&ps, 0, sizeof ps);
    if (gpu_swap_stats(s_rc_dev, s_rc_swap, &ps) != 0) return;
    if (s_fg.sh_valid) s_fg.shown_total += (u32)(ps.present_count - s_fg.sh_last);
    s_fg.sh_last = ps.present_count;
    s_fg.sh_valid = 1;
}

static void fg_lock(void)   { AcquireSRWLockExclusive(&s_fg.lock); }
static void fg_unlock(void) { ReleaseSRWLockExclusive(&s_fg.lock); }

/* RSX_FG_HDR=0: frame generation off while HDR output is on, both engines (as before HDR10 and scRGB were told).
 * Default 1. */
static int fg_hdr_knob(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_HDR", 1));
    return v;
}

/* HDR output keeps the running engine from making frames: RSX_FG_HDR=0; DLSS while the swap chain is scRGB (DLSS
 * frame generation takes HDR10 only: rsxc_hdr.inc, HDR10 instead of scRGB, which failed or RSX_HDR_PQ=2 keeps off).
 * FSR 3.1 takes scRGB and HDR10 (fg_cb tells it which). */
static int fg_hdr_blocks(void)
{
    if (!s_hdr.active) return 0;
    if (!fg_hdr_knob()) return 1;
    return s_fg.kind == FG_DLSS && !s_hdr.pq;
}

/* The split target r can give the HUD-less picture: RGBA8, or FP16 while HDR output is on (rsxc_hdr.inc promotes the
 * scene target to FP16 with the title's highlights named). The picture is drawn through the frame's HDR blit
 * (fg_split), so it is encoded like the frame. */
static int fg_hl_src_ok(const OffRT* r)
{
    return fg_hl_source_ok(r->dxgi == GPU_FORMAT_R8G8B8A8_UNORM, r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT, s_hdr.active);
}

/* rsxc_hdr.inc's hdr_pq_want: HDR output wants HDR10, as DLSS frame generation runs (unless RSX_FG_HDR=0). */
static int fg_hdr_pq_wanted(void)
{
    return s_fg.on && s_fg.kind == FG_DLSS && fg_hdr_knob();
}

/* AMD's calls into us: the made frame (the frame generation DLL asks for it
 * from inside Present). With HDR output on, the back buffer's encoding is
 * told here, not left to AMD's swap chain: it takes the transfer function from
 * the colour space set (SetColorSpace1) but the luminance only from HDR10
 * metadata, read in other units than DXGI's, and with none its scRGB decode
 * divides by 0. scRGB: 1.0 = 80 nits to AMD, and the blit puts the display's
 * peak at peak / unit (rsxc_hdr.inc); PQ: the peak in nits. */
static ffxReturnCode_t fg_cb(ffxDispatchDescFrameGeneration* p, void* user)
{
    (void)user;
    if (s_hdr.active) {
        p->backbufferTransferFunction = s_hdr.pq ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                                                 : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
        p->minMaxLuminance[0] = 0.0f;
        p->minMaxLuminance[1] = s_hdr.pq ? hdr_peak_nits() : hdr_peak_nits() * 80.0f / hdr_unit_nits();
    }
    return s_ffx.dispatch(&s_fg.fctx, &p->header);
}

/* The FidelityFX surface format of the swap chain's buffers (and so of the HUD-less copy). */
static uint32_t fg_ffx_back_format(void)
{
    return !s_hdr.active ? FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM
         : s_hdr.pq      ? FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM
                         : FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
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

static void fg_old_drop(void);   /* (below: the engine going, once its swap chain is released) */

/* gpu_d3d12_swap_replace's make: AMD's swap chain, for the window and the
 * description the old one had. */
static int fg_make(void* user, HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                   IDXGIFactory* factory, ID3D12CommandQueue* queue, IDXGISwapChain4** out)
{
    (void)user;
    fg_old_drop();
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

/* FSR 3.1's frame generation can run: AMD's files (the frame generation DLL too: it is loaded here when the
 * loader came without it, a start with RSX_FG off and RSX_AA=4) and the versions. 1, or the reason said, 0. */
static int fg_ffx_ready(void)
{
    s_ffx.fg_want = 1;
    if (!ffx_load()) {
        printf("[FG] no FidelityFX files: frame generation off\n");
        return 0;
    }
    ffx_fg_load();
    if (!s_ffx.fg_dll || !s_ffx.configure) {
        printf("[FG] no amd_fidelityfx_framegeneration_dx12.dll in %s: frame generation off\n", s_ffx.dir_u8);
        return 0;
    }
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    if (!dev) return 0;
    fg_versions(dev);
    return 1;
}

/* The swap chain was made by fg_make: FSR's engine is on. */
static void fg_fsr_on(void)
{
    s_fg.on = 1;
    s_fg.kind = FG_FSR;
    printf("[FG] FSR 3.1 frame generation x2: AMD's swap chain made (%ux%u)\n", s_fg.sw, s_fg.sh);
    if (aa_mode() < 3) {   /* (the mode can change while running: the swap chain stays) */
        printf("[FG] FSR frame generation needs a temporal AA (RSX_AA=3 TAA, 4 FSR or 5 DLSS) for its motion vectors; not generating until it is\n");
        s_fg.said_aa = 1;
    }
}

/* init_d3d12, once the window's swap chain stands: AMD's in its place when
 * RSX_FG asks for it. Any trouble leaves the swap chain as it is today (a
 * plain one) and RSX_FG off, with a line; -1 only when no swap chain is left. */
static int fg_start_run(void)
{
    if (fg_engine() < 1) return 0;
    s_fg_asked = 1;
    if (!rc_be_ffx) {
        printf("[FG] frame generation needs D3D12 on Windows: off\n");
        return 0;
    }
    if (fg_engine() == 2) {   /* (DLSS frame generation: its own files and swap chain) */
        if (dlss_bg_sl_pending()) return 0;   /* (RSX_DLSS_BG: its start is on its thread, the plain swap chain stands: fg_switch makes Streamline's once it ends) */
        return sl_start();
    }
    if (!fg_ffx_ready()) {
        s_fgsw.pre = 1;
        return 0;
    }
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
    fg_fsr_on();
    return 0;
}

/* The start's: what RSX_FG asked and was not made is not tried again by fg_switch until RSX_FG changes. */
static int fg_start(void)
{
    const int r = fg_start_run();
    s_fgsw.failed = fg_engine() >= 1 && !s_fg.on && !dlss_bg_sl_pending() ? fg_engine() : -1;   /* (pending: fg_switch tries it) */
    s_fgsw.retry = s_fgsw.failed >= 0 && s_fgsw.pre;   /* (missing files: tried again after the next setenv) */
    s_fgsw.failed_gen = ps3_env_gen;
    return r;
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

/* RSX_FG, live: 1 when the engine the start made is wanted still; 0 turns generating off while the swap chain stays
 * (AMD's or Streamline's). Another engine than the one made counts as off: the swap chain is the start's. */
static int fg_wanted(void)
{
    static int knob = -1;
    PS3_KNOB(knob, fg_engine());
    return knob == (s_fg.kind == FG_DLSS ? 2 : 1);
}

static int  fgm_held(void);               /* (the amount, below) */
static int64_t fgm_us(long long q);
static int  fgm_inputs_wanted(void);
static void fgm_update(void);
static void fgm_why(int expected, int no_inputs);
static void fgm_pace(void);

/* The AA is one the engine takes its inputs from: FSR's frame generation any temporal one (RSX_AA=3 TAA, 4 FSR, 5 DLSS),
 * DLSS's the two upscalers (4, 5). The rule is upr_fg_takes (rsxc_up_rules.h). */
static int fg_aa_ok(void)
{
    return upr_fg_takes(s_fg.kind == FG_DLSS ? FG_MAKER_DLSS : FG_MAKER_FSR, aa_mode());
}

/* ui_mode (rsxc_ui.inc): the UI split is on while frame generation can run, as
 * RSX_UPSCALE has it: window mode, or RSX_UI_RES's fixed size when it gives one.
 * The HUD-less picture is T' at the split, at the display size, before any HUD
 * draw (fg_split). Not when the knob went to 0 while running, or the AA is not one the engine takes its
 * inputs from (fg_aa_ok). */
static int fg_ui_wants(void)
{
    if (!s_fg.on) return 0;
    return fg_wanted() && fg_aa_ok();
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
        cf.HUDLessColor = ffx_res(res, fg_ffx_back_format(), s_fg.hl_w, s_fg.hl_h,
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
    const uint32_t fmt = fg_ffx_back_format();   /* (HDR output switched: made again for its format) */
    if (s_fg.fctx) {
        if (s_fg.fw == dw && s_fg.fh == dh && s_fg.fmw == mw && s_fg.fmh == mh && s_fg.ffl == fl && s_fg.ffmt == fmt)
            return 1;
        fg_ctx_drop();
    }
    if (s_fg.xfail && s_fg.xw == dw && s_fg.xh == dh && s_fg.xmw == mw && s_fg.xmh == mh && s_fg.xfl == fl &&
        s_fg.xfmt == fmt)
        return 0;
    s_fg.xfail = 1;   /* until it is made */
    s_fg.xw = dw; s_fg.xh = dh; s_fg.xmw = mw; s_fg.xmh = mh; s_fg.xfl = fl; s_fg.xfmt = fmt;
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
    s_fg.cd.backBufferFormat = fmt;
    s_fg.vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    s_fg.vd.header.pNext = &s_fg.hd.header;
    s_fg.vd.version = FFX_FRAMEGENERATION_VERSION;
    s_fg.hd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    s_fg.hd.header.pNext = &s_fg.bd.header;
    s_fg.hd.hudlessBackBufferFormat = fmt;   /* (the HUD-less copy is encoded as the frame: fg_hl_make) */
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
    s_fg.fw = dw; s_fg.fh = dh; s_fg.fmw = mw; s_fg.fmh = mh; s_fg.ffl = fl; s_fg.ffmt = fmt;
    s_fg.xfail = 0;
    *fresh = 1;
    printf("[FG] frame generation context made: display %ux%u, render size up to %ux%u%s%s\n", dw, dh, mw, mh,
           fl ? ", infinite far plane" : "", !s_hdr.active ? "" : s_hdr.pq ? ", HDR10" : ", scRGB");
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
    if (fg_hdr_blocks()) return;   /* (counted at the present) */
    OffRT* const r = &s_d3d.off_rt[sc->t];
    const u32 w = r->hw, h = r->hh;
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    void* const res_mot = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_taa.tex[0].id);
    void* const res_dep = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_zeta[sc->z].tex.id);
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    if (!dev || !res_mot || !res_dep || !cmdl) return;

    fg_lock();
    if (fg_wanted()) fgm_update();
    if (!fgm_inputs_wanted()) {   /* (no frames made now: no prepare, no HUD-less picture; AMD's history starts again when they are) */
        s_fg.skipped = 1;
        fg_unlock();
        return;
    }
    int fresh = 0;
    if (!fg_context(dev, sc, w, h, &fresh)) {
        fg_unlock();
        return;
    }
    gpu_cmd* const c = s_rc_cmd;
    /* The HUD-less picture is T' at the split (the window picture's size): RGBA8, or FP16 with HDR output on (the scene target is FP16 then). */
    s_fg.hl_want = split && fg_hl_src_ok(r) && GPU_VALID(s_d3d.off_rt[sc->t].tex);

    /* A gap since the last prepared frame (a load, a long stall): this frame starts the history again (reset), and no
     * frame is made between it and the one before. */
    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    const int gap = s_fg.t_valid && fg_gap(fgm_us(s_fg.t_last.QuadPart), fgm_us(now.QuadPart));
    if (gap) {
        static int lg = -1;
        PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
        if (lg > 0) printf("[FG] %.0f ms since the last game frame: reset, no frame made for it\n", (double)(now.QuadPart - s_fg.t_last.QuadPart) * 1000.0 / (double)fq.QuadPart);
    }

    /* The frame number of the Present that follows, and its ffxConfigure (AMD:
     * configure, then prepare). A second prepare before that Present (another
     * batch) keeps the number, and configures only a context that is new. */
    if (!s_fg.pending) s_fg.fid++;
    if (!s_fg.pending || fresh) {
        int gen = 1;
        if (!fg_wanted() || s_fg.fw != s_d3d.win_w || s_fg.fh != s_d3d.win_h || gap) {
            gen = 0;
            s_fg.sk_off++;
        } else if (fgm_held() < 2) {   /* (Auto: 2x does not fit the display; counted at the present) */
            gen = 0;
        }
        const int hl = gen && s_fg.hl_want;
        s_fg.pend_gen = fg_configure(gen, hl);
        s_fg.pend_hl = s_fg.pend_gen && hl;
    }
    s_fg.pending = 1;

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
    pd.reset = (reset || fresh || s_fg.skipped || gap) ? true : false;
    s_fg.skipped = 0;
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

/* ---- DLSS frame generation (RSX_FG=2), through Streamline's bridge ---- */

typedef int         (*SlApiFn)(void);
typedef int         (*SlInitFn)(const wchar_t*, const wchar_t*, int, DesSlLog);
typedef int         (*SlDeviceFn)(void*, const void*, unsigned);
typedef int         (*SlUpgradeFn)(void**);
typedef int         (*SlNativeFn)(void*, void**);
typedef int         (*SlReflexFn)(int, unsigned);
typedef void*       (*SlFrameFn)(unsigned);
typedef void        (*SlSleepFn)(void*);
typedef void        (*SlMarkerFn)(void*, int);
typedef int         (*SlInputsFn)(void*, const DesSlInputs*);
typedef int         (*SlHudlessFn)(void*, void*, void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
typedef int         (*SlOptionsFn)(int, unsigned, unsigned);
typedef int         (*SlStateFn)(DesSlState*);
typedef int         (*SlLatencyFn)(DesSlLatency*);
typedef void        (*SlShutdownFn)(void);
typedef const char* (*SlWhyFn)(void);
typedef int         (*SlFeatureFn)(int);

static struct {
    HMODULE      mod;
    SlApiFn      api;
    SlInitFn     init;
    SlDeviceFn   device;
    SlUpgradeFn  upgrade;
    SlNativeFn   native;
    SlReflexFn   reflex;
    SlFrameFn    frame;
    SlSleepFn    sleep;
    SlMarkerFn   marker;
    SlInputsFn   inputs_fn;
    SlHudlessFn  hudless;
    SlOptionsFn  options;
    SlStateFn    state;
    SlLatencyFn  latency;
    SlShutdownFn shutdown;
    SlWhyFn      why;
    SlFeatureFn  feature;            /* (optional: des_sl_feature; NULL in an older bridge) */
    int          verbose;            /* RSX_SL_LOG: Streamline's own lines, all of them */
    void*        token;              /* this frame's */
    unsigned     index;              /* its number (+1 at every Present) */
    unsigned     marks;              /* the markers given for this token (bit = marker) */
    unsigned     given;              /* the token (index) that has its inputs */
    unsigned     hltag;              /* the token (index) whose HUD-less tag (the picture, or its rectangle alone) was given */
    int          inputs;             /* the Present that follows has inputs (sl_inputs) */
    int64_t      in_us;              /* when the last inputs were given (microseconds), 0 when none yet */
    unsigned     noinp;              /* game frames without inputs in a row that DLSS-G was kept on for (fg_noinput_keep) */
    u32          iww, iwh;           /* the window's size when they were given */
    u32          rw, rh;             /* the render size of the last inputs, 0 when none */
    int          pvalid;             /* pm and pmi are the last inputs' camera */
    float        pm[16], pmi[16];    /* the last inputs' clip transform and its inverse (SceneCam's m and mi) */
    int          mode;               /* what des_sl_options was last given (-1: nothing yet) */
    unsigned     frames;
    unsigned     max;                /* the most made frames per rendered one the GPU says (at least 1) */
    unsigned     tick, max_at, state_at;   /* presents counted, and when the state was last read */
    int          sleep_on;           /* Reflex's sleep (RSX_FG_SLEEP) */
    int          rf_mode;            /* Reflex's mode and frame limit (us) as last set */
    unsigned     rf_limit;
    int          said_opt, said_clamp, said_status, said_inp;
    unsigned     status;
    unsigned     presented;          /* DLSS-G's frames presented for the last rendered one, as last read */
    LARGE_INTEGER pt;                /* RSX_FG_LOG: the last Present's end, and the rendered frames' spacing since the line (ms) */
    int          pt_valid;
    u32          ft_n, nofocus;      /* (and the Presents since the line while the window was not the one in front: DLSS-G makes no frame then) */
    double       ft_sum, ft_sq, ft_max;
} s_sl;

/* ---- The amount of frames made (RSX_FG_MULT; the rules are in rsxc_fg_auto.h) ---- */

static struct {
    volatile int held;        /* the multiplier in force: 0 none, else 2 or more (Auto's settled pick, or the fixed one) */
    volatile int why;         /* FG_WHY_*: why no frames are made now (0: they are, or it is off) */
    int          valid;       /* the rule ran once */
    FgRate       rate;        /* with a cap: the rate the game really draws at (the 45 fps rule counts that, not the cap) */
    int          knob;        /* RSX_FG_MULT as last read */
    int          most;        /* the engine's most multiplier when the rule last ran */
    int          cand;        /* Auto's value when it is not the one in force yet, and since when it has held */
    LARGE_INTEGER cand_at, at;
    int          menu;        /* a menu of ours was open when the rule last ran (for the log line) */
    int          front;       /* the window is the one in front (DLSS frame generation makes no frame otherwise) */
    int          refresh_mhz, cap_mhz;
    unsigned     keep_limit;  /* limit_us as kept across small changes of the display's rate */
    unsigned     limit_us;    /* Auto with no cap and V-Sync on: the frame time the frames shown are held to (0: none; the drawn ones take held of them) */
    int          said;        /* what the last line said: held + 1, or 0 for nothing yet */
    int          said_limit;
    LARGE_INTEGER pace_last;  /* FSR's own hold (fgm_pace): the last game frame's Present */
    int          pace_valid;
    HANDLE       pace_timer;
    int          pace_tried;
    volatile unsigned long long scene;   /* the game's scene frames presented: Presents that had an upscaler's picture */
    volatile int scene_seen;  /* the upscaler ran for the frame being made */
} s_fgm;

static int fgm_held(void) { return s_fgm.held; }

/* A menu of our own UI (the F1 menu) is up: the port turns the overlay's repaints on while one is (and through its
 * closing fade, the hang notice and a report's countdown): frame generation waits for it. DLSS-G is off with its
 * resources kept (sl_set's flags), FSR makes none, and the overlay's repaint (rc_overlay_tick) shows the menu at
 * the display's rate as it did before frame generation; at close the next game frame makes frames again. */
static int fgm_menu_up(void)
{
    return s_overlay_on && s_overlay_repaint && repaint_knob();
}

/* A QueryPerformanceCounter value in microseconds. */
static int64_t fgm_us(long long q)
{
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    const long long sec = q / fq.QuadPart;
    return sec * 1000000LL + (q - sec * fq.QuadPart) * 1000000LL / fq.QuadPart;
}

static int fgm_knob(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_MULT", 0));
    return v < 0 ? 0 : v;
}

/* The engine's most multiplier: FSR 3.1 makes one frame, DLSS what Streamline says the GPU makes. */
static int fgm_most(void)
{
    return s_fg.kind == FG_DLSS ? (int)s_sl.max + 1 : 2;
}

/* The rule, from swap_present (under the lock), about every 100 ms, and at once when the knob or the engine's most
 * changes: sets held (Auto: the pick once it has held 2 s) and the hold on the drawn rate. */
static void fgm_update(void)
{
    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    const int knob = fgm_knob(), most = fgm_most();
    const int changed = !s_fgm.valid || knob != s_fgm.knob || most != s_fgm.most;
    if (!changed && now.QuadPart - s_fgm.at.QuadPart < fq.QuadPart / 10) return;
    s_fgm.valid = 1;
    s_fgm.at = now;
    s_fgm.knob = knob;
    s_fgm.most = most;
    s_fgm.front = s_fg.kind != FG_DLSS || GetForegroundWindow() == (HWND)s_d3d.hwnd;
    const int menu = fgm_menu_up();
    if (menu != s_fgm.menu) {   /* (RSX_FG_LOG=1: the F1 menu opening and closing, once each) */
        s_fgm.menu = menu;
        static int lg = -1;
        PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
        if (lg > 0) printf("[FG] the F1 menu %s: frame generation %s\n", menu ? "opened" : "closed", menu ? "paused" : "resumes");
    }
    s_fgm.limit_us = 0;
    if (knob >= 2) {   /* a fixed amount, as asked (the engine's most at the most) */
        s_fgm.held = most < 2 ? 0 : knob < most ? knob : most;
        s_fgm.cand = s_fgm.held;
        s_fgm.cap_mhz = -1;
        memset(&s_fgm.rate, 0, sizeof s_fgm.rate);   /* (Auto's rate does not carry over: back to Auto, it starts fresh) */
        if (knob > most && most >= 2 && !s_sl.said_clamp++)
            printf("[FG] the most this engine makes is x%d: x%d runs as x%d\n", most, knob, most);
    } else {
        /* The window's display: its mode (whole Hz, steady) unless its measured rate is a little over it (a 143.86 Hz
         * mode that reads 143); the measured one alone reads low and wanders under frame generation. */
        const int mode = rc_display_mode_mhz(), meas = rc_display_refresh_mhz();
        const int refresh = mode <= 0 ? meas : meas > mode && meas <= mode + mode / 100 ? meas : mode;
        const char* const vsync = getenv("DES_VSYNC");
        const int cap = fg_cap_mhz(getenv("DES_FPS"), vsync, refresh, mode);
        const long long sec = now.QuadPart / fq.QuadPart;
        const long long us = sec * 1000000LL + (now.QuadPart - sec * fq.QuadPart) * 1000000LL / fq.QuadPart;
        if (cap > 0) fg_rate_step(&s_fgm.rate, us, s_fgm.scene);   /* (the rate the game really draws at, for the 45 fps rule) */
        else memset(&s_fgm.rate, 0, sizeof s_fgm.rate);
        const int cand = fg_auto_multiplier(refresh, cap, most, cap > 0 ? s_fgm.rate.rate_mhz : 0, s_fgm.held);
        s_fgm.refresh_mhz = refresh;
        s_fgm.cap_mhz = cap;
        if (changed || cand == s_fgm.held) {   /* at once: chosen, the start, the engine's answer; or nothing to change */
            s_fgm.held = cand;
            s_fgm.cand = cand;
            s_fgm.cand_at = now;
        } else if (cand != s_fgm.cand) {       /* a new value: it has to hold */
            s_fgm.cand = cand;
            s_fgm.cand_at = now;
        } else if (now.QuadPart - s_fgm.cand_at.QuadPart >= 2 * fq.QuadPart) {
            s_fgm.held = cand;
        }
        if (cap <= 0 && s_fgm.held >= 2) {   /* (the display's rate reads a little differently from one time to the next: 0.5% is the same) */
            /* The hold only with presents synced to the display (V-Sync on): with it off nothing holds the drawn rate, so
             * frames above the refresh show (a player who benchmarks wants them). */
            const unsigned lim = fg_auto_hold_us(refresh, vsync), was = s_fgm.keep_limit;
            if (!was || lim * 1000ull > was * 1005ull || lim * 1000ull < was * 995ull) s_fgm.keep_limit = lim;
            s_fgm.limit_us = s_fgm.keep_limit;
        } else {
            s_fgm.keep_limit = 0;
        }
    }
    const int said = s_fgm.held + 1 + (knob >= 2 ? 100 : 0);
    if (said != s_fgm.said || s_fgm.limit_us != (unsigned)s_fgm.said_limit) {   /* (a quiet line: only when it changes) */
        s_fgm.said = said;
        s_fgm.said_limit = (int)s_fgm.limit_us;
        char x[16];
        snprintf(x, sizeof x, "x%d", s_fgm.held);
        if (knob >= 2) {
            printf("[FG] frame generation amount: %s (fixed)\n", s_fgm.held ? x : "none");
        } else {
            char cap[40], hold[64];
            if (s_fgm.cap_mhz > 0) snprintf(cap, sizeof cap, "frame rate cap %.2f fps", s_fgm.cap_mhz / 1000.0);
            else snprintf(cap, sizeof cap, "no frame rate cap");
            hold[0] = 0;
            if (s_fgm.limit_us) snprintf(hold, sizeof hold, ", drawn rate held to %.1f fps", 1.0e6 / ((double)s_fgm.limit_us * s_fgm.held));
            printf("[FG] frame generation amount: Auto %s (display %.2f Hz, %s%s%s)\n", s_fgm.held ? x : "none",
                   s_fgm.refresh_mhz / 1000.0, cap, hold, s_fgm.held ? "" : ": 2x does not fit the display");
        }
    }
}

/* FG_WHY_*: why frames are made or not now, from swap_present (the lock held). expected: this Present would make
 * frames but for the reasons here: it is a game frame and generation is wanted. no_inputs: no depth and motion came
 * for it. */
static void fgm_why(int expected, int no_inputs)
{
    int why = FG_WHY_NONE;
    if (!expected) {
        why = s_fgm.why;   /* (a repaint, or off: what was said stays) */
        if (!fg_wanted()) why = FG_WHY_NONE;
        else if (fgm_menu_up()) why = FG_WHY_MENU;   /* (the menu opened while the game draws nothing: repaints only) */
        else if (why == FG_WHY_MENU) why = FG_WHY_NO_INPUTS;   /* (it closed, and the game has not drawn since) */
    } else {   /* (the order is fg_why_pick's, rsxc_up_rules.h) */
        why = fg_why_pick(fg_hdr_blocks(), s_fgm.held, s_fgm.knob, fgm_menu_up(), fg_aa_ok(), s_fgm.front, no_inputs);
    }
    s_fgm.why = why;
}

/* Reflex's mode (RSX_FG_REFLEX, live: 0 the menu's Off, 1 low latency, 2 with boost; never off while DLSS frame
 * generation runs: 0 acts as 1) and its frame limit (Auto with no cap: the drawn rate held under the display), set
 * when they change. The lock held. */
static int s_rf_was = -1;   /* RSX_FG_REFLEX as last seen (0 for Off); sl_begin sets it, its line covers the start */
static void sl_reflex_apply(void)
{
    static int knob = -1;
    PS3_KNOB(knob, ps3_env_int("RSX_FG_REFLEX", 1));
    const int mode = knob < 2 ? 1 : 2;
    if (knob <= 0 && s_rf_was > 0)   /* (turned Off in the menu while DLSS frame generation runs) */
        printf("[FG] NVIDIA Reflex is Off in the settings: on while DLSS frame generation runs (it needs Reflex)\n");
    s_rf_was = knob > 0 ? knob : 0;
    const unsigned limit = fgm_held() >= 2 && !fgm_menu_up() ? s_fgm.limit_us : 0u;   /* (the menu's repaints run at the display's rate) */
    if (mode == s_sl.rf_mode && limit == s_sl.rf_limit) return;
    if (!s_sl.reflex(mode, limit)) {
        if (!s_sl.said_opt++) printf("[FG] Reflex could not be set (%s)\n", s_sl.why());
        return;
    }
    s_sl.rf_mode = mode;
    s_sl.rf_limit = limit;
}

/* FSR 3.1's own hold on the drawn rate (Auto with no cap; DLSS has Reflex's): before a game frame's Present, a wait
 * until the last one's time plus the frame time. Not under the lock: the render thread waits as a V-sync wait would. */
static void fgm_pace(void)
{
    const unsigned us = s_fgm.limit_us;
    if (s_fg.kind != FG_FSR || !us || fgm_held() < 2 || fgm_menu_up()) {
        s_fgm.pace_valid = 0;
        return;
    }
    LARGE_INTEGER now, fq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&fq);
    const long long step = (long long)((double)us * fgm_held() * (double)fq.QuadPart / 1.0e6);   /* (held of the shown frames' time between two drawn) */
    long long target = s_fgm.pace_last.QuadPart + step;
    if (s_fgm.pace_valid && now.QuadPart < target) {
        if (target - now.QuadPart > fq.QuadPart / 500) {   /* over 2 ms to go: a timer for all but the last 1.5 ms */
            if (!s_fgm.pace_tried) {
                s_fgm.pace_tried = 1;
                s_fgm.pace_timer = CreateWaitableTimerExW(NULL, NULL, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
            }
            const long long wait = target - now.QuadPart - fq.QuadPart * 3 / 2000;
            if (s_fgm.pace_timer) {
                LARGE_INTEGER due;
                due.QuadPart = -(wait * 10000000LL / fq.QuadPart);
                if (SetWaitableTimer(s_fgm.pace_timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(s_fgm.pace_timer, 100);
            } else {
                Sleep((DWORD)(wait * 1000LL / fq.QuadPart));
            }
        }
        do {   /* the rest */
            YieldProcessor();
            QueryPerformanceCounter(&now);
        } while (now.QuadPart < target);
    } else {
        target = now.QuadPart;   /* late (or the first): from now, no catching up */
    }
    s_fgm.pace_last.QuadPart = target > now.QuadPart ? target : now.QuadPart;
    s_fgm.pace_valid = 1;
}

/* At each Present, the lock held: a game frame that had the upscaler's picture is a scene frame, which Auto's 45 fps
 * rule (fg_rate_step, with a frame rate cap) counts as the game's drawn rate; menus, movies and loading, repaints and a game with no upscaler
 * running do not count. */
static void fgm_note_present(int game_frame)
{
    if (game_frame && s_fgm.scene_seen) s_fgm.scene++;
    s_fgm.scene_seen = 0;
}

/* Frames are made now, or may be (not: Auto's pick is none, because 2x does not fit the display, or a menu of ours is
 * open): the batch's inputs for the engine are worth giving. Not while the knob is off (live; the inputs then go on as
 * they did). */
static int fgm_inputs_wanted(void)
{
    return !fg_wanted() || (s_fgm.held >= 2 && !fgm_menu_up());
}

/* For a menu (the port declares them under _WIN32; 0 without RSX_FG or before its engine is on):
 * The most DLSS frame generation makes on this GPU, as a multiplier (x2 on an RTX 40; Streamline says, so it is
 * known once the engine started); 0 when DLSS frame generation is not running. */
int RC_FG_NAME(rsxc_fg_dlss_most)(void) { return s_fg.on && s_fg.kind == FG_DLSS ? (int)s_sl.max + 1 : 0; }

/* The multiplier in force now: Auto's pick (which has held 2 s) or the fixed one; 0 when none (no frames are made:
 * rsxc_fg_why says why). */
int RC_FG_NAME(rsxc_fg_auto_pick)(void) { return s_fg.on && fg_wanted() ? s_fgm.held : 0; }

/* Why no frames are made now (FG_WHY_*, rsxc_fg_auto.h): 2x past the display, HDR, the window not in front, no inputs
 * (menus, movies, loading), the engine not running here. 0: they are, or frame generation is off. */
int RC_FG_NAME(rsxc_fg_why)(void)
{
    if (s_fg_asked && !s_fg.on) return FG_WHY_ENGINE;
    if (!s_fg.on) return FG_WHY_NONE;
    if (fg_wanted()) return s_fgm.why;
    static int knob = -1;
    PS3_KNOB(knob, fg_engine());
    return knob >= 1 ? FG_WHY_ENGINE : FG_WHY_NONE;   /* (another engine than the running one is asked for and could not be made) */
}

/* The words for a code, plain (for the "why" line). */
const char* rsxc_fg_why_text(int why) { return fg_why_text(why); }   /* (rsxc_up_rules.h) */

/* For the Frame generation row's notes (the port declares it under _WIN32), before the game runs with these choices: the
 * rules alone (upr_fg_rule, rsxc_up_rules.h) for engine maker (FG_MAKER_*), RSX_AA aa and hdr_blocks, whether HDR output keeps
 * this engine from making frames (fg_hdr_blocks: FSR 3.1 takes scRGB and HDR10, DLSS needs HDR10, RSX_FG_HDR=0 blocks both):
 * FG_WHY_NONE, FG_WHY_HDR or FG_WHY_NO_AA. The same rules the counter's line and the [FG] log come from. */
int rsxc_up_rule_fg_why(int maker, int aa, int hdr_blocks) { return upr_fg_rule(maker, aa, hdr_blocks); }

/* For the frame rate counter (the port declares them under _WIN32): the engine chosen in Settings now, FG_MAKER_*
 * (rsxc_fg_auto.h): 0 when frame generation is Off, the engine that is asked for otherwise (running or not). */
int RC_FG_NAME(rsxc_fg_maker)(void) { return fg_engine(); }

/* The counter's line under the big number (rsxc_fg_auto.h, fg_counter_text): while frames are made "Base <base_fps> \xC2\xB7
 * DLSS FG x2", else the state in a few words ("DLSS FG paused (menu)", "FSR FG off (60 Hz display)"). Nothing (0, out
 * empty) when frame generation is Off in Settings. base_fps: the game's own rate, which the counter measures. */
int RC_FG_NAME(rsxc_fg_counter_line)(char* out, int n, int base_fps)
{
    if (!out || n <= 0) return 0;
    const int maker = fg_engine();
    return fg_counter_text(out, (size_t)n, maker, maker ? RC_FG_NAME(rsxc_fg_why)() : FG_WHY_NONE, RC_FG_NAME(rsxc_fg_auto_pick)(), base_fps,
                           s_fgm.refresh_mhz);
}

/* rc_overlay_tick: 1 while frame generation is making frames for the game's own Presents. The overlay's repaint (a Present
 * of the held frame at the display's rate, so the menu moves at the refresh while the game runs slower) stays out then:
 * every Present counts as a rendered frame to the engine, so a repaint between two game frames makes the engine see
 * frames of no new picture, and the game's frames come with no made frame (the repaint goes with generation off). The
 * menu draws on the game's frames, which are shown at the amount's rate. The caller still lets a repaint through when the
 * game has not presented for a while (loading, a pause): those have no frame to make frames from. While a menu of our
 * own UI is open frame generation is off (fgm_menu_up), and the repaint runs as it does with no frame generation. */
static int fg_repaint_held(void)
{
    if (!s_fg.on || fg_hdr_blocks() || !fg_wanted()) return 0;
    if (fgm_menu_up()) return 0;   /* (a menu of ours: no frames are made now, the repaint shows it at the display's rate) */
    return s_fgm.held >= 2 && s_fgm.why == FG_WHY_NONE && s_fgm.front;
}

/* RSX_FG_LOG for sl_log while sl_prepare_run runs (-1: read the knob; it may run on RSX_DLSS_BG's thread). */
static volatile int s_sl_start_lg = -1;

/* Streamline's lines: its errors, and all of them with RSX_SL_LOG=1 (its
 * warnings are many and harmless: plugins found twice, a note per state read). */
static void sl_log(int level, const char* msg)
{
    if (!msg || !*msg) return;
    if (level < 2 && !s_sl.verbose) {
        /* RSX_FG_LOG=1: the warnings about what is tagged where (extents, the back buffer's rectangle, the HUD-less
         * picture) pass too: the line that tells a mismatch of the picture's rectangle from another cause. During
         * sl_prepare_run the value it was given (the thread of RSX_DLSS_BG reads no environment). */
        static int lg = -1;
        int l = s_sl_start_lg;
        if (l < 0) {
            PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
            l = lg;
        }
        if (l <= 0 || !(strstr(msg, "xtent") || strstr(msg, "ubrect") || strstr(msg, "udless") || strstr(msg, "HUD") ||
                         strstr(msg, "ackbuffer") || strstr(msg, "back buffer") || strstr(msg, "resolution")))
            return;
    }
    const size_t n = strlen(msg);
    printf("[SL] %s%s", msg, msg[n - 1] == '\n' ? "" : "\n");
}

/* The folder of the bridge and Streamline's files, in dir. */
static void sl_dir(wchar_t* dir)
{
    dir[0] = 0;
    const char* e = getenv("RSX_SL_DIR");
    if (e && *e) {
        if (MultiByteToWideChar(CP_UTF8, 0, e, -1, dir, FFX_PATH_MAX) <= 0) dir[0] = 0;
    } else {
        wchar_t exe[FFX_PATH_MAX];
        const DWORD n = GetModuleFileNameW(NULL, exe, FFX_PATH_MAX);
        wchar_t* sl = n > 0 && n < FFX_PATH_MAX ? wcsrchr(exe, L'\\') : NULL;
        if (sl) {
            *sl = 0;
            _snwprintf(dir, FFX_PATH_MAX, L"%ls\\streamline", exe);
            dir[FFX_PATH_MAX - 1] = 0;
        }
    }
    for (size_t n = wcslen(dir); n > 1 && (dir[n - 1] == L'\\' || dir[n - 1] == L'/'); n--) dir[n - 1] = 0;
}

static void sl_unload(void)
{
    if (s_sl.mod) FreeLibrary(s_sl.mod);
    memset(&s_sl, 0, sizeof s_sl);
}

/* NVIDIA's own advice (Streamline's guide): the signature of sl.interposer.dll is checked before it is loaded.
 * Windows' WinVerifyTrust on the full path (the signature is valid and its chain trusted), then the signer
 * certificate's organisation must be "NVIDIA Corporation". NULL when it passes or the file is not there (the
 * load says so), else why not. The file stays open (no writing or deleting by others) in *hold until the
 * caller has loaded it, so it cannot be swapped in between. Streamline's own plugins are checked by Streamline. */
static const char* sl_signature(const wchar_t* dir, HANDLE* hold)
{
    typedef LONG (WINAPI* verify_fn)(HWND, GUID*, LPVOID);
    typedef CRYPT_PROVIDER_DATA* (WINAPI* data_fn)(HANDLE);
    typedef CRYPT_PROVIDER_SGNR* (WINAPI* sgnr_fn)(CRYPT_PROVIDER_DATA*, DWORD, BOOL, DWORD);
    typedef CRYPT_PROVIDER_CERT* (WINAPI* cert_fn)(CRYPT_PROVIDER_SGNR*, DWORD);
    typedef DWORD (WINAPI* name_fn)(PCCERT_CONTEXT, DWORD, DWORD, void*, LPWSTR, DWORD);
    wchar_t rel[FFX_PATH_MAX], path[FFX_PATH_MAX];
    _snwprintf(rel, FFX_PATH_MAX, L"%ls\\sl.interposer.dll", dir);
    rel[FFX_PATH_MAX - 1] = 0;
    const DWORD n = GetFullPathNameW(rel, FFX_PATH_MAX, path, NULL);   /* (WinVerifyTrust wants the full path) */
    if (n == 0 || n >= FFX_PATH_MAX) return "the path is too long";
    *hold = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (*hold == INVALID_HANDLE_VALUE) {
        *hold = NULL;
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? NULL : "the file cannot be opened";
    }
    HMODULE const wt = LoadLibraryExW(L"wintrust.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE const cr = LoadLibraryExW(L"crypt32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const verify_fn verify = wt ? (verify_fn)GetProcAddress(wt, "WinVerifyTrust") : NULL;
    const data_fn data = wt ? (data_fn)GetProcAddress(wt, "WTHelperProvDataFromStateData") : NULL;
    const sgnr_fn sgnr = wt ? (sgnr_fn)GetProcAddress(wt, "WTHelperGetProvSignerFromChain") : NULL;
    const cert_fn cert = wt ? (cert_fn)GetProcAddress(wt, "WTHelperGetProvCertFromChain") : NULL;
    const name_fn name = cr ? (name_fn)GetProcAddress(cr, "CertGetNameStringW") : NULL;
    if (!verify || !data || !sgnr || !cert || !name) return "Windows' signature check is not available";

    WINTRUST_FILE_INFO fi;
    memset(&fi, 0, sizeof fi);
    fi.cbStruct = sizeof fi;
    fi.pcwszFilePath = path;
    fi.hFile = *hold;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA wd;
    memset(&wd, 0, sizeof wd);
    wd.cbStruct = sizeof wd;
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;   /* (no network: a player may be offline) */
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.pFile = &fi;
    const char* why = "it is not signed, or the signature is not valid";
    if (verify((HWND)INVALID_HANDLE_VALUE, &action, &wd) == 0) {
        CRYPT_PROVIDER_DATA* const pd = data(wd.hWVTStateData);
        CRYPT_PROVIDER_SGNR* const sg = pd ? sgnr(pd, 0, FALSE, 0) : NULL;
        CRYPT_PROVIDER_CERT* const ce = sg ? cert(sg, 0) : NULL;
        wchar_t org[128];
        org[0] = 0;
        if (ce && ce->pCert && name(ce->pCert, CERT_NAME_ATTR_TYPE, 0, (void*)szOID_ORGANIZATION_NAME, org, 128) > 1 &&
            wcscmp(org, L"NVIDIA Corporation") == 0)
            why = NULL;
        else
            why = "it is not signed by NVIDIA";
    }
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    verify((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    return why;
}

/* The bridge loaded and its calls looked up: NULL, or what was missing. */
static const char* sl_load(const wchar_t* dir)
{
    static char what[96];
    wchar_t path[FFX_PATH_MAX];
    _snwprintf(path, FFX_PATH_MAX, L"%ls\\des_sl_bridge.dll", dir);
    path[FFX_PATH_MAX - 1] = 0;
    s_sl.mod = LoadLibraryW(path);
    if (!s_sl.mod) {
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
            return "des_sl_bridge.dll cannot be loaded: it needs the Microsoft Visual C++ 2015-2022 runtime (x64)";
        return "no des_sl_bridge.dll";
    }
    const struct { const char* name; void** slot; } fn[] = {
        {"des_sl_api", (void**)&s_sl.api},           {"des_sl_init", (void**)&s_sl.init},
        {"des_sl_device", (void**)&s_sl.device},     {"des_sl_upgrade", (void**)&s_sl.upgrade},
        {"des_sl_native", (void**)&s_sl.native},     {"des_sl_reflex", (void**)&s_sl.reflex},
        {"des_sl_frame", (void**)&s_sl.frame},       {"des_sl_sleep", (void**)&s_sl.sleep},
        {"des_sl_marker", (void**)&s_sl.marker},     {"des_sl_inputs", (void**)&s_sl.inputs_fn},
        {"des_sl_hudless", (void**)&s_sl.hudless},   {"des_sl_options", (void**)&s_sl.options},
        {"des_sl_state", (void**)&s_sl.state},       {"des_sl_latency", (void**)&s_sl.latency},
        {"des_sl_shutdown", (void**)&s_sl.shutdown}, {"des_sl_why", (void**)&s_sl.why},
    };
    for (size_t i = 0; i < sizeof fn / sizeof fn[0]; i++) {
        *fn[i].slot = (void*)GetProcAddress(s_sl.mod, fn[i].name);
        if (!*fn[i].slot) {
            snprintf(what, sizeof what, "the bridge has no %s", fn[i].name);
            sl_unload();
            return what;
        }
    }
    s_sl.feature = (SlFeatureFn)(void*)GetProcAddress(s_sl.mod, "des_sl_feature");
    if (s_sl.api() != DES_SL_API) {
        snprintf(what, sizeof what, "the bridge is version %d, not %d", s_sl.api(), DES_SL_API);
        sl_unload();
        return what;
    }
    return NULL;
}

/* The swap chain through Streamline's factory proxy (gpu_d3d12_swap_replace's
 * make): the native factory's reference goes to the proxy, which makes the
 * swap chain for the window and the description the old one had. */
static int sl_make(void* user, HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                   IDXGIFactory* factory, ID3D12CommandQueue* queue, IDXGISwapChain4** out)
{
    (void)user;
    fg_old_drop();
    if (!s_fgsw.sl_feat && s_sl.feature) {   /* (DLSS-G was unloaded for a plain swap chain: the proxy makes ours now) */
        if (!s_sl.feature(1)) {
            printf("[FG] DLSS frame generation could not be loaded again (%s)\n", s_sl.why());
            return -1;
        }
        s_fgsw.sl_feat = 1;
    }
    const DXGI_SWAP_CHAIN_DESC1 d1 = *desc;   /* (the caller's are on its stack) */
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC f1 = *fs;
    void* f = factory;
    factory->lpVtbl->AddRef(factory);   /* (the proxy owns the one it is given; the caller still has its own) */
    if (!s_sl.upgrade(&f) || !f) {
        factory->lpVtbl->Release(factory);
        printf("[FG] Streamline's DXGI factory could not be made (%s)\n", s_sl.why());
        return -1;
    }
    IDXGIFactory* const proxy = (IDXGIFactory*)f;
    IDXGIFactory2* f2 = NULL;
    IDXGISwapChain1* sc1 = NULL;
    HRESULT hr = proxy->lpVtbl->QueryInterface(proxy, &IID_IDXGIFactory2, (void**)&f2);
    if (SUCCEEDED(hr))
        hr = f2->lpVtbl->CreateSwapChainForHwnd(f2, (IUnknown*)queue, hwnd, &d1, &f1, NULL, &sc1);
    if (SUCCEEDED(hr))
        hr = sc1->lpVtbl->QueryInterface(sc1, &IID_IDXGISwapChain4, (void**)out);
    if (sc1) sc1->lpVtbl->Release(sc1);
    if (f2) f2->lpVtbl->Release(f2);
    proxy->lpVtbl->Release(proxy);
    if (FAILED(hr) || !*out) {
        printf("[FG] Streamline's swap chain could not be made (0x%08lX)\n", (unsigned long)hr);
        *out = NULL;
        return -1;
    }
    s_fg.sw = d1.Width;
    s_fg.sh = d1.Height;
    return 0;
}

/* The frame's markers, each once per token (the lock held). */
static void sl_mark(int m)
{
    if (!s_sl.token || (s_sl.marks & (1u << m))) return;
    s_sl.marks |= 1u << m;
    s_sl.marker(s_sl.token, m);
}

/* The next frame's token, with no markers given yet (the lock held). */
static void sl_next_token(void)
{
    s_sl.token = s_sl.frame(++s_sl.index);
    s_sl.marks = 0;
}

/* What DLSS frame generation says now (the lock held); the most made frames
 * it allows is kept. 1 when the bridge answered. */
static int sl_read_state(DesSlState* st)
{
    memset(st, 0, sizeof *st);
    st->size = sizeof *st;
    if (!s_sl.state(st)) return 0;
    if (st->max_frames) s_sl.max = st->max_frames;
    s_sl.state_at = s_sl.tick;
    s_sl.status = st->status;
    s_sl.presented = st->presented;
    if (st->status && !s_sl.said_status++) printf("[FG] DLSS frame generation status 0x%x\n", st->status);
    return 1;
}

/* DLSS frame generation's mode and count, when they are not what was set. */
static void sl_set(int mode, unsigned frames)
{
    if (s_sl.mode == mode && s_sl.frames == frames) return;
    if (!s_sl.options(mode, frames, 1)) {   /* (kept as it was: asked again at the next present) */
        if (!s_sl.said_opt++) printf("[FG] DLSS frame generation could not be set (%s)\n", s_sl.why());
        return;
    }
    s_sl.mode = mode;
    s_sl.frames = frames;
}

/* What sl_prepare reads from the environment, read where it is asked for (the render thread): sl_prepare_run reads
 * none, so the thread of RSX_DLSS_BG (rsxc_dlss.inc) can run it. */
typedef struct {
    wchar_t dir[FFX_PATH_MAX];
    wchar_t logdir[FFX_PATH_MAX];   /* RSX_SL_LOGDIR=<folder>: Streamline writes its own sl.log there (verbose with RSX_SL_LOG=1) */
    int     verbose;
    int     fglog;                  /* RSX_FG_LOG, for sl_log while the start runs */
} SlArgs;

static void sl_args(SlArgs* a)
{
    sl_dir(a->dir);
    a->verbose = ps3_env_int("RSX_SL_LOG", 0) > 0;
    a->fglog = ps3_env_int("RSX_FG_LOG", 0);
    a->logdir[0] = 0;
    const char* const le = getenv("RSX_SL_LOGDIR");
    if (le && *le && MultiByteToWideChar(CP_UTF8, 0, le, -1, a->logdir, FFX_PATH_MAX) <= 0) a->logdir[0] = 0;
}

/* sl_prepare's work: the files, the start, the device. 1 when it is up, else the reason said, 0. */
static int sl_prepare_body(const SlArgs* a, void* dev);
static int sl_prepare_run(const SlArgs* a, void* dev)
{
    s_sl_start_lg = a->fglog > 0 ? a->fglog : 0;
    const int r = sl_prepare_body(a, dev);
    s_sl_start_lg = -1;
    return r;
}

static int sl_prepare_body(const SlArgs* a, void* dev)
{
    const wchar_t* const dir = a->dir;
    char u8[FFX_PATH_MAX * 3];
    ffx_utf8(dir, u8, sizeof u8);
    const char* const miss = sl_load(dir);
    if (miss) {
        printf("[FG] no Streamline files in %s (%s): DLSS frame generation off\n", u8, miss);
        return 0;
    }
    s_sl.verbose = a->verbose;
    HANDLE hold = NULL;
    const char* const bad = sl_signature(dir, &hold);
    if (bad) {
        printf("[FG] sl.interposer.dll in %s is not loaded (%s): DLSS frame generation off\n", u8, bad);
        if (hold) CloseHandle(hold);
        sl_unload();
        return 0;
    }
    if (hold) printf("[FG] sl.interposer.dll is signed by NVIDIA\n");
    const int started = s_sl.init(dir, a->logdir[0] ? a->logdir : NULL, s_sl.verbose, sl_log);
    if (hold) CloseHandle(hold);
    if (!started) {
        printf("[FG] Streamline did not start (%s): DLSS frame generation off\n", s_sl.why());
        sl_unload();
        return 0;
    }
    LUID luid;
    ID3D12Device* const d12 = (ID3D12Device*)dev;
    d12->lpVtbl->GetAdapterLuid(d12, &luid);
    if (!s_sl.device(dev, &luid, (unsigned)sizeof luid)) {
        printf("[FG] DLSS frame generation cannot run here (%s): off\n", s_sl.why());
        s_sl.shutdown();
        sl_unload();
        s_fgsw.sl_dead = 1;
        return 0;
    }
    s_fgsw.sl_feat = 1;   /* (loaded by the start) */
    return 1;
}

/* RSX_FG=2: Streamline's files, its start and the device, once in a run (it is never shut down and started
 * again). 1 when it is up (or was), else the reason said, 0 (the plain swap chain is as it was). With RSX_DLSS_BG
 * the thread did it (waited for here, and its answer taken once). */
static int sl_prepare(void)
{
    const int bg = dlss_bg_sl_take();
    s_fgsw.bg_said = bg == 2;
    if (bg) return bg == 1;
    dlss_bg_sl_idle();   /* (the thread's NGX start, if it is on one, ends first: NGX and Streamline are not called at once) */
    if (s_sl.mod) return 1;
    if (s_fgsw.sl_dead) {
        printf("[FG] DLSS frame generation could not start earlier in this run, and Streamline cannot start twice: restart the game\n");
        return 0;
    }
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    if (!dev) return 0;
    SlArgs a;
    sl_args(&a);
    return sl_prepare_run(&a, dev);
}

/* RSX_FG=2, from fg_start (the swap chain stands): Streamline's files, its start, the device (sl_prepare), the
 * swap chain through its proxy, Reflex (sl_begin). Any trouble leaves the plain swap chain and RSX_FG off, with a
 * line; -1 only when no swap chain is left. */
static int sl_start(void)
{
    if (!sl_prepare()) {
        s_fgsw.pre = 1;
        return 0;
    }
    const int r = gpu_d3d12_swap_replace(s_rc_dev, s_rc_swap, sl_make, NULL);
    for (u32 i = 0; i < RC_SWAP_MAX; i++) s_rc_swap_image[i].id = 0;   /* (new images: taken by swap_buffers_get) */
    if (r != 0) {
        if (r < 0) printf("[FG] the swap chain could not be made again\n");
        else printf("[FG] Streamline's swap chain was not made: DLSS frame generation off\n");
        s_sl.shutdown();
        sl_unload();
        s_fgsw.sl_dead = 1;
        return r < 0 ? -1 : 0;
    }
    sl_begin();
    return 0;
}

/* The swap chain stands (made through Streamline's proxy): Reflex, the options, the first frame's token; the
 * engine is on. */
static void sl_begin(void)
{
    const int asked = ps3_env_int("RSX_FG_REFLEX", 1);   /* (never off: DLSS frame generation needs Reflex; 0 acts as 1) */
    const int reflex = asked < 2 ? 1 : 2;
    s_rf_was = asked > 0 ? asked : 0;
    if (!s_sl.reflex(reflex, 0)) printf("[FG] Reflex could not be set (%s)\n", s_sl.why());
    s_sl.rf_mode = reflex;
    s_sl.rf_limit = 0;
    s_sl.sleep_on = ps3_env_int("RSX_FG_SLEEP", 1) != 0;
    s_sl.mode = -1;
    s_sl.max = 1;
    sl_set(0, 1);   /* (off until the inputs come; x2 until the amount is known: fgm_update) */
    s_sl.tick = 0;
    sl_next_token();
    sl_mark(DES_SL_SIM_START);
    s_fg.on = 1;
    s_fg.kind = FG_DLSS;
    DesSlState st;
    sl_read_state(&st);
    printf("[FG] DLSS frame generation: Streamline swap chain made (%ux%u), Reflex %s, GPU allows up to x%u\n",
           s_fg.sw, s_fg.sh, reflex == 2 ? "boost" : asked <= 0 ? "on (Off in the settings: DLSS frame generation needs it)" : "on",
           s_sl.max + 1u);
    if (aa_mode() != 4 && aa_mode() != 5) {   /* (the mode can change while running: the swap chain stays) */
        printf("[FG] DLSS frame generation needs RSX_AA=4 or 5 (a temporal upscaler); not generating until it is\n");
        s_fg.said_aa = 1;
    }
}

/* Row-major 4x4s, as SceneCam keeps them (column vectors): o = a * b. */
static void sl_m4mul(float* o, const float* a, const float* b)
{
    float t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a[r * 4 + k] * b[k * 4 + c];
            t[r * 4 + c] = s;
        }
    memcpy(o, t, sizeof t);
}

/* ... and as Streamline wants them (for row vectors): the transpose. */
static void sl_m4t(float* o, const float* a)
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[c * 4 + r] = a[r * 4 + c];
}

static void sl_m4id(float* o)
{
    memset(o, 0, 16 * sizeof *o);
    o[0] = o[5] = o[10] = o[15] = 1.0f;
}

/* After the upscaler ran (rf_vp_pass's thread; jo and reset are what it got):
 * the frame's constants, depth and motion vectors for DLSS frame generation,
 * on the frame's recorder. split: the batch's UI split comes later, and
 * fg_split draws the HUD-less picture there. Once per token: a second batch
 * in the frame leaves the first one's. */
static void sl_inputs(const SceneCam* sc, const float* jo, int reset, int split)
{
    if (fg_hdr_blocks() || !s_sl.token || s_sl.given == s_sl.index) return;   /* (HDR: counted at the present) */
    OffRT* const r = &s_d3d.off_rt[sc->t];
    const u32 w = r->hw, h = r->hh;
    void* const res_mot = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_taa.tex[0].id);
    void* const res_dep = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_zeta[sc->z].tex.id);
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    if (!res_mot || !res_dep || !cmdl || !(sc->fx > 0.0f) || !(sc->fy > 0.0f)) return;
    if (!fgm_inputs_wanted()) {   /* (no frames made now: nothing to give; the history starts again when they are) */
        s_sl.pvalid = 0;
        return;
    }

    /* The lens as a projection (view space: x right, y up, z forward; stored
     * depth zk[1] - zk[0] / z, as scene_pick has it), and its inverse. */
    float v2c[16], c2v[16], c2p[16], p2c[16];
    memset(v2c, 0, sizeof v2c);
    v2c[0] = sc->fx; v2c[2] = sc->cx;
    v2c[5] = sc->fy; v2c[6] = sc->cy;
    v2c[10] = sc->zk[1]; v2c[11] = -sc->zk[0];
    v2c[14] = 1.0f;
    double inv[16];
    if (!mv_inv4(v2c, inv)) return;
    for (int i = 0; i < 16; i++) c2v[i] = (float)inv[i];

    {   /* RSX_FG_LOG=1: what the inputs are, once per change: the textures' own sizes against the extents given, the lens, the
         * jitter and the vectors' scale (a size or a lens that differs from the window's picture is where a mismatch shows) */
        static int lg = -1;
        PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
        static u32 said_zw, said_zh, said_mw, said_mh, said_rw, said_rh, said_ww;
        static float said_fx, said_fy, said_cx, said_cy;
        const u32 zw = s_zeta[sc->z].hw, zh = s_zeta[sc->z].hh;
        if (lg > 0 && (zw != said_zw || zh != said_zh || s_taa.w != said_mw || s_taa.h != said_mh || w != said_rw || h != said_rh ||
                       s_d3d.win_w != said_ww || fabsf(sc->fx - said_fx) > 1e-3f || fabsf(sc->fy - said_fy) > 1e-3f ||
                       fabsf(sc->cx - said_cx) > 1e-3f || fabsf(sc->cy - said_cy) > 1e-3f)) {
            said_zw = zw; said_zh = zh; said_mw = s_taa.w; said_mh = s_taa.h; said_rw = w; said_rh = h; said_ww = s_d3d.win_w;
            said_fx = sc->fx; said_fy = sc->fy; said_cx = sc->cx; said_cy = sc->cy;
            printf("[FG] DLSS inputs: extent %ux%u at 0,0, depth texture %ux%u, motion texture %ux%u, lens fx %.4f fy %.4f (aspect %.4f, "
                   "the picture's %.4f) cx %.4f cy %.4f, jitter %.3f,%.3f px, vectors' scale %.1f,%.1f, near %.3f far %.1f%c",
                   w, h, zw, zh, s_taa.w, s_taa.h, sc->fx, sc->fy, sc->fy / sc->fx, (double)s_d3d.width / (double)s_d3d.height,
                   sc->cx, sc->cy, jo[0], jo[1], 1.0f, 1.0f, sc->znear, sc->zfar, 10);
        }
    }

    fg_lock();
    LARGE_INTEGER qn;
    QueryPerformanceCounter(&qn);
    const int64_t nus = fgm_us(qn.QuadPart);
    /* A gap since the last game frame with inputs (a load, a long stall): this frame starts the history again. DLSS-G
     * is not switched off for it (each off and on costs seconds); its reset makes no frame between the two. */
    const int gap = fg_gap(s_sl.in_us, nus);
    if (gap) {
        static int lg = -1;
        PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
        if (lg > 0) printf("[FG] %.0f ms since the last game frame: reset\n", (double)(nus - s_sl.in_us) / 1000.0);
    }
    s_sl.in_us = nus;
    int rs = reset || gap || !s_sl.pvalid || s_sl.rw != w || s_sl.rh != h;
    if (rs) {
        sl_m4id(c2p);
        sl_m4id(p2c);
    } else {
        sl_m4mul(c2p, s_sl.pm, sc->mi);    /* this frame's clip -> a place -> the last frame's clip */
        sl_m4mul(p2c, sc->m, s_sl.pmi);    /* and back */
    }
    memcpy(s_sl.pm, sc->m, sizeof s_sl.pm);
    memcpy(s_sl.pmi, sc->mi, sizeof s_sl.pmi);
    s_sl.pvalid = 1;
    s_sl.rw = w;
    s_sl.rh = h;

    s_fg.hl_ok = 0;
    s_fg.hl_want = 0;
    DesSlInputs in;
    memset(&in, 0, sizeof in);
    in.size = sizeof in;
    in.cmd = cmdl;
    in.depth = res_dep;
    in.depth_state = (unsigned)s_zeta[sc->z].st;   /* (gpu_state's values are D3D12's) */
    in.motion = res_mot;
    in.motion_state = (unsigned)s_taa.st[0];
    in.rw = w;
    in.rh = h;
    sl_m4t(in.view_to_clip, v2c);
    sl_m4t(in.clip_to_view, c2v);
    sl_m4t(in.clip_to_prev_clip, c2p);
    sl_m4t(in.prev_clip_to_clip, p2c);
    in.jit_x = jo[0];
    in.jit_y = jo[1];
    in.mv_x = 1.0f;   /* the stored vectors are UV deltas: 1 is the whole screen */
    in.mv_y = 1.0f;
    memcpy(in.pos, sc->pos, sizeof in.pos);
    memcpy(in.fwd, sc->fwd, sizeof in.fwd);
    fg_perp(sc->m + 0, sc->fwd, in.right);
    fg_perp(sc->m + 4, sc->fwd, in.up);
    in.znear = sc->znear;
    in.zfar = sc->zfar > 0.0f ? sc->zfar : 1.0e9f;
    in.fov_v = 2.0f * atanf(1.0f / sc->fy);
    in.aspect = sc->fy / sc->fx;
    in.depth_inverted = 0;
    in.reset = rs;
    sl_mark(DES_SL_SIM_START);   /* (if the inputs came before the present thread got it in, after its sleep) */
    sl_mark(DES_SL_SIM_END);
    sl_mark(DES_SL_RENDER_START);
    const int ok = s_sl.inputs_fn(s_sl.token, &in);
    if (ok) {
        s_sl.inputs = 1;
        s_sl.given = s_sl.index;
        s_sl.iww = s_d3d.win_w;
        s_sl.iwh = s_d3d.win_h;
        /* The HUD-less picture is T' at the split (the window picture's size): RGBA8, or FP16 with HDR output on. */
        s_fg.hl_want = split && fg_hl_src_ok(r) && GPU_VALID(r->tex);
    } else if (!s_sl.said_inp++) {
        printf("[FG] DLSS frame generation inputs were refused (%s): no generated frame for it\n", s_sl.why());
    }
    fg_unlock();
    /* Streamline may have set its own descriptor heaps on the list. */
    gpu_cmd_set_table_pools(s_rc_cmd, s_rc_srv_pool, s_rc_samp_pool);
}

/* ---- RSX_FG_MVSTAT=<n>: numbers on the motion vectors the upscalers (RSX_AA=4, 5) and frame generation get (a diagnostic, off by default) ----
 * Every n-th frame the upscaler ran: the motion texture and the colour that went to the upscaler are copied back (the
 * second frame in a row only), and each pixel's colour is compared with the last frame's colour where its motion
 * vector says it was, and where it stayed: with good vectors the first is the smaller error. One line per sample:
 * the vectors' size in pixels (median, 90th, 99th percentile, largest, and the share over half a pixel), the
 * error with and without them (mean, 95th percentile), the share of pixels the vectors improve, and the error
 * with the vectors on an 8 x 4 grid of the picture (x 1000). The picture is not saved. */
static struct {
    gpu_buffer rb[2];   /* the colour copy, the motion copy */
    u32        w, h, pitch;
    int        armed;   /* copies were recorded this frame */
    int        reset, vel;
    float*     prev;    /* the last frame's luma (w x h) */
    u32        pw, ph;
    int        pvalid;
    unsigned   frame, lines;
} s_mvs;

static int mvs_knob(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_MVSTAT", 0));
    return v;
}

/* At the stop (RSX_FG_MVSTAT or not: nothing then): the read-back buffers and the last frame's luma. */
static void mvs_free(void)
{
    if (!s_mvs.prev && !GPU_VALID(s_mvs.rb[0]) && !GPU_VALID(s_mvs.rb[1])) return;
    if (s_rc_dev) wait_for_gpu();
    for (int i = 0; i < 2; i++)
        if (s_rc_dev && GPU_VALID(s_mvs.rb[i])) gpu_buffer_destroy(s_rc_dev, s_mvs.rb[i], 0);
    free(s_mvs.prev);
    memset(&s_mvs, 0, sizeof s_mvs);
}

/* After sl_inputs gave the inputs (on the frame's recorder, the lock held). */
static void mvs_record(u32 w, u32 h, int reset)
{
    const int n = mvs_knob();
    s_mvs.armed = 0;
    if (n <= 0 || !GPU_VALID(s_ffx.tex[0]) || !GPU_VALID(s_taa.tex[0])) return;
    const unsigned k = s_mvs.frame++;
    if (n > 1 && k % (unsigned)n > 1) {   /* (a sample is two frames in a row: the first only gives the colour to compare with) */
        s_mvs.pvalid = 0;
        return;
    }
    const u32 pitch = (w * 8 + 255) & ~255u;
    if (s_mvs.w != w || s_mvs.h != h) {
        for (int i = 0; i < 2; i++) {
            if (GPU_VALID(s_mvs.rb[i])) gpu_buffer_destroy(s_rc_dev, s_mvs.rb[i], 0);
            memset(&s_mvs.rb[i], 0, sizeof s_mvs.rb[i]);
            if (!rc_buf_make((u64)pitch * h, 0, GPU_MEM_READBACK, &s_mvs.rb[i], NULL)) return;
        }
        s_mvs.w = w; s_mvs.h = h; s_mvs.pitch = pitch;
        free(s_mvs.prev); s_mvs.prev = NULL; s_mvs.pvalid = 0;
    }
    gpu_cmd* const c = s_rc_cmd;
    gpu_footprint fp;
    memset(&fp, 0, sizeof fp);
    fp.format = GPU_FORMAT_R16G16B16A16_FLOAT;
    fp.width = w; fp.height = h; fp.depth = 1; fp.row_pitch = pitch;
    const gpu_state s0 = s_ffx.st[0], s1 = s_taa.st[0];
    ffx_state(c, 0, GPU_STATE_COPY_SOURCE);
    gpu_cmd_copy_tex_to_buf(c, s_mvs.rb[0], &fp, s_ffx.tex[0], 0, NULL);
    ffx_state(c, 0, s0);
    taa_state(c, 0, GPU_STATE_COPY_SOURCE);
    gpu_cmd_copy_tex_to_buf(c, s_mvs.rb[1], &fp, s_taa.tex[0], 0, NULL);
    taa_state(c, 0, s1);
    s_mvs.armed = 1;
    s_mvs.reset = reset;
}

static int mvs_bin(const unsigned* hist, unsigned bins, u64 total, double q)
{
    u64 acc = 0;
    const u64 want = (u64)(q * (double)total);
    for (unsigned i = 0; i < bins; i++) {
        acc += hist[i];
        if (acc > want) return (int)i;
    }
    return (int)bins - 1;
}

/* At the Present, after the frame's work was submitted: read the copies back and print the line. */
static void mvs_report(void)
{
    if (!s_mvs.armed) return;
    s_mvs.armed = 0;
    wait_for_gpu();
    const u32 w = s_mvs.w, h = s_mvs.h, pitch = s_mvs.pitch;
    const u8* col = (const u8*)gpu_buffer_map(s_rc_dev, s_mvs.rb[0], 0, (u64)pitch * h);
    const u8* mot = (const u8*)gpu_buffer_map(s_rc_dev, s_mvs.rb[1], 0, (u64)pitch * h);
    float* cur = col && mot ? (float*)malloc((size_t)w * h * sizeof(float)) : NULL;
    if (cur) {
        for (u32 y = 0; y < h; y++) {
            const u16* r = (const u16*)(col + (u64)y * pitch);
            for (u32 x = 0; x < w; x++)
                cur[(size_t)y * w + x] = 0.25f * half_value(r[x * 4]) + 0.5f * half_value(r[x * 4 + 1]) + 0.25f * half_value(r[x * 4 + 2]);
        }
        if (s_mvs.pvalid && s_mvs.prev && s_mvs.pw == w && s_mvs.ph == h && !s_mvs.reset) {
            enum { MB = 1280, EB = 1000, GX = 8, GY = 4 };
            static unsigned hm[MB], he[EB], h0[EB];
            memset(hm, 0, sizeof hm); memset(he, 0, sizeof he); memset(h0, 0, sizeof h0);
            double se = 0, s0 = 0, ge[GY][GX], gz[GY][GX];
            u64 gn[GY][GX], better = 0, moving = 0, n = 0;
            memset(ge, 0, sizeof ge); memset(gz, 0, sizeof gz); memset(gn, 0, sizeof gn);
            double mmax = 0;
            for (u32 y = 0; y < h; y++) {
                const u16* mr = (const u16*)(mot + (u64)y * pitch);
                for (u32 x = 0; x < w; x++) {
                    const float dx = half_value(mr[x * 4]), dy = half_value(mr[x * 4 + 1]);
                    if (!(dx == dx) || !(dy == dy) || dx > 1000.0f || dx < -1000.0f) continue;
                    const double px = dx * (double)w, py = dy * (double)h, mag = sqrt(px * px + py * py);
                    if (mag > mmax) mmax = mag;
                    hm[(unsigned)(mag * 20.0 + 0.5) < MB ? (unsigned)(mag * 20.0 + 0.5) : MB - 1]++;
                    moving += mag > 0.5;
                    const int qx = (int)floor(x + 0.5 + px), qy = (int)floor(y + 0.5 + py);
                    const float c0 = cur[(size_t)y * w + x];
                    const float e0 = fabsf(c0 - s_mvs.prev[(size_t)y * w + x]);
                    if (qx < 0 || qy < 0 || qx >= (int)w || qy >= (int)h) continue;
                    const float e = fabsf(c0 - s_mvs.prev[(size_t)qy * w + qx]);
                    n++;
                    se += e; s0 += e0;
                    better += e < e0 - 0.002f;
                    he[(unsigned)(e * 1000.0f) < EB ? (unsigned)(e * 1000.0f) : EB - 1]++;
                    h0[(unsigned)(e0 * 1000.0f) < EB ? (unsigned)(e0 * 1000.0f) : EB - 1]++;
                    const u32 gx = x * GX / w, gy = y * GY / h;
                    ge[gy][gx] += e; gz[gy][gx] += e0; gn[gy][gx]++;
                }
            }
            if (n && s_mvs.lines < 800) {
                s_mvs.lines++;
                printf("[MVS] %ux%u, twin velocity %d: |mv| px median %.2f p90 %.2f p99 %.2f max %.1f, over 0.5 px %.1f%%; luma error with the vectors mean %.4f p95 %.4f, "
                       "none mean %.4f p95 %.4f, better %.1f%%; grid (x1000, vectors / none):",
                       w, h, s_mvs.vel, mvs_bin(hm, MB, n, 0.5) / 20.0, mvs_bin(hm, MB, n, 0.9) / 20.0, mvs_bin(hm, MB, n, 0.99) / 20.0, mmax,
                       100.0 * (double)moving / (double)(w * h), se / (double)n, mvs_bin(he, EB, n, 0.95) / 1000.0, s0 / (double)n,
                       mvs_bin(h0, EB, n, 0.95) / 1000.0, 100.0 * (double)better / (double)n);
                for (int y = 0; y < GY; y++) {
                    printf(" |");
                    for (int x = 0; x < GX; x++)
                        if (gn[y][x]) printf(" %.0f/%.0f", 1000.0 * ge[y][x] / (double)gn[y][x], 1000.0 * gz[y][x] / (double)gn[y][x]);
                }
                printf("%c", 10);
            }
        }
        if (!s_mvs.prev || s_mvs.pw != w || s_mvs.ph != h) {
            free(s_mvs.prev);
            s_mvs.prev = (float*)malloc((size_t)w * h * sizeof(float));
        }
        if (s_mvs.prev) {
            memcpy(s_mvs.prev, cur, (size_t)w * h * sizeof(float));
            s_mvs.pw = w; s_mvs.ph = h; s_mvs.pvalid = 1;
        }
        free(cur);
    }
    if (col) gpu_buffer_unmap(s_rc_dev, s_mvs.rb[0], 0, 0);
    if (mot) gpu_buffer_unmap(s_rc_dev, s_mvs.rb[1], 0, 0);
}

/* The upscalers' call (ffx_run, dlss_run), after the motion pass of every frame they ran: the last frame's numbers are
 * printed (its copies were submitted with its Present) and this frame's copies are recorded. Needs no frame generation. */
/* RSX_FG_MVSTAT_NOVEL=1: the twin velocity is left out (camera reprojection alone), to compare the numbers with it on. */
static int mvs_novel(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_MVSTAT_NOVEL", 0));
    return v > 0;
}

static void mvs_note(u32 w, u32 h, int reset, int vel)
{
    if (mvs_knob() <= 0 || !s_rc_dev) return;
    mvs_report();
    s_mvs.vel = vel;
    mvs_record(w, h, reset);
}

/* fg_split, once the HUD-less picture is drawn (have), or fg_tail when it was
 * not: the picture (at the display size, T' before any HUD draw) and its
 * rectangle in the window's buffer, or the rectangle alone. Once per token. */
static void sl_hudless_give(int have)
{
    if (s_sl.hltag == s_sl.index) return;
    void* const cmdl = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)s_rc_cmd);
    void* const res = have ? gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_fg.hl.id) : NULL;
    if (!cmdl) return;
    const gpu_viewport vp = blit_viewport();   /* (the picture's place in the window: where the frame is scaled to) */
    fg_lock();
    s_sl.hltag = s_sl.index;
    s_sl.hudless(s_sl.token, cmdl, res, res ? (unsigned)FG_HL_STATE : 0u, (unsigned)vp.x, (unsigned)vp.y,
                 (unsigned)vp.width, (unsigned)vp.height, s_d3d.win_w, s_d3d.win_h);
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
    static unsigned long long said_key;
    const unsigned long long key = ((unsigned long long)(unsigned)vp.x << 48) ^ ((unsigned long long)(unsigned)vp.width << 32) ^
                                   ((unsigned long long)s_d3d.win_w << 16) ^ s_d3d.win_h ^ ((unsigned long long)s_sl.rw << 40) ^
                                   ((unsigned long long)(unsigned)vp.height << 8) ^ (res ? 1ull : 0ull);
    if (lg > 0 && key != said_key) {   /* (what DLSS frame generation is told: the extents and sizes, once per change) */
        said_key = key;
        printf("[FG] DLSS extents: window %ux%u, picture rect %d,%d %.0fx%.0f, HUD-less %s%ux%u, depth and motion %ux%u at 0,0%c",
               s_d3d.win_w, s_d3d.win_h, (int)vp.x, (int)vp.y, vp.width, vp.height, res ? "" : "none ", res ? s_fg.hl_w : 0u,
               res ? s_fg.hl_h : 0u, s_sl.rw, s_sl.rh, 10);
    }
    fg_unlock();
    gpu_cmd_set_table_pools(s_rc_cmd, s_rc_srv_pool, s_rc_samp_pool);
}

/* swap_present, before the Present (the lock taken, until fg_present_end):
 * generation on or off for it, and the markers. */
static void sl_present_begin(int game_frame)
{
    fg_lock();
    s_fg.locked = 1;
    s_fg.presents++;
    s_sl.tick++;
    fgm_note_present(game_frame);
    const int wanted = fg_wanted();
    if (wanted) {
        if (fgm_knob() > fgm_most() && s_sl.tick - s_sl.state_at >= 60) {   /* (the GPU's most is known once it generates) */
            DesSlState st;
            sl_read_state(&st);
        }
        fgm_update();
        sl_reflex_apply();
    }
    int gen = 0, keep = 0;
    if (s_sl.inputs) s_sl.noinp = 0;
    if (fg_hdr_blocks()) {
        s_fg.sk_hdr++;
        if (!s_fg.said_hdr++)
            printf(fg_hdr_knob() ? "[FG] HDR output is scRGB (HDR10 was refused, or RSX_HDR_PQ=2); DLSS frame generation "
                                   "needs HDR10: off while HDR is on\n"
                                 : "[FG] RSX_FG_HDR=0: frame generation off while HDR is on\n");
    } else if (!game_frame || !wanted) {
        s_fg.sk_off++;   /* (a repaint of the overlay's, or the knob is off: off at once) */
    } else if (fgm_held() < 2) {
        s_fg.sk_mult++;   /* (Auto: 2x does not fit the display) */
    } else if (fgm_menu_up()) {
        s_fg.sk_off++;   /* (the F1 menu: off at once, its resources kept, so it comes back cheaply at close) */
    } else if (!s_sl.inputs) {
        s_fg.sk_fsr++;
        if (aa_mode() != 4 && aa_mode() != 5 && !s_fg.said_aa++)
            printf("[FG] DLSS frame generation needs RSX_AA=4 or 5 (a temporal upscaler); not generating\n");
        /* A game frame with no picture to make frames from (a menu of the game's, a movie, loading): no frame is made,
         * but DLSS-G stays on through up to FG_NOINPUT_KEEP of them in a row: each off and on again stops the
         * interpolation for seconds. Then off, until a frame with inputs comes. */
        if (fg_noinput_keep(s_sl.mode == 1, s_sl.noinp)) {
            keep = 1;
            s_sl.noinp++;
        }
    } else if (s_sl.iww != s_d3d.win_w || s_sl.iwh != s_d3d.win_h) {
        s_fg.sk_off++;
    } else {
        gen = 1;
        if (!s_fg.hl_ok) s_fg.sk_hl++;   /* (made from the whole picture) */
    }
    fgm_why(game_frame && wanted, !s_sl.inputs);
    unsigned fr = fgm_held() >= 2 ? (unsigned)fgm_held() - 1u : s_sl.frames ? s_sl.frames : 1u;   /* (no change of count while none) */
    if (fr > s_sl.max) fr = s_sl.max;
    sl_set(gen || keep ? 1 : 0, fr);
    if (gen) {
        s_fg.made++;
        s_fg.made_total += fr;   /* (the frames it was set to make per rendered one; our count, Streamline may present none in a replay) */
    }
    sl_mark(DES_SL_SIM_START);
    sl_mark(DES_SL_SIM_END);   /* (a Present with no inputs: the markers it did not get) */
    sl_mark(DES_SL_RENDER_START);
    sl_mark(DES_SL_RENDER_END);
    sl_mark(DES_SL_PRESENT_START);
    s_sl.inputs = 0;
    s_fg.hl_want = 0;
    s_fg.hl_ok = 0;
}

/* swap_present, after the Present, with the lock held: the end marker, the
 * counts, the next frame's token; then the lock goes and Reflex sleeps. */
static void sl_present_end(void)
{
    sl_mark(DES_SL_PRESENT_END);
    fg_shown_sample();
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
    if (lg > 0) {   /* (the rendered frames' spacing, and DXGI's counts from the first Present on: the first line has them too) */
        LARGE_INTEGER now, fq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&fq);
        if (s_sl.pt_valid) {
            const double ms = (double)(now.QuadPart - s_sl.pt.QuadPart) * 1000.0 / (double)fq.QuadPart;
            s_sl.ft_n++;
            s_sl.ft_sum += ms;
            s_sl.ft_sq += ms * ms;
            if (ms > s_sl.ft_max) s_sl.ft_max = ms;
        }
        s_sl.pt = now;
        s_sl.pt_valid = 1;
        if (GetForegroundWindow() != (HWND)s_d3d.hwnd) s_sl.nofocus++;
        if (!s_fg.st_valid) {
            gpu_present_stats ps;
            memset(&ps, 0, sizeof ps);
            if (gpu_swap_stats(s_rc_dev, s_rc_swap, &ps) == 0) {
                s_fg.st_present = ps.present_count;
                s_fg.st_sync = ps.sync_refresh_count;
                s_fg.st_valid = 1;
            }
        }
    }
    DesSlState st;
    int have = 0;
    if (s_sl.tick - s_sl.state_at >= 16 && (s_sl.status == 0 || s_fg.presents >= FG_ST_PRESENTS)) have = sl_read_state(&st);
    if (s_fg.presents >= FG_ST_PRESENTS) {
        if (lg > 0 && s_fg.lines < 50) {
            s_fg.lines++;
            char dx[96];
            dx[0] = 0;
            gpu_present_stats ps;
            memset(&ps, 0, sizeof ps);
            if (gpu_swap_stats(s_rc_dev, s_rc_swap, &ps) == 0) {   /* (the proxy's own presents, and the display's refreshes) */
                if (s_fg.st_valid)
                    snprintf(dx, sizeof dx, ", DXGI presents +%u, refreshes +%u", (unsigned)(ps.present_count - s_fg.st_present),
                             (unsigned)(ps.sync_refresh_count - s_fg.st_sync));
                s_fg.st_present = ps.present_count;
                s_fg.st_sync = ps.sync_refresh_count;
                s_fg.st_valid = 1;
            }
            DesSlLatency lt;
            memset(&lt, 0, sizeof lt);
            lt.size = sizeof lt;
            if (!s_sl.latency(&lt)) memset(&lt, 0, sizeof lt);
            const double fm = s_sl.ft_n ? s_sl.ft_sum / s_sl.ft_n : 0.0;
            const double fv = s_sl.ft_n ? s_sl.ft_sq / s_sl.ft_n - fm * fm : 0.0;
            printf("[FG] presents %u, generating %u (of them from the whole picture, no HUD-less: %u), skipped: no inputs %u, HDR %u, off %u, no amount %u%s, amount x%d (%s), DLSS-G status 0x%x, "
                   "frames presented per rendered %u, rendered frame time %.2f ms (sd %.2f, max %.2f), window not in front %u, Reflex latency %.1f ms (render %.1f ms)%c",
                   s_fg.presents, s_fg.made, s_fg.sk_hl, s_fg.sk_fsr, s_fg.sk_hdr, s_fg.sk_off, s_fg.sk_mult, dx, fgm_held(), s_fgm.why ? rsxc_fg_why_text(s_fgm.why) : "making frames", have ? st.status : s_sl.status,
                   have ? st.presented : s_sl.presented, fm, fv > 0.0 ? sqrt(fv) : 0.0, s_sl.ft_max, s_sl.nofocus, lt.total_us / 1000.0, lt.gpu_us / 1000.0, 10);
        }
        s_sl.ft_n = s_sl.nofocus = 0;
        s_sl.ft_sum = s_sl.ft_sq = s_sl.ft_max = 0.0;
        s_fg.presents = s_fg.made = s_fg.sk_fsr = s_fg.sk_hl = s_fg.sk_hdr = s_fg.sk_off = s_fg.sk_mult = 0;
    }
    sl_next_token();
    void* const tok = s_sl.token;
    fg_unlock();
    if (s_sl.sleep_on && tok) s_sl.sleep(tok);   /* (Reflex's pacing: outside the lock, it may wait) */
    fg_lock();
    sl_mark(DES_SL_SIM_START);
    fg_unlock();
}

/* fg_stop, before gpu_destroy: generation off with the GPU idle, the swap
 * chain released (the proxy's last reference), then Streamline ends with the
 * device still there. */
static void sl_stop(void)
{
    if (s_rc_dev) wait_for_gpu();
    fg_lock();
    s_sl.options(0, 1, 0);
    if (s_rc_dev) {
        wait_for_gpu();
        gpu_d3d12_swap_release(s_rc_dev, s_rc_swap);
    }
    fg_unlock();
    s_sl.shutdown();
    sl_unload();
    memset(&s_fg, 0, sizeof s_fg);
}

/* rf_vp_pass: the upscaler's answer, passed on. Both engines take the inputs after either upscaler (FSR's run
 * and DLSS's leave the same jitter, vectors and depth: FSR's frame generation prepares after either); TAA's are
 * fg_ran_taa's. split: the batch's UI split follows (fg_split). */
static int fg_ran(int ran, const SceneCam* sc, int split)
{
    if (ran && s_fg.on) {
        s_fgm.scene_seen = 1;
        if (s_fg.kind == FG_DLSS) sl_inputs(sc, s_ffx.last_jit, s_ffx.last_reset, split);
        else fg_prepare(sc, s_ffx.last_jit, s_ffx.last_reset, split);
    }
    return ran;
}

/* rf_vp_pass: TAA's answer (RSX_AA=3, or an upscaler that could not run), passed on. FSR's frame generation then gets
 * its vectors from taa_fg_motion (pass 1 again, in FSR's form, over the one TAA resolved with), and the jitter this
 * batch drew with (jit: T's pixels, as the upscalers get it; none: no jitter). DLSS's takes the upscalers' only. */
static int fg_ran_taa(int ran, const SceneCam* sc, const float* jit, const float* mv_m, int split)
{
    if (ran && s_fg.on && s_fg.kind == FG_FSR && fg_wanted()) {
        s_fgm.scene_seen = 1;
        if (fgm_inputs_wanted()) {
            static const float zero2[2] = {0.0f, 0.0f};
            taa_fg_motion(sc, mv_m);
            fg_prepare(sc, jit ? jit : zero2, !s_taa.fg_follow, split);
        } else {
            s_fg.skipped = 1;   /* (no prepare for it: AMD's history starts again when frames are made, as fg_prepare has it) */
        }
    }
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
    /* Encoded as the frame is (docs: H-3): the same blit (blit_draw) into the swap chain's format, so the HUD-less
     * picture and the back buffer share one encoding with HDR output on too. */
    const gpu_format fmt = hdr_swap_format(s_hdr.active, s_hdr.pq);
    if (!GPU_VALID(s_fg.hl) || s_fg.hl_w != w || s_fg.hl_h != h || s_fg.hl_fmt != fmt) {
        if (s_fg.hl_fail && s_fg.hl_fw == w && s_fg.hl_fh == h && s_fg.hl_ffmt == fmt) return 0;
        rc_grave_tex(&s_fg.hl);
        s_fg.hl_rtv.id = 0;
        s_fg.hl_fail = 1;
        s_fg.hl_fw = w; s_fg.hl_fh = h; s_fg.hl_ffmt = fmt;
        gpu_texture_desc td;
        memset(&td, 0, sizeof td);
        td.width = w; td.height = h; td.layers = 1; td.mips = 1;
        td.format = fmt; td.samples = 1;
        td.use = GPU_USE_RT | GPU_USE_SAMPLED;
        td.state = FG_HL_STATE;
        td.clear_format = fmt;
        s_fg.hl = gpu_texture_create(s_rc_dev, &td);
        if (!GPU_VALID(s_fg.hl)) return 0;
        s_fg.hl_rtv = rc_target_view(s_fg.hl, GPU_VIEW_RTV, 0, 0);
        if (!s_fg.hl_rtv.id) {
            rc_grave_tex(&s_fg.hl);
            return 0;
        }
        s_fg.hl_w = w; s_fg.hl_h = h; s_fg.hl_fmt = fmt;
        s_fg.hl_st = FG_HL_STATE;
        s_fg.hl_fail = 0;
        printf("[FG] HUD-less target made: %ux%u%s\n", w, h, !s_hdr.active ? "" : s_hdr.pq ? ", HDR10" : ", scRGB");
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
    const int dl = s_fg.kind == FG_DLSS;   /* (DLSS: sl_inputs gave the frame's inputs, and the picture goes to it as its HUD-less tag) */
    if (!s_fg.on || !(dl ? s_sl.given == s_sl.index : s_fg.prepared) || !s_fg.hl_want || !s_rc_have_image || fg_hdr_blocks()) return;
    s_fg.hl_want = 0;
    OffRT* const r = &s_d3d.off_rt[slot];
    if (!r->ui_in || !GPU_VALID(r->tex) || !fg_hl_src_ok(r) || r->hw != s_d3d.host_w ||
        r->hh != s_d3d.host_h) {
        if (!s_fg.said_hl++)
            printf("[FG] no HUD-less picture (the split's target is %ux%u, RGBA8 (FP16 with HDR on) needed, at the display buffers' %ux%u): "
                   "the generated frame is made from the whole picture\n",
                   r->hw, r->hh, s_d3d.host_w, s_d3d.host_h);
        return;   /* (DLSS: fg_tail gives its rectangle alone) */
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
    /* With HDR on, T' is the whole scene (FP16, its highlights above 1 in it), so the HDR blit takes it as the
     * picture and leaves T out (write_t -1): the frame's own blit adds T's highlights to the display copy, which
     * read T' clamped to 1, so for a pixel outside the HUD both come to the same value (fg_hl_frame_value). */
    blit_draw(c, s_fg.hl_rtv, s_fg.pool, 0, -1);
    gpu_cmd_barrier(c, s_fg.hl, GPU_STATE_RENDER_TARGET, FG_HL_STATE);
    s_fg.hl_st = FG_HL_STATE;
    off_rt_transition(slot, back);
    s_fg.hl_ok = 1;
    if (dl) sl_hudless_give(1);
}

/* rf_tail, at the present (RSX_FG=2 only): a game frame whose HUD-less picture was not given (no split on an
 * RGBA8 or HDR FP16 T in the batches, or no inputs: a menu of the game's, a movie, DLSS-G kept on through it) tells
 * Streamline the picture's rectangle alone: the back buffer's extent is always the picture rect (never 0 x 0, which
 * Streamline resets to the whole buffer, bars included), and the frame is made from the whole picture. */
static void fg_tail(void)
{
    if (!s_fg.on || s_fg.kind != FG_DLSS || !s_sl.token || !fg_wanted() || s_sl.hltag == s_sl.index || !s_rc_have_image || fg_hdr_blocks()) return;
    sl_hudless_give(0);
}

/* swap_present, before the Present: AMD's context told what this Present is
 * (and the lock taken, until fg_present_end: Present runs the generation
 * through fg_cb). Every Present moves the frame number by one. */
static void fg_present_begin(int game_frame)
{
    if (!s_fg.on) return;
    if (s_fg.kind == FG_DLSS) {
        sl_present_begin(game_frame);
        return;
    }
    if (game_frame) fgm_pace();   /* (Auto with no cap: the drawn rate held under the display, before the lock) */
    fg_lock();
    s_fg.locked = 1;
    s_fg.presents++;
    fgm_note_present(game_frame);
    const int wanted = fg_wanted();
    if (wanted) fgm_update();
    fgm_why(game_frame && wanted, !(s_fg.pending && s_fg.prepared));
    int gen = 0;
    if (s_fg.pending) {   /* fg_prepare took the frame number and configured it */
        s_fg.pending = 0;
        if (!game_frame) {
            /* The rare case: a repaint comes while a prepare waits. The repaint
             * takes that frame number, and generation for it is off. */
            s_fg.sk_off++;
            if (s_fg.pend_gen) fg_configure(0, 0);
        } else if (s_fg.pend_gen) {
            if (fg_hdr_blocks()) {
                s_fg.sk_hdr++;
            } else if (fgm_held() < 2) {   /* (Auto: 2x does not fit the display) */
                s_fg.sk_mult++;
            } else if (fgm_menu_up()) {   /* (the menu opened since the prepare) */
                s_fg.sk_off++;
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
        if (fg_hdr_blocks()) {
            s_fg.sk_hdr++;
            if (!s_fg.said_hdr++) printf("[FG] RSX_FG_HDR=0: frame generation off while HDR is on\n");
        } else if (!game_frame || !wanted) {
            s_fg.sk_off++;
        } else if (fgm_held() < 2) {
            s_fg.sk_mult++;
        } else if (fgm_menu_up()) {
            s_fg.sk_off++;
        } else {
            s_fg.sk_fsr++;
            if (!fg_aa_ok() && !s_fg.said_aa++) printf("[FG] FSR frame generation needs a temporal AA (RSX_AA=3 TAA, 4 FSR or 5 DLSS) for its motion vectors; not generating\n");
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
    if (s_fg.kind == FG_DLSS) {
        sl_present_end();
        return;
    }
    fg_unlock();
    fg_shown_sample();
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
    if (s_fg.presents < FG_ST_PRESENTS) return;
    if (lg > 0 && s_fg.lines < 50) {
        s_fg.lines++;
        char dx[160];
        dx[0] = 0;
        static LARGE_INTEGER t_line;   /* (the Presents' spacing since the last line) */
        LARGE_INTEGER now, fq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&fq);
        const double ms = t_line.QuadPart ? (double)(now.QuadPart - t_line.QuadPart) * 1000.0 / (double)fq.QuadPart / s_fg.presents : 0.0;
        t_line = now;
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
        printf("[FG] presents %u, generating %u (of them from the whole picture, no HUD-less: %u), skipped: no FSR %u, HDR %u, off %u, no amount %u%s, amount x%d (%s), Presents %.2f ms apart%c", s_fg.presents,
               s_fg.made, s_fg.sk_hl, s_fg.sk_fsr, s_fg.sk_hdr, s_fg.sk_off, s_fg.sk_mult, dx, fgm_held(), s_fgm.why ? rsxc_fg_why_text(s_fgm.why) : "making frames", ms, 10);
    }
    s_fg.presents = s_fg.made = s_fg.sk_fsr = s_fg.sk_hl = s_fg.sk_hdr = s_fg.sk_off = s_fg.sk_mult = 0;
}

/* Before ResizeBuffers or a change of fullscreen state (HDR switches resize
 * too): DLSS frame generation off first, or the resize can hang on its
 * presenting thread. The next present turns it on again. */
static void fg_resizing(void)
{
    if (!s_fg.on || s_fg.kind != FG_DLSS || s_sl.mode == 0) return;
    fg_lock();
    sl_set(0, s_sl.frames);
    fg_unlock();
}

/* swap_resize, once the buffers have their new size (the proxy took the
 * ResizeBuffers itself): what was prepared was for the old size, and the
 * context and the HUD-less target are made again at the next prepare. */

static void fg_resized(void)
{
    if (!s_fg.on) return;
    s_fg.prepared = 0;
    s_fg.hl_ok = 0;
    s_sl.inputs = 0;   /* (DLSS: the inputs were for the old size, and its history starts again) */
    s_sl.pvalid = 0;
}

/* In an engine's swap chain make (gpu_d3d12_swap_replace has released the old swap chain): the engine going is
 * done with. DLSS-G's plugin unloads (Streamline's guide: only with the swap chain released). AMD's swap chain
 * context was ended before the replace (fg_switch), as fg_stop does. */
static void fg_old_drop(void)
{
    s_fgsw.made = 1;
    if (s_fgsw.old_kind == FG_DLSS && s_sl.mod && s_sl.feature && s_fgsw.sl_feat) {
        if (s_sl.feature(0)) s_fgsw.sl_feat = 0;
        else printf("[FG] DLSS frame generation did not unload (%s)\n", s_sl.why());
    }
    s_fgsw.old_kind = FG_NONE;
}

/* A make that makes none: the plain swap chain (gpu_d3d12_swap_replace builds it from the old description). */
static int fg_plain_make(void* user, HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                         IDXGIFactory* factory, ID3D12CommandQueue* queue, IDXGISwapChain4** out)
{
    (void)user; (void)hwnd; (void)desc; (void)fs; (void)factory; (void)queue; (void)out;
    fg_old_drop();
    return 1;
}

/* The engine's run state starts again, as at a fresh start (the lock not held): the frame numbers, the said
 * flags, the counts, the amount's rule and the engine's frame state. What stays: the versions chosen, the table
 * pool (it has no free), the made and shown counts the frame rate counter takes differences of. */
static void fg_reset_run(void)
{
    const gpu_table_pool pool = s_fg.pool;
    const int pool_fail = s_fg.pool_fail;
    const uint64_t made_total = s_fg.made_total, shown_total = s_fg.shown_total;
    memset(&s_fg.fw, 0, (size_t)((char*)(&s_fg + 1) - (char*)&s_fg.fw));
    s_fg.pool = pool;
    s_fg.pool_fail = pool_fail;
    s_fg.made_total = made_total;
    s_fg.shown_total = shown_total;
    if (s_fgm.pace_timer) CloseHandle(s_fgm.pace_timer);
    memset(&s_fgm, 0, sizeof s_fgm);
    const unsigned index = s_sl.index;   /* (Streamline is never shut down in a run: its frame numbers only go up) */
    memset(&s_sl.token, 0, (size_t)((char*)(&s_sl + 1) - (char*)&s_sl.token));
    s_sl.index = index;
}

/* The switch dropped the swap chain's images: they and the first image are taken again. */
static void fg_switch_retake(void)
{
    if (swap_buffers_get() != 0) printf("[D3D12] swap chain buffers lost after switching frame generation\n");
    rc_acquire();
}

static const char* fg_engine_name(int e) { return e == 2 ? "DLSS" : e == 1 ? "FSR 3.1" : "off"; }

/* Between frames (swap_resize's top, on the render thread): RSX_FG, live, is another engine than the one that
 * runs: the swap chain is made again for it (see "Switching while running"). A try that cannot be made says
 * why, leaves what ran as it was, and is not made again until RSX_FG changes. */
static void fg_switch(void)
{
    static int knob = -1;
    PS3_KNOB(knob, fg_engine());
    const int have = s_fg.on ? (s_fg.kind == FG_DLSS ? 2 : 1) : 0;
    if (knob == have) {
        s_fgsw.failed = -1;
        return;
    }
    if (knob == s_fgsw.failed && !(s_fgsw.retry && s_fgsw.failed_gen != ps3_env_gen)) return;
    if (knob == 2 && dlss_bg_sl_running()) return;   /* (RSX_DLSS_BG: Streamline's start is on its thread: the next frame asks again) */
    if (s_swap_gone || s_device_lost || !s_rc_dev) return;
    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceCounter(&t0);
    if (knob >= 1) s_fg_asked = 1;
    s_fgsw.retry = 0;
    if (knob >= 1 && !rc_be_ffx) {
        printf("[FG] frame generation needs D3D12 on Windows: not switched\n");
        s_fgsw.failed = knob;
        return;
    }
    /* the new engine's files first: a failure leaves everything as it was */
    if ((knob == 1 && !fg_ffx_ready()) || (knob == 2 && !sl_prepare())) {
        if (!s_fgsw.bg_said)   /* (the thread's start already said why) */
            printf("[FG] not switched to %s: it cannot start here (tried again after the next change of a setting)\n",
                   fg_engine_name(knob));
        s_fgsw.bg_said = 0;
        s_fgsw.failed = knob;
        s_fgsw.retry = 1;
        s_fgsw.failed_gen = ps3_env_gen;
        return;
    }
    /* quiet: generation off, the GPU idle, nothing of the swap chain's held */
    fg_resizing();
    wait_for_gpu();
    if (s_overlay_on && s_overlay.release) s_overlay.release(s_overlay.user);
    for (u32 i = 0; i < RC_SWAP_MAX; i++) s_rc_swap_image[i].id = 0;
    if (s_excl_held) {   /* exclusive fullscreen is given up: exclusive_step takes it back on the new swap chain */
        gpu_swap_exclusive(s_rc_dev, s_rc_swap, 0);
        s_excl_held = 0;
        s_excl_force = 1;
        s_excl_tries = 0;
    }
    if (gpu_swap_exclusive(s_rc_dev, s_rc_swap, -1)) {   /* the display could not be given up: the replace refuses it, and nothing is touched */
        s_fgsw.failed = knob;
        printf("[FG] not switched to %s: exclusive fullscreen could not be given up\n", fg_engine_name(knob));
        fg_switch_retake();
        return;
    }
    /* the engine that runs goes (AMD's swap chain context now, under the lock, with its swap chain still standing as
     * fg_stop has it; DLSS-G's plugin in the replace) */
    fg_lock();
    const int old_kind = s_fg.on ? s_fg.kind : FG_NONE;
    s_fg.on = 0;
    s_fg.prepared = s_fg.pending = 0;
    fg_ctx_drop();
    if (GPU_VALID(s_fg.hl)) rc_grave_tex(&s_fg.hl);
    s_fg.hl_rtv.id = 0;
    s_fgsw.old_kind = old_kind;
    if (s_fg.sctx) s_ffx.destroy(&s_fg.sctx, NULL);
    s_fg.sctx = NULL;
    if (old_kind == FG_DLSS) {
        s_sl.options(0, 1, 0);
        s_sl.mode = -1;   /* (the next try sends its own) */
        s_sl.reflex(0, 0);   /* (Reflex only while DLSS frame generation runs) */
        wait_for_gpu();
    }
    s_fgsw.made = 0;
    const int r = gpu_d3d12_swap_replace(s_rc_dev, s_rc_swap, knob == 1 ? fg_make : knob == 2 ? sl_make : fg_plain_make, NULL);
    for (u32 i = 0; i < RC_SWAP_MAX; i++) s_rc_swap_image[i].id = 0;
    int ok = 0;
    if (r < 0) {   /* no swap chain: nothing can be shown from here */
        s_swap_gone = 1;
        s_fgsw.old_kind = FG_NONE;
        fg_unlock();
        printf("[FG] the swap chain could not be made again while switching: nothing is presented from here; the game needs a restart\n");
        device_lost_mark((HRESULT)E_FAIL);   /* (the port's report says so; the line above is the cause) */
        return;
    }
    if (r == 1 && !s_fgsw.made) {   /* the replace did not start: the old swap chain stands (AMD's context is gone: no frames from it) */
        s_fg.on = old_kind == FG_DLSS;
        if (old_kind == FG_DLSS) s_sl.reflex(s_sl.rf_mode, s_sl.rf_limit);
        s_fgsw.failed = knob;
        s_fgsw.old_kind = FG_NONE;
        fg_unlock();
        printf("[FG] not switched to %s: the swap chain could not be replaced\n", fg_engine_name(knob));
        s_fg_asked = s_fg.on;
        fg_switch_retake();   /* (the images were dropped above: taken again, and the first image) */
        return;
    }
    ffxContext sctx = s_fg.sctx;   /* (fg_make's) */
    const u32 sw = s_fg.sw, sh = s_fg.sh;
    fg_unlock();
    fg_reset_run();
    s_fg.kind = FG_NONE;
    s_fg.sctx = sctx;
    s_fg.sw = sw;
    s_fg.sh = sh;
    if (r == 0 && knob == 1) {
        fg_fsr_on();
        ok = 1;
    } else if (r == 0 && knob == 2) {
        sl_begin();
        ok = 1;
    } else if (knob >= 1) {   /* made none: a plain swap chain stands */
        s_fgsw.failed = knob;
        if (s_fg.sctx) s_ffx.destroy(&s_fg.sctx, NULL);
        s_fg.sctx = NULL;
        printf("[FG] not switched to %s: its swap chain was not made; a plain one stands\n", fg_engine_name(knob));
    }
    if (knob == 0) s_fg_asked = 0;
    if (ok || knob == 0) s_fgsw.failed = -1;
    /* The new swap chain has the old one's format: its colour space set again. Refused: HDR10 falls back to scRGB,
     * scRGB to RGBA8, as swap_resize has it (and swap_resize then picks HDR10 or scRGB for the new engine). */
    int cs_ok = swap_color_space(s_hdr.active, s_hdr.pq);
    if (!cs_ok && s_hdr.active && s_hdr.pq) {
        printf("[D3D12] HDR: the new swap chain's HDR10 colour space was refused; scRGB instead\n");
        s_hdr.pq_failed = 1;
        s_hdr.pq = 0;
        gpu_swap_resize(s_rc_dev, s_rc_swap, s_d3d.win_w, s_d3d.win_h, hdr_swap_format(1, 0));
        cs_ok = swap_color_space(1, 0);
    }
    if (!cs_ok && s_hdr.active) {
        printf("[D3D12] HDR: the new swap chain's scRGB colour space was refused; staying SDR\n");
        s_hdr.failed = 1;
        gpu_swap_resize(s_rc_dev, s_rc_swap, s_d3d.win_w, s_d3d.win_h, GPU_FORMAT_R8G8B8A8_UNORM);
        swap_color_space(0, 0);
        s_hdr.active = 0;
    }
    fg_switch_retake();
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&fq);
    if (ok || knob == 0)
        printf("[FG] switched to %s (%.0f ms)\n", fg_engine_name(knob), (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart);
}

/* Before gpu_destroy: the GPU idle, generating off, the contexts gone, and
 * the swap chain released last (its last reference ends AMD's proxy). The
 * textures and the table pool go with the device. */
static void fg_stop(void)
{
    s_fg_asked = 0;
    if (s_fgm.pace_timer) CloseHandle(s_fgm.pace_timer);
    memset(&s_fgm, 0, sizeof s_fgm);
    mvs_free();
    if (s_fg.on || s_fg.fctx || s_fg.sctx) {   /* an engine's swap chain stands */
        if (s_fg.kind == FG_DLSS) {
            sl_stop();
            return;
        }
        if (s_rc_dev) wait_for_gpu();
        fg_lock();   /* (kept until the swap chain is gone: its destructor takes the context's mutex, as Present does) */
        if (s_rc_dev) fg_ctx_drop();
        if (s_fg.sctx) s_ffx.destroy(&s_fg.sctx, NULL);
        if (s_rc_dev) gpu_d3d12_swap_release(s_rc_dev, s_rc_swap);
        fg_unlock();
        memset(&s_fg, 0, sizeof s_fg);
    }
    if (s_sl.mod) {   /* (Streamline was started and the engine is another now, or none: it ends with the device still there) */
        if (s_rc_dev) wait_for_gpu();
        s_sl.shutdown();
        sl_unload();
    }
}

static void fg_tick(void) {}      /* (AMD's swap chain and Streamline's pace the made frames themselves) */
static int fg_wait_gpu(gpu_fence f, uint32_t ms) { return gpu_fence_wait(s_rc_dev, f, ms); }
static void fg_unshown(void) {}

#elif !defined(RC_FG_VK)   /* (RC_FG_VK: rsxc_fgvk.inc) */

static int fg_ran(int ran, const SceneCam* sc, int split)
{
    (void)sc; (void)split;
    return ran;
}
static int fg_ran_taa(int ran, const SceneCam* sc, const float* jit, const float* mv_m, int split)
{
    (void)sc; (void)jit; (void)mv_m; (void)split;
    return ran;
}
static void fg_split(int slot) { (void)slot; }
static int fg_hdr_pq_wanted(void) { return 0; }
static void mvs_note(u32 w, u32 h, int reset, int vel) { (void)w; (void)h; (void)reset; (void)vel; }
static int mvs_novel(void) { return 0; }
static void fg_tail(void) {}
static int fg_ui_wants(void) { return 0; }
static int fg_repaint_held(void) { return 0; }
static void fg_stop(void) {}
static int fg_start(void)
{
    static int said;
    if (ps3_env_int("RSX_FG", 0) >= 1 && !said++) printf("[FG] frame generation needs D3D12 on Windows: off\n");
    return 0;
}
static void fg_present_begin(int game_frame) { (void)game_frame; }
static void fg_present_end(void) {}
static void fg_resizing(void) {}
static void fg_resized(void) {}
static void fg_switch(void) {}
static void fg_tick(void) {}
static int fg_wait_gpu(gpu_fence f, uint32_t ms) { return gpu_fence_wait(s_rc_dev, f, ms); }
static void fg_unshown(void) {}

#endif

/* rsxc_fgvk.inc: RSX_FG on the Vulkan renderer (RC_FG_VK: FSR's on every platform, DLSS's on Windows and Linux).
 * Included after rsxc_dlss.inc (it uses DLSS's bridge, s_dl, where DLSS_VK is set); the entry points are rsxc_fg.inc's
 * (that file's stubs stand aside for these).
 *
 * The engines make frames without a swap chain of their own: the window's swap chain stays the renderer's, and the
 * pacing is ours. DLSS frame generation (RSX_FG=2) through the bridge's Vulkan half (des_dlssg_vk_*, one made frame
 * per call: 2x, or 3x and 4x where the card makes more, des_dlssg_vk_most); FSR 3.1's (RSX_FG=1, 2x) through AMD's
 * frame generation library with no swap chain of AMD's
 * (FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY: configure, prepare and the frame generation dispatch, all
 * ours, into M).
 *
 * A game frame with frame generation, at its present (fg_present_begin), on a command list of the pacer's own
 * (RC_FG_SLOTS of them, after the frames' and the overlay's):
 *   the window's image S holds the game's frame N, the overlay drawn over it: S is copied into W[k] (the game's frame,
 *   held); the engine makes the frame between N-1 and N into M from W[k], the depth and motion vectors the upscaler left
 *   (FSR's R32F depth copy, s_ffx.tex[2], or with TAA our own, and s_taa.tex[0]) and the HUD-less picture H
 *   (fg_split); M's picture
 *   rectangle is copied into S, and S is presented: the made frame shows first. W[k] is due half a game frame later
 *   (the game frames' spacing, smoothed): the idle tick between the game's frames (fg_tick, from rc_overlay_tick)
 *   copies it into the image the renderer took for its next frame, presents it and takes another one. A game frame
 *   that comes while W is still held shows W first (no game frame is ever dropped, only shown early).
 *   3x and 4x (DLSS's, the amount over 2): the n = amount - 1 frames between N-1 and N are made by n calls, one into
 *   M and the others into X[] (fgv_make_more, recorded right after the game frame's present, so the first made frame
 *   waits for none of them, and before the next frame's work changes the inputs). The tick shows X[0], X[1], then
 *   W[k], each a 1/amount of the game frames' spacing after the one before. A game frame that comes while made frames
 *   are still held drops them (they are between frames already past) and shows W first.
 * Frames with nothing to make from (no upscaler or TAA ran: menus, loading, a movie; TAA for DLSS's, as on D3D12) are
 * presented as they are.
 * The core's frame slot is never moved by the pacer's presents: they use none of its slots.
 *
 * Knobs: RSX_FG as on D3D12 (live). RSX_FG_LOG=1: a line every 600 game frames (made, shown late,
 * the spacing). RSX_FG_UNSHOWN=1 (a diagnostic): frames are made for frames that are not presented (a hidden
 * window, RSX_PRESENT=0), so made frames can be measured with nothing shown; RSX_FG_SHOT=<folder>[:<every>] then
 * writes the game frame before, the made frames (3x and 4x: two or three) and the game frame after as BMPs every
 * <every> made frames (default 60), 10 sets at most.
 */

#if defined(RC_FG_VK)

#include "rsxc_fg_auto.h"
#include "../../../runtime/platform/plat.h"   /* (fgv_wait: the thread's high-resolution timer) */

/* AMD's header, as it is (see rsxc_ffx.inc) */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#pragma clang diagnostic ignored "-Wunknown-pragmas"   /* (its warning push and pop are macros that the pragma does not expand) */
#endif
#include "ffx/framegeneration/include/ffx_framegeneration.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#define FGV_W    2                     /* the game frames held: the one shown late, and the next one's */
#define FGV_X    2                     /* the made frames after the first (4x: three made, M and X[0], X[1]) */
#define FGV_SLOT0 (2 * FRAME_COUNT)     /* the pacer's first command recorder */
enum { FGV_NONE, FGV_FSR, FGV_DLSS };

/* DLSS frame generation's calls (the bridge's Vulkan half: rsxc_dlss.inc's DLSS_VK, Windows and Linux). A Mac has no
 * DLSS: there RSX_FG=2 makes no frames (fgv_dlss_ready says why once) and its paths below are compiled out. */
typedef int  (*FgvCreateFn)(void*, unsigned, unsigned, unsigned);
#if defined(DLSS_VK)
typedef int  (*FgvEvalFn)(const DesDlssgVkEval*);
#else
typedef int  (*FgvEvalFn)(const void*);
#endif
typedef void (*FgvReleaseFn)(void);
typedef int  (*FgvMostFn)(void);

static struct {
    int            kind;               /* the engine RSX_FG asks for now (FGV_*) */
    int            dead;               /* the engine cannot run here: not tried again until RSX_FG changes */
    FgvCreateFn    create;
    FgvEvalFn      eval;
    FgvReleaseFn   release;
    FgvMostFn      most_fn;            /* (optional: a bridge from before 3x and 4x has none) */
    int            most;               /* DLSS's most (2 to 4), once it is ready; 0 before */
    int            feat;               /* DLSS's feature is there, for fw x fh and the format ffmt */
    u32            fw, fh;
    unsigned       ffmt;
    int            xfail;              /* it could not be made for xw x xh, xfmt: not again */
    u32            xw, xh;
    unsigned       xfmt;
    /* FSR's: AMD's context for the window's size cw x ch, the render size up to cmw x cmh, the flags and format */
    int            fsr_ok;             /* AMD's files are loaded, frame generation's with them */
    ffxContext     fctx;
    u32            cw, ch, cmw, cmh, cfl, cfmt;
    int            cxfail;             /* it could not be made for these: not again */
    u32            cxw, cxh, cxmw, cxmh, cxfl, cxfmt;
    uint64_t       fid;                /* the frame number AMD's calls take (one more for each frame made from) */
    int64_t        f_us;               /* the last of them (the frame time it is told) */
    struct {
        u32   w, h;
        float jx, jy, znear, zfar, fov;
        float pos[3], fwd[3], right[3], up[3];
        int   reset;
    }              fin;                /* this frame's camera and render size, for FSR */
    gpu_texture    dz;                 /* TAA's frames (FSR's frame generation only): the depth's R32F copy, ours */
    gpu_state      dzst;
    gpu_view       dz_rtv;
    u32            dzw, dzh;
    int            dzfail;
    gpu_texture    dtex;               /* this frame's depth for the engine: FSR's copy (s_ffx.tex[2]) or dz */
    gpu_state*     dsp;                /* its state */
    gpu_texture   w[FGV_W], m, hl;    /* the held game frames, the made frame, the HUD-less picture (window size) */
    gpu_state      wst[FGV_W], mst, hlst;
    gpu_texture    x[FGV_X];           /* the made frames after the first (3x, 4x; window size, made when first asked) */
    gpu_state      xst[FGV_X];
    gpu_box        xb;                 /* their picture rectangle (the rest is the game frame's: fgv_show_held) */
    int            xn, xtfail;         /* how many of them are there; they could not be made at this size */
    gpu_view       hl_rtv;
    u32            tw, th;
    gpu_format     tfmt;
    int            tfail;
    u32            tfw, tfh;
    gpu_format     tffmt;
    gpu_table_pool pool;               /* the HUD-less pass's table: T' at 0, nothing at 1 */
    int            pool_fail;
    u32            pool_src;
    /* this frame's inputs (fg_ran) */
    int            in;                 /* the next present has inputs */
#if defined(DLSS_VK)
    DesDlssgVkEval ev;                 /* filled but for cmd, backbuffer, out, hudless and the rectangle */
#endif
    float          pm[16], pmi[16];
    int            pvalid;
    u32            prw, prh;
    int64_t        in_us;
    int            hl_want, hl_ok;
    /* the pacer */
    int            pend;               /* W index + 1: the game frame held behind a made one */
    int            xpend, xnext;       /* the made frames in X still to show before W, and the next one's index */
    int            more;               /* the made frames this game frame (2 or 3) when X's are still to be made */
    int64_t        due_us;             /* the next held frame's time (X[xnext] while xpend, else W) */
    double         step_us;            /* the time between the shown frames (the game frames' spacing / amount) */
    int64_t        game_us;            /* the last game frame's present */
    double         gap_us;             /* the game frames' spacing, smoothed (0: none yet) */
    int64_t        made_us;            /* the last made frame */
    int            wi;                 /* the W the next game frame is held in */
    gpu_fence      sf[RC_FG_SLOTS];
    u32            si, sn;
    gpu_fence      mfence;             /* the made frames' last submit (the second queue's shows wait for it) */
    gpu_fence      wq2[FGV_W];         /* the second queue's last read of W[i] (GPU_CAP_QUEUE2) */
    gpu_fence      xq2[FGV_X];         /* ... and of X[i] */
    gpu_fence      q2last;             /* the second queue's last submit */
    /* NVIDIA Reflex (GPU_CAP_LOW_LATENCY, while DLSS frame generation runs): its mode and frame limit as set, the
     * frame's present id (the game frame's own present: the made frame's) and the markers given for it, the frames
     * whose present came under another id */
    uint64_t       rf_id;
    int            rf_on, rf_frame, rf_said;
    unsigned       rf_mode, rf_us, rf_marks, rf_miss;
    /* the amount (2x up to the engine's most, or none where 2x does not fit the display: Auto's rule, as D3D12's
     * fgm_update) and why none is made */
    volatile int   held;               /* 0 none, else 2 to 4 */
    volatile int   why;                /* FG_WHY_* (0: frames are made, or frame generation is off) */
    int            valid, knob, cand, said_amt, said_clamp, most_was;
    FgRate         rate;               /* the rate the game really draws at, with a frame rate cap (the 45 fps rule) */
    uint64_t       scene;              /* the game frames with inputs (frames made from them, or that could be) */
    int64_t        upd_us, cand_us;
    int            refresh_mhz, cap_mhz;
    unsigned       limit_us, keep_limit;   /* Auto, no cap, V-Sync on: the shown frames' time the drawn rate is held to */
    int            said_limit;
    int64_t        pace_last;          /* fgv_pace: the last game frame's present, as it held it */
    int            pace_valid;
    plat_timer     pace_timer;
    volatile uint64_t made_total, shown_total;   /* the menu's counter (rsxc_fg_generated_count, rsxc_fg_shown_count) */
    /* counts (RSX_FG_LOG) */
    u32            frames, made, late, ticked, fails, lines, xdrop;
    int64_t        lag_sum, lag_max;   /* how long after its time the tick showed a held frame */
    /* (RSX_FG_LOG: the last look at the held frame, and the game frames that came with one past its time) */
    int64_t        look_us, miss_since, miss_past;
    int            look_from;
    u32            miss_n, miss_from[4], tick_n[6];
    u64            w_gpu, w_acq, w_pres;
    int            said_aa, said_img, said_hdr, said_hl, said_files, said_cfg, said_prep;
    u32            shots, shot_n;
} s_fgv;

static int fgv_engine(void)
{
    const int v = ps3_env_int("RSX_FG", 0);
    return v < 1 ? FGV_NONE : v == 1 ? FGV_FSR : FGV_DLSS;
}

static int64_t fgv_us(void)
{
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    return f.QuadPart > 0 ? (int64_t)((double)q.QuadPart * 1e6 / (double)f.QuadPart) : 0;
}

static int fgv_hdr_knob(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_HDR", 1));
    return v;
}

/* HDR output keeps frames from being made: RSX_FG_HDR=0, or DLSS's while the swap chain is scRGB (it takes HDR10,
 * as on D3D12; FSR's takes both). */
static int fgv_hdr_blocks(void)
{
    if (!s_hdr.active) return 0;
    return !fgv_hdr_knob() || (s_fgv.kind == FGV_DLSS && !s_hdr.pq);
}

/* The FidelityFX surface format of the swap chain's images (and so of W, M and H), as D3D12's. */
static uint32_t fgv_ffx_format(void)
{
    return !s_hdr.active ? FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM
         : s_hdr.pq      ? FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM
                         : FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
}

static int fg_hdr_pq_wanted(void)
{
    return s_fgv.kind == FGV_DLSS && !s_fgv.dead && fgv_hdr_knob();
}

/* The inputs come from the temporal upscalers (FSR 3.1 or DLSS: RSX_AA=4, 5), and for FSR's frame generation from TAA
 * too (RSX_AA=3, as on D3D12). */
static int fgv_aa_ok(void)
{
    const int a = aa_mode();
    return a == 4 || a == 5 || (a == 3 && s_fgv.kind == FGV_FSR);
}

static int rc_display_refresh_mhz(void);   /* (rsxc_api.inc: the window's display) */
static int rc_display_mode_mhz(void);

/* A menu of our own UI (the F1 menu) is up: no frames are made until it closes, as on D3D12 (fgm_menu_up). */
static int fgv_menu_up(void)
{
    return s_overlay_on && s_overlay_repaint && repaint_knob();
}

static int fgv_knob(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_FG_MULT", 0));
    return v < 0 ? 0 : v;
}

/* The most the engine makes: FSR's 2x; DLSS's what the card makes (des_dlssg_vk_most). 2 until it is ready, and while
 * the images for the frames past the first could not be made at this size (fgv_x_images), so the amount, its pacing
 * and the menu all say what is made. */
static int fgv_most(void)
{
    return s_fgv.kind == FGV_DLSS && s_fgv.most >= 2 && !s_fgv.xtfail ? s_fgv.most : 2;
}

/* The amount, at a game frame, about every 100 ms and at once when the knob or the engine's most changes: D3D12's
 * rule (fgm_update). A fixed amount is that (the engine's most at the most); Auto is the most where the frame rate
 * cap times it fits the display, 3x and 4x only for a game that draws 45 fps or more (fg_auto_multiplier), a new pick
 * taking over once it has held 2 s. */
static void fgv_update(void)
{
    const int64_t now = fgv_us();
    const int knob = fgv_knob(), most = fgv_most();
    const int changed = !s_fgv.valid || knob != s_fgv.knob || most != s_fgv.most_was;
    if (!changed && now - s_fgv.upd_us < 100000) return;
    s_fgv.valid = 1;
    s_fgv.upd_us = now;
    s_fgv.knob = knob;
    s_fgv.most_was = most;
    if (knob >= 2) {
        s_fgv.held = knob < most ? knob : most;
        s_fgv.cand = s_fgv.held;
        s_fgv.cap_mhz = -1;
        s_fgv.limit_us = s_fgv.keep_limit = 0;
        memset(&s_fgv.rate, 0, sizeof s_fgv.rate);   /* (Auto's rate does not carry over: back to Auto, it starts fresh) */
        /* (DLSS: once the card has said, not before; fgv_x_images says its own) */
        if (knob > most && (s_fgv.kind != FGV_DLSS || (s_fgv.most >= 2 && !s_fgv.xtfail)) && !s_fgv.said_clamp++)
            printf("[FG] the most this engine makes on Vulkan is x%d: x%d runs as x%d\n", most, knob, most);
    } else {
        /* (the display: its mode unless the measured rate is a little over it, as on D3D12) */
        const int mode = rc_display_mode_mhz(), meas = rc_display_refresh_mhz();
        const int refresh = mode <= 0 ? meas : meas > mode && meas <= mode + mode / 100 ? meas : mode;
        const int cap = fg_cap_mhz(getenv("DES_FPS"), getenv("DES_VSYNC"), refresh, mode);
        if (cap > 0) fg_rate_step(&s_fgv.rate, now, s_fgv.scene);   /* (the rate the game really draws at, for the 45 fps rule) */
        else memset(&s_fgv.rate, 0, sizeof s_fgv.rate);
        const int cand = fg_auto_multiplier(refresh, cap, most, cap > 0 ? s_fgv.rate.rate_mhz : 0, s_fgv.held);
        s_fgv.refresh_mhz = refresh;
        s_fgv.cap_mhz = cap;
        if (changed || cand == s_fgv.held) {
            s_fgv.held = cand;
            s_fgv.cand = cand;
            s_fgv.cand_us = now;
        } else if (cand != s_fgv.cand) {
            s_fgv.cand = cand;
            s_fgv.cand_us = now;
        } else if (now - s_fgv.cand_us >= 2000000) {
            s_fgv.held = cand;
        }
        if (cap <= 0 && s_fgv.held >= 2) {   /* D3D12's hold (fgm_update), with V-Sync on only; 0.5% is the same rate */
            const unsigned lim = fg_auto_hold_us(refresh, getenv("DES_VSYNC")), was = s_fgv.keep_limit;
            if (!was || lim * 1000ull > was * 1005ull || lim * 1000ull < was * 995ull) s_fgv.keep_limit = lim;
            s_fgv.limit_us = s_fgv.keep_limit;
        } else {
            s_fgv.limit_us = s_fgv.keep_limit = 0;
        }
    }
    const int said = s_fgv.held + 1 + (knob >= 2 ? 100 : 0);
    if (said != s_fgv.said_amt || (int)s_fgv.limit_us != s_fgv.said_limit) {   /* (a quiet line: only when it changes) */
        s_fgv.said_amt = said;
        s_fgv.said_limit = (int)s_fgv.limit_us;
        char x[16];
        snprintf(x, sizeof x, "x%d", s_fgv.held);
        if (knob >= 2)
            printf("[FG] frame generation amount: %s (fixed)\n", x);
        else if (s_fgv.cap_mhz > 0)
            printf("[FG] frame generation amount: Auto %s (display %.2f Hz, frame rate cap %.2f fps%s)\n",
                   s_fgv.held ? x : "none", s_fgv.refresh_mhz / 1000.0, s_fgv.cap_mhz / 1000.0,
                   s_fgv.held ? "" : ": 2x does not fit the display");
        else {
            char hold[64];
            hold[0] = 0;
            if (s_fgv.limit_us)
                snprintf(hold, sizeof hold, ", drawn rate held to %.1f fps", 1.0e6 / ((double)s_fgv.limit_us * s_fgv.held));
            printf("[FG] frame generation amount: Auto %s (display %.2f Hz, no frame rate cap%s%s)\n",
                   s_fgv.held ? x : "none", s_fgv.refresh_mhz / 1000.0, hold,
                   s_fgv.held ? "" : ": 2x does not fit the display");
        }
    }
}

/* The batch's inputs are worth making (fg_ran, fg_ran_taa): frames are made now, or may be (as fgm_inputs_wanted). */
static int fgv_inputs_wanted(void)
{
    return !s_fgv.valid || (s_fgv.held >= 2 && !fgv_menu_up());
}

static int fg_ui_wants(void)
{
    return s_fgv.kind && !s_fgv.dead && fgv_aa_ok();
}

/* The overlay's repaints wait while frames are being made: the game's own presents are all there are. */
static int fg_repaint_held(void)
{
    return s_fgv.kind && s_fgv.made_us && fgv_us() - s_fgv.made_us < 250000;
}

static void mvs_note(u32 w, u32 h, int reset, int vel) { (void)w; (void)h; (void)reset; (void)vel; }
static int mvs_novel(void) { return 0; }

/* ---- DLSS frame generation's calls: the bridge DLSS loads, NGX started with frame generation available ---- */
#if !defined(DLSS_VK)
static int fgv_dlss_ready(void)
{
    if (!s_fgv.dead) {
        s_fgv.dead = 1;
        printf("[FG] DLSS frame generation needs an NVIDIA card, on Windows or Linux: no frames made\n");
    }
    return 0;
}
#else
/* The card's most (2 to 4), from the bridge (2 without the call). The bridge reads it once, when NGX starts. */
static void fgv_ask_most(void)
{
    int m = s_fgv.most_fn ? s_fgv.most_fn() : 2;
    if (m < 2) m = 2;
    if (m > FGV_X + 2) m = FGV_X + 2;
    s_fgv.most = m;
}

static int fgv_dlss_ready(void)
{
    if (s_fgv.eval) return 1;
    if (s_fgv.dead || !rc_be_dlss) return 0;
    void* const dev = gpu_native(s_rc_dev, GPU_NATIVE_DEVICE, 0);
    if (!dev || !dlss_bg_settle(0)) return 0;   /* (RSX_DLSS_BG: NVIDIA's start is still on its thread) */
    dlss_load(dev);   /* (its answer is upscaling's: frame generation's is s_dl.avail) */
    if (!s_dl.mod || !s_dl.up) {
        if (s_dl.load == -2) {
            s_fgv.dead = 1;
            printf("[FG] DLSS frame generation cannot start: %s\n", s_dl.why ? s_dl.why() : "no bridge");
        }
        return 0;   /* (-1: no files yet: looked for again as DLSS's load does) */
    }
    if (!(s_dl.avail & DES_DLSS_VK_FG)) {
        s_fgv.dead = 1;
        const int code = s_dl.why_code(DES_DLSS_VK_FG);
        printf("[FG] DLSS frame generation is not available here%s: no frames made\n",
               code == DES_DLSS_VK_WHY_DRIVER ? " (the graphics driver is too old)" :
               code == DES_DLSS_VK_WHY_GPU ? " (this graphics card does not support it)" : "");
        return 0;
    }
    {
        const char* need[32];
        void* const inst = gpu_native(s_rc_dev, GPU_NATIVE_INSTANCE, 0);
        void* const pd = gpu_native(s_rc_dev, GPU_NATIVE_ADAPTER, 0);
        const int nn = s_dl.dext(inst, pd, DES_DLSS_VK_FG, need, 32);
        for (int i = 0; i < nn; i++)
            if (!gpu_native(s_rc_dev, GPU_NATIVE_EXTENSION, (uintptr_t)need[i])) {
                s_fgv.dead = 1;
                printf("[FG] the Vulkan device was made without %s, which DLSS frame generation needs: no frames made\n",
                       need[i]);
                return 0;
            }
    }
    s_fgv.create = (FgvCreateFn)ffx_lib_sym(s_dl.mod, "des_dlssg_vk_create");
    s_fgv.eval = (FgvEvalFn)ffx_lib_sym(s_dl.mod, "des_dlssg_vk_eval");
    s_fgv.release = (FgvReleaseFn)ffx_lib_sym(s_dl.mod, "des_dlssg_vk_release");
    if (!s_fgv.create || !s_fgv.eval || !s_fgv.release) {
        s_fgv.create = NULL; s_fgv.eval = NULL; s_fgv.release = NULL;
        s_fgv.dead = 1;
        printf("[FG] the DLSS bridge has no frame generation calls: no frames made\n");
        return 0;
    }
    s_fgv.most_fn = (FgvMostFn)ffx_lib_sym(s_dl.mod, "des_dlssg_vk_most");
    fgv_ask_most();
    printf("[FG] DLSS frame generation on Vulkan: ready (up to x%d, paced by the renderer%s)\n", s_fgv.most,
           s_fgv.most_fn ? "" : "; this DLSS bridge was built before 3x and 4x");
    return 1;
}
#endif

/* ---- FSR frame generation's: AMD's files, as the upscaler loads them, with frame generation's library ---- */
static int fgv_fsr_ready(void)
{
    if (s_fgv.fsr_ok) return 1;
    if (s_fgv.dead) return 0;
    s_ffx.fg_want = 1;   /* (loaded before AMD's loader when it is loaded now) */
    if (!ffx_load()) {   /* (no files yet: looked for again as the upscaler's load does) */
        if (!s_fgv.said_files++) printf("[FG] no FidelityFX files: no frames made until they are there\n");
        return 0;
    }
    ffx_fg_load();
    if (!s_ffx.fg_dll || !ffx_fg_calls()) {
        s_fgv.dead = 1;
        printf("[FG] no FidelityFX frame generation library in %s: no frames made\n", s_ffx.dir_u8);
        return 0;
    }
    if (!ffx_vk_dev()) {
        s_fgv.dead = 1;
        printf("[FG] the Vulkan device cannot be handed to FidelityFX: no frames made\n");
        return 0;
    }
    s_fgv.fsr_ok = 1;
    printf("[FG] FSR 3.1 frame generation on Vulkan: ready (2x, paced by the renderer)\n");
    return 1;
}

static int fgv_ready(void)
{
    return s_fgv.kind == FGV_DLSS ? fgv_dlss_ready() : s_fgv.kind == FGV_FSR ? fgv_fsr_ready() : 0;
}

static void fgv_fsr_drop(void)
{
    if (!s_fgv.fctx) return;
    wait_for_gpu();
    s_ffx.fg_destroy(&s_fgv.fctx, NULL);
    s_fgv.fctx = NULL;
}

/* AMD's context for the window's size, this frame's render size, the far plane's kind and the format (made again
 * when one changes). 1 when it is there. */
static int fgv_fsr_context(void)
{
    const u32 dw = s_fgv.tw, dh = s_fgv.th, mw = s_fgv.fin.w, mh = s_fgv.fin.h;
    const u32 fl = s_fgv.fin.zfar > 0.0f ? 0u : (u32)FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;   /* (not inverted) */
    const u32 fmt = fgv_ffx_format();
    if (s_fgv.fctx) {
        if (s_fgv.cw == dw && s_fgv.ch == dh && s_fgv.cmw == mw && s_fgv.cmh == mh && s_fgv.cfl == fl && s_fgv.cfmt == fmt)
            return 1;
        fgv_fsr_drop();
    }
    if (s_fgv.cxfail && s_fgv.cxw == dw && s_fgv.cxh == dh && s_fgv.cxmw == mw && s_fgv.cxmh == mh &&
        s_fgv.cxfl == fl && s_fgv.cxfmt == fmt)
        return 0;
    void* const vdc = ffx_vk_dev();
    if (!vdc) return 0;
    s_fgv.cxfail = 1;   /* until it is made */
    s_fgv.cxw = dw; s_fgv.cxh = dh; s_fgv.cxmw = mw; s_fgv.cxmh = mh; s_fgv.cxfl = fl; s_fgv.cxfmt = fmt;
    struct ffxCreateContextDescFrameGeneration cd;
    struct ffxCreateContextDescFrameGenerationVersion vd;
    struct ffxCreateContextDescFrameGenerationHudless hd;
    struct ffxCreateBackendVKDesc bd;
    memset(&cd, 0, sizeof cd);
    memset(&vd, 0, sizeof vd);
    memset(&hd, 0, sizeof hd);
    memset(&bd, 0, sizeof bd);
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    cd.header.pNext = &vd.header;
    cd.flags = fl;
    cd.displaySize.width = dw;
    cd.displaySize.height = dh;
    cd.maxRenderSize.width = mw;
    cd.maxRenderSize.height = mh;
    cd.backBufferFormat = fmt;
    vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    vd.header.pNext = &hd.header;
    vd.version = FFX_FRAMEGENERATION_VERSION;
    hd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
    hd.header.pNext = &bd.header;
    hd.hudlessBackBufferFormat = fmt;   /* (H is encoded as the frame: fg_split's blit) */
    bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    bd.deviceContext = *(const VkDeviceContext*)vdc;
    ffxContext ctx = NULL;
    const ffxReturnCode_t rc = s_ffx.fg_create(&ctx, &cd.header, NULL);
    if (rc != FFX_API_RETURN_OK || !ctx) {
        printf("[FG] the frame generation context could not be made (code %u) for %ux%u, render size up to %ux%u\n",
               (unsigned)rc, dw, dh, mw, mh);
        return 0;
    }
    s_fgv.fctx = ctx;
    s_fgv.cw = dw; s_fgv.ch = dh; s_fgv.cmw = mw; s_fgv.cmh = mh; s_fgv.cfl = fl; s_fgv.cfmt = fmt;
    s_fgv.cxfail = 0;
    s_fgv.fin.reset = 1;   /* (a new context has no history) */
    printf("[FG] frame generation context made: display %ux%u, render size up to %ux%u%s%s\n", dw, dh, mw, mh,
           fl ? ", infinite far plane" : "", !s_hdr.active ? "" : s_hdr.pq ? ", HDR10" : ", scRGB");
    return 1;
}

static void fgv_perp(const float* v, const float* f, float* out)   /* (v less its part along f, normalized) */
{
    const float d = v[0] * f[0] + v[1] * f[1] + v[2] * f[2];
    float a[3];
    a[0] = v[0] - d * f[0]; a[1] = v[1] - d * f[1]; a[2] = v[2] - d * f[2];
    const float l = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (l > 1.0e-9f) { a[0] /= l; a[1] /= l; a[2] /= l; }
    out[0] = a[0]; out[1] = a[1]; out[2] = a[2];
}

/* FSR's frame: configure (the frame number, the HUD-less picture, the rectangle), prepare (depth, motion, camera)
 * and the frame generation dispatch from W[k] into M, on c (the images in the states fgv_make set). 1 when it ran. */
static int fgv_fsr_run(gpu_cmd* c, int k, const gpu_viewport* vp)
{
    const u32 fmt = s_fgv.cfmt, w = s_fgv.fin.w, h = s_fgv.fin.h;
    void* const r_w = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_fgv.w[k].id);
    void* const r_m = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_fgv.m.id);
    void* const r_d = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_fgv.dtex.id);
    void* const r_v = gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_taa.tex[0].id);
    void* const r_h = s_fgv.hl_ok ? gpu_native(s_rc_dev, GPU_NATIVE_TEXTURE, s_fgv.hl.id) : NULL;
    if (!r_w || !r_m || !r_d || !r_v) return 0;
    struct FfxApiRect2D rect;
    rect.left = (int32_t)vp->x;
    rect.top = (int32_t)vp->y;
    rect.width = (int32_t)vp->width;
    rect.height = (int32_t)vp->height;
    const int reset = s_fgv.fin.reset;
    s_fgv.fid++;

    struct ffxConfigureDescFrameGeneration cf;
    memset(&cf, 0, sizeof cf);
    cf.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cf.frameGenerationEnabled = true;
    cf.allowAsyncWorkloads = false;
    if (r_h)
        cf.HUDLessColor = ffx_res_as(r_h, fmt, s_fgv.tw, s_fgv.th, FFX_API_RESOURCE_USAGE_READ_ONLY,
                                     FFX_API_RESOURCE_STATE_COMMON);
    cf.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;   /* (no swap chain of AMD's: the dispatch is ours) */
    cf.onlyPresentGenerated = false;
    cf.generationRect = rect;
    cf.frameID = s_fgv.fid;
    ffxReturnCode_t rc = s_ffx.fg_configure(&s_fgv.fctx, &cf.header);
    if (rc != FFX_API_RETURN_OK) {
        if (s_fgv.said_cfg++ < 4) printf("[FG] configuring frame generation failed (code %u)\n", (unsigned)rc);
        return 0;
    }

    const int64_t now = fgv_us();
    float dt = s_fgv.f_us ? (float)(now - s_fgv.f_us) / 1000.0f : 33.3f;
    dt = dt < 1.0f ? 1.0f : dt > 100.0f ? 100.0f : dt;
    s_fgv.f_us = now;
    void* const vc = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)c);   /* (asked right before: the barriers are sent) */
    if (!vc) return 0;
    struct ffxDispatchDescFrameGenerationPrepareV2 pd;
    memset(&pd, 0, sizeof pd);
    pd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    pd.frameID = s_fgv.fid;
    pd.flags = 0;
    pd.commandList = vc;
    pd.renderSize.width = w;
    pd.renderSize.height = h;
    pd.jitterOffset.x = s_fgv.fin.jx;
    pd.jitterOffset.y = s_fgv.fin.jy;
    pd.motionVectorScale.x = (float)w;   /* (the stored vectors are UV deltas: in render pixels to AMD) */
    pd.motionVectorScale.y = (float)h;
    pd.frameTimeDelta = dt;
    pd.reset = reset ? true : false;
    pd.cameraNear = s_fgv.fin.znear;
    pd.cameraFar = s_fgv.fin.zfar > 0.0f ? s_fgv.fin.zfar : 1.0e9f;
    pd.cameraFovAngleVertical = s_fgv.fin.fov;
    pd.viewSpaceToMetersFactor = 1.0f;
    pd.depth = ffx_res_as(r_d, FFX_API_SURFACE_FORMAT_R32_FLOAT, w, h, FFX_API_RESOURCE_USAGE_READ_ONLY,
                          FFX_API_RESOURCE_STATE_COMMON);
    pd.motionVectors = ffx_res_as(r_v, FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, w, h, FFX_API_RESOURCE_USAGE_READ_ONLY,
                                  FFX_API_RESOURCE_STATE_COMMON);
    memcpy(pd.cameraPosition, s_fgv.fin.pos, sizeof pd.cameraPosition);
    memcpy(pd.cameraForward, s_fgv.fin.fwd, sizeof pd.cameraForward);
    memcpy(pd.cameraRight, s_fgv.fin.right, sizeof pd.cameraRight);
    memcpy(pd.cameraUp, s_fgv.fin.up, sizeof pd.cameraUp);
    rc = s_ffx.fg_dispatch(&s_fgv.fctx, &pd.header);
    if (rc != FFX_API_RETURN_OK) {
        if (s_fgv.said_prep++ < 4) printf("[FG] the prepare dispatch failed (code %u): no frame made\n", (unsigned)rc);
        return 0;
    }

    struct ffxDispatchDescFrameGeneration gd;
    memset(&gd, 0, sizeof gd);
    gd.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    gd.commandList = vc;
    gd.presentColor = ffx_res_as(r_w, fmt, s_fgv.tw, s_fgv.th, FFX_API_RESOURCE_USAGE_READ_ONLY,
                                 FFX_API_RESOURCE_STATE_COMMON);
    gd.outputs[0] = ffx_res_as(r_m, fmt, s_fgv.tw, s_fgv.th, FFX_API_RESOURCE_USAGE_UAV,
                               FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    gd.numGeneratedFrames = 1;
    gd.reset = reset ? true : false;
    /* (the encoding as D3D12's fg_cb tells it: scRGB 1.0 = 80 nits to AMD, PQ the peak in nits) */
    gd.backbufferTransferFunction = !s_hdr.active ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB
                                  : s_hdr.pq      ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                                                  : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB;
    gd.minMaxLuminance[0] = 0.0f;
    gd.minMaxLuminance[1] = !s_hdr.active ? 1000.0f : s_hdr.pq ? hdr_peak_nits() : hdr_peak_nits() * 80.0f / hdr_unit_nits();
    gd.generationRect = rect;
    gd.frameID = s_fgv.fid;
    rc = s_ffx.fg_dispatch(&s_fgv.fctx, &gd.header);
    if (rc != FFX_API_RETURN_OK) {
        if (s_fgv.fails++ < 4) printf("[FG] the frame generation dispatch failed (code %u)\n", (unsigned)rc);
        return 0;
    }
    return 1;
}

/* ---- the pacer's command lists ---- */
static gpu_cmd* fgv_cmd(void)
{
    const u32 i = s_fgv.sn++ % RC_FG_SLOTS;
    if (s_fgv.sf[i] && gpu_fence_wait(s_rc_dev, s_fgv.sf[i], 2000)) {
        printf("[FG] the GPU has not finished the pacer's work after 2 s\n");
        return NULL;
    }
    s_fgv.si = i;
    return gpu_cmd_begin(s_rc_dev, FGV_SLOT0 + i);
}

/* Every submit may touch the window's image: it waits for its acquire and lets its present wait (frame_cmd_submit).
 * queue 1: the second queue (fgv_q2), after `wait`. */
static gpu_fence fgv_submit_on(gpu_cmd* c, uint32_t queue, gpu_fence wait)
{
    gpu_submit_desc how;
    memset(&how, 0, sizeof how);
    how.swapchain = s_rc_swap;
    how.flags = GPU_SUBMIT_ACQUIRE_WAIT | GPU_SUBMIT_PRESENT_SIGNAL | GPU_SUBMIT_SIGNAL;
    how.queue = queue;
    how.wait = wait;
    gpu_cmd_end(s_rc_dev, c);
    return s_fgv.sf[s_fgv.si] = gpu_submit(s_rc_dev, &c, 1, &how);
}
static void fgv_submit(gpu_cmd* c) { fgv_submit_on(c, 0, 0); }

/* The held game frame shown from the second queue (GPU_CAP_QUEUE2; RSX_FG_QUEUE2=0 keeps one, a diagnostic): with one
 * queue its copy and present wait behind the next frame's work, and a GPU at its limit shows it right after the made
 * frame, however well it was timed. */
static int fgv_q2(void)
{
    static int k = -1;
    PS3_KNOB(k, ps3_env_int("RSX_FG_QUEUE2", 1));
    return k && s_rc_dev && (s_rc_dev->caps.bits & GPU_CAP_QUEUE2);
}

/* NVIDIA Reflex on Vulkan: the pacer's shows of held frames are no game frame's work. Their submits untagged (own),
 * the game frame's id again after. */
static void fgv_rf_own(int own)
{
    if (s_fgv.rf_on && s_fgv.rf_id)
        gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_SUBMIT_ID, own ? 0 : s_fgv.rf_id, 0, NULL);
}

/* W[i] about to be written on the first queue: the second queue's copy from it done (long done, as a rule). */
static void fgv_w_free(int i)
{
    if (!s_fgv.wq2[i]) return;
    gpu_fence_wait(s_rc_dev, s_fgv.wq2[i], 2000);
    s_fgv.wq2[i] = 0;
}
/* X[i] about to be written: likewise. */
static void fgv_x_free(int i)
{
    if (!s_fgv.xq2[i]) return;
    gpu_fence_wait(s_rc_dev, s_fgv.xq2[i], 2000);
    s_fgv.xq2[i] = 0;
}
static void fgv_q2_idle(void)
{
    for (int i = 0; i < FGV_W; i++) fgv_w_free(i);
    for (int i = 0; i < FGV_X; i++) fgv_x_free(i);
}

/* The X images go (the second queue's reads of them done). */
static void fgv_x_drop(void)
{
    for (int i = 0; i < FGV_X; i++) {
        fgv_x_free(i);
        rc_grave_tex(&s_fgv.x[i]);
    }
    s_fgv.xn = 0;
    s_fgv.xtfail = 0;
}

static void fgv_tex(gpu_cmd* c, gpu_texture t, gpu_state* st, gpu_state to)
{
    if (*st == to) return;
    gpu_cmd_barrier(c, t, *st, to);
    *st = to;
}

/* The window-sized images in the swap chain's format (made again when either changes). 1 when they are there. */
static int fgv_images(void)
{
    const u32 w = s_d3d.win_w, h = s_d3d.win_h;
    const gpu_format fmt = hdr_swap_format(s_hdr.active, s_hdr.pq);
    if (GPU_VALID(s_fgv.m) && s_fgv.tw == w && s_fgv.th == h && s_fgv.tfmt == fmt) return 1;
    if (s_fgv.tfail && s_fgv.tfw == w && s_fgv.tfh == h && s_fgv.tffmt == fmt) return 0;
    fgv_q2_idle();
    for (int i = 0; i < FGV_W; i++) rc_grave_tex(&s_fgv.w[i]);
    rc_grave_tex(&s_fgv.m);
    rc_grave_tex(&s_fgv.hl);
    fgv_x_drop();   /* (made again at the new size when asked) */
    s_fgv.hl_rtv.id = 0;
    s_fgv.pend = s_fgv.xpend = 0;
    s_fgv.tfail = 1;
    s_fgv.tfw = w; s_fgv.tfh = h; s_fgv.tffmt = fmt;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1; td.samples = 1;
    td.format = fmt;
    td.state = GPU_STATE_COMMON;
    td.use = GPU_USE_SAMPLED | GPU_USE_STORAGE | GPU_USE_COPY_SRC | GPU_USE_COPY_DST;
    for (int i = 0; i < FGV_W; i++) {
        s_fgv.w[i] = gpu_texture_create(s_rc_dev, &td);
        s_fgv.wst[i] = GPU_STATE_COMMON;
    }
    s_fgv.m = gpu_texture_create(s_rc_dev, &td);
    s_fgv.mst = GPU_STATE_COMMON;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED;
    td.clear_format = fmt;
    s_fgv.hl = gpu_texture_create(s_rc_dev, &td);
    s_fgv.hlst = GPU_STATE_COMMON;
    int ok = GPU_VALID(s_fgv.m) && GPU_VALID(s_fgv.hl);
    for (int i = 0; i < FGV_W; i++) ok = ok && GPU_VALID(s_fgv.w[i]);
    if (ok) {
        s_fgv.hl_rtv = rc_target_view(s_fgv.hl, GPU_VIEW_RTV, 0, 0);
        ok = s_fgv.hl_rtv.id != 0;
    }
    if (!ok) {
        fgv_q2_idle();
        for (int i = 0; i < FGV_W; i++) rc_grave_tex(&s_fgv.w[i]);
        rc_grave_tex(&s_fgv.m);
        rc_grave_tex(&s_fgv.hl);
        s_fgv.hl_rtv.id = 0;
        if (!s_fgv.said_img++) printf("[FG] no %ux%u images for frame generation: no frames made\n", w, h);
        return 0;
    }
    s_fgv.tw = w; s_fgv.th = h; s_fgv.tfmt = fmt;
    s_fgv.tfail = 0;
    printf("[FG] frame generation images made: %ux%u%s\n", w, h, !s_hdr.active ? "" : s_hdr.pq ? ", HDR10" : ", scRGB");
    return 1;
}

/* The X images for n made frames a game frame (n - 1 of them), as W and M are (fgv_images made those). 1 when they
 * are there; else the frames run as 2x (said once). DLSS's only: a Mac has none. */
#if defined(DLSS_VK)
static int fgv_x_images(int n)
{
    const int need = n - 1;
    if (need <= s_fgv.xn) return 1;
    if (s_fgv.xtfail) return 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = s_fgv.tw; td.height = s_fgv.th; td.layers = 1; td.mips = 1; td.samples = 1;
    td.format = s_fgv.tfmt;
    td.state = GPU_STATE_COMMON;
    td.use = GPU_USE_SAMPLED | GPU_USE_STORAGE | GPU_USE_COPY_SRC | GPU_USE_COPY_DST;
    for (int i = s_fgv.xn; i < need; i++) {
        s_fgv.x[i] = gpu_texture_create(s_rc_dev, &td);
        s_fgv.xst[i] = GPU_STATE_COMMON;
        if (!GPU_VALID(s_fgv.x[i])) {
            fgv_x_drop();
            s_fgv.xtfail = 1;   /* (until the size or the format changes: fgv_images drops them then) */
            printf("[FG] no %ux%u images for x%d frame generation: x2 instead\n", s_fgv.tw, s_fgv.th, n + 1);
            return 0;
        }
        s_fgv.xn = i + 1;
    }
    return 1;
}
#endif

/* DLSS's feature for the picture's size (its rectangle in the window: NGX takes the subrects at the size the
 * feature was made for, 0xBAD00005 otherwise) and the window's format, made on its own list (submitted and waited
 * for, as NGX asks). */
#if !defined(DLSS_VK)
static int fgv_feature(u32 w, u32 h) { (void)w; (void)h; return 0; }
#else
static int fgv_feature(u32 w, u32 h)
{
    const unsigned fmt = (unsigned)(uintptr_t)gpu_native(s_rc_dev, GPU_NATIVE_FORMAT, s_fgv.w[0].id);
    if (s_fgv.feat && s_fgv.fw == w && s_fgv.fh == h && s_fgv.ffmt == fmt) return 1;
    if (s_fgv.xfail && s_fgv.xw == w && s_fgv.xh == h && s_fgv.xfmt == fmt) return 0;
    if (s_fgv.feat) {
        wait_for_gpu();
        s_fgv.release();
        s_fgv.feat = 0;
    }
    s_fgv.xfail = 1;
    s_fgv.xw = w; s_fgv.xh = h; s_fgv.xfmt = fmt;
    gpu_cmd* const c = fgv_cmd();
    if (!c) return 0;
    void* const vc = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)c);
    const int ok = vc && s_fgv.create(vc, w, h, fmt);
    gpu_cmd_end(s_rc_dev, c);
    s_fgv.sf[s_fgv.si] = gpu_submit(s_rc_dev, &c, 1, NULL);
    gpu_fence_wait(s_rc_dev, gpu_signal(s_rc_dev), 2000);
    if (!ok) {
        printf("[FG] DLSS frame generation's feature could not be made at %ux%u: %s: no frames made\n", w, h,
               s_dl.why ? s_dl.why() : "?");
        return 0;
    }
    printf("[FG] DLSS frame generation's feature made: %ux%u (format %u)\n", w, h, fmt);
    s_fgv.feat = 1;
    s_fgv.fw = w; s_fgv.fh = h; s_fgv.ffmt = fmt;
    s_fgv.xfail = 0;
    s_fgv.pvalid = 0;   /* (a new feature has no history) */
    return 1;
}
#endif

static void fgv_m4mul(float* o, const float* a, const float* b)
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

#if defined(DLSS_VK)
static void fgv_m4t(float* o, const float* a)   /* (as NGX takes them, the D3D12 path's Streamline form: the transpose) */
{
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) o[c * 4 + r] = a[r * 4 + c];
}
#endif

static void fgv_m4id(float* o)
{
    memset(o, 0, 16 * sizeof *o);
    o[0] = o[5] = o[10] = o[15] = 1.0f;
}

/* After an upscaler ran (rf_vp_pass): the frame's camera, depth and motion for the present, as sl_inputs has them
 * on D3D12. split: the batch's UI split follows (fg_split draws the HUD-less picture there). */
static void fgv_rf_mark(unsigned m);   /* (below: NVIDIA Reflex's markers) */
static void fgv_inputs(const SceneCam* sc, const float* jo, int reset, int split)
{
    fgv_rf_mark(GPU_LATENCY_RENDER_START);   /* (Reflex: the frame's simulation done, its last part sent) */
    OffRT* const r = &s_d3d.off_rt[sc->t];
    const u32 w = r->hw, h = r->hh;
    if (!(sc->fx > 0.0f) || !(sc->fy > 0.0f) || !GPU_VALID(s_fgv.dtex) || !GPU_VALID(s_taa.tex[0])) return;
    float v2c[16], c2v[16], c2p[16], p2c[16];
    memset(v2c, 0, sizeof v2c);
    v2c[0] = sc->fx; v2c[2] = sc->cx;
    v2c[5] = sc->fy; v2c[6] = sc->cy;
    v2c[10] = sc->zk[1]; v2c[11] = -sc->zk[0];
    v2c[14] = 1.0f;
    double inv[16];
    if (!mv_inv4(v2c, inv)) return;
    for (int i = 0; i < 16; i++) c2v[i] = (float)inv[i];
#if defined(DLSS_VK)
    DesDlssgVkEval* const e = &s_fgv.ev;
    if (s_fgv.kind == FGV_DLSS &&
        (!dlss_vk_image(&e->depth, s_fgv.dtex, w, h) || !dlss_vk_image(&e->motion, s_taa.tex[0], w, h)))
        return;
#endif
    const int64_t now = fgv_us();
    const int gap = fg_gap(s_fgv.in_us, now);
    s_fgv.in_us = now;
    const int rs = reset || gap || !s_fgv.pvalid || s_fgv.prw != w || s_fgv.prh != h;
    if (rs) {
        fgv_m4id(c2p);
        fgv_m4id(p2c);
    } else {
        fgv_m4mul(c2p, s_fgv.pm, sc->mi);   /* this frame's clip -> a place -> the last frame's clip */
        fgv_m4mul(p2c, sc->m, s_fgv.pmi);   /* and back */
    }
    memcpy(s_fgv.pm, sc->m, sizeof s_fgv.pm);
    memcpy(s_fgv.pmi, sc->mi, sizeof s_fgv.pmi);
    s_fgv.pvalid = 1;
    s_fgv.prw = w;
    s_fgv.prh = h;
#if defined(DLSS_VK)
    e->size = sizeof *e;
    fgv_m4t(e->view_to_clip, v2c);
    fgv_m4t(e->clip_to_view, c2v);
    fgv_m4t(e->clip_to_prev_clip, c2p);
    fgv_m4t(e->prev_clip_to_clip, p2c);
    e->jit_x = jo[0];
    e->jit_y = jo[1];
    e->mv_x = 1.0f;   /* the stored vectors are UV deltas: 1 is the whole screen */
    e->mv_y = 1.0f;
    e->near_z = sc->znear;
    e->far_z = sc->zfar > 0.0f ? sc->zfar : 1.0e9f;
    e->fov_y = 2.0f * atanf(1.0f / sc->fy);
    e->aspect = sc->fy / sc->fx;
    e->depth_inverted = 0;
    e->hdr = s_hdr.active;
    e->reset = rs;
#else
    (void)c2v; (void)c2p; (void)p2c;   /* (a Mac: only FSR's below) */
#endif
    /* FSR's, as D3D12's fg_prepare has them (jitter as the upscaler got it, vectors scaled to render pixels there) */
    s_fgv.fin.w = w;
    s_fgv.fin.h = h;
    s_fgv.fin.jx = jo[0];
    s_fgv.fin.jy = jo[1];
    s_fgv.fin.znear = sc->znear;
    s_fgv.fin.zfar = sc->zfar;
    s_fgv.fin.fov = 2.0f * atanf(1.0f / sc->fy);
    memcpy(s_fgv.fin.pos, sc->pos, sizeof s_fgv.fin.pos);
    memcpy(s_fgv.fin.fwd, sc->fwd, sizeof s_fgv.fin.fwd);
    fgv_perp(sc->m + 0, sc->fwd, s_fgv.fin.right);
    fgv_perp(sc->m + 4, sc->fwd, s_fgv.fin.up);
    s_fgv.fin.reset = rs;
    s_fgv.in = 1;
    s_fgv.hl_ok = 0;
    s_fgv.hl_want = split && GPU_VALID(r->tex) &&
                    fg_hl_source_ok(r->dxgi == GPU_FORMAT_R8G8B8A8_UNORM, r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT, s_hdr.active);
}

static int fg_ran(int ran, const SceneCam* sc, int split)
{
    if (ran && s_fgv.kind && !s_fgv.dead && fgv_inputs_wanted()) {
        s_fgv.dtex = s_ffx.tex[2];   /* (FSR's and DLSS's runs both leave FSR's R32F copy of the depth) */
        s_fgv.dsp = &s_ffx.st[2];
        fgv_inputs(sc, s_ffx.last_jit, s_ffx.last_reset, split);
    }
    return ran;
}

/* Our R32F target for TAA's depth copy, at the render size (made again when it moves). 1 when it is there. */
static int fgv_dz(u32 w, u32 h)
{
    if (GPU_VALID(s_fgv.dz) && s_fgv.dzw == w && s_fgv.dzh == h) return 1;
    if (s_fgv.dzfail && s_fgv.dzw == w && s_fgv.dzh == h) return 0;
    s_fgv.dzw = w; s_fgv.dzh = h;
    s_fgv.dzfail = 1;   /* (until it is made) */
    if (!ffx_ready()) return 0;   /* (the depth copy's pipeline is FSR's) */
    rc_grave_tex(&s_fgv.dz);
    s_fgv.dz_rtv.id = 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1;
    td.format = GPU_FORMAT_R32_FLOAT;
    td.samples = 1;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED;
    td.state = GPU_STATE_RENDER_TARGET;
    td.clear_format = td.format;
    s_fgv.dz = gpu_texture_create(s_rc_dev, &td);
    if (!GPU_VALID(s_fgv.dz)) { printf("[FG] no %ux%u depth target for TAA's frames: none made from them\n", w, h); return 0; }
    s_fgv.dzst = td.state;
    gpu_view_desc rv;
    memset(&rv, 0, sizeof rv);
    rv.texture = s_fgv.dz;
    rv.kind = GPU_VIEW_RTV;
    s_fgv.dz_rtv = gpu_view_get(s_rc_dev, &rv);
    if (!s_fgv.dz_rtv.id) { rc_grave_tex(&s_fgv.dz); return 0; }
    s_fgv.dzfail = 0;
    return 1;
}

/* TAA's frame (RSX_AA=3, or an upscaler that could not run), FSR's frame generation only, as D3D12's taa_fg_motion and
 * fg_ran_taa: right after taa_run, pass 1 again in FSR's form into the motion target (TAA's resolve has finished with
 * it), and the depth's R32F copy into dz (FSR's pass), from the same table. jit: T's pixels, as the upscalers get it.
 * The caller binds the batch's state again, as after taa_run. DLSS's takes the upscalers' only. */
static int fg_ran_taa(int ran, const SceneCam* sc, const float* jit, const float* mv_m, int split)
{
    if (!ran || !s_fgv.kind || s_fgv.dead) return ran;
    if (s_fgv.kind != FGV_FSR) {
        if (!s_fgv.said_aa++)
            printf("[FG] DLSS frame generation on Vulkan needs an upscaler (FSR 3.1 or DLSS); not generating with TAA\n");
        return ran;
    }
    if (!fgv_inputs_wanted() || !fgv_fsr_ready()) return ran;   /* (no work for frames that are not made) */
    OffRT* const r = &s_d3d.off_rt[sc->t];
    if (sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) || !GPU_VALID(s_taa.tex[0]) || !fgv_dz(r->hw, r->hh)) return ran;
    gpu_cmd* const c = s_rc_cmd;
    const int vel = s_taa.fg_vel;
    const u32 at3 = smaa_srv();   /* (s_rf_par's: this batch's half) */
    const gpu_state zst = s_zeta[sc->z].st, vst = s_mvt.st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    if (vel) mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
    taa_motion_in(sc, vel, at3);
    float km[32];
    memset(km, 0, sizeof km);
    taa_motion_pass(sc, r, s_taa.fg_follow, vel, 4u, mv_m, at3, km);
    fgv_tex(c, s_fgv.dz, &s_fgv.dzst, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_fgv.dz_rtv, r->hw, r->hh, s_taa.lay3, s_ffx.dep, at3, km);
    zeta_transition(sc->z, zst);
    if (vel) mvt_state(c, vst);
    static const float zero2[2] = {0.0f, 0.0f};
    s_fgv.dtex = s_fgv.dz;
    s_fgv.dsp = &s_fgv.dzst;
    fgv_inputs(sc, jit ? jit : zero2, !s_taa.fg_follow, split);
    return ran;
}

/* After the UI split of a batch with inputs: T' scaled into H exactly as the frame is scaled into the window
 * (blit_draw), before any HUD draw lands, as on D3D12. The caller binds the batch's state again. */
static void fg_split(int slot)
{
    if (!s_fgv.in || !s_fgv.hl_want || !s_rc_have_image || fgv_hdr_blocks()) return;
    s_fgv.hl_want = 0;
    OffRT* const r = &s_d3d.off_rt[slot];
    if (!r->ui_in || !GPU_VALID(r->tex) || r->hw != s_d3d.host_w || r->hh != s_d3d.host_h ||
        !fg_hl_source_ok(r->dxgi == GPU_FORMAT_R8G8B8A8_UNORM, r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT, s_hdr.active)) {
        if (!s_fgv.said_hl++)
            printf("[FG] no HUD-less picture (the split's target is %ux%u, the display buffers %ux%u): the made frame "
                   "is made from the whole picture\n", r->hw, r->hh, s_d3d.host_w, s_d3d.host_h);
        return;
    }
    if (!fgv_images()) return;
    if (!GPU_VALID(s_fgv.pool)) {
        if (s_fgv.pool_fail) return;
        s_fgv.pool_fail = 1;
        gpu_table_pool_desc pd;
        memset(&pd, 0, sizeof pd);
        pd.kind = GPU_TABLE_TEX;
        pd.count = 2;   /* the copy, and nothing (the blit's layout binds two) */
        pd.nregions = 1;
        pd.region[0].first = 0; pd.region[0].tables = 1; pd.region[0].size = 2;
        s_fgv.pool = gpu_table_pool_create(s_rc_dev, &pd);
        if (!GPU_VALID(s_fgv.pool)) return;
        s_fgv.pool_fail = 0;
        gpu_view_desc none;
        blit_srv_none(&none);
        gpu_table_write_tex(s_rc_dev, s_fgv.pool, 1, &none);
    }
    if (s_fgv.pool_src != r->tex.id) {   /* T' is another texture: the table follows */
        if (s_fgv.pool_src) wait_for_gpu();   /* (frames in flight may be sampling the old one) */
        gpu_view_desc fr;
        memset(&fr, 0, sizeof fr);
        fr.kind = GPU_VIEW_SRV;
        fr.texture = r->tex;
        gpu_table_write_tex(s_rc_dev, s_fgv.pool, 0, &fr);
        s_fgv.pool_src = r->tex.id;
    }
    gpu_cmd* const c = s_rc_cmd;
    const gpu_state back = r->st;
    off_rt_transition(slot, GPU_STATE_PIXEL_SHADER_RESOURCE);
    fgv_tex(c, s_fgv.hl, &s_fgv.hlst, GPU_STATE_RENDER_TARGET);
    blit_draw(c, s_fgv.hl_rtv, s_fgv.pool, 0, -1);
    fgv_tex(c, s_fgv.hl, &s_fgv.hlst, GPU_STATE_COMMON);
    off_rt_transition(slot, back);
    gpu_cmd_set_table_pools(c, s_rc_srv_pool, s_rc_samp_pool);
    s_fgv.hl_ok = 1;
}

static void fg_tail(void) {}

/* The present's interval and flags, as swap_present has them for a game frame. */
static uint32_t fgv_interval(uint32_t* flags)
{
    static int vsync = -1;
    PS3_KNOB(vsync, ps3_env_int("RSX_VSYNC", 1));
    const int tear = !vsync && s_d3d.tearing;
    *flags = tear ? GPU_PRESENT_TEARING : 0;
    return tear ? 0u : vsync <= 1 ? 1u : vsync > 4 ? 4u : (uint32_t)vsync;
}

/* The image for the renderer's next frame, after a present of the pacer's (the frame slot stays: rc_acquire's
 * other half). */
static void fgv_take_image(void)
{
    gpu_texture img;
    s_rc_image = gpu_swap_acquire(s_rc_dev, s_rc_swap, &img);
    s_rc_have_image = GPU_VALID(img);
    if (s_rc_have_image) swap_follow(img);
}

/* Nothing held is shown any more (a resize, the window gone, frame generation stopping). */
static void fgv_unhold(void)
{
    s_fgv.pend = 0;
    s_fgv.xpend = 0;
}

/* The made frames still held are not shown: a game frame came first (they are between two frames already past). */
static void fgv_drop_x(void)
{
    s_fgv.xdrop += (u32)s_fgv.xpend;
    s_fgv.xpend = 0;
}

/* The next held frame (a made one in X while there are, else the game frame in W) into the window's image and
 * presented, and another image taken. save >= 0: the image holds the next game frame, which is held in W[save] first.
 * 1 when it was presented (and saved). */
static int64_t s_fgv_c_cmd, s_fgv_c_pres, s_fgv_c_acq;   /* (RSX_FG_LOG=2: the last show's parts) */
static int fgv_show_held(int save)
{
    const int j = s_fgv.xpend > 0 ? s_fgv.xnext : -1;
    const int p = s_fgv.pend - 1;
    if (j >= 0) {
        s_fgv.xpend--;
        s_fgv.xnext++;
        s_fgv.due_us += (int64_t)s_fgv.step_us;   /* (the next one: a step after this one's time) */
    } else {
        s_fgv.pend = 0;
    }
    if ((j < 0 && p < 0) || j >= s_fgv.xn || !s_rc_have_image) return 0;
    fgv_take_image();   /* (after the game frame's present none is held until the next frame's acquire, which comes
                         * after Reflex's sleep: a show there used the presented image, and its present failed. The
                         * one held otherwise) */
    if (!s_rc_have_image) return 0;
    const gpu_texture src = j >= 0 ? s_fgv.x[j] : s_fgv.w[p];
    gpu_state* const srcst = j >= 0 ? &s_fgv.xst[j] : &s_fgv.wst[p];
    const int64_t a0 = fgv_us();
    gpu_cmd* const c = fgv_cmd();
    s_fgv_c_cmd = fgv_us() - a0;
    if (!c) return 0;
    const gpu_texture S = s_rc_swap_image[s_rc_image];
    gpu_state sst = GPU_STATE_PRESENT;
    const int q2 = save < 0 && s_fgv.mfence && fgv_q2();   /* (save: the image holds the first queue's frame) */
    if (save >= 0) {
        fgv_w_free(save);
        fgv_tex(c, S, &sst, GPU_STATE_COPY_SOURCE);
        fgv_tex(c, s_fgv.w[save], &s_fgv.wst[save], GPU_STATE_COPY_DEST);
        gpu_cmd_copy_texture_whole(c, s_fgv.w[save], S);
    }
    fgv_tex(c, S, &sst, GPU_STATE_COPY_DEST);
    const int bars = j >= 0 && p >= 0;   /* (a made frame in X: the game frame's bars and what is over them first, as M has them) */
    if (bars) {
        fgv_tex(c, s_fgv.w[p], &s_fgv.wst[p], GPU_STATE_COPY_SOURCE);
        gpu_cmd_copy_texture_whole(c, S, s_fgv.w[p]);
    }
    fgv_tex(c, src, srcst, GPU_STATE_COPY_SOURCE);
    if (bars) gpu_cmd_copy_texture(c, S, 0, s_fgv.xb.left, s_fgv.xb.top, 0, src, 0, &s_fgv.xb);
    else gpu_cmd_copy_texture_whole(c, S, src);
    fgv_tex(c, S, &sst, GPU_STATE_PRESENT);
    fgv_rf_own(1);
    if (q2) {
        const gpu_fence f = fgv_submit_on(c, 1, s_fgv.mfence);
        s_fgv.q2last = f;
        if (j >= 0) s_fgv.xq2[j] = f;
        if (p >= 0 && (j < 0 || bars)) s_fgv.wq2[p] = f;
    } else {
        fgv_submit(c);
    }
    if (j >= 0) {
        s_fgv.made_total++;
        s_fgv.shown_total++;
    }
    uint32_t fl;
    const uint32_t iv = fgv_interval(&fl);
    if (q2) fl |= GPU_PRESENT_QUEUE2;
    const int64_t a1 = fgv_us();
    const double t0 = perf_now();
    gpu_swap_present(s_rc_dev, s_rc_swap, iv, fl);
    fgv_rf_own(0);
    rc_wait_note(RC_WAIT_PRESENT, t0);
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    s_last_present_qpc = q.QuadPart;
    const int64_t a2 = fgv_us();
    fgv_take_image();
    s_fgv_c_pres = a2 - a1;
    s_fgv_c_acq = fgv_us() - a2;
    return 1;
}

/* After shows that saved the window's image in W[k] (fgv_show_held(k)): the image taken last gets it back. */
static void fgv_keep_back(int k)
{
    if (!s_rc_have_image) return;
    gpu_cmd* const c = fgv_cmd();
    if (!c) return;
    const gpu_texture S = s_rc_swap_image[s_rc_image];
    gpu_state sst = GPU_STATE_PRESENT;
    fgv_tex(c, S, &sst, GPU_STATE_COPY_DEST);
    fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COPY_SOURCE);
    gpu_cmd_copy_texture_whole(c, S, s_fgv.w[k]);
    fgv_tex(c, S, &sst, GPU_STATE_PRESENT);
    fgv_submit(c);
}

/* The held game frame shown now (made frames still held before it are dropped: a game frame or a repaint came first),
 * before what the window's image holds (a game frame with nothing to make from, or a repaint), which is carried into
 * the image taken after it (through W[wi], the next one to be written anyway). */
static void fgv_show_held_keep(void)
{
    const int k = s_fgv.wi;
    fgv_drop_x();
    if (fgv_show_held(k)) fgv_keep_back(k);
}

/* RSX_FG_LOG=2 (a diagnostic): 240 game frames traced after the first 1200 that made a frame, printed at once (the
 * time, the spacing, whether the held frame was still there when the frame came and if before its time, and when the
 * tick showed it: how late, how long its present and acquire took, from where). */
#define FGV_TR 240
static struct { int64_t t; int gap, arrive, lag, cost, from, ccmd, cpres, cacq, mk; } s_fgv_tr[FGV_TR];
static int s_fgv_trn, s_fgv_tick_from;   /* (s_fgv_tick_from: 1 from a draw, 2 from fgv_pace) */
static u32 s_fgv_trskip;

static void fgv_trace_tick(int64_t lag, int64_t cost)
{
    if (s_fgv_trn <= 0 || s_fgv_trn > FGV_TR) return;
    s_fgv_tr[s_fgv_trn - 1].lag = (int)lag;
    s_fgv_tr[s_fgv_trn - 1].cost = (int)cost;
    s_fgv_tr[s_fgv_trn - 1].from = s_fgv_tick_from + 1;
    s_fgv_tr[s_fgv_trn - 1].ccmd = (int)s_fgv_c_cmd;
    s_fgv_tr[s_fgv_trn - 1].cpres = (int)s_fgv_c_pres;
    s_fgv_tr[s_fgv_trn - 1].cacq = (int)s_fgv_c_acq;
}

/* The held game frame once it is due: between the game's frames (rc_overlay_tick), and at each of its draws (the
 * render thread can spend most of a frame's time in them, where the idle tick never runs). Mid-frame is safe: the
 * frame only writes the window's image at its end (blit_to_window), and the pacer's command lists are its own. */
static int fgv_tick(void)   /* (1 when a held frame was shown) */
{
    if (!s_fgv.pend) return 0;   /* (set while anything is held: the made frames in X are before W) */
    const int64_t now = fgv_us();
    s_fgv.look_us = now;
    s_fgv.look_from = s_fgv_tick_from;
    if (now < s_fgv.due_us) return 0;
    if (s_rf_tid && GetCurrentThreadId() == s_rf_tid) return 0;   /* (RSX_RF_THREAD: a draw on the replay; the FIFO thread's tick shows it) */
    rf_join();   /* (RSX_RF_THREAD: the image and the slots are the replay's) */
    if (!s_fgv.pend) return 0;
    if (!knob_present() || s_session_locked || window_hidden()) {
        fgv_unhold();
        return 0;
    }
    s_fgv.ticked++;
    const int64_t lag = now - s_fgv.due_us;
    s_fgv.lag_sum += lag;
    if (lag > s_fgv.lag_max) s_fgv.lag_max = lag;
    s_fgv.tick_n[s_fgv_tick_from % 6]++;
    const int shown = fgv_show_held(-1);
    fgv_trace_tick(lag, fgv_us() - now);
    return shown;
}
static void fg_tick(void) { (void)fgv_tick(); }

/* batch_wait's wait for the GPU, with the held frame shown at its time from inside it. A frame the GPU holds up
 * spends most of its time here, where no draw or idle tick comes, and Reflex's sleep (which shows them otherwise)
 * can end long before they fall due. batch_wait runs mid-frame (where the draws tick) or after the present and the next image's
 * acquire (where the idle tick does), never between the frame's blit and its present. As gpu_fence_wait: 0 once
 * the GPU passed f. */
static int fg_wait_gpu(gpu_fence f, uint32_t ms)
{
    for (int k = 0; k < 4 && s_fgv.pend; k++) {   /* (the held frames of one game frame at most) */
        if (s_rf_tid && GetCurrentThreadId() == s_rf_tid) break;   /* (the replay thread's: the FIFO thread shows them) */
        int64_t d = s_fgv.due_us - fgv_us();
        if (d >= (int64_t)ms * 1000) break;
        if (d > 1500) {   /* (the wait's own wake-up is coarse: the last 0.5 to 1.5 ms polled) */
            const uint32_t w = (uint32_t)((d - 500) / 1000);
            if (!gpu_fence_wait(s_rc_dev, f, w)) return 0;   /* (the GPU first) */
        }
        while ((d = s_fgv.due_us - fgv_us()) > 0) {
            if (!gpu_fence_wait(s_rc_dev, f, 0)) return 0;
            YieldProcessor();
        }
        s_fgv_tick_from = 4;
        const int shown = fgv_tick();
        s_fgv_tick_from = 0;
        if (!shown) break;   /* (not shown: let go, or not this thread's) */
    }
    return gpu_fence_wait(s_rc_dev, f, ms);
}

/* Until t (fgv_us's clock): the thread's high-resolution timer for all but the last 1.5 ms, then a spin (fgm_pace's). */
static int64_t fgv_wait(int64_t t)
{
    const int64_t now = fgv_us();
    if (now >= t) return now;
    if (!plat_timer_is_open(&s_fgv.pace_timer)) plat_timer_open(&s_fgv.pace_timer);
    plat_sleep_precise(&s_fgv.pace_timer, plat_clock_now(), (uint64_t)(t - now), 1500, 1);
    return fgv_us();
}

/* The hold on the drawn rate (Auto with no cap, V-Sync on: fgm_pace's rule, for both engines, as no Reflex holds
 * DLSS's on Vulkan): before a game frame's present, a wait until the last one's time plus two of the shown frames'
 * time. The game frame held from the last one is shown at its time inside the wait (the window's image holds the new
 * game frame by now: fgv_show_held_keep carries it over). */
/* ---- NVIDIA Reflex on Vulkan (VK_NV_low_latency2), as D3D12's through Streamline: while DLSS frame generation runs,
 * RSX_FG_REFLEX 1 (Off acts as On: as D3D12) or 2 with boost; its frame limit holds the drawn rate (fgv_pace's job
 * otherwise). Per game frame: the sleep and SIM_START after the present, SIM_END and RENDER_START at the inputs,
 * RENDER_END and PRESENT_START before the present, PRESENT_END after it; all under the game frame's present id. */
static void fgv_rf_mark(unsigned m)
{
    if (!s_fgv.rf_on || !s_fgv.rf_id || (s_fgv.rf_marks & (1u << m))) return;
    for (unsigned i = 0; i <= m; i++)   /* (the ones before it it did not get: in order) */
        if (!(s_fgv.rf_marks & (1u << i))) {
            s_fgv.rf_marks |= 1u << i;
            gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_MARKER, i, s_fgv.rf_id, NULL);
        }
}

static void fgv_rf_off(void)
{
    if (!s_fgv.rf_on) return;
    s_fgv.rf_on = 0;
    s_fgv.rf_mode = s_fgv.rf_us = 0;
    gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_MODE, 0, 0, NULL);
    gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_SUBMIT_ID, 0, 0, NULL);
}

static void fgv_rf_apply(void)
{
    const int can = s_rc_dev && (s_rc_dev->caps.bits & GPU_CAP_LOW_LATENCY) && s_fgv.kind == FGV_DLSS && fgv_ready();
    if (!can) {
        fgv_rf_off();
        return;
    }
    static int knob = -1;
    PS3_KNOB(knob, ps3_env_int("RSX_FG_REFLEX", 1));
    const unsigned mode = knob < 2 ? 1u : 2u;
    const unsigned us = s_fgv.held >= 2 && !fgv_menu_up() ? s_fgv.limit_us : 0u;   /* (the menu repaints at the display's rate) */
    if (s_fgv.rf_on && mode == s_fgv.rf_mode && us == s_fgv.rf_us) return;
    if (gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_MODE, mode, us, NULL)) {
        if (!s_fgv.rf_said++) printf("[FG] NVIDIA Reflex could not be set on Vulkan\n");
        fgv_rf_off();
        return;
    }
    if (!s_fgv.rf_on)
        printf("[FG] NVIDIA Reflex on Vulkan: %s%s\n", mode == 2 ? "on with boost" : "on",
               knob <= 0 ? " (Off in the settings: on while DLSS frame generation runs, as on D3D12)" : "");
    /* The second queue's shows (the made frames, the held game frame) are none of Reflex's frames: once a device.
     * RSX_FG_VK_OOB=0 (a diagnostic) leaves them counted. */
    static int oob = -1;
    static gpu_device* oob_dev;
    PS3_KNOB(oob, ps3_env_int("RSX_FG_VK_OOB", 1));
    if (oob > 0 && fgv_q2() && oob_dev != s_rc_dev &&
        !gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_OUT_OF_BAND, 0, 0, NULL))
        oob_dev = s_rc_dev;
    s_fgv.rf_on = 1;
    s_fgv.rf_mode = mode;
    s_fgv.rf_us = us;
}

/* After the game frame's present: the next frame's id (its present comes after the held frames', when some are held),
 * Reflex's sleep, SIM_START. The sleep's wait is the renderer's: a held frame that falls due in it is shown then. */
static void fgv_rf_sleep(void)
{
    uint64_t next = 0;
    if (gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_NEXT_ID, 0, 0, &next)) return;
    s_fgv.rf_id = next + (uint64_t)(s_fgv.xpend > 0 ? s_fgv.xpend : 0) + (s_fgv.pend ? 1u : 0u);
    s_fgv.rf_marks = 0;
    gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_SUBMIT_ID, s_fgv.rf_id, 0, NULL);
    if (!gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_SLEEP, 0, 0, NULL)) {
        const int64_t end = fgv_us() + 100000;   /* (never longer than 100 ms) */
        for (;;) {
            const int64_t now = fgv_us();
            int64_t t = end - now;
            if (t <= 0) break;
            if (s_fgv.pend) {
                const int64_t d = s_fgv.due_us - now;
                if (d <= 0) {
                    s_fgv_tick_from = 2;
                    const int shown = fgv_tick();
                    s_fgv_tick_from = 0;
                    if (!shown) fgv_unhold();   /* (not shown: the window went; never twice) */
                    continue;
                }
                if (d < t) t = d > 1500 ? d - 1500 : 0;   /* (the last 1.5 ms polled: the wait's own wake-up is coarse) */
            }
            if (!gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_WAIT, (uint64_t)t, 0, NULL)) break;
        }
    }
    if (s_fgv.pend) {   /* (RSX_FG_LOG: the sleep's end is the last look it took) */
        s_fgv.look_us = fgv_us();
        s_fgv.look_from = 3;
    }
    fgv_rf_mark(GPU_LATENCY_SIM_START);
}

static void fgv_pace(void)
{
    const unsigned us = s_fgv.limit_us;
    if (!us || s_fgv.held < 2 || fgv_menu_up() || s_fgv.rf_on) {   /* (Reflex: its own frame limit) */
        s_fgv.pace_valid = 0;
        return;
    }
    int64_t now = fgv_us();
    const int64_t target = s_fgv.pace_last + (int64_t)s_fgv.held * (int64_t)us;   /* (the held shown frames' time) */
    if (s_fgv.pace_valid && now < target) {
        int saved = -1;   /* (the W the window's image, the new game frame, went into: it gets it back at the end) */
        while (s_fgv.pend && s_fgv.due_us < target && s_rc_have_image) {   /* (the made frames in X first, then W) */
            now = fgv_wait(s_fgv.due_us);
            if (!knob_present() || s_session_locked || window_hidden()) {
                fgv_unhold();
                break;
            }
            s_fgv.ticked++;
            s_fgv.tick_n[2]++;
            const int64_t lag = now - s_fgv.due_us;
            s_fgv.lag_sum += lag;
            if (lag > s_fgv.lag_max) s_fgv.lag_max = lag;
            const int save = saved < 0 ? s_fgv.wi : -1;
            if (fgv_show_held(save) && save >= 0) saved = save;
            s_fgv_tick_from = 2;
            fgv_trace_tick(lag, fgv_us() - now);
            s_fgv_tick_from = 0;
        }
        if (saved >= 0) fgv_keep_back(saved);
        now = fgv_wait(target);
        s_fgv.pace_last = target;
    } else {
        s_fgv.pace_last = now;   /* late (or the first): from now, no catching up */
    }
    s_fgv.pace_valid = 1;
}

/* RSX_FG_SHOT: the pictures of a made frame, as BMPs (the GPU is idle after each): the game frames before and after,
 * and the made one, with nx made after it (3x and 4x: X[0] as g2, X[1] as g3). */
static void fgv_shot(int prev, int cur, int nx)
{
    static char dir[260];
    static unsigned every = 60, gen = ~0u;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        const char* e = getenv("RSX_FG_SHOT");
        dir[0] = 0;
        if (e && *e) {
            snprintf(dir, sizeof dir, "%s", e);
            char* colon = strrchr(dir, ':');
            if (colon && colon > dir + 2 && colon[1] >= '0' && colon[1] <= '9') {   /* (not a drive's colon) */
                every = (unsigned)atoi(colon + 1);
                *colon = 0;
            }
            if (!every) every = 60;
        }
    }
    if (!dir[0] || s_fgv.shots >= 10 || ++s_fgv.shot_n % every) return;
    CreateDirectoryA(dir, NULL);
    char path[400];
    const u32 fi = s_d3d.frame_index;
    snprintf(path, sizeof path, "%s/fg_%02u_a.bmp", dir, s_fgv.shots);
    cap_readback_write(s_fgv.w[prev], s_fgv.tw, s_fgv.th, s_fgv.tfmt, s_fgv.wst[prev], fi, path);
    snprintf(path, sizeof path, "%s/fg_%02u_g.bmp", dir, s_fgv.shots);
    cap_readback_write(s_fgv.m, s_fgv.tw, s_fgv.th, s_fgv.tfmt, s_fgv.mst, fi, path);
    for (int i = 0; i < nx && i < s_fgv.xn; i++) {
        snprintf(path, sizeof path, "%s/fg_%02u_g%d.bmp", dir, s_fgv.shots, i + 2);
        cap_readback_write(s_fgv.x[i], s_fgv.tw, s_fgv.th, s_fgv.tfmt, s_fgv.xst[i], fi, path);
    }
    snprintf(path, sizeof path, "%s/fg_%02u_b.bmp", dir, s_fgv.shots);
    cap_readback_write(s_fgv.w[cur], s_fgv.tw, s_fgv.th, s_fgv.tfmt, s_fgv.wst[cur], fi, path);
    printf("[FG] made frame %u written to %s (a: the game frame before, g%s: made, in order, b: the game frame after)\n",
           s_fgv.shots, dir, nx >= 2 ? ", g2, g3" : nx == 1 ? ", g2" : "");
    s_fgv.shots++;
}

/* 3x and 4x (DLSS's): the made frames after the first, the game frame's calls 2 to n into X[0] to X[n-2], on a list
 * of their own. Right after the game frame's present (fg_present_end: the present waits for every submit before it on
 * the queue, so these would hold the first made frame back), and before the next frame's work changes the inputs,
 * which are the first call's. A call that fails ends them: the ones made are shown, the next frame starts afresh.
 * The made frames' count. */
static int fgv_make_more(void)
{
    const int n = s_fgv.more;
    s_fgv.more = 0;
    int got = 0;
#if defined(DLSS_VK)
    gpu_cmd* const c = n >= 2 && s_fgv.feat && s_fgv.xn >= n - 1 ? fgv_cmd() : NULL;
    if (c) {
        const int k = s_fgv.wi ^ 1;   /* (the game frame the first call made from: fgv_make moved wi on from it) */
        fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COMMON);   /* (in GENERAL, as fgv_make has them) */
        if (GPU_VALID(s_fgv.hl)) fgv_tex(c, s_fgv.hl, &s_fgv.hlst, GPU_STATE_COMMON);
        fgv_tex(c, s_fgv.dtex, s_fgv.dsp, GPU_STATE_COMMON);
        taa_state(c, 0, GPU_STATE_COMMON);
        gpu_fence xw = 0;   /* (X's shows on the second queue from the frame before: this submit waits for them on the
                             * GPU, through the second queue's last submit, which comes after them) */
        for (int i = 0; i < n - 1; i++) {
            if (s_fgv.xq2[i]) xw = s_fgv.q2last;
            s_fgv.xq2[i] = 0;
            fgv_tex(c, s_fgv.x[i], &s_fgv.xst[i], GPU_STATE_UNORDERED_ACCESS);
        }
        DesDlssgVkEval e = s_fgv.ev;   /* (the first call's, but for the output and the index) */
        e.cmd = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)c);   /* (asked right before: the barriers are sent) */
        e.reset = 0;
        for (int i = 2; e.cmd && i <= n; i++) {
            e.multi_index = (unsigned)i;
            if (!dlss_vk_image(&e.out, s_fgv.x[i - 2], s_fgv.tw, s_fgv.th) || !s_fgv.eval(&e)) {
                if (s_fgv.fails++ < 4)
                    printf("[FG] DLSS frame generation's made frame %d of %d did not run: %s\n", i, n,
                           s_dl.why ? s_dl.why() : "?");
                break;
            }
            got++;
        }
        gpu_cmd_end(s_rc_dev, c);
        gpu_submit_desc how;
        memset(&how, 0, sizeof how);
        how.flags = GPU_SUBMIT_SIGNAL;   /* (not the window's image: no acquire to wait for, no present to hold) */
        how.wait = xw;
        s_fgv.sf[s_fgv.si] = gpu_submit(s_rc_dev, &c, 1, &how);
        s_fgv.mfence = s_fgv.sf[s_fgv.si];   /* (the second queue's shows of X and W wait for these) */
        if (got < n - 1) s_fgv.pvalid = 0;
    }
#else
    (void)n;   /* (a Mac has no DLSS: never more than one) */
#endif
    if (s_fgv.xpend > got) s_fgv.xpend = got;   /* (the ones not made are not shown) */
    return got;
}

/* A game frame's present (show) or a frame not presented (RSX_FG_UNSHOWN, !show): the game frame held in W[k] and,
 * with inputs, the made frame in M (3x and 4x: the first of them; fgv_make_more the others, set in s_fgv.more);
 * shown: M's picture rectangle in the window's image. 1 when a frame was made. */
static int fgv_make(int show)
{
    if (s_fgv.more) fgv_make_more();   /* (not as a rule: fg_present_end made them. NGX's calls for a pair all run) */
    const int k = s_fgv.wi;
    fgv_w_free(k);
    const gpu_viewport vp = blit_viewport();
    int saved = 0;
    if (show && s_fgv.pend) {   /* (the last game frame is still held: shown first, the made frames before it dropped,
                                 * and this one held as it goes) */
        s_fgv.late++;
        fgv_drop_x();
        saved = fgv_show_held(k);
        if (!s_rc_have_image) return 0;
    }
    const int dl = s_fgv.kind == FGV_DLSS;
    if (!(dl ? fgv_feature((u32)vp.width, (u32)vp.height) : fgv_fsr_context())) {   /* (for the window's size now: made again when it moved) */
        if (saved) {   /* (the game frame back into the new image, as it is) */
            gpu_cmd* const c = fgv_cmd();
            if (!c) return 0;
            const gpu_texture S = s_rc_swap_image[s_rc_image];
            gpu_state sst = GPU_STATE_PRESENT;
            fgv_tex(c, S, &sst, GPU_STATE_COPY_DEST);
            fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COPY_SOURCE);
            gpu_cmd_copy_texture_whole(c, S, s_fgv.w[k]);
            fgv_tex(c, S, &sst, GPU_STATE_PRESENT);
            fgv_submit(c);
        }
        return 0;
    }
    gpu_cmd* const c = fgv_cmd();
    if (!c) return 0;
    const gpu_texture S = s_rc_swap_image[s_rc_image];
    gpu_state sst = GPU_STATE_PRESENT;
    if (!saved) {
        fgv_tex(c, S, &sst, GPU_STATE_COPY_SOURCE);
        fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COPY_DEST);
        gpu_cmd_copy_texture_whole(c, s_fgv.w[k], S);
    }
    /* every image in GENERAL, as NGX's Vulkan side takes them (AMD's: COMMON and UNORDERED_ACCESS are GENERAL to it) */
    fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COMMON);
    fgv_tex(c, s_fgv.m, &s_fgv.mst, GPU_STATE_UNORDERED_ACCESS);
    if (s_fgv.hl_ok) fgv_tex(c, s_fgv.hl, &s_fgv.hlst, GPU_STATE_COMMON);
    fgv_tex(c, s_fgv.dtex, s_fgv.dsp, GPU_STATE_COMMON);
    taa_state(c, 0, GPU_STATE_COMMON);
    int ok, rs, more = 0;
    if (dl) {
#if !defined(DLSS_VK)
        ok = rs = 0;   /* (not reached: fgv_feature answers 0 on a Mac) */
#else
        DesDlssgVkEval* const e = &s_fgv.ev;
        /* the frames made between the last game frame and this one: the amount less one where the X images are there
         * (a reset's call makes none to show, and NVIDIA's rule reads the reset at the first call only: one) */
        const int nm = s_fgv.held > 2 && !e->reset && fgv_x_images(s_fgv.held - 1) ? s_fgv.held - 1 : 1;
        e->multi_count = (unsigned)nm;
        e->multi_index = 1;
        ok = dlss_vk_image(&e->backbuffer, s_fgv.w[k], s_fgv.tw, s_fgv.th) &&
             dlss_vk_image(&e->out, s_fgv.m, s_fgv.tw, s_fgv.th);
        memset(&e->hudless, 0, sizeof e->hudless);
        if (ok && s_fgv.hl_ok) ok = dlss_vk_image(&e->hudless, s_fgv.hl, s_fgv.tw, s_fgv.th);
        e->rect_x = (unsigned)vp.x; e->rect_y = (unsigned)vp.y;
        e->rect_w = (unsigned)vp.width; e->rect_h = (unsigned)vp.height;
        if (ok) {
            e->cmd = gpu_native(s_rc_dev, GPU_NATIVE_CMD, (uintptr_t)c);   /* (asked right before: the barriers are sent) */
            ok = e->cmd && s_fgv.eval(e);
            if (!ok && s_fgv.fails++ < 4) printf("[FG] DLSS frame generation did not run: %s\n", s_dl.why ? s_dl.why() : "?");
        }
        rs = e->reset;
        if (ok && nm > 1) {   /* (the others after the present: fgv_make_more) */
            more = nm;
            s_fgv.xb.left = (unsigned)vp.x; s_fgv.xb.top = (unsigned)vp.y; s_fgv.xb.front = 0;
            s_fgv.xb.right = (unsigned)(vp.x + vp.width); s_fgv.xb.bottom = (unsigned)(vp.y + vp.height); s_fgv.xb.back = 1;
        }
#endif
    } else {
        rs = s_fgv.fin.reset;
        ok = fgv_fsr_run(c, k, &vp);
    }
    const int made = ok && !rs;   /* (a reset's call starts the history: nothing between two frames to show) */
    if (show) {
        if (made) {
            fgv_tex(c, s_fgv.m, &s_fgv.mst, GPU_STATE_COPY_SOURCE);
            fgv_tex(c, S, &sst, GPU_STATE_COPY_DEST);
            if (saved) {   /* (a new image: the bars from the game frame) */
                fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COPY_SOURCE);
                gpu_cmd_copy_texture_whole(c, S, s_fgv.w[k]);
            }
            gpu_box b;
            b.left = (unsigned)vp.x; b.top = (unsigned)vp.y; b.front = 0;
            b.right = (unsigned)(vp.x + vp.width); b.bottom = (unsigned)(vp.y + vp.height); b.back = 1;
            gpu_cmd_copy_texture(c, S, 0, b.left, b.top, 0, s_fgv.m, 0, &b);
        } else if (saved) {
            fgv_tex(c, S, &sst, GPU_STATE_COPY_DEST);
            fgv_tex(c, s_fgv.w[k], &s_fgv.wst[k], GPU_STATE_COPY_SOURCE);
            gpu_cmd_copy_texture_whole(c, S, s_fgv.w[k]);
        }
    }
    fgv_tex(c, S, &sst, GPU_STATE_PRESENT);
    fgv_submit(c);
    s_fgv.mfence = s_fgv.sf[s_fgv.si];
    s_fgv.more = more;
    if (made) {
        s_fgv.wi ^= 1;
        s_fgv.made++;
        s_fgv.made_us = fgv_us();
        if (show) {
            s_fgv.made_total++;
            s_fgv.shown_total++;
        }
    } else if (ok) {
        s_fgv.wi ^= 1;   /* (the history holds this one now) */
    }
    if (!show) {   /* (nothing shown: the others at once) */
        const int nx = s_fgv.more ? fgv_make_more() : 0;
        if (made) fgv_shot(k ^ 1, k, nx);
    }
    return made;
}

/* swap_present, before the game frame's present (or a repaint's): the frame made and shown first, the game frame
 * held for fg_tick. */
static void fg_present_begin(int game_frame)
{
    if (!s_fgv.kind) return;
    if (!game_frame) {   /* (a repaint: the held game frame first, then the repaint, carried into the image it took) */
        if (s_fgv.pend && s_rc_have_image) fgv_show_held_keep();
        if (fgv_menu_up()) s_fgv.why = FG_WHY_MENU;   /* (the menu opened while the game draws nothing: repaints only) */
        else if (s_fgv.why == FG_WHY_MENU) s_fgv.why = FG_WHY_NO_INPUTS;   /* (it closed, and the game has not drawn since) */
        return;
    }
    if (s_fgv.in) s_fgv.scene++;   /* (a game frame the upscaler drew: Auto's 45 fps rule counts these) */
    fgv_update();
    fgv_rf_apply();
    fgv_pace();
    s_fgv.rf_frame = s_fgv.rf_on;
    fgv_rf_mark(GPU_LATENCY_PRESENT_START);
    s_fgv.shown_total++;   /* (every game frame is shown: now, or held for the tick) */
    const int64_t now = fgv_us();
    if (s_fgv.pend && now >= s_fgv.due_us) {   /* (RSX_FG_LOG: held past its time, and no tick came to show it) */
        s_fgv.miss_n++;
        s_fgv.miss_since += now - s_fgv.look_us;
        s_fgv.miss_past += now - s_fgv.due_us;
        s_fgv.miss_from[s_fgv.look_from & 3]++;
    }
    if (s_fgv.game_us && now - s_fgv.game_us < FG_GAP_US) {
        const double d = (double)(now - s_fgv.game_us);
        s_fgv.gap_us = s_fgv.gap_us > 0.0 ? s_fgv.gap_us + (d - s_fgv.gap_us) * 0.125 : d;
    }
    s_fgv.game_us = now;
    s_fgv.frames++;
    const int in = s_fgv.in;
    s_fgv.in = 0;
    /* why none is made, in fg_why_pick's order (rsxc_up_rules.h); the engine first: it is not running here (yet) */
    const int why = !fgv_ready() ? FG_WHY_ENGINE
                  : fg_why_pick(fgv_hdr_blocks(), s_fgv.held, s_fgv.knob, fgv_menu_up(), fgv_aa_ok(), 1, !in);
    s_fgv.why = why;
    if (why == FG_WHY_HDR && in && !s_fgv.said_hdr++)
        printf("[FG] frame generation off while HDR output is scRGB or RSX_FG_HDR=0\n");
    const int gen = why == FG_WHY_NONE && in && s_rc_have_image && fgv_images();
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_FG_LOG", 0));
    if (lg >= 2 && gen && s_fgv_trn < FGV_TR && (s_fgv_trn > 0 || ++s_fgv_trskip > 1200)) {
        const int i = s_fgv_trn++;
        s_fgv_tr[i].t = now;
        s_fgv_tr[i].gap = i ? (int)(now - s_fgv_tr[i - 1].t) : 0;
        s_fgv_tr[i].arrive = !s_fgv.pend ? 0 : now < s_fgv.due_us ? 1 : 2;
        s_fgv_tr[i].lag = s_fgv_tr[i].cost = s_fgv_tr[i].from = 0;
        s_fgv_tr[i].ccmd = s_fgv_tr[i].cpres = s_fgv_tr[i].cacq = s_fgv_tr[i].mk = 0;
    } else if (s_fgv_trn == FGV_TR) {
        s_fgv_trn++;
        printf("[FG] trace: t_us gap_us arrive(0 shown before, 1 held and before its time, 2 held and past it) "
               "tick_lag_us tick_cost_us from(1 idle, 2 draw, 3 hold) cmd_us present_us acquire_us make_us\n");
        for (int i = 0; i < FGV_TR; i++)
            printf("[FG] tr %lld %d %d %d %d %d %d %d %d %d\n", (long long)(s_fgv_tr[i].t - s_fgv_tr[0].t),
                   s_fgv_tr[i].gap, s_fgv_tr[i].arrive, s_fgv_tr[i].lag, s_fgv_tr[i].cost, s_fgv_tr[i].from,
                   s_fgv_tr[i].ccmd, s_fgv_tr[i].cpres, s_fgv_tr[i].cacq, s_fgv_tr[i].mk);
    }
    int made = 0;
    if (gen) {
        const int64_t m0 = fgv_us();
        made = fgv_make(1);
        if (s_fgv_trn > 0 && s_fgv_trn <= FGV_TR) s_fgv_tr[s_fgv_trn - 1].mk = (int)(fgv_us() - m0);
    } else if (s_fgv.pend && s_rc_have_image) {   /* (no frame to make: the held one first, this one after it) */
        s_fgv.late++;
        fgv_show_held_keep();
    }
    s_fgv.hl_ok = 0;
    if (made) {   /* (M is shown now; the others made, X[0] and X[1], then the game frame W, each a step after the last) */
        const int n = s_fgv.more > 1 ? s_fgv.more : 1;
        s_fgv.pend = (s_fgv.wi ^ 1) + 1;   /* (fgv_make moved wi on from the one it held) */
        s_fgv.xpend = n - 1;               /* (fgv_make_more makes them, at the present's end) */
        s_fgv.xnext = 0;
        s_fgv.step_us = s_fgv.limit_us && s_fgv.pace_valid ? (double)s_fgv.limit_us   /* (held: one shown frame's time) */
                      : (s_fgv.gap_us > 0.0 ? s_fgv.gap_us : 33333.0) / (double)(n + 1);
        s_fgv.due_us = now + (int64_t)s_fgv.step_us;
    }
    if (s_fgv.rf_frame) {   /* (the present the id was kept for: another came first, a held frame shown late) */
        uint64_t next = 0;
        /* (the frame's id even when fewer presents came than counted on, made frames dropped: the ids skip) */
        gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_PRESENT_ID, s_fgv.rf_id, 0, NULL);
        if (!gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_NEXT_ID, 0, 0, &next) && next != s_fgv.rf_id) s_fgv.rf_miss++;
    }
    if (lg > 0 && s_fgv.frames >= 600 && s_fgv.lines < 200) {
        s_fgv.lines++;
        char rf[96], xd[64];
        uint64_t lt[2] = {0, 0};
        rf[0] = xd[0] = 0;
        if (s_fgv.rf_on && !gpu_swap_latency(s_rc_dev, s_rc_swap, GPU_LATENCY_TIMES, 0, 0, lt))
            snprintf(rf, sizeof rf, ", Reflex latency %.1f ms (GPU %.1f ms), ids missed %u", (double)lt[0] / 1000.0,
                     (double)lt[1] / 1000.0, s_fgv.rf_miss);
        if (s_fgv.held > 2 || s_fgv.xdrop)
            snprintf(xd, sizeof xd, ", x%d, made frames not shown (a game frame came first) %u", s_fgv.held, s_fgv.xdrop);
        printf("[FG] %u game frames: %u made, held frames shown by the tick %u (%.2f ms after their time on average, "
               "%.2f at most), early (a game frame came first) %u, game frame spacing %.2f ms%s%s\n", s_fgv.frames, s_fgv.made,
               s_fgv.ticked, s_fgv.ticked ? s_fgv.lag_sum / 1000.0 / s_fgv.ticked : 0.0, s_fgv.lag_max / 1000.0, s_fgv.late,
               s_fgv.gap_us / 1000.0, xd, rf);
        {   /* (the held frames no tick came for: when the last look was, from where; the thread's waits a game frame) */
            const rsx_waits* const w = rc_waits_mine();
            const double fr = (double)s_fgv.frames, mn = s_fgv.miss_n ? (double)s_fgv.miss_n : 1.0;
            printf("[FG] shown by the tick from idle %u, draw %u, hold %u, GPU wait %u, replay %u; held past their time "
                   "at the next game frame %u (the last look %.2f ms before it, %.2f ms past their time; from idle %u, "
                   "draw %u, hold %u, Reflex's sleep end %u); the thread's waits a game frame: GPU %.2f ms, acquire "
                   "%.2f, present %.2f\n", s_fgv.tick_n[0], s_fgv.tick_n[1], s_fgv.tick_n[2], s_fgv.tick_n[4],
                   s_fgv.tick_n[5], s_fgv.miss_n, s_fgv.miss_since / 1000.0 / mn,
                   s_fgv.miss_past / 1000.0 / mn, s_fgv.miss_from[0], s_fgv.miss_from[1], s_fgv.miss_from[2],
                   s_fgv.miss_from[3], (double)(w->gpu_us - s_fgv.w_gpu) / 1000.0 / fr,
                   (double)(w->acquire_us - s_fgv.w_acq) / 1000.0 / fr, (double)(w->present_us - s_fgv.w_pres) / 1000.0 / fr);
            memset(s_fgv.tick_n, 0, sizeof s_fgv.tick_n);
            s_fgv.w_gpu = w->gpu_us;
            s_fgv.w_acq = w->acquire_us;
            s_fgv.w_pres = w->present_us;
            s_fgv.miss_n = 0;
            s_fgv.miss_since = s_fgv.miss_past = 0;
            memset(s_fgv.miss_from, 0, sizeof s_fgv.miss_from);
        }
        s_fgv.rf_miss = 0;
        s_fgv.xdrop = 0;
        s_fgv.frames = s_fgv.made = s_fgv.ticked = s_fgv.late = 0;
        s_fgv.lag_sum = s_fgv.lag_max = 0;
    }
}

/* After the present: 3x and 4x's other made frames (so the one just presented waits for none of them), then Reflex's
 * end of the frame. */
static void fg_present_end(void)
{
    const int rf = s_fgv.rf_frame;
    s_fgv.rf_frame = 0;
    if (rf) fgv_rf_mark(GPU_LATENCY_PRESENT_END);
    if (s_fgv.more) fgv_make_more();
    if (rf && s_fgv.rf_on) fgv_rf_sleep();
}

/* A frame that is not presented (the frame end, a hidden window or RSX_PRESENT=0): with RSX_FG_UNSHOWN=1 the frame
 * is made anyway (nothing shown), for RSX_FG_SHOT and the numbers. */
static void fg_unshown(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_FG_UNSHOWN", 0));
    const int in = s_fgv.in;
    s_fgv.in = 0;
    fgv_unhold();
    if (in) s_fgv.scene++;   /* (as fg_present_begin) */
    if (on <= 0) return;
    fgv_update();   /* (the amount's rule as shown frames have it: Auto may say none) */
    const int why = !fgv_ready() ? FG_WHY_ENGINE
                  : fg_why_pick(fgv_hdr_blocks(), s_fgv.held, s_fgv.knob, fgv_menu_up(), fgv_aa_ok(), 1, !in);
    s_fgv.why = why;
    if (why != FG_WHY_NONE || !in || !s_rc_have_image || !fgv_images()) return;
    fgv_make(0);
}

static void fgv_drop(void)
{
    fgv_unhold();
    s_fgv.more = 0;   /* (the feature goes: its calls for the last pair with it) */
    s_fgv.in = 0;
    if (s_fgv.feat) {
        wait_for_gpu();
        s_fgv.release();
        s_fgv.feat = 0;
    }
    fgv_fsr_drop();
    s_fgv.xfail = 0;
    s_fgv.cxfail = 0;
    s_fgv.fid = 0;
    s_fgv.pvalid = 0;
}

static void fg_resizing(void) { fgv_unhold(); }    /* (the held frames are the old size's: dropped) */
static void fg_resized(void) {}                     /* (the images and the feature follow at the next frame) */

/* RSX_FG, live (swap_resize, between frames): another engine drops the running one's feature. */
static void fg_switch(void)
{
    const int k = fgv_engine();
    if (k == s_fgv.kind) return;
    if (s_fgv.kind) fgv_drop();
    s_fgv.kind = k;
    s_fgv.dead = 0;
    s_fgv.said_aa = 0;
    s_fgv.made_us = 0;
    s_fgv.valid = 0;   /* (the amount again, at once) */
    s_fgv.held = 0;
    s_fgv.most_was = 0;
    memset(&s_fgv.rate, 0, sizeof s_fgv.rate);
    s_fgv.why = FG_WHY_NONE;
    s_fgv.said_amt = 0;
    s_fgv.said_clamp = 0;
    if (k) printf("[FG] RSX_FG=%d: %s frame generation asked for (Vulkan)\n", k == FGV_DLSS ? 2 : 1,
                  k == FGV_DLSS ? "DLSS" : "FSR");
    /* Two presents a game frame: with the two images of FRAME_COUNT each present waits for the one before last to let
     * its image go (2.5 ms a present on average with V-Sync off, measured), so a third image while frame generation
     * runs, as AMD's and NVIDIA's swap chains have. RSX_FG_VK_IMAGES (a diagnostic): another count. */
    static int imgs = -1;
    PS3_KNOB(imgs, ps3_env_int("RSX_FG_VK_IMAGES", 3));
    if (s_rc_dev && GPU_VALID(s_rc_swap))
        gpu_swap_images(s_rc_dev, s_rc_swap, k ? (uint32_t)(imgs >= 2 ? imgs : 2) : (uint32_t)FRAME_COUNT);
}

static int fg_start(void)
{
    fg_switch();
    return 0;
}

/* rc_release_device, the GPU idle: the feature goes before NGX does (dlss_shutdown). */
static void fg_stop(void)
{
    fgv_rf_off();
    if (s_fgv.feat && s_fgv.release) s_fgv.release();
    s_fgv.feat = 0;
    if (s_fgv.fctx && s_ffx.fg_destroy) s_ffx.fg_destroy(&s_fgv.fctx, NULL);   /* (before AMD's files go) */
    s_fgv.fctx = NULL;
    s_fgv.fsr_ok = 0;
    s_fgv.cxfail = 0;
    s_fgv.fid = 0;
    s_fgv.create = NULL; s_fgv.eval = NULL; s_fgv.release = NULL;
    s_fgv.most_fn = NULL;
    s_fgv.most = s_fgv.most_was = 0;
    s_fgv.more = 0;
    fgv_q2_idle();
    fgv_x_drop();
    for (int i = 0; i < FGV_W; i++) rc_grave_tex(&s_fgv.w[i]);
    rc_grave_tex(&s_fgv.m);
    rc_grave_tex(&s_fgv.hl);
    s_fgv.hl_rtv.id = 0;
    rc_grave_tex(&s_fgv.dz);
    s_fgv.dz_rtv.id = 0;
    s_fgv.dzw = s_fgv.dzh = 0;
    s_fgv.dzfail = 0;
    s_fgv.dtex.id = 0;
    s_fgv.dsp = NULL;
    s_fgv.pool.id = 0;
    s_fgv.pool_fail = 0;
    s_fgv.pool_src = 0;
    s_fgv.tfail = 0;
    s_fgv.tw = s_fgv.th = 0;
    fgv_unhold();
    s_fgv.in = 0;
    s_fgv.kind = 0;
    s_fgv.dead = 0;
    memset(s_fgv.sf, 0, sizeof s_fgv.sf);
}

/* ---- For the menu and the frame rate counter, as D3D12's (rsxc_fg.inc): this renderer's copies, which rsx_out.c
 * asks while the Vulkan renderer runs (RC_FG_NAME: rsxc_fg_*_vk). Any thread. ---- */
uint64_t RC_FG_NAME(rsxc_fg_generated_count)(void);
uint64_t RC_FG_NAME(rsxc_fg_shown_count)(void);
int RC_FG_NAME(rsxc_fg_dlss_most)(void);
int RC_FG_NAME(rsxc_fg_auto_pick)(void);
int RC_FG_NAME(rsxc_fg_why)(void);
int RC_FG_NAME(rsxc_fg_maker)(void);
int RC_FG_NAME(rsxc_fg_counter_line)(char* out, int n, int base_fps);

uint64_t RC_FG_NAME(rsxc_fg_generated_count)(void) { return s_fgv.made_total; }
uint64_t RC_FG_NAME(rsxc_fg_shown_count)(void) { return s_fgv.shown_total; }
int RC_FG_NAME(rsxc_fg_dlss_most)(void) { return s_fgv.kind == FGV_DLSS && s_fgv.create && !s_fgv.dead ? fgv_most() : 0; }
int RC_FG_NAME(rsxc_fg_auto_pick)(void) { return s_fgv.kind && !s_fgv.dead ? s_fgv.held : 0; }
int RC_FG_NAME(rsxc_fg_why)(void) { return s_fgv.kind ? s_fgv.why : FG_WHY_NONE; }
int RC_FG_NAME(rsxc_fg_maker)(void) { return fgv_engine(); }   /* (FGV_* are FG_MAKER_*'s values) */
int RC_FG_NAME(rsxc_fg_counter_line)(char* out, int n, int base_fps)
{
    if (!out || n <= 0) return 0;
    const int maker = fgv_engine();
    return fg_counter_text(out, (size_t)n, maker, maker ? RC_FG_NAME(rsxc_fg_why)() : FG_WHY_NONE,
                           RC_FG_NAME(rsxc_fg_auto_pick)(), base_fps, s_fgv.refresh_mhz);
}

#if !defined(_WIN32)
/* The rules' words and the Frame generation row's rule, as D3D12's file has them (on Windows that copy serves both
 * renderers; here this is the only one). */
const char* rsxc_fg_why_text(int why);
int rsxc_up_rule_fg_why(int maker, int aa, int hdr_blocks);
const char* rsxc_fg_why_text(int why) { return fg_why_text(why); }
int rsxc_up_rule_fg_why(int maker, int aa, int hdr_blocks) { return upr_fg_rule(maker, aa, hdr_blocks); }
#endif

#endif /* RC_FG_VK */

/* RSX_UPSCALE: the 3D picture below the window's size, brought up by FSR 3.1,
 * DLSS or the UI split's own scaler (docs: the port's docs/194 item 14).
 *
 * RSX_UPSCALE=<pct> (live): the 3D picture's size as a percent of the UI's
 * (the window's picture, ui_display_dims). Unset, 0 or 100: off, and nothing
 * here runs (every frame as before). 25..99: on (1..24 count as 25). It
 * works with RSX_AA 3, 4 and 5 (TAA, FSR, DLAA/DLSS) and does nothing with
 * another value. On:
 *  - the UI split is on (rsxc_ui.inc), in window mode as RSX_UI_RES=1, or at
 *    RSX_UI_RES's fixed size when it names one;
 *  - the render scale is derived: the UI's height times pct, over the guest
 *    frame's height (rsx_scale_wanted: RSX_SCALE is not read). It follows the
 *    UI size the display buffers are at (ui_res_apply: the held size), so a
 *    drag-resize remakes the targets once, as the UI's do;
 *  - RSX_AA=4 and 5 write the upscaled picture at the UI's size: FSR's and
 *    DLSS's render size is T's size and their output the UI's. Where it lands
 *    is explained at up_land (rsxc_ffx.inc); jit_apply's sequence has FSR's
 *    length (up_phases); the mipmapped textures of the scene are read at the
 *    level of the UI's size (up_lod_pct);
 *  - RSX_AA=3 runs TAA at T's size as before, and the split's scaler (bilinear,
 *    or Catmull-Rom with RSX_OUTFILTER=1) brings it up: no TAAU.
 * RSX_UPSCALE_BIAS=<float> (live, default 0, tests): an extra mipmap bias, in
 * stops, added to the scene's; RSX_UPSCALE_LOG=0 stops the [UPSCALE] lines. */

#include "rsxc_up_rules.h"

#define UP_PCT_MIN 25
#define UP_PHASES_MAX 128   /* (25% gives 128) */

static int up_parse(void)
{
    const int p = ps3_env_int("RSX_UPSCALE", 0);
    return p <= 0 || p >= 100 ? 0 : p < UP_PCT_MIN ? UP_PCT_MIN : p;
}
static int knob_upscale(void) { static int v = -1; PS3_KNOB(v, up_parse()); return v; }

/* RSX_SHARPEN=<0..100> (live; unset, empty or "default": -1): the sharpening pass after the upscaler or AA engine
 * (rsxc_sharp.inc). -1 leaves every engine as it is (FSR's own RCAS at RSX_FFX_SHARP's default, TAA's one-stop pass,
 * none for DLSS); 0..100 turns the engines' own sharpening off and sharpens once at that strength, 0 not at all. */
static int shp_parse(void)
{
    const char* e = getenv("RSX_SHARPEN");
    if (!e || !*e || !strcmp(e, "default")) return -1;
    const int p = atoi(e);
    return p < 0 ? 0 : p > 100 ? 100 : p;
}
static int shp_pct(void) { static int v = -1; PS3_KNOB(v, shp_parse()); return v; }
/* Set by rf_vp_pass before the engine runs (shp_plan, rsxc_sharp.inc): this batch's sharpening is the pass's, so the
 * engines (TAA's pass, FSR's RCAS) leave theirs off. 0 where the pass cannot run: they sharpen as they do by default. */
static int s_shp_go;

/* Why the upscaler RSX_AA names (4 FSR, 5 DLSS) is not running (UP_WHY_*, rsxc_up_rules.h): set where it fails,
 * cleared when it ran (ffx_run, dlss_run); rsxc_up_why (rsxc_dlss.inc) tells a menu, rsxc_up_why_text the words. TAA
 * runs in its place. */
static volatile int s_up_why_fsr, s_up_why_dlss;

/* On: the knob, with an AA mode that has a temporal pass (taa_wants: 3, 4, 5, and not at present). */
static int up_on(void) { return knob_upscale() > 0 && taa_wants(); }

/* The percent in use: the knob's, but DLSS goes down to Ultra Performance
 * (3x) and no further, so 25..32 is 33 with it (said once by up_batch; upr_pct, rsxc_up_rules.h). */
static int up_pct(void) { return upr_pct(knob_upscale(), aa_mode(), rc_be_dlss); }
static int up_engine_ok(void);   /* (rsxc_dlss.inc: FSR or DLSS, the one RSX_AA names, can run) */
static void up_forget(void);     /* (rsxc_dlss.inc: the upscalers' history starts again) */
static int up_engine_tried(void); /* (rsxc_dlss.inc: its DLL's load has been tried) */

/* The UI size the display buffers are at, 0 until they are (ui_res_apply tells). */
static u32 s_up_ui_w, s_up_ui_h;
static void up_ui_known(void)
{
    s_up_ui_w = ui_on() ? s_d3d.host_w : 0u;
    s_up_ui_h = ui_on() ? s_d3d.host_h : 0u;
}

/* The scale (percent of the guest frame, as RSX_SCALE) the targets are made at:
 * the UI's size over the guest's on the axis where it is larger (the height
 * for a 16:9 UI, the width for 21:9), times the percent; so on that axis the
 * render size is pct of the UI's, and the other axis is not below it. 0 while
 * off or before the UI's size is known. */
static u32 up_scale_wanted(void)
{
    if (!up_on() || !s_up_ui_h || !s_d3d.width || !s_d3d.height) return 0;
    const double kx = (double)s_up_ui_w / (double)s_d3d.width, ky = (double)s_up_ui_h / (double)s_d3d.height;
    const double v = (kx > ky ? kx : ky) * (double)up_pct() + 0.5;
    return (u32)(v < 10.0 ? 10.0 : v > 800.0 ? 800.0 : v);
}

/* The UI's size over the render size w x h on the axis where it is larger
 * (at least 1): the upscale ratio FSR and DLSS see. */
static double up_ratio(u32 w, u32 h)
{
    const double rx = w ? (double)s_up_ui_w / (double)w : 1.0, ry = h ? (double)s_up_ui_h / (double)h : 1.0;
    const double r = rx > ry ? rx : ry;
    return r < 1.0 ? 1.0 : r;
}

static float up_bias_extra(void)
{
    static float v = 0.0f;
    PS3_KNOB(v, (float)atof(getenv("RSX_UPSCALE_BIAS") ? getenv("RSX_UPSCALE_BIAS") : "0"));
    return v;
}

/* FSR's jitter phase count, 8 * (display / render)^2 (the larger axis's ratio),
 * for a render size w x h; 0 when the sequence stays as it is: off, TAA, no UI
 * size yet, or the engine RSX_AA names cannot run (TAA runs instead, with its 8).
 * DLSS asks for the same length. */
static u32 up_phases(u32 w, u32 h)
{
    if (!up_on() || aa_mode() < 4 || !s_up_ui_h || !w || !h || !up_engine_ok()) return 0;
    const double r = up_ratio(w, h);
    const u32 n = (u32)(8.0 * r * r + 0.5);
    return n < 8 ? 8 : n > UP_PHASES_MAX ? UP_PHASES_MAX : n;
}

/* The mipmap bias of a draw into a scaled target while upscaling, as the
 * percent samp_key_lod puts in the filter word (the bias is log2 of it / 100):
 * 100 * render / UI on the axis where the UI is larger (up_ratio), so the scene's textures are read at the level the UI's
 * size gives them (what FSR and DLSS ask for), times 2^RSX_UPSCALE_BIAS. 0: none
 * (a draw into a target that is not scaled, one into T' at the UI's size: the
 * HUD, and a ratio of 1). */
static u32 up_lod_pct(const D3D12DrawRecord* dr)
{
    if (!dr || !dr->rt_off || !s_up_ui_h) return 0;
    const u32 w = dr->rt_w ? dr->rt_w : s_d3d.width, h = dr->rt_h ? dr->rt_h : s_d3d.height;
    if (rt_host_dim(w, h, w) == w && rt_host_dim(w, h, h) == h) return 0;
    const int s = off_rt_find(dr->rt_off);
    if (s >= 0 && s_d3d.off_rt[s].ui_in) return 0;
    const float ex = up_bias_extra();
    const u32 rw = rt_host_dim(s_d3d.width, s_d3d.height, s_d3d.width), rh = rt_host_dim(s_d3d.width, s_d3d.height, s_d3d.height);
    const float p = 100.0f / (float)up_ratio(rw, rh) * exp2f(ex);
    const u32 v = (u32)(p + 0.5f);
    if (v >= 100u && ex == 0.0f) return 0;
    return v < 1u ? 1u : v > 127u ? 127u : v;
}

/* What the last presented scene was drawn with, for a menu's footer (rsxc_up_drawing): up_drew writes it when a
 * batch's AA pass ran, up_presented counts presented batches (its clock). Written on the batch's thread, read on the
 * menu's: one read may mix two batches' sizes, which a line redrawn next frame does not mind. */
static volatile u32 s_upd_eng, s_upd_rw, s_upd_rh, s_upd_ow, s_upd_oh, s_upd_pct, s_upd_at, s_upd_n;
#define UPD_STALE 120u   /* presents (about 2 s at 30 fps, every other one a copy) after which no scene is drawing */
static void up_presented(void) { s_upd_n++; }
/* eng: 0 none ran, 1 FXAA, 2 SMAA, 3 TAA, 4 FSR 3.1, 5 DLSS; ow x oh the upscaler's output (0: not upscaled by it);
 * t the scene target. */
static void up_drew(int eng, u32 ow, u32 oh, int t)
{
    if (!eng || t < 0) return;
    const u32 rw = s_d3d.off_rt[t].hw, rh = s_d3d.off_rt[t].hh;
    if (!ow || !oh) {   /* TAA or a filter: at the render size, then the split's plain scale when RSX_UPSCALE is on */
        const int sc = up_on() && s_up_ui_h;
        ow = sc ? s_up_ui_w : rw;
        oh = sc ? s_up_ui_h : rh;
    }
    s_upd_eng = (u32)eng;
    s_upd_rw = rw; s_upd_rh = rh; s_upd_ow = ow; s_upd_oh = oh;
    s_upd_pct = eng >= 4 && up_on() ? (u32)up_pct() : oh ? (u32)((100u * rh + oh / 2u) / oh) : 100u;
    s_upd_at = s_upd_n;
}

#if defined(RC_UP_NAME)
/* For a menu, through rsxc_up_drawing (rsx_out.c), which asks the renderer that runs (each one's copy is
 * rsxc_up_drawing_<backend>): what the last presented scene was anti-aliased or upscaled with, as up_drew's engine (0:
 * no scene in the last UPD_STALE presents, or no AA), the render size rw x rh, the output size ow x oh (the same:
 * native) and pct, the render size as a percent of the output's (the quality row's for FSR and DLSS). Any pointer may
 * be NULL. */
int RC_UP_NAME(rsxc_up_drawing)(unsigned* rw, unsigned* rh, unsigned* ow, unsigned* oh, unsigned* pct);
int RC_UP_NAME(rsxc_up_drawing)(unsigned* rw, unsigned* rh, unsigned* ow, unsigned* oh, unsigned* pct)
{
    const u32 eng = s_upd_eng, at = s_upd_at, n = s_upd_n;
    const int on = eng && n - at <= UPD_STALE;
    if (rw) *rw = on ? s_upd_rw : 0u;
    if (rh) *rh = on ? s_upd_rh : 0u;
    if (ow) *ow = on ? s_upd_ow : 0u;
    if (oh) *oh = on ? s_upd_oh : 0u;
    if (pct) *pct = on ? s_upd_pct : 0u;
    return on ? (int)eng : 0;
}
#endif

/* An upscaler (FSR, DLSS) that has run this batch and not yet landed: its
 * picture is in s_ffx.tex[1], ow x oh, fp16 T's format (up_land). */
static struct {
    int pend, fp16, pq;
    u32 ow, oh;
} s_up;

static const char* up_name(void)
{
    if (aa_mode() == 4 && rc_be_ffx) return up_engine_ok() ? "FSR 3.1" : "TAA (FSR 3.1 cannot run)";
    if (aa_mode() == 5 && rc_be_dlss) return up_engine_ok() ? "DLSS" : "TAA (DLSS cannot run)";
    return "TAA";
}

/* At the start of a batch (render_frame, after ui_res_apply): the line for the
 * sizes that are in use. */
static void up_batch(void)
{
    static int clamped;
    static UpLine line;
    static u32 lines;
    int now = up_on() && s_up_ui_h && rsx_scale_pct() == up_scale_wanted();
    if (now && !ps3_env_int("RSX_UPSCALE_LOG", 1)) return;
    const u32 rw = rt_host_dim(s_d3d.width, s_d3d.height, s_d3d.width), rh = rt_host_dim(s_d3d.width, s_d3d.height, s_d3d.height);
    if (!now) {
        if (line.shown) {
            line.shown = 0;
            if (up_on()) return;   /* (waiting for the targets: not off) */
            if (lines++ < 40) printf("[UPSCALE] off\n");
        }
        return;
    }
    if (!clamped && up_pct() != knob_upscale()) {
        clamped = 1;
        printf("[UPSCALE] %d%% is below DLSS's lowest (Ultra Performance, 3x): %d%% is used\n", knob_upscale(), up_pct());
    }
    if (((aa_mode() == 4 && rc_be_ffx) || (aa_mode() == 5 && rc_be_dlss)) && !up_engine_tried())
        return;   /* the name once its DLL's load has been tried (the first upscaler run) */
    /* said again when the upscaler could not run and now can: a failed feature or context is made again whenever
     * the sizes change, and the line stayed "cannot run" until the sizes changed once more */
    int again;
    if (!up_rule_line(&line, aa_mode(), up_pct(), rw, rh, s_up_ui_w, s_up_ui_h, up_engine_ok(), &again)) return;
    if (lines++ < 40)
        printf("[UPSCALE] %s %ux%u -> %ux%u (%d%%)%s\n", up_name(), rw, rh, s_up_ui_w, s_up_ui_h, up_pct(),
               again ? " (it runs again)" : "");
}

/* The render targets are at the scale the UI's size asks for. After a window resize the display buffers take the
 * new UI size first and the targets follow one batch later: in that batch the render size is the old one, and an
 * upscaler made for it against the new output size fails (a render size past the output). It is not asked then
 * (up_skip: TAA at the render size, no failure remembered). */
static int up_settled(void)
{
    return up_rule_settled(up_on(), rsx_scale_pct(), up_scale_wanted());
}

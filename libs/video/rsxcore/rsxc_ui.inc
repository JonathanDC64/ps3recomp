/* RSX_UI_RES: the HUD and menus at the window's size (docs: the port's docs/154).
 *
 * Off by default (0): nothing here runs, and every frame is as before.
 *
 * On, the display buffers (host_w x host_h) are made at the UI's size instead
 * of the render scale's, and each 3D frame is split where its scene ends:
 * - the split is aa_pick's op (the last post op before the display copy), or
 *   later: after the last depth-tested or MRT draw into T and after the AA
 *   pass, so no scene draw lands on the window-sized target;
 * - there, T (the scene target, at the render scale) is scaled once into T',
 *   a target of T's format at the UI's size (bilinear, alpha kept; a plain
 *   copy when the sizes match), and T's slot points at T' for the rest of
 *   the frame (ui_swap): the HUD and the display copy draw at the UI's size,
 *   since a draw's viewport comes from its target's hw/hh;
 * - the slot stays at T' across batches (the one-op batches that copy the
 *   last T out again show the HUD) until a later batch draws into T before
 *   its own split: it then points at T again.
 * The 3D scene, its post chain and anti-aliasing stay at the render scale.
 * T, at the split, is the HUD-less picture.
 *
 * Values: 0 off; 1 the window's picture (blit_to_window's rectangle: the
 * client size and RSX_ASPECT's shape), capped at 3840x2160's pixel count and
 * taken only once it held for UI_RES_HOLD batches (a drag-resize remakes the
 * targets once); <W>x<H> a fixed size (tests, replays). Live.
 * RSX_UI_LOG=1 (default) prints a line when the split's target or the size
 * changes (or the split comes and goes), 2 every batch.
 *
 * A 2D frame (fewer depth-tested draws into T than a 3D frame: a loading
 * screen of T's kind, the title) splits at op 0, so all of it draws at the
 * UI's size; a run of them keeps T at T' with no split pass (ui_pick_2d).
 *
 * RSX_UPSCALE (rsxc_up.inc) turns the split on by itself (window mode, or the
 * fixed size when RSX_UI_RES gives one) and makes the render scale follow it.
 * So does RSX_FG with RSX_AA=4 (rsxc_fg.inc): frame generation takes the
 * HUD-less picture from T' at the split, before the HUD is drawn.
 *
 * Not done yet (docs/194 item 13): the sprite-edge clamp and the mip bias
 * take the frame's scale, not the draw's target's; RSX_UI_BEFORE_FP. */

static void up_ui_known(void);   /* (rsxc_up.inc: the UI size the display buffers are at) */
static int fg_ui_wants(void);    /* (rsxc_fg.inc: RSX_FG's frame generation is running) */

#define UI_RES_HOLD 10
#define UI_RES_CAP  (3840u * 2160u)

static unsigned s_ui_gen = ~0u;
static int s_ui_mode;          /* 0 off, 1 window, 2 fixed */
static u32 s_ui_fw, s_ui_fh;   /* the fixed size */
static u32 s_ui_pend_w, s_ui_pend_h, s_ui_pend_n;   /* a window size waiting to hold */
static int s_ui_log_t = -2;
static u32 s_ui_log_w, s_ui_log_h, s_ui_log_n;

static int ui_mode(void)
{
    if (s_ui_gen != ps3_env_gen) {
        s_ui_gen = ps3_env_gen;
        s_ui_mode = 0;
        const char* e = getenv("RSX_UI_RES");
        u32 w = 0, h = 0;
        if (e && sscanf(e, "%ux%u", &w, &h) == 2 && w >= 64 && h >= 64 && w <= 16384 && h <= 16384) {
            s_ui_mode = 2; s_ui_fw = w; s_ui_fh = h;
        } else if (e && atoi(e) == 1)
            s_ui_mode = 1;
        if (!s_ui_mode && up_on()) s_ui_mode = 1;   /* RSX_UPSCALE needs the split (rsxc_up.inc) */
    }
    /* RSX_FG: the HUD-less picture for frame generation is T' at the split (not in the cache: it follows the swap chain's start) */
    return s_ui_mode ? s_ui_mode : fg_ui_wants() ? 1 : 0;
}
static int ui_on(void) { return ui_mode() != 0; }
/* RSX_UI_NET=0 (live): the safety net off, for an A/B (ui_net). */
static int knob_ui_net(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_UI_NET", 1)); return v; }
static int knob_ui_log(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_UI_LOG", 1)); return v; }

/* The display buffers' size: the render scale's (today's), or the UI's. */
static void ui_display_dims(u32* w, u32* h)
{
    *w = rt_host_dim(s_d3d.width, s_d3d.height, s_d3d.width);
    *h = rt_host_dim(s_d3d.width, s_d3d.height, s_d3d.height);
    const int m = ui_mode();
    u32 vw, vh;
    if (m == 2) { vw = s_ui_fw; vh = s_ui_fh; }   /* a fixed size: capped as the window's */
    else if (m != 1) return;
    else {
        /* blit_to_window's rectangle (rsxc_hdr.inc): the frame's shape in the window */
        const u32 ww = s_d3d.win_w, wh = s_d3d.win_h;
        if (!ww || !wh || !s_d3d.width || !s_d3d.height) { *w = s_d3d.host_w; *h = s_d3d.host_h; return; }
        const float ar = rsx_aspect();
        const float gh = (float)s_d3d.height, gw = ar > 0.0f ? gh * ar : (float)s_d3d.width;
        float k = (float)ww / gw;
        if ((float)wh / gh < k) k = (float)wh / gh;
        vw = (u32)floorf(gw * k + 0.5f); vh = (u32)floorf(gh * k + 0.5f);
    }
    if ((u64)vw * vh > UI_RES_CAP) {
        const float c = sqrtf((float)UI_RES_CAP / ((float)vw * (float)vh));
        vw = (u32)floorf((float)vw * c); vh = (u32)floorf((float)vh * c);
    }
    *w = vw < 64 ? 64 : vw; *h = vh < 64 ? 64 : vh;
}

/* T' of slot r dropped (its own size moved, or the slot is dropped). */
static void ui_alt_drop(OffRT* r)
{
    if (r->ui_in) {   /* the slot back at T first */
        gpu_texture t = r->tex; r->tex = r->ui_tex; r->ui_tex = t;
        gpu_view v = r->rtv; r->rtv = r->ui_rtv; r->ui_rtv = v;
        u32 x = r->hw; r->hw = r->ui_hw; r->ui_hw = x;
        x = r->hh; r->hh = r->ui_hh; r->ui_hh = x;
        gpu_state s = r->st; r->st = r->ui_st; r->ui_st = s;
        r->ui_in = 0;
    }
    if (GPU_VALID(r->ui_tex)) rc_grave_tex(&r->ui_tex);
    r->ui_rtv.id = 0;
    r->ui_hw = r->ui_hh = 0;
}

/* Slot r between T and T' (the texture, its view, size and state go together). */
static void ui_swap(OffRT* r)
{
    gpu_texture t = r->tex; r->tex = r->ui_tex; r->ui_tex = t;
    gpu_view v = r->rtv; r->rtv = r->ui_rtv; r->ui_rtv = v;
    u32 x = r->hw; r->hw = r->ui_hw; r->ui_hw = x;
    x = r->hh; r->hh = r->ui_hh; r->ui_hh = x;
    gpu_state s = r->st; r->st = r->ui_st; r->ui_st = s;
    r->ui_in = !r->ui_in;
}

/* At the start of a batch (render_frame, beside rsx_scale_apply): the display
 * buffers to the UI's size when it moved (or back to the render scale's when
 * RSX_UI_RES went off). The GPU idle and the write-backs stored first, as
 * rsx_scale_apply does; the offscreen targets and depth surfaces stay. */
static void ui_res_apply(void)
{
    static int was_on = 0;   /* on since the last clean-up: T' can exist before a window size holds */
    if (ui_on()) was_on = 1;
    else if (!was_on) return;
    u32 w, h;
    ui_display_dims(&w, &h);
    if (w == s_d3d.host_w && h == s_d3d.host_h) {
        s_ui_pend_n = 0;
        if (!ui_on()) {   /* turned off at the same size: the slots back at T */
            wb_store_all();
            for (int i = 0; i < MAX_OFF_RTS; i++) {
                OffRT* r = &s_d3d.off_rt[i];
                if (GPU_VALID(r->ui_tex) || r->ui_in) { ui_alt_drop(r); rc_grave_tex(&r->snap_tex); }
            }
        }
        was_on = ui_on();
        up_ui_known();
        return;
    }
    if (ui_mode() == 1) {   /* a window size: only once it held */
        if (w != s_ui_pend_w || h != s_ui_pend_h) { s_ui_pend_w = w; s_ui_pend_h = h; s_ui_pend_n = 0; }
        if (++s_ui_pend_n < UI_RES_HOLD) return;
    }
    s_ui_pend_n = 0;
    was_on = ui_on();
    wb_store_all();
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (GPU_VALID(r->ui_tex) || r->ui_in) {
            ui_alt_drop(r);
            rc_grave_tex(&r->snap_tex);   /* (made at T' size) */
        }
    }
    for (int i = 0; i < SUBVP_SLOTS; i++) rc_grave_tex(&s_subvp[i].tex);
    rc_grave_tex(&s_rc_screen_copy_tex);
    gpu_buffer_destroy(s_rc_dev, s_rc_readback_buf, 0); s_rc_readback_buf.id = 0;
    for (u32 i = 0; i < FRAME_COUNT; i++) rc_grave_tex(&s_rc_rt_tex[i]);
    rc_grave_tex(&s_rc_depth_tex);
    printf("[UI] display buffers %ux%u -> %ux%u%s%c", s_d3d.host_w, s_d3d.host_h, w, h,
           was_on ? "" : " (RSX_UI_RES off)", 10);
    s_d3d.host_w = w;
    s_d3d.host_h = h;
    if (display_targets_make() != 0 || depth_buffer_make(s_d3d.host_w, s_d3d.host_h) != 0) {
        fprintf(stderr, "[UI] the display buffers at %ux%u could not be made%c", w, h, 10);
        abort();
    }
    blit_srvs_write();
    up_ui_known();
}

static const char* s_ui_why = "";   /* why the last ui_pick found no split (the "no split" line, RSX_UI_LOG) */

/* Where this batch's split goes: T's slot and *before (the op it runs before),
 * or -1. aa_t / aa_before: the AA pass's, when it runs (the split comes at or
 * after it). */
/* A 2D frame (a loading screen of T's kind, the title): T and its display
 * copy as aa_pick finds them, but fewer depth-tested draws into T than a 3D
 * frame. The whole batch draws T at the UI's size: the split is at op 0.
 * Not when a draw binds T with other targets (MRT, whose sizes must match)
 * or depth-tests into it (the shared depth buffer is not T's), and not when
 * nothing but clears and the display copy draw (the one-op batches that
 * copy the last T out again: T stays where it is). Depth-tested draws into
 * targets of less than half the frame's area are no scene: the profile list
 * draws each head into a 128x128 target, the Create Profile preview into
 * 512x512 ones, and the frame around them is a 2D one. A deferred scene
 * draws into targets of the frame's size. */
static int ui_pick_2d(const D3D12DrawRecord* draws, u32 n, u32* before)
{
    int t = -1;
    u32 dc = 0;
    for (u32 d = n; d-- > 0; ) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->rt_off || !(dr->cmask & 7u)) continue;
        u64 best = 0;
        for (int u = 0; u < RSX_FP_UNITS; u++) {
            const int s = dr->tex_rt[u];
            if (s < 0) continue;
            const u64 a = (u64)s_d3d.off_rt[s].w * s_d3d.off_rt[s].h;
            if (a > best) { best = a; t = s; }
        }
        if (t >= 0) { dc = d; break; }
    }
    if (t < 0) { s_ui_why = "no display copy"; return -1; }
    const OffRT* T = &s_d3d.off_rt[t];
    /* aa_pick's tests on T: not a small target, and a format the pass has */
    if ((u64)T->w * T->h * 4u < (u64)s_d3d.width * s_d3d.height) { s_ui_why = "the display copy's source is small"; return -1; }
    if (T->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && T->dxgi != GPU_FORMAT_R16G16B16A16_FLOAT) { s_ui_why = "its format"; return -1; }
    int into = 0;
    u32 depth = 0;   /* depth-tested draws into targets of the frame's size: a 3D scene drawn elsewhere (deferred) is no 2D frame */
    u32 sz_w[3] = {0, 0, 0}, sz_h[3] = {0, 0, 0}, sz_n[3] = {0, 0, 0};   /* (their targets' sizes, for the "no split" line) */
    for (u32 d = 0; d < n; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp) continue;
        const int tiny = dr->rt_off && dr->rt_w && dr->rt_h &&
                         (u64)dr->rt_w * dr->rt_h * 2u < (u64)s_d3d.width * s_d3d.height;
        if (!dr->is_clear && !tiny && (dr->depth & 1u)) {
            ++depth;
            for (int k = 0; k < 3; k++) {
                if (sz_n[k] && (sz_w[k] != dr->rt_w || sz_h[k] != dr->rt_h)) continue;
                if (!sz_n[k]) { sz_w[k] = dr->rt_w; sz_h[k] = dr->rt_h; }
                sz_n[k]++;
                break;
            }
            if (depth >= AA_MIN_SCENE) {
                static char why[200];
                int len = snprintf(why, sizeof why, "a 3D scene drawn elsewhere: %u depth-tested draws into", depth);
                for (int k = 0; k < 3 && sz_n[k] && len < (int)sizeof why - 40; k++)
                    len += snprintf(why + len, sizeof why - (size_t)len, " %u x %ux%u%s", sz_n[k], sz_w[k], sz_h[k],
                                    sz_w[k] ? "" : " (the display buffer)");
                s_ui_why = why;
                return -1;
            }
        }
        if (d >= dc) continue;
        const int it = dr->rt_off == T->off;
        for (int m = 0; m < 3; m++) if (dr->rt_mrt[m] == T->off || (it && dr->rt_mrt[m])) { s_ui_why = "MRT draw into T"; return -1; }
        if (!it || dr->is_clear) continue;
        if (dr->depth & 1u) { s_ui_why = "depth-tested draw into T"; return -1; }
        into = 1;
    }
    if (!into) { s_ui_why = "nothing drawn into T"; return -1; }
    *before = 0;
    return t;
}

static int ui_pick(const D3D12DrawRecord* draws, u32 ndraws, int aa_t, u32 aa_before, u32* before)
{
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    int why = 0;
    u32 b = 0;
    s_ui_why = "";
    const int t = aa_pick(draws, n, &b, &why);
    if (t < 0) {
        if (why == AA_NO_SCENE) return ui_pick_2d(draws, n, before);
        s_ui_why = s_aa_why[why];
        return -1;
    }
    const OffRT* T = &s_d3d.off_rt[t];
    if (aa_t == t && aa_before > b) b = aa_before;
    /* the display copy: the last draw into a display buffer that samples T */
    u32 dc = n;
    for (u32 d = n; d-- > 0; ) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->rt_off || !(dr->cmask & 7u)) continue;
        int s = 0;
        for (int u = 0; u < RSX_FP_UNITS; u++) if (dr->tex_rt[u] == t) { s = 1; break; }
        if (s) { dc = d; break; }
    }
    if (b > dc) { s_ui_why = "the split comes after the display copy"; return -1; }
    for (u32 d = b; d < dc; d++) {   /* no depth-tested or MRT draw into T after the split */
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear) continue;
        int into = dr->rt_off == T->off, mrt = 0;
        for (int m = 0; m < 3; m++) if (dr->rt_mrt[m] == T->off || (into && dr->rt_mrt[m])) mrt = 1;
        if ((into && (dr->depth & 1u)) || mrt) b = d + 1;
    }
    *before = b;
    return t;
}

/* The safety net. A presented batch whose display copy (the last draw into a
 * display buffer) samples a frame-sized target that is still at the render
 * scale after this batch's draws would put it into the larger display buffer
 * 1:1: the picture cut to the render-scaled top-left, the rest black. Whatever
 * the pick above found (or refused), that never goes out: T is scaled into
 * T' right before the display copy (a plain linear scale, no upscaler).
 * Returns T's slot and *before (the display copy's op), or -1. */
static int ui_net(const D3D12DrawRecord* draws, u32 ndraws, u32* before)
{
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    int t = -1;
    u32 dc = 0;
    if (!knob_ui_net()) return -1;
    for (u32 d = n; d-- > 0; ) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->rt_off || !(dr->cmask & 7u)) continue;
        u64 best = 0;
        for (int u = 0; u < RSX_FP_UNITS; u++) {
            const int s = dr->tex_rt[u];
            if (s < 0) continue;
            const u64 a = (u64)s_d3d.off_rt[s].w * s_d3d.off_rt[s].h;
            if (a > best) { best = a; t = s; }
        }
        if (t >= 0) { dc = d; break; }
    }
    if (t < 0) return -1;
    const OffRT* T = &s_d3d.off_rt[t];
    if ((u64)T->w * T->h * 2u < (u64)s_d3d.width * s_d3d.height) return -1;   /* not frame-sized: a picture in a picture */
    if (T->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && T->dxgi != GPU_FORMAT_R16G16B16A16_FLOAT) return -1;
    if (off_rt_own_hw(T) == s_d3d.host_w && off_rt_own_hh(T) == s_d3d.host_h) return -1;   /* at the display's size anyway */
    int back = 0;   /* a draw into it before the copy brings a slot at T' back to T */
    for (u32 d = 0; d < dc && !back; d++)
        if (draws[d].is_vp && !draws[d].is_clear && draws[d].rt_off == T->off) back = 1;
    if (T->ui_in && !back) return -1;   /* already at the display's size */
    *before = dc;
    return t;
}

static void ui_net_log(int t, u32 before, u32 n, int by_pick)
{
    const int lv = knob_ui_log();
    if (lv <= 0) return;
    static int said_sz[4];
    static u32 said_w, said_h;
    if (lv == 1) {   /* once per change of the picture's size, as the split line */
        if (said_w == s_d3d.host_w && said_h == s_d3d.host_h && said_sz[0] == t && said_sz[1] == by_pick) return;
        said_w = s_d3d.host_w; said_h = s_d3d.host_h; said_sz[0] = t; said_sz[1] = by_pick;
    }
    printf("[UI] safety net: T=0x%08X %ux%u (host %ux%u) would reach the display buffers (%ux%u) at the render scale; "
           "scaled before its display copy at op %u of %u (%s)%c", s_d3d.off_rt[t].off, s_d3d.off_rt[t].w, s_d3d.off_rt[t].h,
           off_rt_own_hw(&s_d3d.off_rt[t]), off_rt_own_hh(&s_d3d.off_rt[t]), s_d3d.host_w, s_d3d.host_h, before, n,
           by_pick ? "the pick split another target: not scaled" : *s_ui_why ? s_ui_why : "the pick found no split", 10);
}

static void ui_log(int t, u32 before, u32 n)
{
    const int lv = knob_ui_log();
    if (lv <= 0) return;
    if (lv == 1) {
        /* (the op's number moves with every frame's draw count: not a change) */
        if (t == s_ui_log_t && s_ui_log_w == s_d3d.host_w && s_ui_log_h == s_d3d.host_h) return;
        s_ui_log_t = t; s_ui_log_w = s_d3d.host_w; s_ui_log_h = s_d3d.host_h;
        if (s_ui_log_n > 40) return;
        if (s_ui_log_n++ == 40) { printf("[UI] further changes not logged (RSX_UI_LOG=2 logs every batch)\n"); return; }
    }
    if (t >= 0)
        printf("[UI] split on T=0x%08X %ux%u before op %u of %u: %ux%u -> %ux%u%c", s_d3d.off_rt[t].off,
               s_d3d.off_rt[t].w, s_d3d.off_rt[t].h, before, n, s_d3d.off_rt[t].ui_in ? s_d3d.off_rt[t].ui_hw
               : s_d3d.off_rt[t].hw, s_d3d.off_rt[t].ui_in ? s_d3d.off_rt[t].ui_hh : s_d3d.off_rt[t].hh,
               s_d3d.host_w, s_d3d.host_h, 10);
    else
        printf("[UI] no split this batch%s%s%s%c", *s_ui_why ? " (" : "", s_ui_why, *s_ui_why ? ")" : "", 10);
}

/* The split pass: T scaled into T' (bilinear from four Loads: no sampler, and
 * at 1:1 it is not run, a copy is). Going down (render scale above the window),
 * each pixel averages ceil(ratio) bilinear taps per axis (up to 8), a box over
 * its footprint, so 200% and 400% do not alias; at 2:1 and 4:1 the taps land on
 * texel centres. Going up with the Sharp filter picked (RSX_OUTFILTER=1, which
 * blit_to_window used for this scale before), a Catmull-Rom bicubic as its
 * pass, alpha kept and floored at 0 for FP16. Its own layout, pool and pipelines, as the
 * write-back's downscale. */
static gpu_layout     s_ui_layout;
static gpu_shader     s_ui_vs, s_ui_ps;
static gpu_pipeline   s_ui_pso[2];   /* RGBA8, FP16 */
static gpu_table_pool s_ui_pool;

static int ui_pass_init(void)
{
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    static const char vs[] =
        "float4 main(uint id : SV_VertexID) : SV_Position {\n"
        "    float2 t = float2((id << 1) & 2, id & 2);\n"
        "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        "}\n";
    static const char ps[] =
        "Texture2D<float4> src : register(t0);\n"
        "cbuffer K : register(b0) { float2 ratio; float2 smax; float sharp; float3 pad; };\n"
        "float4 tap(float2 s) {\n"
        "    float2 q = s - 0.5;\n"
        "    float2 b = floor(q);\n"
        "    float2 f = q - b;\n"
        "    int2 i0 = int2(clamp(b, float2(0.0, 0.0), smax));\n"
        "    int2 i1 = int2(clamp(b + 1.0, float2(0.0, 0.0), smax));\n"
        "    float4 a = src.Load(int3(i0.x, i0.y, 0));\n"
        "    float4 c = src.Load(int3(i1.x, i0.y, 0));\n"
        "    float4 d = src.Load(int3(i0.x, i1.y, 0));\n"
        "    float4 e = src.Load(int3(i1.x, i1.y, 0));\n"
        "    return lerp(lerp(a, c, f.x), lerp(d, e, f.x), f.y);\n"
        "}\n"
        "float cr(float x) {\n"
        "    x = abs(x);\n"
        "    if (x < 1.0) return 1.0 + x * x * (1.5 * x - 2.5);\n"
        "    if (x < 2.0) return -0.5 * (x - 1.0) * (x - 2.0) * (x - 2.0);\n"
        "    return 0.0;\n"
        "}\n"
        "float4 bicubic(float2 s) {\n"
        "    float2 q = s - 0.5;\n"
        "    float2 b = floor(q);\n"
        "    float2 f = q - b;\n"
        "    float4 acc = float4(0.0, 0.0, 0.0, 0.0);\n"
        "    [unroll] for (int j = 0; j < 4; j++) {\n"
        "        int y = int(clamp(b.y - 1.0 + j, 0.0, smax.y));\n"
        "        float4 row = float4(0.0, 0.0, 0.0, 0.0);\n"
        "        [unroll] for (int i = 0; i < 4; i++)\n"
        "            row += cr(f.x + 1.0 - i) * src.Load(int3(int(clamp(b.x - 1.0 + i, 0.0, smax.x)), y, 0));\n"
        "        acc += cr(f.y + 1.0 - j) * row;\n"
        "    }\n"
        "    return max(acc, float4(0.0, 0.0, 0.0, 0.0));\n"
        "}\n"
        "float4 main(float4 p : SV_Position) : SV_Target {\n"
        "    if (ratio.x <= 1.0 && ratio.y <= 1.0)\n"
        "        return sharp > 0.5 ? bicubic(p.xy * ratio) : tap(p.xy * ratio);\n"
        "    int nx = (int)min(ceil(ratio.x), 8.0);\n"
        "    int ny = (int)min(ceil(ratio.y), 8.0);\n"
        "    float2 stp = 1.0 / float2(nx, ny);\n"
        "    float4 acc = float4(0.0, 0.0, 0.0, 0.0);\n"
        "    [loop] for (int y = 0; y < ny; y++)\n"
        "        [loop] for (int x = 0; x < nx; x++)\n"
        "            acc += tap((p.xy + (float2(x, y) + 0.5) * stp - 0.5) * ratio);\n"
        "    return acc / float(nx * ny);\n"
        "}\n";
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 2;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 1, GPU_VIS_PIXEL);
    ld.slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 8, GPU_VIS_PIXEL);
    s_ui_vs = sc_shader_for(&ld, GPU_SC_VS, vs, sizeof vs - 1, "ui_split_vs", NULL, GPU_SC_NO_CACHE);
    if (GPU_VALID(s_ui_vs))
        s_ui_ps = sc_shader_for(&ld, GPU_SC_PS, ps, sizeof ps - 1, "ui_split_ps", NULL, GPU_SC_NO_CACHE);
    if (!GPU_VALID(s_ui_ps)) {
        if (t_sc_msg[0]) fprintf(stderr, "[UI] split pass: %s%c", t_sc_msg, 10);
        return 0;
    }
    s_ui_layout = lay_make(&ld);
    if (!GPU_VALID(s_ui_layout)) return 0;
    gpu_table_pool_desc pd;
    memset(&pd, 0, sizeof pd);
    pd.kind = GPU_TABLE_TEX;
    pd.count = 2;
    pd.nregions = 1;
    pd.region[0].first = 0; pd.region[0].tables = 2; pd.region[0].size = 1;
    s_ui_pool = gpu_table_pool_create(s_rc_dev, &pd);
    if (!GPU_VALID(s_ui_pool)) return 0;
    state = 1;
    return 1;
}

static gpu_pipeline ui_pso(gpu_format f)
{
    const gpu_pipeline none = {0};
    const int k = f == GPU_FORMAT_R16G16B16A16_FLOAT;
    if (s_ui_pso[k].v) return s_ui_pso[k];
    gpu_pipeline_desc pd;
    pass_desc(&pd, s_ui_layout, s_ui_vs, s_ui_ps, f, GPU_WRITE_ALL, 0);
    s_ui_pso[k] = rc_pipeline(&pd, NULL);
    return s_ui_pso[k].v ? s_ui_pso[k] : none;
}

/* Slot t to T', with T's picture scaled into it; recorded on c. Returns 1
 * when the slot now points at T' (the caller rebinds its targets). */
static int ui_split(gpu_cmd* c, int t)
{
    OffRT* r = &s_d3d.off_rt[t];
    if (r->ui_in || !GPU_VALID(r->tex)) return 0;
    const u32 w = s_d3d.host_w, h = s_d3d.host_h;
    if (GPU_VALID(r->ui_tex) && (r->ui_hw != w || r->ui_hh != h || r->ui_dxgi != r->dxgi)) ui_alt_drop(r);
    if (!GPU_VALID(r->ui_tex)) {
        gpu_texture_desc td;
        memset(&td, 0, sizeof td);
        td.width = w; td.height = h; td.layers = 1; td.mips = 1;
        td.format = (gpu_format)r->dxgi; td.samples = 1;
        td.use = GPU_USE_RT | GPU_USE_SAMPLED | GPU_USE_COPY_SRC | GPU_USE_COPY_DST;
        td.state = GPU_STATE_RENDER_TARGET;
        r->ui_tex = gpu_texture_create(s_rc_dev, &td);
        if (!GPU_VALID(r->ui_tex)) return 0;
        r->ui_rtv = rc_target_view(r->ui_tex, GPU_VIEW_RTV, 0, 0);
        r->ui_hw = w; r->ui_hh = h; r->ui_dxgi = r->dxgi;
        r->ui_st = GPU_STATE_RENDER_TARGET;
    }
    if (w == r->hw && h == r->hh) {   /* the same size: a copy, exact */
        off_rt_transition(t, GPU_STATE_COPY_SOURCE);
        if (r->ui_st != GPU_STATE_COPY_DEST) { gpu_cmd_barrier(c, r->ui_tex, r->ui_st, GPU_STATE_COPY_DEST);
                                               r->ui_st = GPU_STATE_COPY_DEST; }
        gpu_cmd_copy_texture_whole(c, r->ui_tex, r->tex);
    } else {
        if (!ui_pass_init()) return 0;
        const gpu_pipeline pso = ui_pso((gpu_format)r->dxgi);
        if (!pso.v) return 0;
        off_rt_transition(t, GPU_STATE_PIXEL_SHADER_RESOURCE);
        if (r->ui_st != GPU_STATE_RENDER_TARGET) { gpu_cmd_barrier(c, r->ui_tex, r->ui_st, GPU_STATE_RENDER_TARGET);
                                                   r->ui_st = GPU_STATE_RENDER_TARGET; }
        const u32 di = (u32)(s_d3d.frame_count & 1u);
        gpu_view_desc sv;
        memset(&sv, 0, sizeof sv);
        sv.texture = r->tex;
        sv.kind = GPU_VIEW_SRV;
        gpu_table_write_tex(s_rc_dev, s_ui_pool, di, &sv);
        gpu_pass pass;
        memset(&pass, 0, sizeof pass);
        pass.nrt = 1;
        pass.rt[0] = r->ui_rtv;
        const gpu_table_pool no_pool = {0};
        gpu_cmd_pass_begin(c, &pass);
        gpu_cmd_set_layout(c, s_ui_layout);
        gpu_cmd_set_pipeline(c, pso);
        gpu_cmd_set_table_pools(c, s_ui_pool, no_pool);
        gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_ui_pool, di));
        const float k[8] = {(float)r->hw / (float)w, (float)r->hh / (float)h,
                            (float)r->hw - 1.0f, (float)r->hh - 1.0f,
                            knob_outfilter() == 1 ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
        gpu_cmd_push_const(c, 1, 8, k, 0);
        const gpu_viewport vp = {0, 0, (float)w, (float)h, 0.0f, 1.0f};
        const gpu_rect rc = {0, 0, (int32_t)w, (int32_t)h};
        gpu_cmd_set_viewport(c, &vp);
        gpu_cmd_set_scissor(c, &rc);
        gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
        gpu_cmd_draw(c, 3, 1, 0, 0);
    }
    ui_swap(r);
    return 1;
}

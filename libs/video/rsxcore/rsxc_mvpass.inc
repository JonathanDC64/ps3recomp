/*
 * ps3recomp rsxcore - RSX_MV's velocity target and its debug view.
 *
 * rsxc_mv.inc matches a scene's draws with the last scene's and fills the
 * twin banks; rsxc_pipeline.inc builds the twin pipelines, which write a
 * second colour target. This is that target: RG16F at the scene target's
 * host size, per pixel how far the surface there moved since the last scene,
 * in UV units (x right, y down), this scene minus the last. rf_vp_pass binds
 * it beside the scene target while twin draws are drawn and clears it to
 * MV_UNSET at its first bind in a batch: a pixel no twin draw covers (the
 * sky) keeps that. Its reader takes such a pixel as far away and moved by the
 * camera alone: mv_pick's matrix (RfJob's mv_m) takes a point on the far
 * plane to its last clip place (as k_mv_view_ps does).
 *
 * RSX_MV_VIEW=1 (set at the start): at the end of each presented batch with
 * twins, the velocity target is drawn over the display buffer: grey is still,
 * red/green is motion along x/y (brighter = right/down), times
 * RSX_MV_VIEW_GAIN (20); blue is brighter where it is the far plane's (all of
 * it in a batch with no twins but the camera's matrix, as a vista with few
 * candidate draws). RSX_MV_VIEW=2: the far plane's everywhere (the camera's
 * turn alone).
 *
 * The replay's (rf_vp_pass's thread): nothing here is touched by the FIFO
 * thread.
 */

#define MVT_FORMAT GPU_FORMAT_R16G16_FLOAT
#define MV_UNSET   4096.0f   /* (x) no twin drew there: no motion comes near it */
static const float k_mv_unset[4] = {MV_UNSET, 0.0f, 0.0f, 0.0f};

static struct {
    gpu_texture  tex;
    gpu_view     rtv;
    gpu_state    st;
    u32          w, h;
    int          failed;      /* the last make failed (logged once) */
    int          drawn;       /* some batch drew into it */
    gpu_layout   layout;      /* the view's */
    gpu_pipeline view;
    int          view_failed;
    u32          sw, twins, batches;   /* RSX_MV_LOG: target switches made for it, twin draws */
} s_mvt;

static u32 mv_srv(u32 par) { return POST_SRV_MV + par; }

static void mvt_state(gpu_cmd* c, gpu_state to)
{
    if (s_mvt.st == to) return;
    gpu_cmd_barrier(c, s_mvt.tex, s_mvt.st, to);
    s_mvt.st = to;
}

/* The target at w x h (made again when the scene target's size changes).
 * 1 when it is there. */
static int mvt_ready(u32 w, u32 h)
{
    if (GPU_VALID(s_mvt.tex) && s_mvt.w == w && s_mvt.h == h) return 1;
    if (!w || !h || !s_rc_dev || s_mvt.failed) return 0;   /* (after a failure: not again for each draw) */
    rc_grave_tex(&s_mvt.tex);   /* the open list may still use it (its view goes with it) */
    s_mvt.rtv.id = 0;
    s_mvt.drawn = 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1;
    td.format = MVT_FORMAT;
    td.samples = 1;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED;
    td.state = GPU_STATE_RENDER_TARGET;
    td.clear_format = td.format;
    memcpy(td.clear_color, k_mv_unset, sizeof td.clear_color);
    s_mvt.tex = gpu_texture_create(s_rc_dev, &td);
    if (GPU_VALID(s_mvt.tex)) {
        gpu_view_desc rv;
        memset(&rv, 0, sizeof rv);
        rv.texture = s_mvt.tex;
        rv.kind = GPU_VIEW_RTV;
        s_mvt.rtv = gpu_view_get(s_rc_dev, &rv);
    }
    if (!GPU_VALID(s_mvt.tex) || !s_mvt.rtv.id) {
        printf("[D3D12] RSX_MV: no %ux%u velocity target: no twin draws from here on\n", w, h);
        s_mvt.failed = 1;
        s_mv_no_target = 1;   /* (mv_pick: no more twins) */
        rc_grave_tex(&s_mvt.tex);
        s_mvt.rtv.id = 0;
        return 0;
    }
    s_mvt.failed = 0;
    s_mvt.st = GPU_STATE_RENDER_TARGET;
    s_mvt.w = w; s_mvt.h = h;
    return 1;
}

static const char k_mv_view_ps[] =
    "Texture2D<float4> mv : register(t0);\n"
    "SamplerState pt : register(s0);\n"
    "cbuffer K : register(b0) { float2 rcp_size; float gain; float far_ok; float4 m0, m1, m2, m3; };\n"
    "float4 main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const float2 uv = pos.xy * rcp_size;\n"
    "    float2 v = mv.SampleLevel(pt, uv, 0).xy;\n"
    "    float b = 0.5;\n"
    "    if (v.x > 1000.0 || far_ok > 1.5) {\n"   /* MV_UNSET (or all far): a far point, moved by the camera */
    "        const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 1.0);\n"
    "        const float4 l = float4(dot(m0, c), dot(m1, c), dot(m2, c), dot(m3, c));\n"
    "        v = (far_ok > 0.5 && l.w > 1e-6) ? (c.xy - l.xy / l.w) * float2(0.5, -0.5) : float2(0.0, 0.0);\n"
    "        b = 0.6;\n"
    "    }\n"
    "    return float4(saturate(0.5 + 0.5 * v * gain), b, 1.0);\n"
    "}\n";

static int mv_view_ready(void)
{
    if (s_mvt.view.v) return 1;
    if (s_mvt.view_failed || !s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_mvt.view_failed = 1;   /* until it is made */
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 2;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 1, GPU_VIS_PIXEL);
    ld.slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 20, GPU_VIS_PIXEL);
    ld.nstatic = 1;
    ld.statics[0] = pass_sampler(GPU_FILTER(0, 0, 0, 0), 0);
    gpu_shader vb = sc_shader_for(&ld, GPU_SC_VS, rsx_fxaa_vs, sizeof rsx_fxaa_vs - 1, "rsx_fxaa_vs", NULL,
                                  GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
    gpu_shader pb = {0};
    if (GPU_VALID(vb))
        pb = sc_shader_for(&ld, GPU_SC_PS, k_mv_view_ps, sizeof k_mv_view_ps - 1, "mv_view_ps", NULL,
                           GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
    if (GPU_VALID(pb)) s_mvt.layout = lay_make(&ld);
    if (GPU_VALID(s_mvt.layout)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_mvt.layout, vb, pb, GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_ALL, 1);
        s_mvt.view = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vb);
    sc_shader_drop(&pb);
    if (!s_mvt.view.v) {
        printf("[D3D12] RSX_MV_VIEW: the view could not be made (%s)\n", sc_msg("?"));
        return 0;
    }
    s_mvt.view_failed = 0;
    return 1;
}

/* RSX_MV_VIEW: the velocity target over the display buffer (fi's), w x h,
 * at the end of a presented batch with twins, or all far (no twins, m set);
 * m is mv_pick's far-point matrix, or NULL. Leaves the display buffer bound
 * with disp_pass, its viewport and scissor, as rf_vp_pass's end does. */
static void mv_view(gpu_cmd* c, const gpu_pass* disp_pass, u32 par, const float* m, int all_far, u32 w, u32 h)
{
    static int on = -1, gain = -1;
    PS3_KNOB(on, ps3_env_int("RSX_MV_VIEW", 0));
    if (!on || (!s_mvt.drawn && !all_far) || !GPU_VALID(s_mvt.tex) || (all_far && !m)) return;
    if (!s_mv_view_slots) {   /* turned on live: the pool was made without its tables */
        static int said;
        if (!said) printf("[D3D12] RSX_MV_VIEW: set it at the start to see the view%c", 10);
        said = 1;
        return;
    }
    if (!mv_view_ready()) return;
    PS3_KNOB(gain, ps3_env_int("RSX_MV_VIEW_GAIN", 20));
    mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
    srv_write(mv_srv(par), s_mvt.tex, MVT_FORMAT, GPU_SWIZZLE_IDENTITY);
    float k[20] = {1.0f / (float)w, 1.0f / (float)h, (float)gain, m ? (all_far || on == 2 ? 2.0f : 1.0f) : 0.0f};
    if (m) memcpy(k + 4, m, 16 * sizeof *k);
    const gpu_viewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const gpu_rect sc = {0, 0, (int32_t)w, (int32_t)h};
    gpu_pass p;   /* the display buffer alone: the view's pipeline has no depth */
    memset(&p, 0, sizeof p);
    p.nrt = 1;
    p.rt[0] = disp_pass->rt[0];
    gpu_cmd_pass_begin(c, &p);
    gpu_cmd_set_viewport(c, &vp);
    gpu_cmd_set_scissor(c, &sc);
    gpu_cmd_set_layout(c, s_mvt.layout);
    gpu_cmd_set_pipeline(c, s_mvt.view);
    gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_rc_srv_pool, mv_srv(par)));
    gpu_cmd_push_const(c, 1, 20, k, 0);
    gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
    gpu_cmd_draw(c, 3, 1, 0, 0);
    gpu_cmd_pass_begin(c, disp_pass);
}

/* RSX_MV_LOG=<n>: the replay's half of the log, every n batches with twins. */
static void mv_pass_log(u32 sw, u32 twins)
{
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_MV_LOG", 0));
    if (lg <= 0 || !twins) return;
    s_mvt.sw += sw; s_mvt.twins += twins;
    if (++s_mvt.batches < (u32)lg) return;
    fprintf(stderr, "[MV] %u batches: %.0f twin draws and %.1f velocity target switches a batch (%ux%u)%c",
            s_mvt.batches, (double)s_mvt.twins / s_mvt.batches, (double)s_mvt.sw / s_mvt.batches,
            s_mvt.w, s_mvt.h, 10);
    s_mvt.sw = s_mvt.twins = s_mvt.batches = 0;
}

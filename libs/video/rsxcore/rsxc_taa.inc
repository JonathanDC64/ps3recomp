/*
 * ps3recomp rsxcore - TAA (RSX_AA=3): temporal anti-aliasing at the split.
 *
 * The scene is drawn a fraction of a pixel off each frame (RSX_JITTER, which
 * RSX_AA=3 turns on with 8 phases unless RSX_JITTER says otherwise), and a
 * history of the finished picture gathers those samples: an edge seen at
 * eight offsets comes out smooth, and a thin railing or a leaf that falls
 * between pixels in one frame is caught in another. RSX_AA=3 turns RSX_MV on
 * for the velocity. It runs where SMAA and FXAA run (aa_pick's split: after
 * the title's post effects, before its HUD), on the scene target T, with the
 * scene's depth and camera (scene_pick, rsxc_scene.inc). Three passes:
 *  1. motion (RGBA16F at T's size): for each pixel, the nearest of the 3 x 3
 *     around it (the smallest stored depth) gives its motion, so an edge
 *     follows the object in front, not the ground behind. The motion is the
 *     twin draws' velocity (RSX_MV) where one drew this batch, otherwise the
 *     camera's: the pixel's depth taken back through the scene camera's
 *     inverse and on through RSX_MV's far-point matrix (RfJob mv_m: this
 *     batch's clip place to the last one's), so the ground, the walls and the
 *     sky follow the camera. It writes where that point was in the last frame
 *     (UV), the view depth it had then (the matrix's w is that over the view
 *     depth now), and its view depth now (the tag);
 *  2. resolve (RGBA16F, two by turns: the history): the last frame's history
 *     read there with a Catmull-Rom filter (five bilinear taps), in YCoCg,
 *     clipped toward the mean of the pixel's 3 x 3 neighbourhood by its
 *     variance (what the neighbourhood cannot hold is not this place any
 *     more), then blended with this frame's pixel (RSX_TAA_BLEND, 0.1 of it).
 *     A history texel counts only where its depth tag matches the depth the
 *     point should have had (RSX_TAA_TOL, 0.1 of it): where something moved
 *     away, nothing old shows through (disocclusion). The new tag is stored
 *     in the history's alpha;
 *  3. out, into T (RGB; T's alpha keeps what the title keeps there): the
 *     history back to RGB, sharpened by RCAS (robust contrast-adaptive
 *     sharpening, as the published method describes it) by RSX_TAA_SHARP
 *     stops (1 by default; off or a negative value: no sharpening).
 *
 * The history starts again (that frame shows the new picture alone, as it is
 * drawn) when the last presented scene did not run TAA, T's size or format
 * changed, or RSX_MV has no far-point matrix (a camera cut, the first scene
 * after RSX_MV came on). The twin velocity is used only when it was drawn this
 * batch (RfJob's batch cleared the velocity target). A batch where TAA cannot
 * run (no scene camera, no depth at T's size) gets FXAA instead.
 *
 * No table region of its own: TAA runs in place of SMAA and FXAA, so passes
 * 1 and 2 use SMAA's two 3-wide tables of the batch's half and pass 3 the AA
 * table. With RSX_AA other than 3 and 4 nothing here runs, so the commands are
 * the same as before. RSX_AA=4 (rsxc_ffx.inc) shares pass 1 (motion, with its
 * own flag), the scene's inputs and this file's pipelines, and runs the whole
 * of TAA where FSR cannot run; s_taa.by says which of them made the history.
 *
 * RSX_TAA_LOG=1: every 600 runs (=n: every n), how often the history was followed and why
 * it was not. On rf_vp_pass's thread.
 */

#define TAA_FMT     GPU_FORMAT_R16G16B16A16_FLOAT
#define TAA_ST_RUNS 600u

/* RSX_AA=4 (FSR, rsxc_ffx.inc) and 5 (DLAA, rsxc_dlss.inc) need the same jitter, velocity and cameras, and run TAA where they cannot run. */
static int taa_wants(void) { return aa_mode() >= 3 && !knob_aa_at_present(); }

static struct {
    gpu_layout   lay3, lay1;
    gpu_pipeline motion, resolve, out[2];   /* out: RGBA8 and FP16 T */
    int          failed;
    gpu_texture  tex[4];                    /* motion, history 0, history 1, a 1 x 1 kept for good */
    gpu_view     rtv[4];
    gpu_state    st[4];
    u32          w, h, made;
    int          hcur;                      /* tex[1 + hcur] holds the last run's history */
    int          hok;                       /* ... and the last presented scene ran TAA (or FSR) */
    int          by;                        /* who made that history last: 3 TAA, 4 FSR, 5 DLAA (rsxc_ffx.inc, rsxc_dlss.inc; they keep their own) */
    u32          fmt;                       /* T's format at the last run */
    u32          runs, follow, vel, nofar, nolast, skipped, lines;
    int          fg_follow, fg_vel;         /* the last taa_run's pass 1: the history followed, the twin velocity used (taa_fg_motion repeats it) */
} s_taa;

static const char rsx_taa_src[] =
    "cbuffer K : register(b0) { float4 b0, b1, b2, b3; float4 sz; float4 zk; float4 o0; float4 o1; };\n"
    /* b0-b3: (NDC x, NDC y, stored depth, 1) to the last frame's clip place, rows;
     * sz: T's w, h, flags (1 history, 2 velocity, 4 FSR's motion: no 3 x 3 search, 0 where none), FP16 T;
     * zk: zk0, zk1 (view depth = zk0 / (zk1 - d));
     * o0: blend, tolerance, sharpness (linear; 0 none), gamma */
    "Texture2D<float4> t0 : register(t0);\n"
    "Texture2D<float4> t1 : register(t1);\n"
    "Texture2D<float4> t2 : register(t2);\n"
    "SamplerState ls : register(s0);\n"
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float view_z(float d)\n"
    "{\n"
    "    const float den = zk.y - d;\n"
    "    return (d >= 1.0 || den <= 0.0) ? 60000.0 : min(zk.x / den, 60000.0);\n"
    "}\n"
    /* 1. motion: t0 depth, t1 velocity (UV, this - last; x > 1000: none) */
    "float4 ps_motion(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const int2 hi = int2(sz.xy) - 1;\n"
    "    const uint fl = (uint)sz.z;\n"
    "    int2 q = p;\n"
    "    float dq = t0.Load(int3(p, 0)).x;\n"
    /* FSR (flag 4) dilates the depth on its own, so its motion is the pixel's */
    "    if (!(fl & 4u)) {\n"
    "        [unroll] for (int y = -1; y <= 1; y++)\n"
    "            [unroll] for (int x = -1; x <= 1; x++) {\n"
    "                const int2 s = clamp(p + int2(x, y), int2(0, 0), hi);\n"
    "                const float d = t0.Load(int3(s, 0)).x;\n"
    "                if (d < dq) { dq = d; q = s; }\n"
    "            }\n"
    "    }\n"
    "    const float vq = view_z(dq);\n"
    "    const float none = (fl & 4u) ? 0.0 : 4096.0;\n"   /* where there is no motion: TAA's marker, FSR's zero */
    "    if (!(fl & 1u)) return float4(none, 0.0, 0.0, vq);\n"
    "    const float2 uv = (float2(p) + 0.5) / sz.xy;\n"
    "    const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, dq, 1.0);\n"
    "    const float4 l = float4(dot(b0, c), dot(b1, c), dot(b2, c), dot(b3, c));\n"
    "    if (l.w <= 1e-6) return float4(none, 0.0, 0.0, vq);\n"
    "    float2 puv = float2(l.x / l.w * 0.5 + 0.5, 0.5 - l.y / l.w * 0.5);\n"
    "    if (fl & 2u) {\n"
    "        const float2 v = t1.Load(int3(q, 0)).xy;\n"
    "        if (v.x < 1000.0 && !any(isnan(v)) && !any(isinf(v))) puv = uv - v;\n"
    "    }\n"
    /* c is NDC with w 1, so l.w is the point's clip w then over its clip w now:
     * times the view depth now, the view depth it had then (as RSX_AO's) */
    "    const float ez = dq >= 1.0 ? 60000.0 : min(l.w * vq, 60000.0);\n"
    "    return float4(puv - uv, ez, vq);\n"
    "}\n"
    "float3 to_ycocg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }\n"
    "float3 to_rgb(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }\n"
    "float3 cur_at(int2 p)\n"   /* FP16 T: a reversible squeeze, so a bright spot does not outweigh its neighbours */
    "{\n"
    "    float3 c = t0.Load(int3(p, 0)).rgb;\n"
    "    if (sz.w > 0.5) { c = any(isnan(c)) ? 0.0 : clamp(c, 0.0, 65000.0); c /= 1.0 + max(max(c.r, c.g), c.b); }\n"
    "    return to_ycocg(c);\n"
    "}\n"
    "float3 hist_cr(float2 uv)\n"   /* Catmull-Rom, the 5 bilinear taps form (corners left out) */
    "{\n"
    "    const float2 sp = uv * sz.xy;\n"
    "    const float2 tc = floor(sp - 0.5) + 0.5;\n"
    "    const float2 f = sp - tc;\n"
    "    const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "    const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "    const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "    const float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "    const float2 w12 = w1 + w2;\n"
    "    const float2 o12 = w2 / w12;\n"
    "    const float2 u0 = (tc - 1.0) / sz.xy, u3 = (tc + 2.0) / sz.xy, u12 = (tc + o12) / sz.xy;\n"
    "    float3 r = 0.0;\n"
    "    float wt = 0.0, w;\n"
    "    w = w12.x * w0.y;  r += t2.SampleLevel(ls, float2(u12.x, u0.y), 0).rgb * w; wt += w;\n"
    "    w = w0.x * w12.y;  r += t2.SampleLevel(ls, float2(u0.x, u12.y), 0).rgb * w; wt += w;\n"
    "    w = w12.x * w12.y; r += t2.SampleLevel(ls, float2(u12.x, u12.y), 0).rgb * w; wt += w;\n"
    "    w = w3.x * w12.y;  r += t2.SampleLevel(ls, float2(u3.x, u12.y), 0).rgb * w; wt += w;\n"
    "    w = w12.x * w3.y;  r += t2.SampleLevel(ls, float2(u12.x, u3.y), 0).rgb * w; wt += w;\n"
    "    return r / max(wt, 1e-4);\n"
    "}\n"
    /* 2. resolve: t0 T's copy, t1 motion, t2 the last history (YCoCg, tag) */
    "float4 ps_resolve(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const int2 hi = int2(sz.xy) - 1;\n"
    "    const float4 mo = t1.Load(int3(p, 0));\n"
    "    const float3 cx = cur_at(p);\n"
    "    if (mo.x > 1000.0) return float4(cx, mo.w);\n"
    "    const float2 hu = (float2(p) + 0.5) / sz.xy + mo.xy;\n"
    "    if (hu.x < 0.0 || hu.y < 0.0 || hu.x > 1.0 || hu.y > 1.0) return float4(cx, mo.w);\n"
    /* the depth tag: the 2 x 2 history texels around, bilinear weights, those at the depth it had */
    "    const float2 g = hu * sz.xy - 0.5;\n"
    "    const float2 gf = floor(g);\n"
    "    const float2 f = g - gf;\n"
    "    float ws = 0.0;\n"
    "    [unroll] for (int y = 0; y <= 1; y++)\n"
    "        [unroll] for (int x = 0; x <= 1; x++) {\n"
    "            const int2 s = clamp(int2(gf) + int2(x, y), int2(0, 0), hi);\n"
    "            const float tg = t2.Load(int3(s, 0)).a;\n"
    "            const float bw = (x > 0 ? f.x : 1.0 - f.x) * (y > 0 ? f.y : 1.0 - f.y);\n"
    "            ws += abs(tg - mo.z) <= o0.y * mo.z + 0.05 ? bw : 0.0;\n"
    "        }\n"
    "    if (ws < 0.25) return float4(cx, mo.w);\n"
    /* the neighbourhood's mean and spread */
    "    float3 m1 = 0.0, m2 = 0.0, mn = cx, mx = cx;\n"
    "    [unroll] for (int y = -1; y <= 1; y++)\n"
    "        [unroll] for (int x = -1; x <= 1; x++) {\n"
    "            const float3 s = cur_at(clamp(p + int2(x, y), int2(0, 0), hi));\n"
    "            m1 += s; m2 += s * s; mn = min(mn, s); mx = max(mx, s);\n"
    "        }\n"
    "    m1 /= 9.0;\n"
    "    const float3 sd = sqrt(max(m2 / 9.0 - m1 * m1, 0.0));\n"
    "    const float3 lo = max(m1 - o0.w * sd, mn), hi3 = min(m1 + o0.w * sd, mx);\n"
    "    float3 h = hist_cr(hu);\n"
    /* clip toward the box's centre (not a clamp per channel: the colour keeps its hue) */
    "    const float3 ce = 0.5 * (hi3 + lo), ex = max(0.5 * (hi3 - lo), 1e-5);\n"
    "    const float3 dv = h - ce;\n"
    "    const float3 a = abs(dv / ex);\n"
    "    const float am = max(a.x, max(a.y, a.z));\n"
    "    if (am > 1.0) h = ce + dv / am;\n"
    /* the blend, weighted against flicker by brightness */
    "    const float b = lerp(1.0, o0.x, saturate(ws));\n"
    "    const float wc = b / (1.0 + cx.x), wh = (1.0 - b) / (1.0 + h.x);\n"
    "    return float4((cx * wc + h * wh) / (wc + wh), mo.w);\n"
    "}\n"
    "float3 hist_rgb(int2 p)\n"
    "{\n"
    "    return to_rgb(t0.Load(int3(clamp(p, int2(0, 0), int2(sz.xy) - 1), 0)).rgb);\n"
    "}\n"
    /* 3. out: t0 the new history */
    "float4 ps_out(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 p = int2(pos.xy);\n"
    "    float3 e = hist_rgb(p);\n"
    "    if (o0.z > 0.0) {\n"   /* RCAS: the most negative lobe that keeps the cross inside [0, 1] */
    "        const float3 b = hist_rgb(p + int2(0, -1)), d = hist_rgb(p + int2(-1, 0));\n"
    "        const float3 fr = hist_rgb(p + int2(1, 0)), h = hist_rgb(p + int2(0, 1));\n"
    "        const float3 mn4 = min(min(b, d), min(fr, h)), mx4 = max(max(b, d), max(fr, h));\n"
    "        const float3 hmin = min(mn4, e) / max(4.0 * mx4, 1e-5);\n"
    "        const float3 hmax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1e-5);\n"
    "        const float3 lb = max(-hmin, hmax);\n"
    "        const float3 lw = float3(0.5, 1.0, 0.5);\n"
    "        const float bl = dot(b, lw), dl = dot(d, lw), fl = dot(fr, lw), hl = dot(h, lw), el = dot(e, lw);\n"
    "        const float rg = max(max(max(bl, dl), max(fl, hl)), el) - min(min(min(bl, dl), min(fl, hl)), el);\n"
    "        const float nz = 1.0 - 0.5 * saturate(abs(0.25 * (bl + dl + fl + hl) - el) / max(rg, 1e-5));\n"
    "        const float lobe = max(-0.1875, min(max(lb.r, max(lb.g, lb.b)), 0.0)) * o0.z * nz;\n"
    "        e = (lobe * (b + d + fr + h) + e) / (4.0 * lobe + 1.0);\n"
    "    }\n"
    "    if (sz.w > 0.5) e = max(e, 0.0) / max(1.0 - max(max(e.r, e.g), e.b), 1e-3);\n"   /* the squeeze undone */
    "    return float4(max(e, 0.0), 1.0);\n"
    "}\n";

/* The passes' two layouts' descriptions (FSR's, rsxc_ffx.inc, are the same). */
static void taa_lay_descs(gpu_layout_desc* l3, gpu_layout_desc* l1)
{
    memset(l3, 0, sizeof *l3);
    l3->nslots = 2;
    l3->slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 3, GPU_VIS_PIXEL);   /* SMAA's 3-wide tables */
    l3->slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 32, GPU_VIS_PIXEL);
    l3->nstatic = 1;
    l3->statics[0] = pass_sampler(GPU_FILTER(1, 1, 1, 0), 0);
    *l1 = *l3;
    l1->slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 1, GPU_VIS_PIXEL);   /* the AA table */
}

static int taa_ready(void)
{
    if (s_taa.motion.v && s_taa.resolve.v && s_taa.out[0].v && s_taa.out[1].v) return 1;
    if (s_taa.failed || !s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_taa.failed = 1;   /* until it is made */
    gpu_layout_desc l3, l1;
    taa_lay_descs(&l3, &l1);
    const size_t n = sizeof rsx_taa_src - 1;
    const u32 fl = GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE;
    gpu_shader vs3 = sc_shader_for(&l3, GPU_SC_VS, rsx_taa_src, n, "rsx_taa", "vs_main", fl);
    gpu_shader vs1 = sc_shader_for(&l1, GPU_SC_VS, rsx_taa_src, n, "rsx_taa", "vs_main", fl);
    gpu_shader pm = {0}, pr = {0}, po = {0};
    int ok = GPU_VALID(vs3) && GPU_VALID(vs1);
    if (ok) ok = GPU_VALID(pm = sc_shader_for(&l3, GPU_SC_PS, rsx_taa_src, n, "rsx_taa", "ps_motion", fl));
    if (ok) ok = GPU_VALID(pr = sc_shader_for(&l3, GPU_SC_PS, rsx_taa_src, n, "rsx_taa", "ps_resolve", fl));
    if (ok) ok = GPU_VALID(po = sc_shader_for(&l1, GPU_SC_PS, rsx_taa_src, n, "rsx_taa", "ps_out", fl));
    if (!ok) printf("[TAA] shader compile failed: %s\n", sc_msg("?"));
    if (ok) { s_taa.lay3 = lay_make(&l3); s_taa.lay1 = lay_make(&l1); }
    if (ok && GPU_VALID(s_taa.lay3) && GPU_VALID(s_taa.lay1)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_taa.lay3, vs3, pm, TAA_FMT, GPU_WRITE_ALL, 1);
        s_taa.motion = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_taa.lay3, vs3, pr, TAA_FMT, GPU_WRITE_ALL, 1);
        s_taa.resolve = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_taa.lay1, vs1, po, GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_taa.out[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_taa.out[1] = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs3); sc_shader_drop(&vs1);
    sc_shader_drop(&pm); sc_shader_drop(&pr); sc_shader_drop(&po);
    if (!s_taa.motion.v || !s_taa.resolve.v || !s_taa.out[0].v || !s_taa.out[1].v) {
        printf("[TAA] the passes could not be made: FXAA instead\n");
        return 0;
    }
    s_taa.failed = 0;
    return 1;
}

static int taa_tex_make(int i, u32 w, u32 h)
{
    rc_grave_tex(&s_taa.tex[i]);   /* the open list may still use it (its view goes with it) */
    s_taa.rtv[i].id = 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1;
    td.format = TAA_FMT;
    td.samples = 1;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED;
    td.state = GPU_STATE_RENDER_TARGET;
    td.clear_format = TAA_FMT;
    s_taa.tex[i] = gpu_texture_create(s_rc_dev, &td);
    if (!GPU_VALID(s_taa.tex[i])) return 0;
    gpu_view_desc rv;
    memset(&rv, 0, sizeof rv);
    rv.texture = s_taa.tex[i];
    rv.kind = GPU_VIEW_RTV;
    s_taa.rtv[i] = gpu_view_get(s_rc_dev, &rv);
    s_taa.st[i] = GPU_STATE_RENDER_TARGET;
    return s_taa.rtv[i].id != 0;
}

/* The motion target and the histories at w x h (made again when the size
 * changes; the history then starts again). */
static int taa_targets(u32 w, u32 h)
{
    if (s_taa.w == w && s_taa.h == h) return s_taa.made;
    s_taa.w = w; s_taa.h = h;
    s_taa.hok = 0;
    s_taa.made = taa_tex_make(0, w, h) && taa_tex_make(1, w, h) && taa_tex_make(2, w, h) &&
                 (GPU_VALID(s_taa.tex[3]) || taa_tex_make(3, 1, 1));
    if (!s_taa.made) printf("[TAA] no %ux%u targets: FXAA instead\n", w, h);
    return s_taa.made;
}

static void taa_state(gpu_cmd* c, int i, gpu_state to)
{
    if (s_taa.st[i] == to) return;
    gpu_cmd_barrier(c, s_taa.tex[i], s_taa.st[i], to);
    s_taa.st[i] = to;
}

static void taa_draw(gpu_cmd* c, gpu_view rtv, u32 w, u32 h, gpu_layout lay, gpu_pipeline p, u32 table, const float* k)
{
    const gpu_viewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const gpu_rect sc = {0, 0, (int32_t)w, (int32_t)h};
    aa_target(rtv);
    gpu_cmd_set_viewport(c, &vp);
    gpu_cmd_set_scissor(c, &sc);
    gpu_cmd_set_layout(c, lay);
    gpu_cmd_set_pipeline(c, p);
    gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_rc_srv_pool, table));
    gpu_cmd_push_const(c, 1, 32, k, 0);
    gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
    gpu_cmd_draw(c, 3, 1, 0, 0);
}

static float taa_knob_f(const char* name, float def, float lo, float hi)
{
    const char* e = getenv(name);
    if (!e || !*e) return def;
    if (!strcmp(e, "off") && lo == 0.0f) return -1.0f;   /* (RSX_TAA_SHARP=off) */
    const float v = (float)atof(e);
    return (v >= lo && v <= hi) ? v : def;
}

/* The batch's scene picked, but TAA did not run on it: the next one starts
 * the history again. */
static void taa_forget(void) { s_taa.hok = 0; }

/* A batch that picked TAA takes the history's state; taa_run gives it back,
 * so a pick whose split is never reached also starts the history again. */
static int taa_take(void) { const int h = s_taa.hok; s_taa.hok = 0; return h; }

static void taa_count(int follow, int vel, int mv_far)
{
    s_taa.runs++;
    if (follow) { s_taa.follow++; if (vel) s_taa.vel++; }
    else if (!s_taa.hok || s_taa.by != 3) s_taa.nolast++;
    else if (!mv_far) s_taa.nofar++;
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_TAA_LOG", 0));
    if (s_taa.runs < (lg > 1 ? (u32)lg : TAA_ST_RUNS)) return;
    if (lg > 0 && s_taa.lines < 50) {
        s_taa.lines++;
        printf("[TAA] %u runs: history followed in %u (twin velocity in %u); started again: %u the last"
               " scene had none, %u no far-point matrix (a camera cut); %u batches got FXAA%c",
               s_taa.runs, s_taa.follow, s_taa.vel, s_taa.nolast, s_taa.nofar, s_taa.skipped, 10);
    }
    s_taa.runs = s_taa.follow = s_taa.vel = s_taa.nolast = s_taa.nofar = s_taa.skipped = 0;
}

static void taa_mul4(const double* a, const double* b, double* o)
{
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double v = 0.0;
            for (int k = 0; k < 4; k++) v += a[i * 4 + k] * b[k * 4 + j];
            o[i * 4 + j] = v;
        }
}

/* Pass 1's inputs in the AA table's first three slots (at3 + 0 depth, + 1 the
 * twin velocity or the 1 x 1, + 2 the 1 x 1): shared with FSR (rsxc_ffx.inc).
 * The depth and the velocity target are already shader resources. */
static void taa_motion_in(const SceneCam* sc, int vel, u32 at3)
{
    srv_write(at3 + 0, s_zeta[sc->z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 1, vel ? s_mvt.tex : s_taa.tex[3], vel ? MVT_FORMAT : TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 2, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
}

/* Pass 1, motion, into s_taa.tex[0]: fills k[0..21] (the caller zeroed k and
 * set k[24..27]) and draws. follow: the camera's matrix is used (the history
 * is followed), vel: the twin velocity too; extra: more flag bits (4: FSR's).
 * Leaves tex[0] a shader resource. */
static void taa_motion_pass(const SceneCam* sc, const OffRT* r, int follow, int vel, u32 extra, const float* mv_m,
                            u32 at3, float* k)
{
    if (follow) {
        /* (NDC x, NDC y, stored depth, 1) to the last frame's clip place:
         * mv_m x (m x mi). The scene camera's own c0-c3 (sc->m, sc->mi) are
         * the unjittered ones, and the history is the unjittered picture. */
        double m[16], mi[16], mvm[16], a[16], b[16];
        for (int i = 0; i < 16; i++) { m[i] = sc->m[i]; mi[i] = sc->mi[i]; mvm[i] = mv_m[i]; }
        taa_mul4(m, mi, a);
        taa_mul4(mvm, a, b);
        for (int i = 0; i < 16; i++) k[i] = (float)b[i];
    }
    k[16] = (float)r->hw; k[17] = (float)r->hh;
    k[18] = (float)((follow ? 1u : 0u) | (follow && vel ? 2u : 0u) | extra);
    k[19] = r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT ? 1.0f : 0.0f;
    k[20] = sc->zk[0]; k[21] = sc->zk[1];
    gpu_cmd* const c = s_rc_cmd;
    taa_state(c, 0, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_taa.rtv[0], r->hw, r->hh, s_taa.lay3, s_taa.motion, at3 + 0, k);
    taa_state(c, 0, GPU_STATE_PIXEL_SHADER_RESOURCE);
}

/* The passes on T (sc->t, aa_pick's target), at the split: par the batch's
 * frame half; mv_m and mv_far RfJob's far-point matrix; vel 1 when the
 * velocity target was cleared and drawn this batch; hok taa_take's. Leaves T in
 * RENDER_TARGET, its depth and the velocity target as they were; the caller
 * binds the batch's state again. 1 when it ran (0: the caller runs FXAA). */
static int taa_run(const SceneCam* sc, u32 par, const float* mv_m, int mv_far, int vel, int hok)
{
    s_taa.hok = hok;
    OffRT* r = &s_d3d.off_rt[sc->t];
    const int fp16 = r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT;
    if (!GPU_VALID(r->tex) || (r->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && !fp16) || r->hw != sc->w || r->hh != sc->h ||
        sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) || s_zeta[sc->z].hw != r->hw || s_zeta[sc->z].hh != r->hh ||
        !taa_ready() || !taa_targets(r->hw, r->hh) || !GPU_VALID(off_rt_snapshot(sc->t))) {
        s_taa.skipped++;
        s_taa.hok = 0;
        return 0;
    }
    static unsigned gen;
    static float blend = 0.1f, tol = 0.1f, sharp = 1.0f, gamma = 1.0f;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        blend = taa_knob_f("RSX_TAA_BLEND", 0.1f, 0.02f, 1.0f);
        tol = taa_knob_f("RSX_TAA_TOL", 0.1f, 0.0f, 10.0f);
        sharp = taa_knob_f("RSX_TAA_SHARP", 1.0f, 0.0f, 4.0f);
        gamma = taa_knob_f("RSX_TAA_GAMMA", 1.0f, 0.25f, 4.0f);
    }
    gpu_cmd* const c = s_rc_cmd;
    vel = vel && GPU_VALID(s_mvt.tex) && s_mvt.w == r->hw && s_mvt.h == r->hh;
    const int follow = s_taa.hok && s_taa.by == 3 && mv_far && s_taa.fmt == r->dxgi;
    taa_count(follow, follow && vel, mv_far);
    const int prev = 1 + s_taa.hcur, cur = 1 + (s_taa.hcur ^ 1);
    const u32 at3 = smaa_srv(), at1 = aa_srv();   /* (s_rf_par's: this batch's half) */
    (void)par;
    const gpu_state zst = s_zeta[sc->z].st, vst = s_mvt.st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    if (vel) mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
    taa_state(c, prev, GPU_STATE_PIXEL_SHADER_RESOURCE);
    taa_state(c, 3, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* Every slot written, so no table holds a stale descriptor. + 2 is the
     * one SMAA never writes (its windows' unused third): it gets the 1 x 1
     * texture that is never dropped, so SMAA after TAA binds no dropped one.
     * The others SMAA and FXAA write again before each of their draws. */
    taa_motion_in(sc, vel, at3);
    srv_write(at3 + 3, r->snap_tex, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 4, s_taa.tex[0], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at3 + 5, s_taa.tex[prev], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at1, s_taa.tex[cur], TAA_FMT, GPU_SWIZZLE_IDENTITY);

    float k[32];
    memset(k, 0, sizeof k);
    k[24] = blend; k[25] = tol; k[26] = sharp > 0.0f && !s_shp_go ? exp2f(-sharp) : 0.0f;   /* (RSX_SHARPEN sharpens once, rsxc_sharp.inc) */ k[27] = gamma;
    /* 1. motion */
    taa_motion_pass(sc, r, follow, vel, 0u, mv_m, at3, k);
    /* 2. resolve, into the other history */
    /* (the copy is a shader resource since off_rt_snapshot) */
    taa_state(c, cur, GPU_STATE_RENDER_TARGET);
    taa_draw(c, s_taa.rtv[cur], r->hw, r->hh, s_taa.lay3, s_taa.resolve, at3 + 3, k);
    taa_state(c, cur, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* 3. out, into T */
    off_rt_transition(sc->t, GPU_STATE_RENDER_TARGET);
    taa_draw(c, r->rtv, r->hw, r->hh, s_taa.lay1, s_taa.out[fp16], at1, k);
    zeta_transition(sc->z, zst);
    if (vel) mvt_state(c, vst);
    s_taa.hcur ^= 1;
    s_taa.hok = 1;
    s_taa.by = 3;
    s_taa.fmt = r->dxgi;
    s_taa.fg_follow = follow;
    s_taa.fg_vel = vel;
    return 1;
}

#if defined(RC_FG_D3D12)
/* RSX_FG=1 (FSR 3.1's frame generation) with TAA as the AA: right after taa_run, pass 1 again in FSR's form (flag 4: no 3 x 3
 * search, 0 where there is no motion) into the motion target, which TAA's own resolve has finished with. The same
 * vectors as FSR's and DLSS's runs give, for frame generation's prepare (fg_ran_taa, rsxc_fg.inc). The depth and the
 * velocity target are left as they were; the caller binds the batch's state again, as after taa_run. */
static void taa_fg_motion(const SceneCam* sc, const float* mv_m)
{
    OffRT* const r = &s_d3d.off_rt[sc->t];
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
    zeta_transition(sc->z, zst);
    if (vel) mvt_state(c, vst);
}
#endif

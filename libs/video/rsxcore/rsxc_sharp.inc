/*
 * ps3recomp rsxcore - RSX_SHARPEN: one sharpening pass after the upscaler or the
 * anti-aliasing engine, before the HUD.
 *
 * RSX_SHARPEN=<0..100> (live; unset, empty or "default": off, and nothing here
 * runs). A percentage turns the engines' own sharpening off (FSR's RCAS, TAA's
 * one-stop pass) and sharpens once, here, for every engine that runs on the scene
 * target (TAA, FSR, DLSS/DLAA); 0 is no sharpening at all. Written from scratch:
 * an unsharp step against the blur of the picture's neighbours (half from the four
 * next to it, half from the four two pixels away: a picture a DLSS or FSR brings up
 * from below the window's size is soft over about two pixels, and one pixel's reach
 * does not see that), SHP_GAIN times the difference, kept inside the range of the
 * pixel and its four neighbours (the output never passes their lowest or highest
 * value: no halo, whatever the strength; a pixel at a local peak of fine texture
 * is not pushed past it); the strength is how far the pixel goes towards that
 * result (0% not at all, 100% all the way), with these things that make it adaptive:
 *  - contrast: hard edges get less of it than soft texture (a step that is
 *    already crisp has nothing to gain, and is where halos come from), and a
 *    difference of a level or two of the 8 bits (grain, rounding) gets none;
 *  - depth: the scene's depth buffer (it is sampled at its own size, so it works
 *    below the output's) says what is sky and how far a pixel is. The sky and the
 *    far plane are left alone, strength falls from 80 m to 800 m, and a pixel
 *    whose neighbour is at a very different depth (an outline against what is far
 *    behind it) gets less, so there is no halo round a character against a wall;
 *  - HDR: an FP16 target is read through the same squeeze TAA uses, so a bright
 *    light does not outweigh its neighbours and is not brightened by the step.
 * Alpha is left as it is (the title keeps the depth of field's mask there).
 *
 * Where: on the target that holds the finished scene at the output's size and
 * nothing of the HUD yet. With the UI split (rsxc_ui.inc) that is T' right after
 * the split (and up_land, for FSR and DLSS below native); without it, T right
 * after the engine's pass. The pass reads a copy of the target (shp_snapshot: its own texture, at the output's size)
 * and the scene's depth, and draws into the target's RGB. One full-screen pass,
 * at the output's size, only while the percentage is above 0.
 *
 * Tables: a 4-wide one of its own a half (POST_SRV_SHP: the copy, the depth, the
 * 1 x 1 TAA keeps twice), so no earlier pass of the batch reads one that is
 * rewritten (a descriptor is written when the pass is recorded, and an earlier
 * pass reads it when the list runs). The pool has them only when RSX_SHARPEN is
 * set at the start or RSX_SHARPEN_SLOTS=1 is (rsxc_state.inc, rsxc_init.inc: the
 * pool is made as before without either, and a percentage set later then does
 * nothing but say so once). RSX_SHARPEN_LOG=0 stops the [SHARPEN] lines.
 * RSX_SHARPEN_DEBUG (live, for the tests, never set in play): 1 makes the pass
 * write its strength, depth fade and depth-edge factor as R, G, B; 2 its contrast
 * factor, local contrast and depth jump; 3 how far it moved each pixel (8x, in R
 * and B) beside the depth fade (G): the numbers behind "the sky is left alone".
 * On rf_vp_pass's thread.
 */

#define SHP_NEAR_M 80.0f    /* strength starts to fall here (metres) ... */
#define SHP_FAR_M  800.0f   /* ... and is gone here */
#define SHP_GAIN   6.0f     /* the full step is this times the pixel's difference from the blur of its neighbours, kept in the cross's range; the strength blends towards it */
#define SHP_REACH  0.5f     /* how much of that blur is from two pixels away rather than one */
#define SHP_EDGE_LOSS 0.2f  /* what a hard edge loses of the strength */

/* shp_pct (RSX_SHARPEN's percent, -1 for "default") is in rsxc_up.inc: the engines read it. */

static const char rsx_shp_src[] =
    "cbuffer K : register(b0) { float4 p0; float4 p1; float4 p2; float4 p3; };\n"
    /* p0: amount (0..1), near, far, FP16 target; p1: zk0, zk1, depth w, depth h; p2: target w, h, debug (RSX_SHARPEN_DEBUG, for the tests: 1 writes amount, depth fade, edge as R, G, B; 2 writes adapt, contrast, depth jump), gain; p3: reach (0: the blur is the four neighbours, 1: the four two pixels away), hard-edge loss */
    "Texture2D<float4> t0 : register(t0);\n"   /* the target's copy */
    "Texture2D<float4> t1 : register(t1);\n"   /* the scene's depth */
    "Texture2D<float4> t2 : register(t2);\n"   /* (the 1 x 1: the table is three wide) */
    "SamplerState ls : register(s0);\n"
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float view_z(float d)\n"
    "{\n"
    "    const float den = p1.y - d;\n"
    "    return (d >= 1.0 || den <= 0.0) ? 60000.0 : min(p1.x / den, 60000.0);\n"
    "}\n"
    "float3 enc(float3 c)\n"
    "{\n"
    "    if (p0.w > 0.5) { c = any(isnan(c)) ? 0.0 : clamp(c, 0.0, 65000.0); c /= 1.0 + max(max(c.r, c.g), c.b); }\n"
    "    return c;\n"
    "}\n"
    "float3 dec(float3 e)\n"
    "{\n"
    "    if (p0.w > 0.5) e = max(e, 0.0) / max(1.0 - max(max(e.r, e.g), e.b), 1e-3);\n"
    "    return e;\n"
    "}\n"
    "float3 tap(int2 p)\n"
    "{\n"
    "    return enc(t0.Load(int3(clamp(p, int2(0, 0), int2(p2.xy) - 1), 0)).rgb);\n"
    "}\n"
    "float4 shade(float4 pos)\n"
    "{\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const float3 raw = t0.Load(int3(p, 0)).rgb;\n"
    /* depth at the pixel, and one output pixel away on each side (in depth texels: at least one) */
    "    const int2 dsz = int2(p1.zw);\n"
    "    const int2 dp = clamp(int2((float2(p) + 0.5) / p2.xy * p1.zw), int2(0, 0), dsz - 1);\n"
    "    const int2 st = max(int2(p1.zw / p2.xy + 0.5), int2(1, 1));\n"
    "    const float zc = view_z(t1.Load(int3(dp, 0)).x);\n"
    "    const float fd = 1.0 - smoothstep(p0.y, p0.z, zc);\n"
    "    if (fd <= 0.0) return (p2.z > 0.5 && p2.z < 2.5) ? float4(0.0, 0.0, 0.0, 1.0) : float4(raw, 1.0);\n"   /* sky, the far plane: as it is */
    "    const float zl = view_z(t1.Load(int3(clamp(dp - int2(st.x, 0), int2(0, 0), dsz - 1), 0)).x);\n"
    "    const float zr = view_z(t1.Load(int3(clamp(dp + int2(st.x, 0), int2(0, 0), dsz - 1), 0)).x);\n"
    "    const float zu = view_z(t1.Load(int3(clamp(dp - int2(0, st.y), int2(0, 0), dsz - 1), 0)).x);\n"
    "    const float zd = view_z(t1.Load(int3(clamp(dp + int2(0, st.y), int2(0, 0), dsz - 1), 0)).x);\n"
    "    const float4 zn = float4(zl, zr, zu, zd);\n"
    "    const float4 rel = abs(zn - zc) / max(min(zn, zc), 0.5);\n"
    "    const float jump = max(max(rel.x, rel.y), max(rel.z, rel.w));\n"
    "    const float edge = 1.0 - smoothstep(0.1, 0.6, jump);\n"   /* an outline against what is far behind: none */
    "    const float3 e = tap(p);\n"
    "    const float3 b = tap(p + int2(0, -1)), d = tap(p + int2(-1, 0));\n"
    "    const float3 f = tap(p + int2(1, 0)), h = tap(p + int2(0, 1));\n"
    "    const float3 lw = float3(0.25, 0.5, 0.25);\n"
    "    const float lb = dot(b, lw), ld = dot(d, lw), lf = dot(f, lw), lh = dot(h, lw), le = dot(e, lw);\n"
    "    const float rng = max(max(max(lb, ld), max(lf, lh)), le) - min(min(min(lb, ld), min(lf, lh)), le);\n"
    "    const float adapt = 1.0 - p3.y * saturate(rng * 2.5);\n"   /* soft texture gets all of it, a hard edge what SHP_EDGE_LOSS leaves */
    "    const float amt = p0.x * adapt * fd * edge;\n"
    "    if (p2.z > 1.5 && p2.z < 2.5) return float4(adapt, saturate(rng * 2.5), saturate(jump), 1.0);\n"   /* RSX_SHARPEN_DEBUG=2 */
    "    if (p2.z > 0.5 && p2.z < 1.5) return float4(amt, fd, edge, 1.0);\n"   /* RSX_SHARPEN_DEBUG=1: the numbers, for the tests */
    "    if (amt <= 0.0) return float4(raw, 1.0);\n"
    "    const float3 avg4 = 0.25 * (b + d + f + h);\n"
    "    const float3 avgw = 0.25 * (tap(p + int2(0, -2)) + tap(p + int2(-2, 0)) + tap(p + int2(2, 0)) + tap(p + int2(0, 2)));\n"
    "    const float3 avg = lerp(avg4, avgw, p3.x);\n"
    /* (a difference of a level or two of the 8 bits is grain and rounding: left alone, so it is not boosted) */
    "    const float amc = amt * smoothstep(0.002, 0.008, abs(le - dot(avg, lw)));\n"
    /* (nothing to push, or a light past the squeeze's 0.995 (about 199 on an FP16 target): the pixel as it is, not
     * its round trip through the squeeze, which would cut such a light down to 199) */
    "    if (amc <= 0.0 || (p0.w > 0.5 && max(max(e.r, e.g), e.b) > 0.995)) return float4(raw, 1.0);\n"
    "    const float3 lo = min(min(min(b, d), min(f, h)), e), hi = max(max(max(b, d), max(f, h)), e);\n"
    /* The full push (SHP_GAIN times the pixel's difference from the blur), kept in the range of the cross (lo, hi)
     * and not past it: no halo. The strength (and the adaptive factors) then blend the pixel into that result, so a
     * percent is that share of the way and the slider is graded all the way up. */
    "    const float3 full = clamp(e + p2.w * (e - avg), lo, hi);\n"
    "    float3 s = lerp(e, full, saturate(amc));\n"
    "    s = p0.w > 0.5 ? min(s, 0.995) : saturate(s);\n"
    "    return float4(dec(s), 1.0);\n"
    "}\n"
    "float4 ps_main(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const float4 o = shade(pos);\n"
    "    if (p2.z < 2.5) return o;\n"
    /* RSX_SHARPEN_DEBUG=3: how far the pass moved the pixel (8x, R, B) and the depth fade there (G), in one frame */
    "    const int2 p = int2(pos.xy);\n"
    "    const int2 dp = clamp(int2((float2(p) + 0.5) / p2.xy * p1.zw), int2(0, 0), int2(p1.zw) - 1);\n"
    "    const float fd = 1.0 - smoothstep(p0.y, p0.z, view_z(t1.Load(int3(dp, 0)).x));\n"
    "    const float mv = saturate(8.0 * max(max(abs(o.r - t0.Load(int3(p, 0)).r), abs(o.g - t0.Load(int3(p, 0)).g)),\n"
    "                                        abs(o.b - t0.Load(int3(p, 0)).b)));\n"
    "    return float4(mv, fd, mv, 1.0);\n"
    "}\n";

static struct {
    gpu_layout   lay;      /* TAA's layout with a four-wide table (the table region's size) */
    gpu_pipeline pso[2];   /* RGBA8 and FP16 target */
    int          failed;
    u32          runs, lines;
    int          lpct;     /* the percent last logged (-2: none yet) */
    int          said;
    gpu_texture  snap;     /* the pass's own copy of the target (shp_snapshot), and what it was made for */
    u32          sw, sh, sdxgi, recreated;
    gpu_state    sst;
} s_shp = {{0}, {{0}, {0}}, 0, 0, 0, -2, 0};

/* The pass's pipelines, on TAA's layout with a four-wide table. */
static int shp_ready(void)
{
    if (s_shp.pso[0].v && s_shp.pso[1].v) return 1;
    if (s_shp.failed || !s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_shp.failed = 1;   /* until it is made */
    gpu_layout_desc l4, l1;
    taa_lay_descs(&l4, &l1);
    l4.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 4, GPU_VIS_PIXEL);
    const size_t n = sizeof rsx_shp_src - 1;
    const u32 fl = GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE;
    gpu_shader vs = sc_shader_for(&l4, GPU_SC_VS, rsx_shp_src, n, "rsx_shp", "vs_main", fl);
    gpu_shader ps = {0};
    int ok = GPU_VALID(vs);
    if (ok) ok = GPU_VALID(ps = sc_shader_for(&l4, GPU_SC_PS, rsx_shp_src, n, "rsx_shp", "ps_main", fl));
    if (!ok) printf("[SHARPEN] shader compile failed: %s\n", sc_msg("?"));
    if (ok) s_shp.lay = lay_make(&l4);
    if (ok && GPU_VALID(s_shp.lay)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_shp.lay, vs, ps, GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_shp.pso[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_shp.pso[1] = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs);
    sc_shader_drop(&ps);
    if (!s_shp.pso[0].v || !s_shp.pso[1].v) {
        printf("[SHARPEN] the pass could not be made: no sharpening\n");
        return 0;
    }
    s_shp.failed = 0;
    return 1;
}

/* Whether this batch's sharpening is the pass's, asked before the engine runs (the scene sc, ui_t the UI split's
 * target, -1: none), so the engine leaves its own sharpening off exactly when shp_run can draw (0% too: none at all).
 * The pass waits for the finished scene: T' after the split (the scene's own slot), or T with no split and nothing
 * for up_land to land (no upscale). It needs the pool's tables, a target it can read and draw, the depth, TAA's
 * 1 x 1 texture and its pipelines. */
static int shp_plan(const SceneCam* sc, int ui_t)
{
    if (shp_pct() < 0 || !sc || sc->z < 0 || sc->t < 0) return 0;
    if (!s_shp_slots) {   /* turned on live in a session whose pool was made without its tables */
        if (!s_shp.said++) printf("[SHARPEN] the pool has no tables for it: set RSX_SHARPEN or RSX_SHARPEN_SLOTS=1 at the start\n");
        return 0;
    }
    if (ui_t >= 0 ? ui_t != sc->t : up_on()) return 0;
    const OffRT* r = &s_d3d.off_rt[sc->t];
    if (!GPU_VALID(r->tex) || (r->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && r->dxgi != GPU_FORMAT_R16G16B16A16_FLOAT) ||
        !GPU_VALID(s_zeta[sc->z].tex))
        return 0;
    if (!GPU_VALID(s_taa.tex[3]) && !taa_tex_make(3, 1, 1)) return 0;
    return shp_ready();
}

/* The pass's own copy of the target. The engines' (off_rt_snapshot) is at the render size, the pass's at the
 * output's: one texture for both would be made again twice a frame. Otherwise as off_rt_snapshot. */
static gpu_texture shp_snapshot(int slot)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (!GPU_VALID(r->tex)) return k_rc_no_tex;
    if (GPU_VALID(s_shp.snap) && (s_shp.sw != r->hw || s_shp.sh != r->hh || s_shp.sdxgi != r->dxgi))
        rc_grave_tex(&s_shp.snap);   /* the open list may still use it */
    if (!GPU_VALID(s_shp.snap)) {
        gpu_texture_desc td;
        memset(&td, 0, sizeof td);
        td.width = r->hw; td.height = r->hh; td.layers = 1; td.mips = 1;
        td.format = (gpu_format)r->dxgi; td.samples = 1;
        td.use = GPU_USE_SAMPLED | GPU_USE_COPY_DST;
        td.state = GPU_STATE_COPY_DEST;
        s_shp.snap = gpu_texture_create(s_rc_dev, &td);
        if (!GPU_VALID(s_shp.snap)) return k_rc_no_tex;
        s_shp.sw = r->hw; s_shp.sh = r->hh; s_shp.sdxgi = r->dxgi;
        s_shp.sst = GPU_STATE_COPY_DEST;
        s_shp.recreated++;
    }
    const gpu_state back = r->st;
    off_rt_transition(slot, GPU_STATE_COPY_SOURCE);
    if (s_shp.sst != GPU_STATE_COPY_DEST)
        gpu_cmd_barrier(s_rc_cmd, s_shp.snap, s_shp.sst, GPU_STATE_COPY_DEST);
    gpu_cmd_copy_texture_whole(s_rc_cmd, s_shp.snap, r->tex);
    gpu_cmd_barrier(s_rc_cmd, s_shp.snap, GPU_STATE_COPY_DEST, GPU_STATE_PIXEL_SHADER_RESOURCE);
    s_shp.sst = GPU_STATE_PIXEL_SHADER_RESOURCE;
    off_rt_transition(slot, back);
    return s_shp.snap;
}

/* The sharpening pass on slot t (the scene's target: T, or T' after the split), with the scene's depth (sc->z). 1
 * when it drew (the caller binds the batch's state again). */
static int shp_run(const SceneCam* sc, int t)
{
    const int pct = shp_pct();
    if (pct <= 0 || !sc || sc->z < 0 || t < 0 || !s_shp_slots) return 0;
    OffRT* r = &s_d3d.off_rt[t];
    const int fp16 = r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT;
    if (!GPU_VALID(r->tex) || (r->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && !fp16) || !GPU_VALID(s_zeta[sc->z].tex) ||
        !GPU_VALID(s_taa.tex[3]) || !shp_ready())
        return 0;
    const gpu_texture snap = shp_snapshot(t);
    if (!GPU_VALID(snap)) return 0;
    gpu_cmd* const c = s_rc_cmd;
    const u32 at = POST_SRV_SHP + 4u * s_rf_par;   /* (this batch's half's) */
    const gpu_state zst = s_zeta[sc->z].st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    taa_state(c, 3, GPU_STATE_PIXEL_SHADER_RESOURCE);
    srv_write(at + 0, snap, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 1, s_zeta[sc->z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    srv_write(at + 2, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 3, s_taa.tex[3], TAA_FMT, GPU_SWIZZLE_IDENTITY);
    float k[32];
    memset(k, 0, sizeof k);
    k[0] = (float)pct / 100.0f; k[1] = SHP_NEAR_M; k[2] = SHP_FAR_M; k[3] = fp16 ? 1.0f : 0.0f;
    k[4] = sc->zk[0]; k[5] = sc->zk[1]; k[6] = (float)s_zeta[sc->z].hw; k[7] = (float)s_zeta[sc->z].hh;
    k[8] = (float)r->hw; k[9] = (float)r->hh;
    {   /* RSX_SHARPEN_GAIN, _REACH, _EDGE_LOSS (live, for the tests): the three SHP_ values above */
        static float gn = -1.0f, rc = -1.0f, el = -1.0f;
        PS3_KNOB(gn, taa_knob_f("RSX_SHARPEN_GAIN", SHP_GAIN, 0.0f, 16.0f));
        PS3_KNOB(rc, taa_knob_f("RSX_SHARPEN_REACH", SHP_REACH, 0.0f, 1.0f));
        PS3_KNOB(el, taa_knob_f("RSX_SHARPEN_EDGE_LOSS", SHP_EDGE_LOSS, 0.0f, 1.0f));
        k[11] = gn; k[12] = rc; k[13] = el;
    }
    { static int dbg = -1; PS3_KNOB(dbg, ps3_env_int("RSX_SHARPEN_DEBUG", 0)); k[10] = (float)dbg; }
    off_rt_transition(t, GPU_STATE_RENDER_TARGET);
    taa_draw(c, r->rtv, r->hw, r->hh, s_shp.lay, s_shp.pso[fp16], at, k);
    zeta_transition(sc->z, zst);
    s_shp.runs++;
    if (s_shp.lpct != pct && ps3_env_int("RSX_SHARPEN_LOG", 1) && s_shp.lines++ < 20) {
        printf("[SHARPEN] %d%% on %s at %ux%u (depth %ux%u)\n", pct, aa_mode() == 3 ? "TAA" : aa_mode() == 4 ? "FSR" : "DLSS",
               r->hw, r->hh, s_zeta[sc->z].hw, s_zeta[sc->z].hh);
    }
    s_shp.lpct = pct;
    return 1;
}

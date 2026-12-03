/*
 * ps3recomp rsxcore - RSX_MBLUR, motion blur along each pixel's own motion.
 *
 * A title's camera blur takes one matrix for the whole screen: the world is
 * taken as still, so what moves by itself (an enemy, a swing) gets the
 * camera's blur, not its own. With RSX_MBLUR=1 (live) the core draws its own
 * blur in place of that draw, named by RSX_MBLUR_FP=<hex fp>[,...] (live; the
 * port names the camera blur's program), from RSX_MV's velocity target, so
 * every pixel is blurred along its own motion. RSX_MBLUR turns RSX_MV on.
 *
 * The named draw reads a copy of the scene target T (unit 0) and writes T's
 * colour (RGB; T's alpha keeps what the title keeps there). In its place,
 * three passes (the reconstruction filter as published for games, written
 * here from the method):
 *  1. tile max, in two steps: per row of each tile (K pixels), the longest
 *     blur vector in it (RG16F, ceil(w/K) x h), then per tile the longest of
 *     its K rows' (RG16F, ceil(w/K) x ceil(h/K)). The same vector as a
 *     search of all K x K pixels (the first longest, row by row), but each
 *     pass reads K pixels a pixel, not K x K: at 3840x2160 (K 86) the one
 *     search cost 1.5 ms, about all of the blur's;
 *  2. neighbour max: the longest over the 3 x 3 tiles around (same size);
 *  3. gather, into T: 16 taps along the neighbourhood's longest vector, each
 *     weighted by whether it lies in front of or behind the pixel (the depth
 *     the named draw reads, unit 1) and whether its blur, or the pixel's,
 *     reaches that far. A pixel whose neighbourhood barely moves keeps the
 *     copy's colour.
 *
 * The blur vector: a pixel's velocity (UV units, this scene minus the last)
 * in pixels, times the gain, half each side of the pixel, at most K pixels
 * (RSX_MBLUR_MAX, percent of T's height, 4 by default). A pixel no twin draw
 * covered (MV_UNSET: the sky) moves by the camera alone (RfJob's far-point
 * matrix, as RSX_MV_VIEW shows it). The gain is the title's own strength,
 * float x of the named draw's inline constant RSX_MBLUR_K (default 5; 0 or
 * less, or no constants: 1), times 7/8 (the title's seven taps of an eighth
 * of the motion each, measured from the program), times RSX_MBLUR_SHUTTER
 * (default 1). The port sets the shutter from the title's frame step, so a
 * frame at 60 fps, half as long as one at 30, still blurs as far: the blur's
 * length follows the title's own state, never the wall clock.
 *
 * Not drawn (the title's own draw then runs as before): no velocity this
 * batch and no far-point matrix (a camera cut, RSX_MV just turned on), a
 * source or target that is not where the pass expects, a pass that could not
 * be made.
 *
 * Its descriptor tables are made at the start only when RSX_MBLUR_FP is set
 * then (s_mb_slots; the port's run defaults set it), so a session without it
 * makes the same commands as before; RSX_MBLUR alone then does nothing.
 * They take the pool's fifth table region (GPU_MAX_TABLE_REGIONS, after RSX_AO's), so with
 * RSX_MBLUR_FP set the debug view RSX_MV_VIEW has none and stays off.
 *
 * RSX_MBLUR_LOG=<n>: every n replaced draws, how many were drawn and the
 * gain they had. The replay's (rf_vp_pass's thread).
 */

#define MB_FMT GPU_FORMAT_R16G16_FLOAT

static int knob_mblur(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_MBLUR", 0) ? 1 : 0);
    return on;
}
static int mb_wants_mv(void) { return s_mb_slots && knob_mblur(); }

/* RSX_MBLUR_FP's programs (live). 1 if fp is one. */
static int mb_fp_named(u32 fp)
{
    static u32 s_fp[8];
    static int n;
    static unsigned gen;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        n = 0;
        const char* e = getenv("RSX_MBLUR_FP");
        while (e && *e && n < 8) {
            char* end = NULL;
            const unsigned long v = strtoul(e, &end, 16);
            if (end == e) break;
            if (v) s_fp[n++] = (u32)v;
            e = end;
            while (*e == ',' || *e == ' ') e++;
        }
    }
    for (int i = 0; i < n; i++) if (s_fp[i] == fp) return 1;
    return 0;
}

/* The descriptor tables, four 4-wide ones a half (RSX_FRAMES_IN_FLIGHT: the
 * last batch's passes may still read theirs): the row max's [velocity x 4],
 * the tile max's [row max x 4], the neighbour max's [tiles x 4], the
 * gather's [T's copy, depth, velocity, neighbour max]. Every slot is
 * written, so no table holds a stale one. */
static u32 mb_srv(u32 par) { return POST_SRV_MB + 16u * (par & 1u); }

static struct {
    gpu_layout   lay;
    gpu_pipeline row, tile, nbr, gather[2];   /* gather: RGBA8 and FP16 T */
    int          failed;
    gpu_texture  tex[3];                 /* tile max, neighbour max, row max */
    gpu_view     rtv[3];
    gpu_state    st[3];
    u32          tw, th, rh, made;
    u32          frame;
    u32          drawn, skipped, logged;
    float        gain_sum;
} s_mb;

static const char rsx_mblur_src[] =
    "Texture2D<float4> t0 : register(t0);\n"   /* gather: T's copy */
    "Texture2D<float4> t1 : register(t1);\n"   /* gather: depth (or the copy again) */
    "Texture2D<float4> t2 : register(t2);\n"   /* velocity (tile max, gather) */
    "Texture2D<float4> t3 : register(t3);\n"   /* row max (tile max), tiles (neighbour max), neighbour max (gather) */
    "SamplerState pt : register(s0);\n"
    "cbuffer K : register(b0) { float4 m0, m1, m2, m3; float4 sz; float4 tl; float4 o0; float4 o1; };\n"
    /* sz: T's w, h, K (tile size = most pixels a side), gain; tl: far matrix ok, tiles w, h, frame;
     * o0.x: 1 with depth */
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float2 vel_px(int2 p)\n"   /* half the blur, in pixels, at most K */
    "{\n"
    "    float2 v = t2.Load(int3(p, 0)).xy;\n"
    "    if (v.x > 1000.0) {\n"   /* MV_UNSET: a far point, moved by the camera */
    "        if (tl.x < 0.5) return float2(0.0, 0.0);\n"
    "        const float2 uv = (float2(p) + 0.5) / sz.xy;\n"
    "        const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 1.0);\n"
    "        const float4 l = float4(dot(m0, c), dot(m1, c), dot(m2, c), dot(m3, c));\n"
    "        v = l.w > 1e-6 ? (c.xy - l.xy / l.w) * float2(0.5, -0.5) : float2(0.0, 0.0);\n"
    "    }\n"
    "    if (any(isnan(v)) || any(isinf(v))) return float2(0.0, 0.0);\n"
    "    const float2 b = v * sz.xy * sz.w;\n"
    "    const float n = length(b);\n"
    "    return (n > sz.z && n > 0.0) ? b * (sz.z / n) : b;\n"
    "}\n"
    "float4 ps_row(float4 pos : SV_Position) : SV_Target\n"   /* (tile column, pixel row) */
    "{\n"
    "    const int k = int(sz.z);\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const int o = p.x * k, hi = int(sz.x) - 1;\n"
    "    float2 best = float2(0.0, 0.0);\n"
    "    float bl = 0.0;\n"
    "    [loop] for (int x = 0; x < k; x++) {\n"
    "        const float2 v = vel_px(int2(min(o + x, hi), p.y));\n"
    "        const float l = dot(v, v);\n"
    "        if (l > bl) { bl = l; best = v; }\n"
    "    }\n"
    "    return float4(best, 0.0, 1.0);\n"
    "}\n"
    "float4 ps_tile(float4 pos : SV_Position) : SV_Target\n"   /* the longest of the tile's rows' */
    "{\n"
    "    const int k = int(sz.z);\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const int o = p.y * k, hi = int(sz.y) - 1;\n"
    "    float2 best = float2(0.0, 0.0);\n"
    "    float bl = 0.0;\n"
    "    [loop] for (int y = 0; y < k; y++) {\n"
    "        const float2 v = t3.Load(int3(p.x, min(o + y, hi), 0)).xy;\n"
    "        const float l = dot(v, v);\n"
    "        if (l > bl) { bl = l; best = v; }\n"
    "    }\n"
    "    return float4(best, 0.0, 1.0);\n"
    "}\n"
    "float4 ps_nbr(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const int2 hi = int2(tl.yz) - 1;\n"
    "    float2 best = float2(0.0, 0.0);\n"
    "    float bl = 0.0;\n"
    "    [unroll] for (int y = -1; y <= 1; y++)\n"
    "        [unroll] for (int x = -1; x <= 1; x++) {\n"
    "            const float2 v = t3.Load(int3(clamp(p + int2(x, y), int2(0, 0), hi), 0)).xy;\n"
    "            const float l = dot(v, v);\n"
    "            if (l > bl) { bl = l; best = v; }\n"
    "        }\n"
    "    return float4(best, 0.0, 1.0);\n"
    "}\n"
    "float lin_z(int2 p)\n"   /* grows with distance (a perspective depth, near 0, far 1) */
    "{\n"
    "    if (o0.x < 0.5) return 1.0;\n"
    "    return 1.0 / max(1.0 - t1.Load(int3(p, 0)).x, 1e-5);\n"
    "}\n"
    "float cone(float d, float l) { return saturate(1.0 - d / max(l, 0.5)); }\n"
    "float cyl(float d, float l) { const float m = max(l, 0.5); return 1.0 - smoothstep(0.95 * m, 1.05 * m, d); }\n"
    "float4 ps_gather(float4 pos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 p = int2(pos.xy);\n"
    "    const float4 cx = t0.Load(int3(p, 0));\n"
    "    const int2 tp = min(p / int(sz.z), int2(tl.yz) - 1);\n"
    "    const float2 vn = t3.Load(int3(tp, 0)).xy;\n"
    "    const float ln = length(vn);\n"
    "    if (ln < 0.5) return cx;\n"
    "    const float lx = length(vel_px(p));\n"
    "    const float zx = lin_z(p);\n"
    "    const float ext = 0.05 * zx;\n"
    "    const float j = frac(52.9829189 * frac(dot(pos.xy + tl.w * float2(5.588, 3.0), float2(0.06711056, 0.00583715)))) - 0.5;\n"
    "    const int2 hi = int2(sz.xy) - 1;\n"
    "    float w = 4.0 / 17.0 * 4.0;\n"   /* the pixel itself: about one tap's weight */
    "    float3 sum = cx.rgb * w;\n"
    "    [unroll] for (int i = 0; i < 16; i++) {\n"
    "        const float t = lerp(-1.0, 1.0, (float(i) + 0.5 + j) / 16.0);\n"
    "        const int2 q = clamp(int2(floor(pos.xy + vn * t)), int2(0, 0), hi);\n"
    "        const float d = abs(t) * ln;\n"
    "        const float ly = length(vel_px(q));\n"
    "        const float zy = lin_z(q);\n"
    "        const float front = saturate(1.0 - (zy - zx) / ext);\n"   /* the tap is in front of the pixel */
    "        const float back = saturate(1.0 - (zx - zy) / ext);\n"    /* ... behind it */
    "        const float a = front * cone(d, ly) + back * cone(d, lx) + cyl(d, ly) * cyl(d, lx) * 2.0;\n"
    "        w += a;\n"
    "        sum += t0.Load(int3(q, 0)).rgb * a;\n"
    "    }\n"
    "    return float4(sum / w, cx.a);\n"
    "}\n";

static int mb_ready(void)
{
    if (s_mb.row.v && s_mb.tile.v && s_mb.nbr.v && s_mb.gather[0].v && s_mb.gather[1].v) return 1;
    if (s_mb.failed || !s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_mb.failed = 1;   /* until it is made */
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 2;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 4, GPU_VIS_PIXEL);
    ld.slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 32, GPU_VIS_PIXEL);
    ld.nstatic = 1;
    ld.statics[0] = pass_sampler(GPU_FILTER(0, 0, 0, 0), 0);
    const size_t n = sizeof rsx_mblur_src - 1;
    static const char* const entry[4] = {"ps_tile", "ps_nbr", "ps_gather", "ps_row"};
    gpu_shader vs = sc_shader_for(&ld, GPU_SC_VS, rsx_mblur_src, n, "rsx_mblur", "vs_main",
                                  GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
    gpu_shader ps[4] = {{0}};
    int ok = GPU_VALID(vs);
    for (int i = 0; ok && i < 4; i++) {
        ps[i] = sc_shader_for(&ld, GPU_SC_PS, rsx_mblur_src, n, "rsx_mblur", entry[i], GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
        ok = GPU_VALID(ps[i]);
    }
    if (!ok) printf("[MBLUR] shader compile failed: %s\n", sc_msg("?"));
    if (ok) s_mb.lay = lay_make(&ld);
    if (ok && GPU_VALID(s_mb.lay)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_mb.lay, vs, ps[0], MB_FMT, GPU_WRITE_ALL, 1);
        s_mb.tile = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_mb.lay, vs, ps[1], MB_FMT, GPU_WRITE_ALL, 1);
        s_mb.nbr = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_mb.lay, vs, ps[2], GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_mb.gather[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_mb.gather[1] = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_mb.lay, vs, ps[3], MB_FMT, GPU_WRITE_ALL, 1);
        s_mb.row = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs);
    for (int i = 0; i < 4; i++) sc_shader_drop(&ps[i]);
    if (!s_mb.row.v || !s_mb.tile.v || !s_mb.nbr.v || !s_mb.gather[0].v || !s_mb.gather[1].v) {
        printf("[MBLUR] the passes could not be made: the title's own blur stays\n");
        return 0;
    }
    s_mb.failed = 0;
    return 1;
}

static int mb_tex_make(int i, u32 w, u32 h)
{
    rc_grave_tex(&s_mb.tex[i]);   /* the open list may still use it (its view goes with it) */
    s_mb.rtv[i].id = 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1;
    td.format = MB_FMT;
    td.samples = 1;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED;
    td.state = GPU_STATE_RENDER_TARGET;
    td.clear_format = MB_FMT;
    s_mb.tex[i] = gpu_texture_create(s_rc_dev, &td);
    if (!GPU_VALID(s_mb.tex[i])) return 0;
    gpu_view_desc rv;
    memset(&rv, 0, sizeof rv);
    rv.texture = s_mb.tex[i];
    rv.kind = GPU_VIEW_RTV;
    s_mb.rtv[i] = gpu_view_get(s_rc_dev, &rv);
    s_mb.st[i] = GPU_STATE_RENDER_TARGET;
    return s_mb.rtv[i].id != 0;
}

/* The tile targets at w x h, the row max at w x rh (made again when a size
 * changes). */
static int mb_targets(u32 w, u32 h, u32 rh)
{
    if (s_mb.tw == w && s_mb.th == h && s_mb.rh == rh) return s_mb.made;
    s_mb.tw = w; s_mb.th = h; s_mb.rh = rh;
    s_mb.made = mb_tex_make(0, w, h) && mb_tex_make(1, w, h) && mb_tex_make(2, w, rh);
    if (!s_mb.made) printf("[MBLUR] no %ux%u tile targets: the title's own blur stays\n", w, h);
    return s_mb.made;
}

static void mb_state(gpu_cmd* c, int i, gpu_state to)
{
    if (s_mb.st[i] == to) return;
    gpu_cmd_barrier(c, s_mb.tex[i], s_mb.st[i], to);
    s_mb.st[i] = to;
}

static void mb_draw(gpu_cmd* c, gpu_view rtv, u32 w, u32 h, gpu_pipeline p, u32 table, const float* k)
{
    const gpu_viewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const gpu_rect sc = {0, 0, (int32_t)w, (int32_t)h};
    aa_target(rtv);
    gpu_cmd_set_viewport(c, &vp);
    gpu_cmd_set_scissor(c, &sc);
    gpu_cmd_set_layout(c, s_mb.lay);
    gpu_cmd_set_pipeline(c, p);
    gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_rc_srv_pool, table));
    gpu_cmd_push_const(c, 1, 32, k, 0);
    gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
    gpu_cmd_draw(c, 3, 1, 0, 0);
}

/* The draw this batch's blur replaces: the first named one (RSX_MBLUR on, a
 * presented batch), or ~0u. Before the replay, from draw records only. */
static u32 mb_pick(const D3D12DrawRecord* draws, u32 n, int present)
{
    if (!knob_mblur() || !present) return ~0u;
    if (!s_mb_slots) {
        static int said;
        if (!said) printf("[MBLUR] set RSX_MBLUR_FP at the start to use RSX_MBLUR%c", 10);
        said = 1;
        return ~0u;
    }
    for (u32 d = 0; d < n && d < MAX_DRAWS; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (dr->is_vp && !dr->is_clear && dr->fp_addr && mb_fp_named(dr->fp_addr)) return d;
    }
    return ~0u;
}

static float mb_knob_f(const char* name, float def, float lo, float hi)
{
    const char* e = getenv(name);
    if (!e || !*e) return def;
    const float v = (float)atof(e);
    return (v >= lo && v <= hi) ? v : def;
}

/* The passes in place of draw dr (mb_pick's), par the batch's frame half;
 * mv_m and mv_far RfJob's far-point matrix; vel 1 when the velocity target
 * was cleared and drawn this batch. Leaves T in RENDER_TARGET, the copy, the
 * depth and the velocity target as they were; the caller binds the batch's
 * state again. 1 when it ran (the title's draw is then left out). */
static int mb_run(const D3D12DrawRecord* dr, u32 par, const float* mv_m, int mv_far, int vel)
{
    static unsigned gen;
    static float maxpct = 4.0f, shutter = 1.0f;
    static int kidx = 5, lg = 0;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        maxpct = mb_knob_f("RSX_MBLUR_MAX", 4.0f, 0.5f, 25.0f);
        shutter = mb_knob_f("RSX_MBLUR_SHUTTER", 1.0f, 0.0f, 16.0f);
        kidx = ps3_env_int("RSX_MBLUR_K", 5);
        lg = ps3_env_int("RSX_MBLUR_LOG", 0);
    }
    const int t = dr->rt_off ? off_rt_find(dr->rt_off) : -1;
    const int src = dr->tex_rt[0];
    int ok = t >= 0 && src >= 0 && src < MAX_OFF_RTS && src != t;
    const OffRT* r = ok ? &s_d3d.off_rt[t] : NULL;
    const OffRT* s = ok ? &s_d3d.off_rt[src] : NULL;
    ok = ok && GPU_VALID(r->tex) && GPU_VALID(s->tex) && r->rtv.id && r->hw && r->hh &&
         s->hw == r->hw && s->hh == r->hh &&
         (r->dxgi == GPU_FORMAT_R8G8B8A8_UNORM || r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT);
    vel = vel && GPU_VALID(s_mvt.tex) && r && s_mvt.w == r->hw && s_mvt.h == r->hh;
    ok = ok && (vel || mv_far) && GPU_VALID(s_mvt.tex) && s_mvt.w == r->hw && s_mvt.h == r->hh;
    const int z = dr->tex_z[1];
    const int dep = ok && z >= 0 && GPU_VALID(s_zeta[z].tex) && s_zeta[z].hw == r->hw && s_zeta[z].hh == r->hh;
    u32 k_px = 4;
    if (ok) {
        u32 k = (u32)(r->hh * maxpct / 100.0f + 0.5f);
        if (k < 4) k = 4;
        if (k > 128) k = 128;
        if (!mb_ready() || !mb_targets((r->hw + k - 1) / k, (r->hh + k - 1) / k, r->hh)) ok = 0;
        k_px = k;
    }
    if (!ok) {
        s_mb.skipped++;
        return 0;
    }
    /* the title's strength: float x of its inline constant kidx */
    float strength = 1.0f;
    if (kidx >= 0 && dr->cb_slot < MAX_DRAWS && fpcb_has(dr->cb_slot) && kidx < (int)s_fpk_n[dr->cb_slot]) {
        const float* c = (const float*)fpcb_ptr(dr->cb_slot, par);
        const float v = c[(FPCB_K + kidx) * 4];
        if (v > 0.0f && v < 64.0f) strength = v;
    }
    const float gain = strength * (7.0f / 8.0f) * shutter * 0.5f;
    gpu_cmd* const c = s_rc_cmd;
    const u32 at = mb_srv(par);
    const gpu_state vst = s_mvt.st;
    const gpu_state zst = dep ? s_zeta[z].st : GPU_STATE_PIXEL_SHADER_RESOURCE;
    const gpu_state sst = s->st;   /* the copy's (still a render target when the title just drew it) */
    if (!vel) {   /* no twins this batch: every pixel is far (the target is not read as velocity) */
        mvt_state(c, GPU_STATE_RENDER_TARGET);
        aa_target(s_mvt.rtv);
        gpu_cmd_clear_color(c, s_mvt.rtv, k_mv_unset, NULL);
    }
    mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
    if (dep) zeta_transition(z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    off_rt_transition(src, GPU_STATE_PIXEL_SHADER_RESOURCE);
    for (u32 i = 0; i < 4; i++) srv_write(at + i, s_mvt.tex, MVT_FORMAT, GPU_SWIZZLE_IDENTITY);
    for (u32 i = 4; i < 8; i++) srv_write(at + i, s_mb.tex[2], MB_FMT, GPU_SWIZZLE_IDENTITY);
    for (u32 i = 8; i < 12; i++) srv_write(at + i, s_mb.tex[0], MB_FMT, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 12, s->tex, (gpu_format)s->dxgi, GPU_SWIZZLE_IDENTITY);
    if (dep) srv_write(at + 13, s_zeta[z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    else srv_write(at + 13, s->tex, (gpu_format)s->dxgi, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 14, s_mvt.tex, MVT_FORMAT, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 15, s_mb.tex[1], MB_FMT, GPU_SWIZZLE_IDENTITY);

    float k[32];
    memset(k, 0, sizeof k);
    if (mv_far) memcpy(k, mv_m, 16 * sizeof *k);
    k[16] = (float)r->hw; k[17] = (float)r->hh; k[18] = (float)k_px; k[19] = gain;
    k[20] = mv_far ? 1.0f : 0.0f; k[21] = (float)s_mb.tw; k[22] = (float)s_mb.th; k[23] = (float)(s_mb.frame & 255u);
    k[24] = dep ? 1.0f : 0.0f;
    mb_state(c, 2, GPU_STATE_RENDER_TARGET);
    mb_draw(c, s_mb.rtv[2], s_mb.tw, s_mb.rh, s_mb.row, at + 0, k);
    mb_state(c, 2, GPU_STATE_PIXEL_SHADER_RESOURCE);
    mb_state(c, 0, GPU_STATE_RENDER_TARGET);
    mb_draw(c, s_mb.rtv[0], s_mb.tw, s_mb.th, s_mb.tile, at + 4, k);
    mb_state(c, 0, GPU_STATE_PIXEL_SHADER_RESOURCE);
    mb_state(c, 1, GPU_STATE_RENDER_TARGET);
    mb_draw(c, s_mb.rtv[1], s_mb.tw, s_mb.th, s_mb.nbr, at + 8, k);
    mb_state(c, 1, GPU_STATE_PIXEL_SHADER_RESOURCE);
    off_rt_transition(t, GPU_STATE_RENDER_TARGET);
    mb_draw(c, r->rtv, r->hw, r->hh, s_mb.gather[r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT], at + 12, k);
    if (dep) zeta_transition(z, zst);
    off_rt_transition(src, sst);
    mvt_state(c, vst);
    s_mb.frame++;
    s_mb.drawn++;
    s_mb.gain_sum += gain;
    if (lg > 0 && s_mb.drawn + s_mb.skipped >= s_mb.logged + (u32)lg) {
        const u32 nd = s_mb.drawn;
        fprintf(stderr, "[MBLUR] %u drawn, %u left to the title; gain %.3f (strength %.3f from k%d, shutter %.3f), "
                        "K %u px, %s, %s%c",
                nd, s_mb.skipped, nd ? s_mb.gain_sum / nd : 0.0f, strength, kidx, shutter, k_px,
                vel ? "velocity" : "camera only", dep ? "depth" : "no depth", 10);
        s_mb.logged = s_mb.drawn + s_mb.skipped;
    }
    return 1;
}

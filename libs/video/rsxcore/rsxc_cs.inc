/*
 * ps3recomp rsxcore - RSX_CS: contact shadows toward the scene's shadow light.
 *
 * Off by default. RSX_CS=1: on. Live.
 *
 * Where: RSX_AO's point (ao_point: on T after the opaque scene, before the
 * first later draw that samples T), after AO's passes when AO is on too.
 *
 * The light. The batch's shadow pass is its depth-only draws into a depth
 * surface that is not the scene's, before the point; each viewport rect in
 * it is a cell of the atlas (Demon's Souls: four, near to far, each a
 * perspective-warped light view). A cell's camera is the c0-c3 and
 * viewport z lane most of its draws use, read back from their constant bank
 * (vpcb_ptr; a few banks a batch). A light view's rows 0, 1 and 3 do not
 * change along the light's direction, so the direction is cross(row 0,
 * row 1), its sign the one that brings stored depth down (toward the light).
 * A cell whose row 3 is not at right angles to it (a spot light, a point of
 * view) is no directional light, and one whose light is not the most
 * draws' is another's: both are left out (cs_begin), the batch without
 * contact shadows only when no cell is left.
 *
 * Passes (pixel shaders, a full-screen triangle each, at T's size):
 *  1. The atlas test into an R8 target (RSX_CS_HALF=1: at half size, each
 *     pixel for every second one on each axis; unset: half on an integrated
 *     GPU, full otherwise): cleared to 0 (lit), then for each
 *     cell, far to near (the nearest cell holding a pixel wins): the pixel's
 *     place (from T's depth through the scene camera's inverse) through the
 *     cell's camera and viewport, a 3x3 compare against the atlas: the share
 *     the shadow map already shadows. The place goes straight from (NDC,
 *     stored depth) to the atlas's pixels and depth: one matrix a cell.
 *  2. The march and the apply into T, RGB only: from the pixel toward the
 *     light, RSX_CS_STEPS steps (12) over RSX_CS_LENGTH units (0.15), each
 *     step's depth against the scene's there: a hit is a surface in front of
 *     the step by more than a bias and less than RSX_CS_THICKNESS (0.3). The
 *     result darkens T by RSX_CS_STRENGTH (0.3) x the hit x (1 - pass 1's
 *     share) x the view-depth fade (RSX_CS_FADE=near,far, 12,30) x how much
 *     the surface faces the light (normals from depth, as AO's). So where the
 *     shadow map already shadows, nothing more is darkened. The length is a
 *     contact's: a longer march reaches a character's legs from a hand's
 *     breadth away and draws a second, darker shadow beside the shadow map's
 *     (Boletaria 1-1 at 0.4: a blob under the feet). The strength makes it
 *     about as dark as the game's own shadow at its edges (x0.75 there).
 *
 * The tables are RSX_AO's (ao_srv), in slots AO's passes never read: pass 1
 * reads the atlas at slot 1 (AO pass 1's table, which reads only slot 0),
 * pass 2 the share at slot 11 (AO's apply table, which reads 8-10). They are
 * written before AO's passes bind them (cs_begin), and AO's filler loop
 * leaves them (cs_slot). With AO off, cs_run fills the rest of both tables.
 *
 * Other knobs (live): RSX_CS_BIAS (the atlas compare's, in stored depth,
 * 0.002), RSX_CS_VIEW (1: the darkening alone, grey; 2: T black where
 * pass 1 finds the shadow map's shadow; 3: T black at the march's hits,
 * before the fades), RSX_CS_LOG (1, the default: a line when the light
 * or the reason there is none changes, up to CS_LOG_MAX; 2: every batch).
 *
 * The replay's (rf_vp_pass's thread), as ao_run.
 */

#define CS_CELLS   4
#define CS_SEEN    8    /* viewports looked at in the atlas */
#define CS_MATS    8    /* distinct matrices tallied in each */
#define CS_LOG_MAX 40

static int knob_cs(void)     { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_CS", 0)); return v == 1 ? 1 : 0; }
static int knob_cs_log(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_CS_LOG", 1)); return v; }

typedef struct {
    double m[16];          /* the cell's clip transform, rows */
    float  zs, zo;         /* its viewport z lane */
    u32    vx, vy, vw, vh; /* its viewport rect (the atlas's guest pixels) */
    u32    draw;           /* its first draw with them (op) */
} CsCell;

static struct {
    gpu_layout   lay;
    gpu_pipeline sm;          /* pass 1, into R8 */
    gpu_pipeline cs[2];       /* pass 2 into RGBA8, FP16 */
    int          failed;
    gpu_texture  sm_tex;      /* pass 1's share */
    gpu_view     sm_rtv;
    gpu_state    sm_st;
    u32          sw, sh;
    int          made;
    /* this batch's (cs_begin) */
    int          go;          /* cs_run runs */
    int          z;           /* the atlas (s_zeta) */
    u32          par;
    int          ncell;
    CsCell       cell[CS_CELLS];
    double       L[3];        /* toward the light, unit */
    float        spread;      /* the kept cells' largest angle from L (degrees) */
    /* the log */
    u32          log_key[4];
    int          log_valid, log_n;
    /* the knobs */
    unsigned     kgen;
    int          kloaded;
    float        len, thick, strength, fade0, fade1, bias;
    int          steps, view, half;
} s_cs;

static void cs_knobs(void)
{
    if (s_cs.kloaded && s_cs.kgen == ps3_env_gen) return;
    s_cs.kloaded = 1;
    s_cs.kgen = ps3_env_gen;
    s_cs.len      = ao_envf("RSX_CS_LENGTH", 0.15f);
    s_cs.thick    = ao_envf("RSX_CS_THICKNESS", 0.3f);
    s_cs.strength = ao_envf("RSX_CS_STRENGTH", 0.3f);
    s_cs.bias     = ao_envf("RSX_CS_BIAS", 0.002f);
    ao_envf2("RSX_CS_FADE", &s_cs.fade0, &s_cs.fade1, 12.0f, 30.0f);
    s_cs.steps    = ps3_env_int("RSX_CS_STEPS", 12);
    s_cs.view     = ps3_env_int("RSX_CS_VIEW", 0);
    {   /* (as RSX_AO_HALF: unset, half on an integrated GPU) */
        static int igpu = -1;
        if (igpu < 0) {
            gpu_adapter_info ai;
            memset(&ai, 0, sizeof ai);
            if (s_rc_dev) gpu_adapter(s_rc_dev, &ai);
            igpu = ai.integrated ? 1 : 0;
        }
        const char* e = getenv("RSX_CS_HALF");
        s_cs.half = e && *e ? atoi(e) != 0 : igpu == 1;
    }
    if (s_cs.len < 0.01f) s_cs.len = 0.01f;
    if (s_cs.steps < 1) s_cs.steps = 1;
    if (s_cs.steps > 32) s_cs.steps = 32;
    if (s_cs.strength < 0.0f) s_cs.strength = 0.0f;
    if (s_cs.strength > 1.0f) s_cs.strength = 1.0f;
    if (s_cs.fade1 <= s_cs.fade0) s_cs.fade1 = s_cs.fade0 + 1.0f;
}

/* Whether AO's filler loop leaves slot i of its tables (pass 1's atlas, pass
 * 2's share) this batch. */
static int cs_slot(u32 i) { return s_cs.go && (i == 1u || i == 11u); }

/* ---- the shaders ----
 * Pass 1's constants: a0-a3 the rows taking (NDC x, NDC y, stored depth, 1)
 * of T (the jitter taken out) to the cell's (atlas x, atlas y, stored depth,
 * 1), host pixels, homogeneous; a4 the cell's rect (x0, y0, x1, y1, host
 * pixels); a5 the bias, the mode (0 clear, 1 test), T's size; a6.x +1 when
 * a larger stored depth is farther from the light, else -1; a6.y 1 at half
 * size.
 * Pass 2's: a0-a3 the scene's inverse (as AO's pass 1: (NDC x, NDC y, stored
 * depth, 1) to a place, homogeneous, w = 1 / view depth); a4 the clip
 * transform of the direction toward the light (the jitter in; z, unused
 * there, is 1 when pass 1 is at half size); a5 that
 * direction, the march's length; a6 T's size, thickness, steps; a7 strength,
 * fade near, far, view. */
static const char rsx_cs_src[] =
    "cbuffer K : register(b0) { float4 a0, a1, a2, a3, a4, a5, a6, a7; };\n"
    "Texture2D<float> dep : register(t0);\n"
    "Texture2D<float4> tx1 : register(t1);\n"
    "Texture2D<float4> tx2 : register(t2);\n"
    "Texture2D<float4> tx3 : register(t3);\n"
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "static const uint bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };\n"
    "float4 ps_sm(float4 fpos : SV_Position) : SV_Target\n"
    "{\n"
    "    if (a5.y < 0.5) return float4(0.0, 0.0, 0.0, 0.0);\n"
    "    const int2 px = int2(fpos.xy) << (a6.y > 0.5 ? 1 : 0);\n"
    "    const float d = dep.Load(int3(px, 0));\n"
    "    if (d >= 1.0) discard;\n"
    "    const float2 uv = (float2(px) + 0.5) / a5.zw;\n"
    "    const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
    "    const float4 q = float4(dot(a0, c), dot(a1, c), dot(a2, c), dot(a3, c));\n"
    "    if (q.w <= 1e-6) discard;\n"
    "    const float3 s = q.xyz / q.w;\n"
    "    if (s.x < a4.x + 1.0 || s.y < a4.y + 1.0 || s.x > a4.z - 1.0 || s.y > a4.w - 1.0) discard;\n"
    "    const int2 i0 = int2(floor(s.xy)), lo = int2(a4.xy), hi = int2(a4.zw) - 1;\n"
    "    const float ref = s.z * a6.x - a5.x;\n"
    "    float n = 0.0;\n"
    "    [unroll] for (int y = -1; y <= 1; y++)\n"
    "        [unroll] for (int x = -1; x <= 1; x++) {\n"
    "            const float z = tx1.Load(int3(clamp(i0 + int2(x, y), lo, hi), 0)).x * a6.x;\n"
    "            n += ref > z ? 1.0 : 0.0;\n"
    "        }\n"
    "    return float4(n / 9.0, 0.0, 0.0, 0.0);\n"
    "}\n"
    "float4 unproj(float2 ndc, float d) { const float4 c = float4(ndc, d, 1.0); return float4(dot(a0, c), dot(a1, c), dot(a2, c), dot(a3, c)); }\n"
    "float3 pos_at(int2 px)\n"
    "{\n"
    "    const float2 uv = (float2(px) + 0.5) / a6.xy;\n"
    "    const float4 p = unproj(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0), dep.Load(int3(px, 0)));\n"
    "    return p.xyz / p.w;\n"
    "}\n"
    "// Pass 2: t0 depth, t2 T's copy, t3 pass 1's share.\n"
    "float4 ps_cs(float4 fpos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 px = int2(fpos.xy);\n"
    "    const float4 col = tx2.Load(int3(px, 0));\n"
    "    const int view = (int)a7.w;\n"
    "    const float d0 = dep.Load(int3(px, 0));\n"
    "    const float4 grey = float4(0.5, 0.5, 0.5, col.a);\n"
    "    if (d0 >= 1.0) return view > 0 ? grey : col;\n"
    "    const float2 uv = (float2(px) + 0.5) / a6.xy;\n"
    "    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);\n"
    "    const float4 ph = unproj(ndc, d0);\n"
    "    if (ph.w <= 1e-6) return view > 0 ? grey : col;\n"
    "    const float vz = 1.0 / ph.w;\n"
    "    const float3 P = ph.xyz * vz;\n"
    "    const int2 mx = int2(a6.xy) - 1;\n"
    "    const float3 pl = pos_at(clamp(px + int2(-1, 0), 0, mx)), pr = pos_at(clamp(px + int2(1, 0), 0, mx));\n"
    "    const float3 pu = pos_at(clamp(px + int2(0, -1), 0, mx)), pd = pos_at(clamp(px + int2(0, 1), 0, mx));\n"
    "    const float3 dx = abs(length(pr - P)) < abs(length(P - pl)) ? pr - P : P - pl;\n"
    "    const float3 dy = abs(length(pd - P)) < abs(length(P - pu)) ? pd - P : P - pu;\n"
    "    float3 N = normalize(cross(dx, dy));\n"
    "    const float3 V = -normalize(P - unproj(ndc, 0.0).xyz / unproj(ndc, 0.0).w);\n"
    "    if (dot(N, V) < 0.0) N = -N;\n"
    "    const float nl = dot(N, a5.xyz);\n"
    "    const float facing = saturate(nl * 4.0);\n"
    "    float hit = 0.0;\n"
    "    if (facing > 0.0) {\n"
    "        const int NS = (int)a6.w;\n"
    "        const float jit = (bayer[(px.x & 3) + (px.y & 3) * 4] + 0.5) / 16.0;\n"
    "        const float zb = 0.02 + 0.004 * vz;\n"
    "        [loop] for (int j = 0; j < NS; j++) {\n"
    "            const float s = a5.w * (j + jit) / NS;\n"
    "            const float3 cq = float3(ndc * vz, vz) + s * a4.xyw;\n"
    "            if (cq.z <= 1e-3) break;\n"
    "            const float2 qn = cq.xy / cq.z;\n"
    "            const float2 qp = float2(qn.x * 0.5 + 0.5, 0.5 - qn.y * 0.5) * a6.xy;\n"
    "            if (any(qp < 0.0) || any(qp >= a6.xy)) break;\n"
    "            const int2 qi = int2(qp);\n"
    "            if (all(qi == px)) continue;\n"
    "            const float ds = dep.Load(int3(qi, 0));\n"
    "            if (ds >= 1.0) continue;\n"
    "            const float iw = dot(a3, float4(qn, ds, 1.0));\n"
    "            if (iw <= 1e-6) continue;\n"
    "            const float dz = cq.z - 1.0 / iw;\n"
    "            if (dz > zb && dz < a6.z) { hit = 1.0 - 0.5 * (j + jit) / NS; break; }\n"
    "        }\n"
    "    }\n"
    "    const int sh = a4.z > 0.5 ? 1 : 0;\n"
    "    const float atl = tx3.Load(int3(min(px >> sh, ((int2(a6.xy) + sh) >> sh) - 1), 0)).x;\n"
    "    if (view == 2) return float4(col.rgb * (1.0 - atl), col.a);\n"
    "    if (view == 3) return float4(col.rgb * (1.0 - hit * facing), col.a);\n"
    "    const float fade = 1.0 - saturate((vz - a7.y) / (a7.z - a7.y));\n"
    "    const float k = 1.0 - a7.x * hit * (1.0 - atl) * fade * facing;\n"
    "    if (view == 1) return float4(k.xxx * 0.5, col.a);\n"
    "    return float4(col.rgb * k, col.a);\n"
    "}\n";

static int cs_ready(void)
{
    if (s_cs.sm.v && s_cs.cs[0].v && s_cs.cs[1].v) return 1;
    if (s_cs.failed || !s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_cs.failed = 1;   /* until it is made */
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 2;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 4, GPU_VIS_PIXEL);
    ld.slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 32, GPU_VIS_PIXEL);
    const size_t n = sizeof rsx_cs_src - 1;
    gpu_shader vs = sc_shader_for(&ld, GPU_SC_VS, rsx_cs_src, n, "rsx_cs", "vs_main", GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
    gpu_shader ps[2] = {{0}};
    int ok = GPU_VALID(vs);
    if (ok) { ps[0] = sc_shader_for(&ld, GPU_SC_PS, rsx_cs_src, n, "rsx_cs", "ps_sm", GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE); ok = GPU_VALID(ps[0]); }
    if (ok) { ps[1] = sc_shader_for(&ld, GPU_SC_PS, rsx_cs_src, n, "rsx_cs", "ps_cs", GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE); ok = GPU_VALID(ps[1]); }
    if (!ok) printf("[CS] shader compile failed: %s\n", sc_msg("?"));
    if (ok) s_cs.lay = lay_make(&ld);
    if (ok && GPU_VALID(s_cs.lay)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_cs.lay, vs, ps[0], GPU_FORMAT_R8_UNORM, GPU_WRITE_ALL, 1);
        s_cs.sm = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_cs.lay, vs, ps[1], GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_cs.cs[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_cs.cs[1] = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs);
    for (int i = 0; i < 2; i++) sc_shader_drop(&ps[i]);
    if (!s_cs.sm.v || !s_cs.cs[0].v || !s_cs.cs[1].v) {
        printf("[CS] the passes could not be made: contact shadows stay off\n");
        return 0;
    }
    s_cs.failed = 0;
    return 1;
}

static int cs_targets(u32 w, u32 h)
{
    if (s_cs.sw == w && s_cs.sh == h) return s_cs.made;
    s_cs.sw = w; s_cs.sh = h;
    s_cs.made = ao_tex_make(&s_cs.sm_tex, &s_cs.sm_rtv, &s_cs.sm_st, GPU_FORMAT_R8_UNORM, w, h);
    if (!s_cs.made) printf("[CS] no %ux%u target: no contact shadows at this size\n", w, h);
    return s_cs.made;
}

static void cs_draw(gpu_cmd* c, gpu_view rtv, u32 w, u32 h, gpu_pipeline p, u32 table, const float* k)
{
    const gpu_viewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const gpu_rect sc = {0, 0, (int32_t)w, (int32_t)h};
    aa_target(rtv);
    gpu_cmd_set_viewport(c, &vp);
    gpu_cmd_set_scissor(c, &sc);
    gpu_cmd_set_layout(c, s_cs.lay);
    gpu_cmd_set_pipeline(c, p);
    gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_rc_srv_pool, table));
    gpu_cmd_push_const(c, 1, 32, k, 0);
    gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
    gpu_cmd_draw(c, 3, 1, 0, 0);
}

static void cs_cross(const double* a, const double* b, double* o)
{
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

/* A cell's direction toward the light (unit); 0 when
 * the cell is no directional light. */
static int cs_dir(const CsCell* e, double* L)
{
    const double* M = e->m;
    double d[3];
    cs_cross(&M[0], &M[4], d);
    const double ld = sqrt(sc_dot3(d, d)), l3 = sqrt(sc_dot3(&M[12], &M[12]));
    if (!(ld > 1e-12) || !(l3 > 1e-12)) return 0;
    if (fabs(sc_dot3(&M[12], d)) > 0.05 * l3 * ld) return 0;
    /* Stored depth's change along d: z / w with w unchanged along d, and w
     * above 0 wherever the cell draws (not w at the camera, which a warped
     * light view can put behind its eye, the sign then flipping as the
     * camera turned). */
    const double g = e->zs * sc_dot3(&M[8], d);
    if (g == 0.0) return 0;
    for (int k = 0; k < 3; k++) L[k] = (g > 0.0 ? -d[k] : d[k]) / ld;
    return 1;
}

/* RSX_CS_LOG: the batch's light or why there is none. */
static void cs_log(const char* no)
{
    const int lv = knob_cs_log();
    if (lv <= 0) return;
    const u32 key[4] = {no ? (u32)(uintptr_t)no : 0u, no ? 0u : (u32)s_cs.ncell,
                        no ? 0u : (u32)lround((s_cs.L[0] + 1.0) * 50.0) | (u32)lround((s_cs.L[1] + 1.0) * 50.0) << 8 |
                                  (u32)lround((s_cs.L[2] + 1.0) * 50.0) << 16,
                        no ? 0u : s_zeta[s_cs.z].off};
    if (lv == 1) {
        if (s_cs.log_valid && !memcmp(key, s_cs.log_key, sizeof key)) return;
        memcpy(s_cs.log_key, key, sizeof key);
        s_cs.log_valid = 1;
        if (s_cs.log_n >= CS_LOG_MAX) return;
        if (++s_cs.log_n == CS_LOG_MAX) printf("[CS] (the last change line: RSX_CS_LOG=2 shows every batch)\n");
    }
    if (no) { printf("[CS] no pass: %s\n", no); return; }
    printf("[CS] on: atlas 0x%08X %ux%u (host %ux%u), %d cells (first ops", s_zeta[s_cs.z].off,
           s_zeta[s_cs.z].w, s_zeta[s_cs.z].h, s_zeta[s_cs.z].hw, s_zeta[s_cs.z].hh, s_cs.ncell);
    for (int i = 0; i < s_cs.ncell; i++)
        printf(" %u@%u,%u %ux%u", s_cs.cell[i].draw, s_cs.cell[i].vx, s_cs.cell[i].vy, s_cs.cell[i].vw, s_cs.cell[i].vh);
    printf("), toward the light (%.3f %.3f %.3f), cells within %.2f degrees\n", s_cs.L[0], s_cs.L[1], s_cs.L[2], s_cs.spread);
}

/* The batch's light: the shadow pass's cells before op `before`, the scene
 * sc. Sets s_cs.go and writes the two slots of RSX_AO's tables that are
 * contact shadows' (before AO's passes bind them). */
static void cs_begin(const D3D12DrawRecord* draws, u32 ndraws, const SceneCam* sc, int before, u32 par)
{
    s_cs.go = 0;
    cs_knobs();
    const u32 n = (u32)before < ndraws && before < MAX_DRAWS ? (u32)before : 0u;
    const u32 sz = sc->z >= 0 ? s_zeta[sc->z].off : 0u;
    s_cs.ncell = 0;
    s_cs.z = -1;
    /* Every atlas draw before the point, by viewport, each viewport's
     * matrices tallied: a cell's transform is the one most of its draws use
     * (the first draw alone can be one that is not the light's, and that
     * frame's cells then disagreed, the pass off, the shadow under the
     * player coming and going with the camera). */
    static struct { CsCell e; u32 n; } cand[CS_SEEN][CS_MATS];
    int nm[CS_SEEN], nv = 0;
    for (u32 d = 0; d < n; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || !dr->zfmt || dr->zeta == sz || (dr->depth & 3u) != 3u) continue;
        if (dr->rt_off == s_d3d.off_rt[sc->t].off) continue;
        const int z = zeta_find(dr->zeta);
        if (z < 0 || (s_cs.z >= 0 && z != s_cs.z)) continue;
        const ZetaRT* Z = &s_zeta[z];
        if (Z->w < 256 || Z->w != Z->h) continue;   /* (a shadow atlas is square) */
        if (dr->vp_w < 2 || dr->vp_h < 2 || dr->vp_x + dr->vp_w > Z->w || dr->vp_y + dr->vp_h > Z->h) continue;
        if (!vpcb_has(dr->vcb_slot)) continue;
        int v = 0;
        while (v < nv && !(cand[v][0].e.vx == dr->vp_x && cand[v][0].e.vy == dr->vp_y &&
                           cand[v][0].e.vw == dr->vp_w && cand[v][0].e.vh == dr->vp_h)) v++;
        if (v == nv) {
            if (nv == CS_SEEN) continue;
            nm[nv++] = 0;
        }
        /* c0-c3 and the z lane: from the CPU's copy (cs_bank_note), not the
         * bank, whose upload memory is uncached for the CPU (about 2.8 ms a
         * frame on D3D12 for the shadow pass's draws). */
        float c[16], vz[8];
        const CsBank* kb = cs_bank_get(dr->vcb_slot, par);
        if (kb) {
            memcpy(c, kb->c, sizeof c);
            vz[2] = kb->zs; vz[6] = kb->zo;
        } else {
            const u8* b = vpcb_ptr(dr->vcb_slot, par);
            memcpy(c, b, sizeof c);
            memcpy(vz, b + RSX_MAX_VERTEX_CONSTANTS * 16, sizeof vz);
        }
        CsCell t;
        for (int r = 0; r < 4; r++)
            for (int j = 0; j < 4; j++) t.m[r * 4 + j] = c[j * 4 + r];
        t.zs = vz[2]; t.zo = vz[6];
        t.vx = dr->vp_x; t.vy = dr->vp_y; t.vw = dr->vp_w; t.vh = dr->vp_h;
        t.draw = d;
        int k = 0;
        while (k < nm[v] && !(cand[v][k].e.zs == t.zs && cand[v][k].e.zo == t.zo &&
                              !memcmp(cand[v][k].e.m, t.m, sizeof t.m))) k++;
        if (k < nm[v]) { cand[v][k].n++; continue; }
        if (k == CS_MATS) continue;
        cand[v][k].e = t;
        cand[v][k].n = 1;
        nm[v]++;
        s_cs.z = z;
    }
    if (!nv) { cs_log("no shadow pass before the point"); return; }
    /* Each viewport's commonest matrix and its light; then the largest set
     * of viewports agreeing within 2 degrees (by draws) is the light's, the
     * others (another light's, or none) are left out. */
    CsCell pick[CS_SEEN];
    u32 w[CS_SEEN];
    double Lv[CS_SEEN][3];
    int ok[CS_SEEN], nok = 0;
    for (int v = 0; v < nv; v++) {
        int best = 0;
        for (int k = 1; k < nm[v]; k++)
            if (cand[v][k].n > cand[v][best].n) best = k;
        pick[v] = cand[v][best].e;
        w[v] = cand[v][best].n;
        ok[v] = cs_dir(&pick[v], Lv[v]);
        nok += ok[v];
    }
    if (!nok) { cs_log("the shadow light is not directional"); return; }
    int seed = -1;
    u32 top = 0;
    for (int i = 0; i < nv; i++) {
        if (!ok[i]) continue;
        u32 sum = 0;
        for (int j = 0; j < nv; j++)
            if (ok[j] && sc_dot3(Lv[i], Lv[j]) >= 0.99939082701909573) sum += w[j];   /* (cos 2 degrees) */
        if (sum > top) { top = sum; seed = i; }
    }
    for (int k = 0; k < 3; k++) s_cs.L[k] = Lv[seed][k];
    s_cs.spread = 0.0f;
    int left = 0;
    for (int v = 0; v < nv; v++) {
        const double a = ok[v] ? acos(fmax(-1.0, fmin(1.0, sc_dot3(Lv[v], s_cs.L)))) * 57.29577951308232 : 180.0;
        if (a > 2.0 || s_cs.ncell == CS_CELLS) { left++; continue; }
        if (a > s_cs.spread) s_cs.spread = (float)a;
        s_cs.cell[s_cs.ncell++] = pick[v];
    }
    if (left && knob_cs_log() > 0) {   /* (the cells left out: why, for a report) */
        static int said;
        if (knob_cs_log() > 1 || said < CS_LOG_MAX) {
            said++;
            printf("[CS] %d of %d cells left out:", left, nv);
            for (int v = 0; v < nv; v++)
                printf(" %u@%u,%u %ux%u x%u %s(%.3f %.3f %.3f)", pick[v].draw, pick[v].vx, pick[v].vy, pick[v].vw,
                       pick[v].vh, w[v], ok[v] ? "" : "not directional ", ok[v] ? Lv[v][0] : 0.0,
                       ok[v] ? Lv[v][1] : 0.0, ok[v] ? Lv[v][2] : 0.0);
            printf("%c", 10);
        }
    }
    const OffRT* r = &s_d3d.off_rt[sc->t];
    if (!cs_ready() || !cs_targets((r->hw + (u32)s_cs.half) >> s_cs.half, (r->hh + (u32)s_cs.half) >> s_cs.half) || !GPU_VALID(s_zeta[s_cs.z].tex)) { cs_log("no passes or targets"); return; }
    cs_log(NULL);
    s_cs.par = par;
    s_cs.go = 1;
    const u32 at = ao_srv(par);
    srv_write(at + 1, s_zeta[s_cs.z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    srv_write(at + 11, s_cs.sm_tex, GPU_FORMAT_R8_UNORM, GPU_SWIZZLE_IDENTITY);
}

/* The passes on T (sc->t), after RSX_AO's when ao (1: AO ran this batch and
 * filled the rest of the tables). jit the batch's RSX_JITTER offset. 1 when
 * it ran (the caller binds the batch's state again). */
static int cs_run(const SceneCam* sc, const float* jit, int ao)
{
    if (!s_cs.go) return 0;
    s_cs.go = 0;
    OffRT* r = &s_d3d.off_rt[sc->t];
    if (!GPU_VALID(r->tex) || r->hw != sc->w || r->hh != sc->h || sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) ||
        s_zeta[sc->z].hw != r->hw || s_zeta[sc->z].hh != r->hh || !GPU_VALID(off_rt_snapshot(sc->t)))
        return 0;
    gpu_cmd* const c = s_rc_cmd;
    const u32 at = ao_srv(s_cs.par);
    const gpu_state zst = s_zeta[sc->z].st, ast = s_zeta[s_cs.z].st;
    if (!ao) {
        for (u32 i = 0; i < 12; i++)
            if (i != 1u && i != 11u) srv_write(at + i, s_zeta[sc->z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
        srv_write(at + 10, r->snap_tex, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    }
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    zeta_transition(s_cs.z, GPU_STATE_PIXEL_SHADER_RESOURCE);

    const double jx = 2.0 * jit[0] / r->hw, jy = -2.0 * jit[1] / r->hh;
    double mi[16];
    for (int i = 0; i < 16; i++) mi[i] = sc->mi[i];
    for (int i = 0; i < 4; i++) mi[i * 4 + 3] -= mi[i * 4 + 0] * jx + mi[i * 4 + 1] * jy;
    float k[32];
    /* 1. the atlas test: cleared, then the cells far to near */
    ao_state(c, s_cs.sm_tex, &s_cs.sm_st, GPU_STATE_RENDER_TARGET);
    memset(k, 0, sizeof k);
    k[22] = (float)r->hw; k[23] = (float)r->hh;
    cs_draw(c, s_cs.sm_rtv, s_cs.sw, s_cs.sh, s_cs.sm, at + 0, k);
    const ZetaRT* A = &s_zeta[s_cs.z];
    const double sx = A->w ? (double)A->hw / A->w : 1.0, sy = A->h ? (double)A->hh / A->h : 1.0;
    for (int i = s_cs.ncell; i-- > 0; ) {
        const CsCell* e = &s_cs.cell[i];
        const double* M = e->m;
        const double hx = 0.5 * e->vw * sx, ox = e->vx * sx + hx;
        const double hy = 0.5 * e->vh * sy, oy = e->vy * sy + hy;
        double V[16], C[16];
        for (int j = 0; j < 4; j++) {
            V[0 * 4 + j] = hx * M[0 * 4 + j] + ox * M[3 * 4 + j];
            V[1 * 4 + j] = -hy * M[1 * 4 + j] + oy * M[3 * 4 + j];
            V[2 * 4 + j] = e->zs * M[2 * 4 + j] + e->zo * M[3 * 4 + j];
            V[3 * 4 + j] = M[3 * 4 + j];
        }
        ao_mul4(V, mi, C);
        memset(k, 0, sizeof k);
        for (int j = 0; j < 16; j++) k[j] = (float)C[j];
        k[16] = (float)(e->vx * sx); k[17] = (float)(e->vy * sy);
        k[18] = (float)((e->vx + e->vw) * sx); k[19] = (float)((e->vy + e->vh) * sy);
        k[20] = s_cs.bias; k[21] = 1.0f; k[22] = (float)r->hw; k[23] = (float)r->hh;
        k[24] = e->zs < 0.0f ? -1.0f : 1.0f; k[25] = (float)s_cs.half;
        cs_draw(c, s_cs.sm_rtv, s_cs.sw, s_cs.sh, s_cs.sm, at + 0, k);
    }
    ao_state(c, s_cs.sm_tex, &s_cs.sm_st, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* 2. the march and the apply */
    memset(k, 0, sizeof k);
    for (int i = 0; i < 16; i++) k[i] = (float)mi[i];
    {   /* the direction's clip transform, with the jitter (x, y follow w) */
        const double* L = s_cs.L;
        double cl[4];
        for (int rr = 0; rr < 4; rr++)
            cl[rr] = sc->m[rr * 4 + 0] * L[0] + sc->m[rr * 4 + 1] * L[1] + sc->m[rr * 4 + 2] * L[2];
        k[16] = (float)(cl[0] + jx * cl[3]); k[17] = (float)(cl[1] + jy * cl[3]); k[18] = (float)s_cs.half; k[19] = (float)cl[3];
        k[20] = (float)L[0]; k[21] = (float)L[1]; k[22] = (float)L[2]; k[23] = s_cs.len;
    }
    k[24] = (float)r->hw; k[25] = (float)r->hh; k[26] = s_cs.thick; k[27] = (float)s_cs.steps;
    k[28] = s_cs.strength; k[29] = s_cs.fade0; k[30] = s_cs.fade1; k[31] = (float)s_cs.view;
    off_rt_transition(sc->t, GPU_STATE_RENDER_TARGET);
    cs_draw(c, r->rtv, r->hw, r->hh, s_cs.cs[r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT], at + 8, k);
    zeta_transition(s_cs.z, ast);
    zeta_transition(sc->z, zst);
    return 1;
}

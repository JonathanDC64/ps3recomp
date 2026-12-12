/*
 * ps3recomp rsxcore - RSX_AO: ambient occlusion on the 3D scene.
 *
 * Off by default. RSX_AO=1: on, sparing (corners and contact darkened by up
 * to 60%, and less on lit surfaces); 2: on at full strength. Live.
 *
 * Where: in a presented batch with a scene (scene_pick: T, its depth, its
 * camera), on T after the opaque scene is drawn and before the first later
 * draw that samples T (the game's copy of T for its transparents, bloom,
 * depth of field and HUD): the first draw sampling T once SC_MIN_SCENE
 * depth-tested draws have gone into it. RSX_AO_BEFORE_FP=<fp>[,<fp>...] (hex)
 * names the op instead.
 *
 * Passes (pixel shaders, a full-screen triangle each):
 *  1. AO into an R16G16F target: R the visibility, G the view depth (0: sky,
 *     no AO). The position of a pixel comes from its stored depth through the
 *     scene camera's inverse (SceneCam mi, with the batch's RSX_JITTER offset
 *     taken out); normals from depth (the smaller depth step on each axis).
 *     For each of RSX_AO_SLICES screen directions, the samples on both sides
 *     each occlude the sectors between their front and their back (front +
 *     RSX_AO_THICKNESS along the view ray) in a 32-bit mask, spaced for equal
 *     cosine weight about the normal (a visibility bitmask), so the mask's
 *     count is the cosine-weighted occlusion. Slice angles and step offsets
 *     come from the pixel's place in a 4x4 tile (a Bayer order), moved each
 *     frame by an R2 sequence when the temporal pass is on.
 *     RSX_AO_HALF=1: at half size (each pixel for every second pixel on each
 *     axis; its search still steps in T's pixels). Unset: half on an
 *     integrated GPU, full otherwise.
 *  2. RSX_AO_TEMPORAL=1 (the default): the last frames' AO, followed to this
 *     frame, blended in (up to RSX_AO_FRAMES, 8), into an RGBA16F history
 *     (ao, view depth, frames). A pixel is followed by its velocity
 *     (RSX_MV's target, which the pass turns on) or, where no matched draw
 *     drew (velocity unset), by the camera alone (RfJob mv_m, with both
 *     frames' jitter). A history texel counts only at the view depth it
 *     should have there (RSX_AO_TOL, 0.08 of it, + 0.05): no history across
 *     edges, nor after a camera cut, a size change or a batch without AO.
 *     What it brings is then held to this frame's AO about the pixel (pass
 *     1's 4x4 tile at the pixel's view depth: its mean, give or take
 *     RSX_AO_CLAMP (1) of its standard deviations; 0: not held). Without
 *     that, a shadow on a place that stays put (the floor under a walking
 *     character) followed its caster late and stayed behind it, fading over
 *     the frames: a report saw a series of trailing shadows. Walking (720p,
 *     120 fps), the share of the screen whose AO was darker than this
 *     frame's by more than 0.05 went from 0.46% to 0.04% (0.00% with no
 *     history at all); standing still the flicker stayed the same.
 *     mv_m is RSX_MV's: the camera of its batch's first candidate draw and
 *     of the batch before. So the history is used only when that camera is
 *     the scene's (scene_pick's c0-c3, byte for byte) this batch and at AO's
 *     last run, and AO's last run was the batch before; velocity only when
 *     the scene it was measured from (RfJob mv_sn) is AO's last run's.
 *     Otherwise that frame starts the history again. RSX_AO_LOG counts how
 *     often (a line every AO_ST_RUNS runs).
 *  3. Apply into T, RGB only, at T's size: a 4x4 depth-aware box over pass 1
 *     or 2 (it sees each of the 16 tile places once), then
 *     T.rgb * lerp(1, max(ao, RSX_AO_FLOOR), strength * fade * guard): fade
 *     by view depth (RSX_AO_FADE=near,far, 12,35), guard by T's brightness
 *     (RSX_AO_GUARD=lo,hi in T's units, white 0.5) so lit and glowing
 *     surfaces keep theirs.
 *
 * The two looks: RSX_AO=1 strength 0.6, guard 0.2,0.35; RSX_AO=2 strength
 * 1.0, guard 0.35,0.5. RSX_AO_STRENGTH and RSX_AO_GUARD set them.
 *
 * Other knobs (live): RSX_AO_RADIUS (1.5 units), RSX_AO_THICKNESS (0.5),
 * RSX_AO_MAXPX (the radius on screen at most 0.25 of the height),
 * RSX_AO_SLICES and RSX_AO_STEPS (3 and 8; 2 and 4 at half size with the
 * temporal pass), RSX_AO_QUALITY (1 Low: half size, 2 x 8 samples; 2 Medium:
 * half, 3 x 8; 3 High: full, 2 x 8; 4 Ultra: full, 3 x 8; unset or 0: half
 * on an integrated GPU, full otherwise, as RSX_AO_HALF; RSX_AO_HALF, _SLICES
 * and _STEPS override it), RSX_AO_CLAMP (1), RSX_AO_VIEW (1: the AO alone;
 * 2: the AO before the box and the looks; 3: the temporal pass's AO against
 * this frame's mean about the pixel, 4: the history it brought, before
 * RSX_AO_CLAMP, against the same: black where darker by more than 0.05, grey
 * (0.15) where lighter by more, white (0.5) within; 5: the history's age,
 * black 1 frame, grey under half of RSX_AO_FRAMES, white half or more. Steps,
 * not shades: the game's own passes after AO change any shade),
 * RSX_AO_LOG (1, the default: a line when the choice changes,
 * up to AO_LOG_MAX; 2: every batch; 0: none).
 *
 * RSX_MV on (which AO's temporal pass turns on) draws a draw whose fragment
 * program has no pipeline at all not at all, where without it the fallback
 * draws it (rf_pso_retry has dropped the velocity half before that); a
 * stderr line says so (up to 8).
 *
 * The replay's (rf_vp_pass's thread), as aa_pick and scene_pick.
 */

#define AO_LOG_MAX 60
#define AO_ST_RUNS 600   /* RSX_AO_LOG: the history counts every this many runs (up to 20 lines at 1) */

static int knob_ao(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_AO", 0));
    return v == 1 || v == 2 ? v : 0;
}
static int knob_ao_temporal(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_AO_TEMPORAL", 1)); return v; }
static int knob_ao_log(void)      { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_AO_LOG", 1)); return v; }
/* RSX_MV's tracking and velocity, for the temporal pass (rsxc_mv.inc mv_on). */
static int ao_wants_mv(void) { return knob_ao() > 0 && knob_ao_temporal() != 0; }

/* The descriptor tables, three a half (RSX_FRAMES_IN_FLIGHT: the last
 * batch's passes may still read theirs): pass 1's [depth], the temporal
 * pass's [depth, pass 1, last history, velocity], the apply's [depth, AO,
 * T's copy]. */
static u32 ao_srv(u32 par) { return POST_SRV_AO + 12u * (par & 1u); }

static int cs_slot(u32 i);   /* (rsxc_cs.inc) */

static const char k_ao_no_point[] = "no draw samples the scene target after the scene";

static struct {
    gpu_layout   lay;
    gpu_pipeline ao[2];        /* pass 1, full and half size */
    gpu_pipeline tmp;          /* pass 2 */
    gpu_pipeline apply[2];     /* pass 3 into RGBA8, FP16 */
    int          failed;
    gpu_texture  ao_tex;       /* pass 1's (ao, view depth) */
    gpu_view     ao_rtv;
    gpu_state    ao_st;
    gpu_texture  hist[2];      /* pass 2's (ao, view depth, frames), by turns */
    gpu_view     hist_rtv[2];
    gpu_state    hist_st[2];
    u32          aw, ah;       /* their size */
    int          made;         /* failed to make at aw x ah: not again until the size changes */
    int          hist_cur;     /* hist[hist_cur] holds the last AO'd scene's */
    int          hist_ok;      /* ... and it is the last presented scene's */
    float        jprev[2];     /* that scene's jitter (T host pixels) */
    u32          last_bn;      /* that scene's RSX_MV batch number (RfJob mv_bn) ... */
    int          last_cam;     /* ... and whether RSX_MV's camera was the scene's there */
    u32          st_run, st_hist, st_vel, st_nofar, st_cam, st_lcam, st_gap, st_velsc, st_lines;   /* RSX_AO_LOG's counts */
    u32          frame;        /* the noise's frame */
    u32          fp[AA_FP_MAX];
    int          fp_n;
    unsigned     fp_gen;
    u32          log_key[4];
    int          log_valid, log_n;
    /* the knobs (ao_knobs) */
    unsigned     kgen;
    int          kloaded;
    float        radius, thick, strength, floor_, fade0, fade1, guard0, guard1, maxpx, tol, hold;
    int          mode, slices, steps, view, half, temporal, nmax;
} s_ao;

static float ao_envf(const char* n, float d)
{
    const char* e = getenv(n);
    return e && *e ? (float)atof(e) : d;
}
static void ao_envf2(const char* n, float* a, float* b, float da, float db)
{
    const char* e = getenv(n);
    double x = da, y = db;
    *a = da; *b = db;
    if (e && *e && sscanf(e, "%lf,%lf", &x, &y) == 2) { *a = (float)x; *b = (float)y; }
}
static void ao_knobs(void)
{
    if (s_ao.kloaded && s_ao.kgen == ps3_env_gen) return;
    static int igpu = -1;
    if (igpu < 0) {
        gpu_adapter_info ai;
        memset(&ai, 0, sizeof ai);
        if (s_rc_dev) gpu_adapter(s_rc_dev, &ai);
        igpu = ai.integrated ? 1 : 0;
    }
    s_ao.kloaded = 1;
    s_ao.kgen = ps3_env_gen;
    s_ao.mode     = knob_ao();
    s_ao.strength = ao_envf("RSX_AO_STRENGTH", s_ao.mode == 2 ? 1.0f : 0.6f);
    ao_envf2("RSX_AO_GUARD", &s_ao.guard0, &s_ao.guard1, s_ao.mode == 2 ? 0.35f : 0.2f, s_ao.mode == 2 ? 0.5f : 0.35f);
    s_ao.radius   = ao_envf("RSX_AO_RADIUS", 1.5f);
    s_ao.thick    = ao_envf("RSX_AO_THICKNESS", 0.5f);
    s_ao.floor_   = ao_envf("RSX_AO_FLOOR", 0.2f);
    s_ao.maxpx    = ao_envf("RSX_AO_MAXPX", 0.25f);
    s_ao.tol      = ao_envf("RSX_AO_TOL", 0.08f);
    s_ao.hold     = ao_envf("RSX_AO_CLAMP", 1.0f);
    ao_envf2("RSX_AO_FADE", &s_ao.fade0, &s_ao.fade1, 12.0f, 35.0f);
    s_ao.view     = ps3_env_int("RSX_AO_VIEW", 0);
    s_ao.temporal = knob_ao_temporal() != 0;
    s_ao.nmax     = ps3_env_int("RSX_AO_FRAMES", 8);
    /* RSX_AO_QUALITY 1-4 (Low, Medium, High, Ultra): size and samples a pixel;
     * 0 or unset, as before it existed (half size on an integrated GPU, full
     * otherwise, the samples by size). RSX_AO_HALF, _SLICES and _STEPS still
     * set each one. The steps stay 8 on every level: they set how dark the
     * AO is (4 steps miss thin occluders: 0.43 levels darker than off on
     * average against 0.55 with 8, in a 3840x2160 replay), so a level with
     * fewer read lighter than the one below it. The levels differ in
     * sharpness (size) and noise (slices) only; strength is RSX_AO's. */
    static const struct { int half, slices, steps; } k_ao_q[4] = {
        {1, 2, 8}, {1, 3, 8}, {0, 2, 8}, {0, 3, 8},
    };
    int q = ps3_env_int("RSX_AO_QUALITY", 0);
    if (q < 0 || q > 4) q = 0;
    {
        const char* e = getenv("RSX_AO_HALF");
        s_ao.half = e && *e ? atoi(e) != 0 : q ? k_ao_q[q - 1].half : igpu == 1;
    }
    const int lean = s_ao.half && s_ao.temporal;   /* (half size, smoothed: fewer samples a pixel) */
    s_ao.slices   = ps3_env_int("RSX_AO_SLICES", q ? k_ao_q[q - 1].slices : lean ? 2 : 3);
    s_ao.steps    = ps3_env_int("RSX_AO_STEPS", q ? k_ao_q[q - 1].steps : lean ? 4 : 8);
    if (s_ao.maxpx < 0.02f) s_ao.maxpx = 0.02f;
    if (s_ao.maxpx > 0.5f) s_ao.maxpx = 0.5f;
    if (s_ao.slices < 1) s_ao.slices = 1;
    if (s_ao.slices > 8) s_ao.slices = 8;
    if (s_ao.steps < 1) s_ao.steps = 1;
    if (s_ao.steps > 16) s_ao.steps = 16;
    if (s_ao.nmax < 1) s_ao.nmax = 1;
    if (s_ao.nmax > 64) s_ao.nmax = 64;
    if (s_ao.tol < 0.0f) s_ao.tol = 0.0f;
    if (s_ao.hold < 0.0f) s_ao.hold = 0.0f;
    if (s_ao.fade1 <= s_ao.fade0) s_ao.fade1 = s_ao.fade0 + 1.0f;
    if (s_ao.guard1 <= s_ao.guard0) s_ao.guard1 = s_ao.guard0 + 0.01f;
}

static void ao_before_fp_load(void)
{
    if (s_ao.fp_gen == ps3_env_gen) return;
    s_ao.fp_gen = ps3_env_gen;
    s_ao.fp_n = 0;
    const char* e = getenv("RSX_AO_BEFORE_FP");
    while (e && *e && s_ao.fp_n < AA_FP_MAX) {
        char* end;
        const unsigned long v = strtoul(e, &end, 16);
        if (end == e) break;
        s_ao.fp[s_ao.fp_n++] = (u32)v;
        e = *end == ',' ? end + 1 : end;
    }
}

/* ---- the shaders ----
 * Pass 1's constants: a0-a3 the inverse's rows ((NDC x, NDC y, stored depth,
 * 1) to a place, the jitter taken out); a4 the camera's place and the
 * pixels per unit at view depth 1 (vertically); a5 row 3 of the clip
 * transform (view depth = dot(a5.xyz, p - a4.xyz)) and the frame's rotation
 * offset; a6 T's size, the radius cap (a share of the height) and the
 * frame's step offset; a7 radius, thickness, slices, steps.
 * Pass 2's: a0-a3 the rows taking (NDC x, NDC y, stored depth, 1) to the last
 * frame's clip place (its jitter in); a4 (-, -, scale, flags: 1 history, 2
 * velocity); a5 T's size, the AO size; a6 the jitter's change in UV (last -
 * this), the most frames, the depth tolerance; a7 RSX_AO_CLAMP, RSX_AO_VIEW
 * when 3-5 (else 0; w then carries what the view shows).
 * Pass 3's: a0 strength, floor, fade near, far; a1 guard lo, hi, view, scale;
 * a2 the view depth's (zk0, zk1: zk0 / (zk1 - d)), T's size; a3.x 1 when
 * tx1 is pass 2's. */
static const char rsx_ao_src[] =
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
    "static const float PI = 3.14159265;\n"
    "static const uint bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };\n"
    "float3 unproj(float2 px, float d)\n"
    "{\n"
    "    const float2 uv = px / a6.xy;\n"
    "    const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);\n"
    "    const float4 p = float4(dot(a0, c), dot(a1, c), dot(a2, c), dot(a3, c));\n"
    "    return p.xyz / p.w;\n"
    "}\n"
    "float3 pos_at(int2 px) { return unproj(float2(px) + 0.5, dep.Load(int3(px, 0))); }\n"
    "float vdepth(float3 p) { return dot(a5.xyz, p - a4.xyz); }\n"
    "uint sectors(float lo, float hi)\n"
    "{\n"
    "    const uint a = (uint)clamp(floor(lo * 32.0), 0.0, 32.0);\n"
    "    const uint b = (uint)clamp(ceil(hi * 32.0), 0.0, 32.0);\n"
    "    if (b <= a) return 0u;\n"
    "    const uint n = b - a;\n"
    "    return (n >= 32u ? 0xFFFFFFFFu : ((1u << n) - 1u)) << a;\n"
    "}\n"
    "float4 ao_pass(float4 fpos, int sh)\n"
    "{\n"
    "    const int2 hpx = int2(fpos.xy);\n"
    "    const int2 px = hpx << sh;\n"
    "    const float d0 = dep.Load(int3(px, 0));\n"
    "    if (d0 >= 1.0) return float4(1.0, 0.0, 0.0, 0.0);\n"
    "    const float3 P = unproj(float2(px) + 0.5, d0);\n"
    "    const float vz = vdepth(P);\n"
    "    if (vz <= 1e-3) return float4(1.0, 0.0, 0.0, 0.0);\n"
    "    const int2 mx = int2(a6.xy) - 1;\n"
    "    const float3 pl = pos_at(clamp(px + int2(-1, 0), 0, mx)), pr = pos_at(clamp(px + int2(1, 0), 0, mx));\n"
    "    const float3 pu = pos_at(clamp(px + int2(0, -1), 0, mx)), pd = pos_at(clamp(px + int2(0, 1), 0, mx));\n"
    "    const float3 dx = abs(vdepth(pr) - vz) < abs(vz - vdepth(pl)) ? pr - P : P - pl;\n"
    "    const float3 dy = abs(vdepth(pd) - vz) < abs(vz - vdepth(pu)) ? pd - P : P - pu;\n"
    "    const float3 V = normalize(a4.xyz - P);\n"
    "    float3 N = normalize(cross(dx, dy));\n"
    "    if (dot(N, V) < 0.0) N = -N;\n"
    "    const float rpx = min(a7.x * a4.w / vz, a6.y * a6.z);\n"
    "    if (rpx < 1.0) return float4(1.0, vz, 0.0, 0.0);\n"
    "    const uint b0 = bayer[(hpx.x & 3) + (hpx.y & 3) * 4];\n"
    "    const uint b1 = bayer[((hpx.x + 2) & 3) + ((hpx.y + 1) & 3) * 4];\n"
    "    const float rot = (b0 + a5.w) / 16.0, jit = (b1 + a6.w) / 16.0;\n"
    "    const int S = (int)a7.z, NS = (int)a7.w;\n"
    "    const float r2 = a7.x * a7.x * 2.25;\n"
    "    // the inverse's columns, scaled for pixel indices once: a sample's place is 4 multiply-adds\n"
    "    const float4 c0 = float4(a0.x, a1.x, a2.x, a3.x), c1 = float4(a0.y, a1.y, a2.y, a3.y);\n"
    "    const float4 cX = c0 * (2.0 / a6.x), cY = c1 * (-2.0 / a6.y), cZ = float4(a0.z, a1.z, a2.z, a3.z);\n"
    "    const float4 cW = float4(a0.w, a1.w, a2.w, a3.w) + c0 * (1.0 / a6.x - 1.0) + c1 * (1.0 - 1.0 / a6.y);\n"
    "    float vis = 0.0, wsum = 0.0;\n"
    "    [loop] for (int s = 0; s < S; s++) {\n"
    "        const float phi = (s + rot) / S * PI;\n"
    "        const float2 dir = float2(cos(phi), sin(phi));\n"
    "        const float3 D = unproj(float2(px) + 0.5 + dir * 4.0, d0) - P;\n"
    "        float3 od = D - V * dot(D, V);\n"
    "        const float odl = length(od);\n"
    "        if (odl < 1e-6) continue;\n"
    "        od /= odl;\n"
    "        const float3 axis = normalize(cross(od, V));\n"
    "        const float3 pn = N - axis * dot(N, axis);\n"
    "        const float pnl = length(pn);\n"
    "        if (pnl < 1e-4) continue;\n"
    "        const float n = (dot(od, pn) < 0.0 ? -1.0 : 1.0) * acos(saturate(dot(pn, V) / pnl));\n"
    "        uint mask = 0u;\n"
    "        [loop] for (int side = -1; side <= 1; side += 2) {\n"
    "            [loop] for (int j = 0; j < NS; j++) {\n"
    "                float t = (j + jit) / NS;\n"
    "                t = t * t;\n"
    "                const int2 sp = int2(float2(px) + 0.5 + dir * side * max(t * rpx, j + 1.0));\n"
    "                if (any(sp < 0) || any(sp > mx)) continue;\n"
    "                const float ds = dep.Load(int3(sp, 0));\n"
    "                if (ds >= 1.0) continue;\n"
    "                const float4 q = cX * sp.x + cY * sp.y + cZ * ds + cW;\n"
    "                const float3 Sf = q.xyz / q.w;\n"
    "                const float3 df = Sf - P;\n"
    "                if (dot(df, df) > r2) continue;\n"
    "                const float3 db = df + normalize(Sf - a4.xyz) * a7.y;\n"
    "                const float hf = side * acos(clamp(dot(normalize(df), V), -1.0, 1.0));\n"
    "                const float hb = side * acos(clamp(dot(normalize(db), V), -1.0, 1.0));\n"
    "                const float tf = clamp(hf - n, -PI * 0.5, PI * 0.5), tb = clamp(hb - n, -PI * 0.5, PI * 0.5);\n"
    "                const float uf = sin(tf) * 0.5 + 0.5, ub = sin(tb) * 0.5 + 0.5;\n"
    "                mask |= sectors(min(uf, ub), max(uf, ub));\n"
    "            }\n"
    "        }\n"
    "        vis += pnl * (1.0 - countbits(mask) / 32.0);\n"
    "        wsum += pnl;\n"
    "    }\n"
    "    return float4(wsum > 0.0 ? vis / wsum : 1.0, vz, 0.0, 0.0);\n"
    "}\n"
    "float4 ps_ao_full(float4 fpos : SV_Position) : SV_Target { return ao_pass(fpos, 0); }\n"
    "float4 ps_ao_half(float4 fpos : SV_Position) : SV_Target { return ao_pass(fpos, 1); }\n"
    "// Pass 2: tx1 pass 1, tx2 the last history, tx3 the velocity (T's size, UV, this - last; x > 1000: unset).\n"
    "float4 ps_tmp(float4 fpos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 hp = int2(fpos.xy);\n"
    "    const float2 cur = tx1.Load(int3(hp, 0)).xy;\n"
    "    if (cur.y <= 0.0) return float4(1.0, 0.0, 0.0, 0.0);\n"
    "    const uint fl = (uint)a4.w;\n"
    "    if (!(fl & 1u)) return float4(cur, 1.0, 0.0);\n"
    "    const int2 px = hp << (a4.z > 1.5 ? 1 : 0);\n"
    "    const float2 uv = (float2(px) + 0.5) / a5.xy;\n"
    "    const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, dep.Load(int3(px, 0)), 1.0);\n"
    "    const float4 p = float4(dot(a0, c), dot(a1, c), dot(a2, c), dot(a3, c));\n"
    "    if (p.w <= 1e-6) return float4(cur, 1.0, 0.0);\n"
    "    float2 puv = float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5);\n"
    "    if (fl & 2u) {\n"
    "        const float2 v = tx3.Load(int3(px, 0)).xy;\n"
    "        if (v.x < 1000.0) puv = uv - v + a6.xy;\n"
    "    }\n"
    "    const float ez = p.w * cur.y;   // the view depth it had then (by the camera)\n"
    "    const float2 g = (puv * a5.xy - 0.5) / a4.z;\n"
    "    const float2 gf = floor(g);\n"
    "    const int2 i0 = int2(gf), hmx = int2(a5.zw) - 1;\n"
    "    const float2 f = g - gf;\n"
    "    float ao = 0.0, n = 0.0, ws = 0.0;\n"
    "    [unroll] for (int y = 0; y <= 1; y++)\n"
    "        [unroll] for (int x = 0; x <= 1; x++) {\n"
    "            const int2 q = i0 + int2(x, y);\n"
    "            if (any(q < 0) || any(q > hmx)) continue;\n"
    "            const float4 s = tx2.Load(int3(q, 0));\n"
    "            const float bw = (x > 0 ? f.x : 1.0 - f.x) * (y > 0 ? f.y : 1.0 - f.y);\n"
    "            const float w = (s.y > 0.0 && abs(s.y - ez) < a6.w * ez + 0.05) ? bw : 0.0;\n"
    "            ao += s.x * w; n += s.z * w; ws += w;\n"
    "        }\n"
    "    if (ws < 0.25) return float4(cur, 1.0, 0.0);\n"
    "    n = min(n / ws + 1.0, a6.z);\n"
    "    if (a7.x <= 0.0 && a7.y <= 0.0) return float4(lerp(ao / ws, cur.x, 1.0 / n), cur.y, n, 0.0);\n"
    "    // this frame's AO about the pixel: pass 1's 4x4 tile (each of its 16 places once) at its depth\n"
    "    float m1 = 0.0, m2 = 0.0, mw = 0.0;\n"
    "    [unroll] for (int oy = -2; oy <= 1; oy++)\n"
    "        [unroll] for (int ox = -2; ox <= 1; ox++) {\n"
    "            const float2 s = tx1.Load(int3(clamp(hp + int2(ox, oy), 0, hmx), 0)).xy;\n"
    "            const float w = (s.y > 0.0 && abs(s.y - cur.y) < 0.05 * cur.y + 0.05) ? 1.0 : 0.0;\n"
    "            m1 += s.x * w; m2 += s.x * s.x * w; mw += w;\n"
    "        }\n"
    "    m1 /= mw;\n"
    "    const float sd = sqrt(max(m2 / mw - m1 * m1, 0.0));\n"
    "    const float h0 = ao / ws;\n"
    "    const float h = a7.x > 0.0 ? clamp(h0, m1 - a7.x * sd, m1 + a7.x * sd) : h0;\n"
    "    const float o = lerp(h, cur.x, 1.0 / n);\n"
    "    const float dw = a7.y > 4.5 ? (n - 1.0) / max(a6.z - 1.0, 1.0) * 0.25 : a7.y > 3.5 ? h0 - m1 : a7.y > 2.5 ? o - m1 : 0.0;\n"
    "    return float4(o, cur.y, n, dw);\n"
    "}\n"
    "// Pass 3: tx1 the AO (pass 1 or 2), tx2 T's copy.\n"
    "float4 ps_apply(float4 fpos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 px = int2(fpos.xy);\n"
    "    const float4 c = tx2.Load(int3(px, 0));\n"
    "    const int sh = a1.w > 1.5 ? 1 : 0;\n"
    "    const int2 hp = px >> sh, hmx = ((int2(a2.zw) + sh) >> sh) - 1;\n"
    "    if (a1.z > 1.5 && a1.z < 2.5) return float4(tx1.Load(int3(min(hp, hmx), 0)).xxx * 0.5, c.a);\n"
    "    const float d = dep.Load(int3(px, 0));\n"
    "    const float den = a2.y - d;\n"
    "    const float vz = (d >= 1.0 || den <= 0.0) ? 0.0 : a2.x / den;\n"
    "    if (vz <= 1e-3) return a1.z > 0.5 ? float4(0.5, 0.5, 0.5, c.a) : c;\n"
    "    if (a1.z > 2.5) {\n"
    "        float l = 0.0, lw = 0.0;\n"
    "        [unroll] for (int y = -2; y <= 1; y++)\n"
    "            [unroll] for (int x = -2; x <= 1; x++) {\n"
    "                const float4 s = tx1.Load(int3(clamp(hp + int2(x, y), 0, hmx), 0));\n"
    "                const float w = (s.y > 0.0 && abs(s.y - vz) < 0.05 * vz + 0.05) ? 1.0 : 0.0;\n"
    "                l += s.w * w; lw += w;\n"
    "            }\n"
    "        l = lw > 0.0 ? l / lw * a3.x : 0.0;\n"
    "        const float v = a1.z > 4.5 ? (l < 0.02 ? 0.0 : l < 0.125 ? 0.15 : 0.5) : (l < -0.05 ? 0.0 : l > 0.05 ? 0.15 : 0.5);\n"
    "        return float4(v.xxx, c.a);\n"
    "    }\n"
    "    float sum = 0.0, ws = 0.0;\n"
    "    [unroll] for (int y = -2; y <= 1; y++)\n"
    "        [unroll] for (int x = -2; x <= 1; x++) {\n"
    "            const float2 s = tx1.Load(int3(clamp(hp + int2(x, y), 0, hmx), 0)).xy;\n"
    "            const float w = (s.y > 0.0 && abs(s.y - vz) < 0.05 * vz + 0.05) ? 1.0 : 0.0;\n"
    "            sum += s.x * w; ws += w;\n"
    "        }\n"
    "    const float ao = ws > 0.0 ? sum / ws : 1.0;\n"
    "    const float fade = 1.0 - saturate((vz - a0.z) / (a0.w - a0.z));\n"
    "    const float lum = dot(c.rgb, float3(0.299, 0.587, 0.114));\n"
    "    const float guard = 1.0 - saturate((lum - a1.x) / (a1.y - a1.x));\n"
    "    const float a = lerp(1.0, max(ao, a0.y), a0.x * fade * guard);\n"
    "    if (a1.z > 0.5) return float4(a.xxx * 0.5, c.a);\n"
    "    return float4(c.rgb * a, c.a);\n"
    "}\n";

static int ao_ready(void)
{
    if (s_ao.ao[0].v && s_ao.ao[1].v && s_ao.tmp.v && s_ao.apply[0].v && s_ao.apply[1].v) return 1;
    if (s_ao.failed || !s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_ao.failed = 1;   /* until it is made */
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 2;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 4, GPU_VIS_PIXEL);
    ld.slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 32, GPU_VIS_PIXEL);
    const size_t n = sizeof rsx_ao_src - 1;
    static const char* const entry[5] = {"ps_ao_full", "ps_ao_half", "ps_tmp", "ps_apply", NULL};
    gpu_shader vs = sc_shader_for(&ld, GPU_SC_VS, rsx_ao_src, n, "rsx_ao", "vs_main", GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
    gpu_shader ps[4] = {{0}};
    int ok = GPU_VALID(vs);
    for (int i = 0; ok && entry[i]; i++) {
        ps[i] = sc_shader_for(&ld, GPU_SC_PS, rsx_ao_src, n, "rsx_ao", entry[i], GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
        ok = GPU_VALID(ps[i]);
    }
    if (!ok) printf("[AO] shader compile failed: %s\n", sc_msg("?"));
    if (ok) s_ao.lay = lay_make(&ld);
    if (ok && GPU_VALID(s_ao.lay)) {
        gpu_pipeline_desc pd;
        for (int i = 0; i < 2; i++) {
            pass_desc(&pd, s_ao.lay, vs, ps[i], GPU_FORMAT_R16G16_FLOAT, GPU_WRITE_ALL, 1);
            s_ao.ao[i] = rc_pipeline(&pd, NULL);
        }
        pass_desc(&pd, s_ao.lay, vs, ps[2], GPU_FORMAT_R16G16B16A16_FLOAT, GPU_WRITE_ALL, 1);
        s_ao.tmp = rc_pipeline(&pd, NULL);
        pass_desc(&pd, s_ao.lay, vs, ps[3], GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_ao.apply[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_ao.apply[1] = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs);
    for (int i = 0; i < 4; i++) sc_shader_drop(&ps[i]);
    if (!s_ao.ao[0].v || !s_ao.ao[1].v || !s_ao.tmp.v || !s_ao.apply[0].v || !s_ao.apply[1].v) {
        printf("[AO] the passes could not be made: ambient occlusion stays off\n");
        return 0;
    }
    s_ao.failed = 0;
    return 1;
}

static int ao_tex_make(gpu_texture* tex, gpu_view* rtv, gpu_state* st, gpu_format fmt, u32 w, u32 h)
{
    rc_grave_tex(tex);   /* the open list may still use it (its view goes with it) */
    rtv->id = 0;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = w; td.height = h; td.layers = 1; td.mips = 1;
    td.format = fmt;
    td.samples = 1;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED;
    td.state = GPU_STATE_RENDER_TARGET;
    td.clear_format = fmt;
    *tex = gpu_texture_create(s_rc_dev, &td);
    if (!GPU_VALID(*tex)) return 0;
    gpu_view_desc rv;
    memset(&rv, 0, sizeof rv);
    rv.texture = *tex;
    rv.kind = GPU_VIEW_RTV;
    *rtv = gpu_view_get(s_rc_dev, &rv);
    *st = GPU_STATE_RENDER_TARGET;
    return rtv->id != 0;
}

/* Pass 1's target and the histories at w x h (made again when the size
 * changes; the history then starts again). 1 when they are there. */
static int ao_targets(u32 w, u32 h)
{
    if (s_ao.aw == w && s_ao.ah == h)
        return s_ao.made;
    s_ao.aw = w; s_ao.ah = h;
    s_ao.hist_ok = 0;
    s_ao.made = ao_tex_make(&s_ao.ao_tex, &s_ao.ao_rtv, &s_ao.ao_st, GPU_FORMAT_R16G16_FLOAT, w, h) &&
                ao_tex_make(&s_ao.hist[0], &s_ao.hist_rtv[0], &s_ao.hist_st[0], GPU_FORMAT_R16G16B16A16_FLOAT, w, h) &&
                ao_tex_make(&s_ao.hist[1], &s_ao.hist_rtv[1], &s_ao.hist_st[1], GPU_FORMAT_R16G16B16A16_FLOAT, w, h);
    if (!s_ao.made) printf("[AO] no %ux%u targets: no ambient occlusion at this size\n", w, h);
    return s_ao.made;
}

static void ao_state(gpu_cmd* c, gpu_texture t, gpu_state* st, gpu_state to)
{
    if (*st == to) return;
    gpu_cmd_barrier(c, t, *st, to);
    *st = to;
}

static void ao_draw(gpu_cmd* c, gpu_view rtv, u32 w, u32 h, gpu_pipeline p, u32 table, const float* k)
{
    const gpu_viewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const gpu_rect sc = {0, 0, (int32_t)w, (int32_t)h};
    aa_target(rtv);
    gpu_cmd_set_viewport(c, &vp);
    gpu_cmd_set_scissor(c, &sc);
    gpu_cmd_set_layout(c, s_ao.lay);
    gpu_cmd_set_pipeline(c, p);
    gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_rc_srv_pool, table));
    gpu_cmd_push_const(c, 1, 32, k, 0);
    gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
    gpu_cmd_draw(c, 3, 1, 0, 0);
}

static void ao_mul4(const double* a, const double* b, double* o)   /* rows: o = a x b */
{
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double v = 0.0;
            for (int k = 0; k < 4; k++) v += a[i * 4 + k] * b[k * 4 + j];
            o[i * 4 + j] = v;
        }
}

/* This batch's AO point, the scene found (sc): the op the passes go before,
 * or -1. */
static int ao_point(const D3D12DrawRecord* draws, u32 ndraws, const SceneCam* sc)
{
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    const OffRT* T = &s_d3d.off_rt[sc->t];
    ao_before_fp_load();
    u32 scene = 0;
    int at = -1;
    for (u32 d = 0; d < n && at < 0; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear) continue;
        for (int k = 0; k < s_ao.fp_n; k++)
            if (dr->fp_addr == s_ao.fp[k]) return (int)d;
        if (dr->rt_off == T->off && (dr->depth & 1u)) { scene++; continue; }
        if (scene < SC_MIN_SCENE) continue;
        for (int u = 0; u < RSX_FP_UNITS; u++)
            if (dr->tex_rt[u] == sc->t) { at = (int)d; break; }
    }
    return at;
}

/* RSX_AO_LOG: the batch's choice; no: why there is no pass (NULL: there is,
 * before op `before`). */
static void ao_log(const D3D12DrawRecord* draws, u32 ndraws, const SceneCam* sc, int before, const char* no)
{
    const int lv = knob_ao_log();
    if (lv <= 0) return;
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    const int on = !no;
    const u32 fb = on && (u32)before < n ? draws[before].fp_addr : 0;
    const u32 key[4] = {on ? s_d3d.off_rt[sc->t].off : 0u, fb, on ? 0u : (u32)(uintptr_t)no, on ? (u32)sc->z : 0u};
    if (lv == 1) {
        if (s_ao.log_valid && !memcmp(key, s_ao.log_key, sizeof key)) return;
        memcpy(s_ao.log_key, key, sizeof key);
        s_ao.log_valid = 1;
        if (s_ao.log_n >= AO_LOG_MAX) return;
        if (++s_ao.log_n == AO_LOG_MAX) printf("[AO] (the last change line: RSX_AO_LOG=2 shows every batch)\n");
    }
    if (on)
        printf("[AO] on T=0x%08X %ux%u before op %d of %u (fp 0x%X), depth slot %d, camera from op %u\n",
               s_d3d.off_rt[sc->t].off, sc->w, sc->h, before, n, fb, sc->z, sc->cam_draw);
    else
        printf("[AO] no pass: %s\n", no);
}

/* RSX_AO_LOG: how often the temporal pass followed the last frame (and why
 * not), a line every AO_ST_RUNS runs with it. */
static void ao_count(int follow, int vel_h, int mv_far, int cam, u32 mv_bn, int vel)
{
    s_ao.st_run++;
    if (follow) { s_ao.st_hist++; if (vel_h) s_ao.st_vel++; else if (vel) s_ao.st_velsc++; }
    else if (s_ao.hist_ok) {   /* (the first cause only) */
        if (!mv_far) s_ao.st_nofar++;
        else if (!cam) s_ao.st_cam++;
        else if (!s_ao.last_cam) s_ao.st_lcam++;
        else if (mv_bn != s_ao.last_bn + 1u) s_ao.st_gap++;
    }
    if (s_ao.st_run < AO_ST_RUNS) return;
    const int lv = knob_ao_log();
    if (lv >= 2 || (lv == 1 && s_ao.st_lines < 20)) {
        s_ao.st_lines++;
        printf("[AO] %u runs: history followed in %u (with velocity %u, velocity of another scene %u);"
               " dropped: %u no far-point matrix, %u MV camera not the scene's, %u not at the last run,"
               " %u not the batch after it\n", s_ao.st_run, s_ao.st_hist, s_ao.st_vel, s_ao.st_velsc,
               s_ao.st_nofar, s_ao.st_cam, s_ao.st_lcam, s_ao.st_gap);
    }
    s_ao.st_run = s_ao.st_hist = s_ao.st_vel = s_ao.st_velsc = 0;
    s_ao.st_nofar = s_ao.st_cam = s_ao.st_lcam = s_ao.st_gap = 0;
}

/* The passes on T (sc->t), before op `before`: par the batch's frame half;
 * jit its RSX_JITTER offset (T host pixels); mv_m and mv_far RfJob's
 * far-point matrix, mv_cam and mv_cam_ok the camera it is from, mv_bn and
 * mv_sn the batch's and its velocity's scene's RSX_MV batch numbers; vel 1
 * when the velocity target holds this batch's velocity at T's size. Leaves T in RENDER_TARGET and its depth and the
 * velocity target as they were; the caller binds the batch's state again.
 * 1 when it ran. */
static int ao_run(const SceneCam* sc, u32 par, const float* jit, const float* mv_m, int mv_far,
                  const float* mv_cam, int mv_cam_ok, u32 mv_bn, u32 mv_sn, int vel)
{
    OffRT* r = &s_d3d.off_rt[sc->t];
    ao_knobs();
    const u32 sh = s_ao.half ? 1u : 0u;
    const u32 aw = (r->hw + sh) >> sh, ah = (r->hh + sh) >> sh;
    if (!GPU_VALID(r->tex) || r->hw != sc->w || r->hh != sc->h || sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) ||
        s_zeta[sc->z].hw != r->hw || s_zeta[sc->z].hh != r->hh || !ao_ready() || !ao_targets(aw, ah) || !GPU_VALID(off_rt_snapshot(sc->t))) {
        s_ao.hist_ok = 0;
        return 0;
    }
    gpu_cmd* const c = s_rc_cmd;
    const u32 at = ao_srv(par);
    const gpu_state zst = s_zeta[sc->z].st;
    const int tmp = s_ao.temporal;
    const int prev = s_ao.hist_cur, cur = prev ^ 1;
    vel = vel && GPU_VALID(s_mvt.tex) && s_mvt.w == r->hw && s_mvt.h == r->hh;
    /* mv_m and the velocity are RSX_MV's: whether they are this scene's (the header) */
    const int cam = mv_cam_ok && !memcmp(mv_cam, sc->c, sizeof sc->c);
    const int follow = s_ao.hist_ok && mv_far && cam && s_ao.last_cam && mv_bn == s_ao.last_bn + 1u;
    const int vel_h = follow && vel && mv_sn == s_ao.last_bn;
    const gpu_state vst = s_mvt.st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* every slot written (one a pass does not read gets the depth in pass 1's
     * table, the AO target in the others: what is a shader resource then), so
     * no table holds a stale or empty descriptor */
    for (u32 i = 0; i < 12; i++)
        if (cs_slot(i))
            continue;   /* (contact shadows' this batch: rsxc_cs.inc) */
        else if (i < 4u || i % 4u == 0)
            srv_write(at + i, s_zeta[sc->z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
        else
            srv_write(at + i, s_ao.ao_tex, GPU_FORMAT_R16G16_FLOAT, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 10, r->snap_tex, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    if (tmp) {
        srv_write(at + 6, s_ao.hist[prev], GPU_FORMAT_R16G16B16A16_FLOAT, GPU_SWIZZLE_IDENTITY);
        if (vel) srv_write(at + 7, s_mvt.tex, MVT_FORMAT, GPU_SWIZZLE_IDENTITY);
        srv_write(at + 9, s_ao.hist[cur], GPU_FORMAT_R16G16B16A16_FLOAT, GPU_SWIZZLE_IDENTITY);
    }

    /* The NDC jitter (x right, y up) and the inverse with it taken out: a
     * pixel's stored depth is the jittered scene's. */
    const double jx = 2.0 * jit[0] / r->hw, jy = -2.0 * jit[1] / r->hh;
    double mi[16];
    for (int i = 0; i < 16; i++) mi[i] = sc->mi[i];
    for (int i = 0; i < 4; i++) mi[i * 4 + 3] -= mi[i * 4 + 0] * jx + mi[i * 4 + 1] * jy;
    float k[32];
    /* 1. AO */
    {
        const float f0 = tmp ? (float)fmod(0.5 + s_ao.frame * 0.7548776662, 1.0) : 0.5f;
        const float f1 = tmp ? (float)fmod(0.5 + s_ao.frame * 0.5698402910, 1.0) : 0.5f;
        for (int i = 0; i < 16; i++) k[i] = (float)mi[i];
        k[16] = sc->pos[0]; k[17] = sc->pos[1]; k[18] = sc->pos[2];
        k[19] = sc->fy * 0.5f * (float)r->hh;   /* pixels per unit at view depth 1, vertically */
        k[20] = sc->m[12]; k[21] = sc->m[13]; k[22] = sc->m[14]; k[23] = f0;
        k[24] = (float)r->hw; k[25] = (float)r->hh; k[26] = s_ao.maxpx; k[27] = f1;
        k[28] = s_ao.radius; k[29] = s_ao.thick; k[30] = (float)s_ao.slices; k[31] = (float)s_ao.steps;
        ao_state(c, s_ao.ao_tex, &s_ao.ao_st, GPU_STATE_RENDER_TARGET);
        ao_draw(c, s_ao.ao_rtv, aw, ah, s_ao.ao[sh], at + 0, k);
        ao_state(c, s_ao.ao_tex, &s_ao.ao_st, GPU_STATE_PIXEL_SHADER_RESOURCE);
    }
    /* 2. the history */
    if (tmp) {
        u32 fl = 0;
        memset(k, 0, sizeof k);
        if (follow) {
            /* (NDC x, NDC y, stored depth, 1) to the last frame's clip place:
             * mv_m x (m x mi'), then the last frame's jitter */
            double m[16], mvm[16], a[16], b[16];
            for (int i = 0; i < 16; i++) { m[i] = sc->m[i]; mvm[i] = mv_m[i]; }
            ao_mul4(m, mi, a);
            ao_mul4(mvm, a, b);
            const double px = 2.0 * s_ao.jprev[0] / r->hw, py = -2.0 * s_ao.jprev[1] / r->hh;
            for (int j = 0; j < 4; j++) { b[0 * 4 + j] += px * b[3 * 4 + j]; b[1 * 4 + j] += py * b[3 * 4 + j]; }
            for (int i = 0; i < 16; i++) k[i] = (float)b[i];
            fl = 1u | (vel_h ? 2u : 0u);
        }
        ao_count(follow, vel_h, mv_far, cam, mv_bn, vel);
        k[18] = (float)(1u << sh); k[19] = (float)fl;
        k[20] = (float)r->hw; k[21] = (float)r->hh; k[22] = (float)aw; k[23] = (float)ah;
        k[24] = (s_ao.jprev[0] - jit[0]) / (float)r->hw; k[25] = (s_ao.jprev[1] - jit[1]) / (float)r->hh;
        k[26] = (float)s_ao.nmax; k[27] = s_ao.tol;
        k[28] = s_ao.hold; k[29] = s_ao.view >= 3 && s_ao.view <= 5 ? (float)s_ao.view : 0.0f;
        if (vel) mvt_state(c, GPU_STATE_PIXEL_SHADER_RESOURCE);
        ao_state(c, s_ao.hist[prev], &s_ao.hist_st[prev], GPU_STATE_PIXEL_SHADER_RESOURCE);
        ao_state(c, s_ao.hist[cur], &s_ao.hist_st[cur], GPU_STATE_RENDER_TARGET);
        ao_draw(c, s_ao.hist_rtv[cur], aw, ah, s_ao.tmp, at + 4, k);
        ao_state(c, s_ao.hist[cur], &s_ao.hist_st[cur], GPU_STATE_PIXEL_SHADER_RESOURCE);
    }
    /* 3. into T */
    memset(k, 0, sizeof k);
    k[0] = s_ao.strength; k[1] = s_ao.floor_; k[2] = s_ao.fade0; k[3] = s_ao.fade1;
    k[4] = s_ao.guard0; k[5] = s_ao.guard1; k[6] = (float)s_ao.view; k[7] = (float)(1u << sh);
    k[8] = sc->zk[0]; k[9] = sc->zk[1]; k[10] = (float)r->hw; k[11] = (float)r->hh;
    k[12] = tmp ? 1.0f : 0.0f;
    off_rt_transition(sc->t, GPU_STATE_RENDER_TARGET);
    ao_draw(c, r->rtv, r->hw, r->hh, s_ao.apply[r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT], at + 8, k);
    zeta_transition(sc->z, zst);
    if (vel) mvt_state(c, vst);
    s_ao.hist_cur = tmp ? cur : prev;
    s_ao.hist_ok = tmp;
    s_ao.jprev[0] = jit[0]; s_ao.jprev[1] = jit[1];
    s_ao.last_bn = mv_bn;
    s_ao.last_cam = cam;
    s_ao.frame++;
    return 1;
}

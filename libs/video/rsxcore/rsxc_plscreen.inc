/*
 * ps3recomp rsxcore - RSX_LIGHT_SHADOWS: the screen pass for torches.
 *
 * On with RSX_LIGHT_SHADOWS=1 or 2; RSX_LIGHT_SHADOWS_SCREEN=1 (the default,
 * live) turns this pass on, 0 leaves the lights as the receivers' edit alone
 * had them.
 *
 * Why. The game lights most surfaces near a torch or a brazier with baked
 * light; the light's own dynamic term reaches only a few draws, so the shadow
 * the receivers' edit (rsxc_plcube.inc) takes from that term alone is faint
 * and patchy. This pass darkens the whole scene colour, the baked light
 * included, where a character blocks the light. The lights it takes are the
 * cube lights nobody carries (s_plc_carried: a torch, a brazier); the
 * player's own glow keeps the receivers' edit, which finds no cube for the
 * lights this pass has (pl_cube_bind_lit leaves their constants zero).
 *
 * Where: RSX_AO's point (ao_point: on T after the opaque scene, before the
 * first later draw that samples T), after AO's and CS's passes. It runs only
 * in a batch whose cubes were drawn (pl_cube_pass) and not in a threaded
 * replay, which has none.
 *
 * The pass (one pixel shader, a full-screen triangle, at T's size, RGB only,
 * from a copy of T as RSX_CS's apply): a pixel's place comes from T's depth
 * through the scene camera's inverse (SceneCam mi, the batch's jitter taken
 * out), in the space the lights are in; its normal from depth, as AO's and
 * CS's. For each of those lights the pixel is within the end of: the cube
 * lookup of the receivers' edit (the face of the major axis, the same tent
 * filter of RSX_LIGHT_SHADOWS_SOFT, the same depth compare and bias), so the
 * share of the light a character blocks; times how much the surface faces
 * the light (a surface turned away has none), times a falloff from 0.3 of
 * the end to the end. The strongest light darkens T by
 * RSX_LIGHT_SHADOWS_SCREEN_STRENGTH percent (live, 50) of that. T's white
 * is 0.5 and the game's later passes clip above it, so a bright stone above
 * white hardly darkened and showed as a hole in the shadow: within the
 * shadow T is first brought down to white (fully where the shadow is full),
 * then darkened, the same share for dim and bright pixels. The light's
 * place is its cube's (s_plc_org): RSX_LIGHT_SHADOWS_SCREEN_LIFT cm above
 * the game's, which sits at the foot of the fire, below the floor's level.
 * RSX_LIGHT_SHADOWS_SCREEN_VIEW=1 (live) shows the darkening alone, in grey
 * (white: none, written as T's white, 0.5), where the pass reaches.
 *
 * The cubes' atlas is read at the table's t1, the scene's depth at t0, T's
 * copy at t2. The table is the pass's own (POST_SRV_PLS, one 4-wide table a
 * half), so it shares no slot with AO's or CS's. The soft edge and the
 * strength and the view are in the shader's text (the constants are full:
 * the inverse and four lights), so a change of any makes its pipelines again.
 *
 * A stderr line "[LIGHTSHADOWS] screen pass: on, N torch light(s)" or "off,
 * <why>" when that changes in a scene batch (up to PLS_LOG_MAX); the
 * periodic line (RSX_LIGHT_SHADOWS_LOG) counts the batches it ran in.
 *
 * The replay's (rf_vp_pass's thread), as ao_run and cs_run.
 */

#define PLS_LOG_MAX 40

static struct {
    gpu_layout   lay;
    gpu_pipeline ps[2];       /* into RGBA8, FP16 */
    int          key, failed; /* the soft edge and strength the pipelines are for */
    int          go;          /* pls_run runs this batch */
    const char*  log_no;
    int          log_n, log_valid, log_said;
} s_pls;

static int pls_envi(const char* name, int def, int lo, int hi)
{
    const int v = ps3_env_int(name, def);
    return v < lo ? lo : v > hi ? hi : v;
}

/* Whether draws note their cameras for this pass (sc_on), at record time:
 * the mode and the knob, the batch's cubes not yet known. */
static int pls_on(void) { return s_pl_m && knob_pls(); }

/* The soft edge's radius, as the receivers' edit has it. */
static int pls_soft(void)
{
    static int soft = -1;
    PS3_KNOB(soft, ps3_env_int("RSX_LIGHT_SHADOWS_SOFT", 3));
    return soft < 1 ? 1 : soft > 4 ? 4 : (rsxc_pl_spread == 4 && soft > 2) ? 2 : soft;
}

/* ---- the shader ----
 * a0-a3: the scene's inverse ((NDC x, NDC y, stored depth, 1) to a place,
 * homogeneous), a4-a7: light l's place and end (end 0: not this pass's).
 * t0 the scene's depth, t1 the cubes' atlas, t2 T's copy. PR (the tent's
 * radius, as a float and an int) and STRN (the strength, percent) come first,
 * from pls_ready. */
static const char rsx_pls_src[] =
    "cbuffer K : register(b0) { float4 a0, a1, a2, a3, a4, a5, a6, a7; };\n"
    "Texture2D<float> dep : register(t0);\n"
    "Texture2D<float> atl : register(t1);\n"
    "Texture2D<float4> tx2 : register(t2);\n"
    "float4 vs_main(uint id : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 t = float2((id << 1) & 2, id & 2);\n"
    "    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "static const float3 pl_R[6] = { float3(0,0,-1), float3(0,0,1), float3(1,0,0), float3(1,0,0), float3(1,0,0), float3(-1,0,0) };\n"
    "static const float3 pl_U[6] = { float3(0,1,0), float3(0,1,0), float3(0,0,-1), float3(0,0,1), float3(0,1,0), float3(0,1,0) };\n"
    "float4 unproj(float2 ndc, float d) { const float4 c = float4(ndc, d, 1.0); return float4(dot(a0, c), dot(a1, c), dot(a2, c), dot(a3, c)); }\n"
    "float3 pos_at(int2 px, float2 sz)\n"
    "{\n"
    "    const float2 uv = (float2(px) + 0.5) / sz;\n"
    "    const float4 p = unproj(float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0), dep.Load(int3(px, 0)));\n"
    "    return p.xyz / p.w;\n"
    "}\n"
    "float4 light_at(int l) { return l == 0 ? a4 : l == 1 ? a5 : l == 2 ? a6 : a7; }\n"
    "// The share of light li (its place and end given) that its cube says is blocked at v from it.\n"
    "float blocked(float3 v, float end, int li)\n"
    "{\n"
    "    const float3 a = abs(v);\n"
    "    int f; float vz;\n"
    "    if (a.x >= a.y && a.x >= a.z) { f = v.x > 0 ? 0 : 1; vz = a.x; }\n"
    "    else if (a.y >= a.z) { f = v.y > 0 ? 2 : 3; vz = a.y; }\n"
    "    else { f = v.z > 0 ? 4 : 5; vz = a.z; }\n"
    "    if (vz < 0.3) return 0.0;\n"
    "    const float2 ndc = float2(dot(v, pl_R[f]), dot(v, pl_U[f])) / vz;\n"
    "    const float2 uv = saturate(float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5));\n"
    "    float w, h; atl.GetDimensions(w, h);\n"
    "    const float fsz = w / 3.0;\n"
    "    const float2 fs = float2(fsz, fsz);\n"
    "    const float2 c0 = float2(f % 3, li * 2 + f / 3) * fs;\n"
    "    const float2 pf0 = c0 + uv * fs - 0.5;\n"
    "    const float n = 0.3, fa = end + 1.0;\n"
    "    const float A = fa / (fa - n), B = -n * fa / (fa - n);\n"
    "    const float2 t = pf0 - floor(pf0), b = floor(pf0) - (PR - 1.0);\n"
    "    float sum = 0.0;\n"
    "    [unroll] for (int j = 0; j < 2 * PRI; j++) {\n"
    "        const float wy = PR - abs(t.y + (PR - 1.0) - j);\n"
    "        [unroll] for (int i = 0; i < 2 * PRI; i++) {\n"
    "            const float wx = PR - abs(t.x + (PR - 1.0) - i);\n"
    "            const int2 px = int2(clamp(b + float2(i, j), c0, c0 + fs - 1.0));\n"
    "            const float d = atl.Load(int3(px, 0));\n"
    "            sum += wx * wy * ((d >= 1.0 || B / (d - A) + 0.05 >= vz) ? 1.0 : 0.0);\n"
    "        }\n"
    "    }\n"
    "    return 1.0 - sum / (PR * PR * PR * PR);\n"
    "}\n"
    "float4 ps_pls(float4 fpos : SV_Position) : SV_Target\n"
    "{\n"
    "    const int2 px = int2(fpos.xy);\n"
    "    const float4 col = tx2.Load(int3(px, 0));\n"
    "    const float d0 = dep.Load(int3(px, 0));\n"
    "    if (d0 >= 1.0) return col;\n"
    "    float dw, dh; dep.GetDimensions(dw, dh);\n"
    "    const float2 sz = float2(dw, dh);\n"
    "    const float2 ndc = float2(((px.x + 0.5) / sz.x) * 2.0 - 1.0, 1.0 - ((px.y + 0.5) / sz.y) * 2.0);\n"
    "    const float4 ph = unproj(ndc, d0);\n"
    "    if (ph.w <= 1e-6) return col;\n"
    "    const float3 P = ph.xyz / ph.w;\n"
    "    bool reach = false;\n"
    "    [unroll] for (int k = 0; k < 4; k++) {\n"
    "        const float4 L = light_at(k);\n"
    "        const float3 v = P - L.xyz;\n"
    "        if (L.w > 0.0 && dot(v, v) < L.w * L.w) reach = true;\n"
    "    }\n"
    "    if (!reach) return col;\n"
    "    const int2 mx = int2(sz) - 1;\n"
    "    const float3 pl = pos_at(clamp(px + int2(-1, 0), 0, mx), sz), pr = pos_at(clamp(px + int2(1, 0), 0, mx), sz);\n"
    "    const float3 pu = pos_at(clamp(px + int2(0, -1), 0, mx), sz), pd = pos_at(clamp(px + int2(0, 1), 0, mx), sz);\n"
    "    const float3 dx = abs(length(pr - P)) < abs(length(P - pl)) ? pr - P : P - pl;\n"
    "    const float3 dy = abs(length(pd - P)) < abs(length(P - pu)) ? pd - P : P - pu;\n"
    "    float3 N = normalize(cross(dx, dy));\n"
    "    const float4 pe = unproj(ndc, 0.0);\n"
    "    const float3 V = normalize(pe.xyz / pe.w - P);\n"
    "    if (dot(N, V) < 0.0) N = -N;\n"
    "    float dark = 0.0;\n"
    "    [loop] for (int l = 0; l < 4; l++) {\n"
    "        const float4 L = light_at(l);\n"
    "        if (L.w <= 0.0) continue;\n"
    "        const float3 v = P - L.xyz;\n"
    "        const float d = length(v);\n"
    "        if (d >= L.w || d < 1e-3) continue;\n"
    "        const float facing = saturate(dot(N, -v / d) * 4.0);\n"
    "        const float fall = 1.0 - smoothstep(0.3 * L.w, L.w, d);\n"
    "        if (facing * fall <= 0.0) continue;\n"
    "        dark = max(dark, STRN / 100.0 * blocked(v, L.w, l) * facing * fall);\n"
    "    }\n"
    "    if (PVIEW == 1) return float4((0.5 - 0.5 * dark).xxx, col.a);   // (white is 0.5)\n"
    "    // T's white is 0.5 and the game's later passes clip above it: a lit stone at 0.8 shows white,\n"
    "    // and at half of that still near white. So in the shadow T comes down to white first, as far\n"
    "    // as the shadow is full, then darkens: what shows darkens by the same share everywhere.\n"
    "    const float full = saturate(dark * 100.0 / max(STRN, 1.0));\n"
    "    return float4(lerp(col.rgb, min(col.rgb, 0.5), full) * (1.0 - dark), col.a);\n"
    "}\n";

/* The pipelines for soft radius r, strength st (percent) and view; made again when
 * either changes (the old ones stay: the open list may still use them). */
static int pls_ready(int r, int st, int view)
{
    const int key = view * 100000 + r * 1000 + st;
    if (s_pls.key == key && (s_pls.failed || (s_pls.ps[0].v && s_pls.ps[1].v))) return !s_pls.failed;
    if (!s_rc_dev || !GPU_VALID(s_rc_srv_pool)) return 0;
    s_pls.key = key;
    s_pls.failed = 1;   /* until it is made */
    memset(s_pls.ps, 0, sizeof s_pls.ps);
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 2;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 4, GPU_VIS_PIXEL);
    ld.slot[1] = lay_slot(GPU_SLOT_CONST32, 0, 32, GPU_VIS_PIXEL);
    char src[sizeof rsx_pls_src + 128];
    const int hl = snprintf(src, 128, "#define PR %d.0\n#define PRI %d\n#define STRN %d.0\n#define PVIEW %d\n", r, r, st, view);
    memcpy(src + hl, rsx_pls_src, sizeof rsx_pls_src);
    const size_t n = (size_t)hl + sizeof rsx_pls_src - 1;
    gpu_shader vs = sc_shader_for(&ld, GPU_SC_VS, src, n, "rsx_pls", "vs_main", GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE);
    gpu_shader ps = {0};
    int ok = GPU_VALID(vs);
    if (ok) { ps = sc_shader_for(&ld, GPU_SC_PS, src, n, "rsx_pls", "ps_pls", GPU_SC_NO_CACHE | GPU_SC_OPTIMIZE); ok = GPU_VALID(ps); }
    if (!ok) fprintf(stderr, "[LIGHTSHADOWS] screen pass: shader compile failed: %s\n", sc_msg("?"));
    if (ok && !GPU_VALID(s_pls.lay)) s_pls.lay = lay_make(&ld);
    if (ok && GPU_VALID(s_pls.lay)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_pls.lay, vs, ps, GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_R | GPU_WRITE_G | GPU_WRITE_B, 1);
        s_pls.ps[0] = rc_pipeline(&pd, NULL);
        pd.rt_format[0] = GPU_FORMAT_R16G16B16A16_FLOAT;
        s_pls.ps[1] = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vs);
    sc_shader_drop(&ps);
    if (!s_pls.ps[0].v || !s_pls.ps[1].v) {
        fprintf(stderr, "[LIGHTSHADOWS] screen pass: the pipelines could not be made\n");
        return 0;
    }
    s_pls.failed = 0;
    return 1;
}

/* The line when the pass's state changes: no (why it is off), or NULL and n
 * lights (on). */
static void pls_log(const char* no, int n)
{
    if (s_pls.log_valid && s_pls.log_no == no && (no || s_pls.log_n == n)) return;
    s_pls.log_valid = 1;
    s_pls.log_no = no;
    s_pls.log_n = n;
    if (s_pls.log_said >= PLS_LOG_MAX) return;
    if (++s_pls.log_said == PLS_LOG_MAX) fprintf(stderr, "[LIGHTSHADOWS] screen pass: (the last change line)\n");
    if (no) fprintf(stderr, "[LIGHTSHADOWS] screen pass: off, %s\n", no);
    else fprintf(stderr, "[LIGHTSHADOWS] screen pass: on, %d torch light(s), strength %d%%\n", n,
                 pls_envi("RSX_LIGHT_SHADOWS_SCREEN_STRENGTH", 50, 0, 100));
}

/* The cube lights this pass takes: the batch's, not carried. */
static int pls_lights(void)
{
    int n = 0;
    for (int l = 0; l < s_plc_nlights; l++) n += !s_plc_carried[l];
    return n;
}

/* Whether the batch (j) wants the pass, from its cubes alone. A scene batch
 * that does not want it logs why (up to PLS_LOG_MAX). */
static int pls_check(const RfJob* j)
{
    if (!s_pl_m) { s_pls.log_valid = 0; return 0; }
    const char* no = NULL;
    if (!knob_pls()) no = "RSX_LIGHT_SHADOWS_SCREEN is 0";
    else if (j->threaded) no = "the replay is threaded (no cubes drawn)";
    else if (!s_plc_have || s_plc_z < 0 || !GPU_VALID(s_zeta[s_plc_z].tex)) no = "no light cubes in this batch";
    else if (!pls_lights()) no = "every cube light is carried";
    if (no && j->present && j->n >= AA_MIN_SCENE) pls_log(no, 0);
    return no == NULL;
}

/* A scene batch that wants the pass (pls_check), the scene found (ok: why it
 * was not, when not) and the point (before): sets s_pls.go. */
static void pls_begin(int ok, const char* why, int before)
{
    s_pls.go = 0;
    s_pls_seen++;
    if (!ok) { pls_log(why, 0); return; }
    if (before < 0) { pls_log(k_ao_no_point, 0); return; }
    pls_log(NULL, pls_lights());
    s_pls.go = 1;
}

static void pls_draw(gpu_cmd* c, gpu_view rtv, u32 w, u32 h, gpu_pipeline p, u32 table, const float* k)
{
    const gpu_viewport vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    const gpu_rect sc = {0, 0, (int32_t)w, (int32_t)h};
    aa_target(rtv);
    gpu_cmd_set_viewport(c, &vp);
    gpu_cmd_set_scissor(c, &sc);
    gpu_cmd_set_layout(c, s_pls.lay);
    gpu_cmd_set_pipeline(c, p);
    gpu_cmd_bind_table(c, 0, gpu_table_ref(s_rc_dev, s_rc_srv_pool, table));
    gpu_cmd_push_const(c, 1, 32, k, 0);
    gpu_cmd_set_topology(c, GPU_TOPO_TRIANGLELIST);
    gpu_cmd_draw(c, 3, 1, 0, 0);
}

/* The pass on T (sc->t), after RSX_AO's and RSX_CS's. jit the batch's
 * RSX_JITTER offset, par its parity half. 1 when it ran (the caller binds the batch's state again). */
static int pls_run(const SceneCam* sc, const float* jit, u32 par)
{
    if (!s_pls.go) return 0;
    s_pls.go = 0;
    OffRT* r = &s_d3d.off_rt[sc->t];
    if (!s_plc_have || s_plc_z < 0 || !GPU_VALID(s_zeta[s_plc_z].tex) || !GPU_VALID(r->tex) || r->hw != sc->w ||
        r->hh != sc->h || sc->z < 0 || !GPU_VALID(s_zeta[sc->z].tex) || s_zeta[sc->z].hw != r->hw ||
        s_zeta[sc->z].hh != r->hh)
        return 0;
    float k[32];
    memset(k, 0, sizeof k);
    int n = 0;
    for (int l = 0; l < s_plc_nlights && l < PL_MAX_LIGHTS; l++) {
        if (s_plc_carried[l]) continue;
        memcpy(&k[16 + l * 4], s_plc_org[l], 12);   /* (the cube's place: lifted, rsxc_plcube.inc) */
        k[16 + l * 4 + 3] = s_plc_light[l][7];
        n++;
    }
    if (!n || !pls_ready(pls_soft(), pls_envi("RSX_LIGHT_SHADOWS_SCREEN_STRENGTH", 50, 0, 100), pls_envi("RSX_LIGHT_SHADOWS_SCREEN_VIEW", 0, 0, 1)) ||
        !GPU_VALID(off_rt_snapshot(sc->t)))
        return 0;
    gpu_cmd* const c = s_rc_cmd;
    const u32 at = POST_SRV_PLS + 4u * (par & 1u);
    srv_write(at + 0, s_zeta[sc->z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    srv_write(at + 1, s_zeta[s_plc_z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    srv_write(at + 2, r->snap_tex, (gpu_format)r->dxgi, GPU_SWIZZLE_IDENTITY);
    srv_write(at + 3, s_zeta[sc->z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    const gpu_state zst = s_zeta[sc->z].st, ast = s_zeta[s_plc_z].st;
    zeta_transition(sc->z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    zeta_transition(s_plc_z, GPU_STATE_PIXEL_SHADER_RESOURCE);
    /* The inverse with the batch's jitter taken out, as AO's and CS's. */
    const double jx = 2.0 * jit[0] / r->hw, jy = -2.0 * jit[1] / r->hh;
    double mi[16];
    for (int i = 0; i < 16; i++) mi[i] = sc->mi[i];
    for (int i = 0; i < 4; i++) mi[i * 4 + 3] -= mi[i * 4 + 0] * jx + mi[i * 4 + 1] * jy;
    for (int i = 0; i < 16; i++) k[i] = (float)mi[i];
    off_rt_transition(sc->t, GPU_STATE_RENDER_TARGET);
    pls_draw(c, r->rtv, r->hw, r->hh, s_pls.ps[r->dxgi == GPU_FORMAT_R16G16B16A16_FLOAT], at, k);
    zeta_transition(s_plc_z, ast);
    zeta_transition(sc->z, zst);
    s_pls_ran++;
    return 1;
}

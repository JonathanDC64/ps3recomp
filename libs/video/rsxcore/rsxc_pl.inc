/* RSX_LIGHT_SHADOWS (docs/158 8.4, a port's "Light shadows" row): characters
 * cast shadows from the point lights near the camera, which the game draws
 * unshadowed. 0 (the default, or no light table): off, one knob test per
 * draw and nothing else, so the picture is today's bit for bit. 1: the
 * player's light (the light nearest the camera that ends within 6 m).
 * 2: nearby lights, the nearest up to RSX_LIGHT_SHADOWS_MAX (4; 1 on an
 * integrated GPU) that end within 12 m and sit within 20 m of the camera.
 * Live: a change between 0 and on rebuilds the pipelines (the receivers'
 * text has the edit only when on, rsxc_shader.c).
 *
 * Lights. The host hands the core a table (rsxc_light_table_set): for each
 * fragment program with point lights, the inline constants (fp_constants[k])
 * of light n's position and falloff scale and of its colour and falloff end.
 * pl_note reads them from each lit draw's own constants, so the batch's
 * lights are known by the end of its recording.
 *
 * Casters (pl_caster). The shadow pass's draws (no colour target, a
 * 2048x2048 depth surface) of skinned meshes with the blend-weight input:
 * characters. Each mesh is kept once (the game draws a mesh once per shadow
 * cell), with its record number and a copy of its vertex constants (cached
 * memory: the bank in the upload heap is write-combined, slow to read back).
 * rsxc_plcube.inc draws them again into a cube around each light. */
#define PL_MAX_LIGHTS 4
#define PL_ID_K       124   /* fp_constants[124 + i]: the colour and end of cube i's light (rsxc_shader.c) */
typedef struct { float v[8]; u32 draws; } PlLight;   /* p.xyz, scale, c.xyz, end */
static PlLight s_pl_l[96];
static u32 s_pl_nl, s_pl_last_slot = ~0u;

#define PL_CUBE_MAX 1024
typedef struct { u32 rec; int vs; u32 nv, ni; float t[3]; float c[RSX_MAX_VERTEX_CONSTANTS * 4]; } PlCubeMesh;
static PlCubeMesh* s_plc_m;
static u32 s_plc_n, s_plc_lost;
/* This batch's point-lit draws (record numbers, program hashes):
 * rsxc_plcube.inc gives each whose text has the edit (rsxc_light_edited) the
 * atlas at unit 15 and the cubes' lights at fp_constants[124-127]. */
static u32 s_plc_lit[MAX_DRAWS], s_plc_lit_h[MAX_DRAWS], s_plc_nlit;

/* 1 on an integrated GPU (gpu_adapter_info.integrated), read once. */
static int pl_igpu(void)
{
    static int igpu = -1;
    if (igpu < 0 && s_rc_dev) {
        gpu_adapter_info ai;
        memset(&ai, 0, sizeof ai);
        gpu_adapter(s_rc_dev, &ai);
        igpu = ai.integrated ? 1 : 0;
    }
    return igpu > 0;
}

/* The mode this batch (rsxc_light_mode: the knob, 0 without a table), on
 * the FIFO thread. The receivers' text has the edit only while it is on
 * (rsxc_shader.c), so a change between off and on rebuilds the pipelines,
 * but only when a lit program was built the other way since the last
 * rebuild (rsxc_pl_built): turning it on before the first lit program is
 * built costs nothing. Likewise the soft edge's 2x2 for integrated GPUs. */
static int s_pl_m;
static int pl_mode(void)
{
    static int spread_set;
    if (!spread_set && s_rc_dev) {
        spread_set = 1;
        if (pl_igpu()) {
            rsxc_pl_spread = 4;
            if (rsxc_pl_built[1]) { rsxc_pl_built[0] = rsxc_pl_built[1] = 0; s_d3d.vp_gen++; }
        }
    }
    const int m = rsxc_light_mode();
    if (m != s_pl_m) {
        const int stale = rsxc_pl_built[m ? 0 : 1];
        if (stale) {
            rsxc_pl_built[0] = rsxc_pl_built[1] = 0;
            s_d3d.vp_gen++;
        }
        fprintf(stderr, "[LIGHTSHADOWS] %s%s\n", m ? (m == 1 ? "the player's light" : "nearby lights") : "off",
                stale ? ": rebuilding pipelines" : "");
        s_pl_m = m;
    }
    return m;
}

static void pl_cube_note(const D3D12DrawRecord* dr, const rsx_state* st, int vs, const float* t)
{
    for (u32 i = 0; i < s_plc_n; i++) {
        const PlCubeMesh* m = &s_plc_m[i];
        if (m->vs == vs && m->nv == dr->vertex_count && m->ni == dr->index_count && !memcmp(m->t, t, sizeof m->t))
            return;
    }
    if (!s_plc_m) s_plc_m = (PlCubeMesh*)calloc(PL_CUBE_MAX, sizeof(PlCubeMesh));
    if (!s_plc_m || s_plc_n == PL_CUBE_MAX) { s_plc_lost++; return; }
    PlCubeMesh* m = &s_plc_m[s_plc_n++];
    m->rec = s_pl_last_slot; m->vs = vs; m->nv = dr->vertex_count; m->ni = dr->index_count;
    memcpy(m->t, t, sizeof m->t);
    memcpy(m->c, st->vertex_constants, sizeof m->c);
}

/* Every recorded draw, first: a slot number that does not grow starts a new
 * batch. */
static void pl_begin(u32 slot)
{
    if (!pl_mode()) return;
    if (slot <= s_pl_last_slot && s_pl_last_slot != ~0u) {
        s_pl_nl = 0;
        s_plc_n = s_plc_lost = 0;
        s_plc_nlit = 0;
    }
    s_pl_last_slot = slot;
}

static void pl_caster(const D3D12DrawRecord* dr, const rsx_state* st, int vs_idx)
{
    if (!s_pl_m || !dr || dr->ctgt != 0 || !dr->zeta || dr->rt_w != 2048 || dr->rt_h != 2048) return;
    /* Characters: the blend-weight input (docs/158 8.2) */
    if (!(st->vertex_attrib_input_mask & 2u)) return;
    /* Skinned: the program reads constants by index (D3 bit 1), as the bone
     * fetch c[8 + 3 x index] does. Memoised per vertex program slot. */
    static signed char skin_of[4096];
    int skin = -1;
    if (vs_idx >= 0 && vs_idx < 4096 && skin_of[vs_idx]) skin = skin_of[vs_idx] > 0;
    if (skin < 0) {
        u32 vstart = st->transform_program_start * 16u;
        if (vstart >= st->vp_ucode_bytes) vstart = 0;
        skin = 0;
        for (u32 o = vstart; o + 16 <= st->vp_ucode_bytes; o += 16) {
            const u8* p = st->vp_ucode + o + 12;
            const u32 d3 = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
            if (d3 & 2u) { skin = 1; break; }
            if (d3 & 1u) break;
        }
        if (vs_idx >= 0 && vs_idx < 4096) skin_of[vs_idx] = skin ? 1 : -1;
    }
    if (!skin) return;
    /* The translation of the 3x4 matrix at c8: the first bone (camera-relative) */
    const float (*c)[4] = (const float (*)[4])st->vertex_constants;
    const float t[3] = { c[8][3], c[9][3], c[10][3] };
    pl_cube_note(dr, st, vs_idx, t);
}

/* Each draw with a fragment program: its lights, from the table. A lit draw
 * is noted for the cubes' lights (written at the batch's end). */
static void pl_note(u32 foff)
{
    if (!s_pl_m) return;
    u32 usz = 0;
    u8 k4[4][4];
    const u32 h = fp_hash_at(foff, &usz);
    const int n = rsxc_light_lookup(h, k4);
    if (n <= 0) return;
    if (s_plc_nlit < MAX_DRAWS) {
        s_plc_lit[s_plc_nlit] = s_pl_last_slot;
        s_plc_lit_h[s_plc_nlit++] = h;
    }
    extern uint8_t* vm_base;
    float k[FPCB_KMAX * 4];
    const int nk = rsx_fp_extract_consts(vm_base + foff, RSX_FP_MAX_BYTES, k, FPCB_KMAX);
    for (int i = 0; i < n; i++) {
        const u8* q = k4[i];
        if (q[0] >= nk || q[3] >= nk) continue;
        /* (the two slots of an id hold the same value: q[0] and q[1], q[2] and q[3]) */
        const float v[8] = { k[q[0] * 4], k[q[0] * 4 + 1], k[q[0] * 4 + 2], k[q[0] * 4 + 3],
                             k[q[3] * 4], k[q[3] * 4 + 1], k[q[3] * 4 + 2], k[q[3] * 4 + 3] };
        if (v[4] == 0.0f && v[5] == 0.0f && v[6] == 0.0f) continue;   /* an unused slot */
        u32 j = 0;
        while (j < s_pl_nl && memcmp(s_pl_l[j].v, v, sizeof v)) j++;
        if (j == s_pl_nl) {
            if (s_pl_nl == sizeof s_pl_l / sizeof s_pl_l[0]) continue;
            memcpy(s_pl_l[j].v, v, sizeof v);
            s_pl_l[j].draws = 0;
            s_pl_nl++;
        }
        s_pl_l[j].draws++;
    }
}

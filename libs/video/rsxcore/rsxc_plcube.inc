/* RSX_LIGHT_SHADOWS (rsxc_pl.inc): the cubes of depth around the lights.
 * At the end of a batch, on the FIFO thread (pl_cube_prepare): the lights
 * (pl_lights_pick), and for each the batch's character meshes within its
 * reach, less its bearer's when someone carries it (closer than
 * RSX_LIGHT_SHADOWS_CUT cm across, 140: the player's own meshes for the
 * player's light; a torch has no bearer, so a character walking past it casts).
 * Each mesh is drawn again
 * once per cube face it can reach, with its own record's pipeline, vertices
 * and textures and a copy of its constants whose c0-c3 are the face's matrix
 * (docs/158 8.3: the game's depth programs read c0-c3 as the columns of the
 * clip transform) and whose viewport remap is identity, so the face matrix
 * writes D3D depth. The faces are an atlas 3 wide and 2 per light high, in a
 * depth surface of the game's own format, so the records' pipelines fit it.
 * The cube pass runs before the batch's draws (rf_vp_pass), so the receivers
 * read this batch's cubes. RSX_LIGHT_SHADOWS_VIEW=1 draws the atlas in the
 * frame's lower right corner (nearer is brighter). Not with RSX_RF_THREAD
 * (the lists are not in the job): there the lights are left unshadowed. */
#define PL_CUBE_OFF  0x7FF00000u   /* the atlas's zeta key: past RSX memory, never a guest offset */
#define PL_CUBE_FACE 512u
typedef struct { u32 rec; u32 bank[6]; u8 light; } PlCubeDraw;
static PlCubeDraw s_plc_d[PL_CUBE_MAX * 2];
static u32 s_plc_nd, s_plc_faces;
static int s_plc_z = -1, s_plc_have;
static float s_plc_light[PL_MAX_LIGHTS][8];
static int s_plc_nlights;
/* The last batch's cube lights, and which of them someone carried: a light
 * is the same one when its colour and end are equal and it moved less than
 * a metre (pl_prev_of). */
static float s_plc_prev[PL_MAX_LIGHTS][8];
static u8 s_plc_prev_carried[PL_MAX_LIGHTS];
static int s_plc_nprev;
/* Per cube light, this batch's and the last one's (pl_hold): how many
 * batches it has been held, and in how many the lit draws had it before. */
static u32 s_plc_age[PL_MAX_LIGHTS], s_plc_prev_age[PL_MAX_LIGHTS];
static u32 s_plc_seen[PL_MAX_LIGHTS], s_plc_prev_seen[PL_MAX_LIGHTS];
/* This batch's cube lights someone carries (the player's own glow), set
 * with the cubes; the others (torches, braziers) get the screen pass
 * (rsxc_plscreen.inc) when RSX_LIGHT_SHADOWS_SCREEN is on. s_pls_seen and
 * s_pls_ran count the scene batches checked and those it ran in. */
static u8 s_plc_carried[PL_MAX_LIGHTS];
static u32 s_pls_seen, s_pls_ran;
static int knob_pls(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_LIGHT_SHADOWS_SCREEN", 1)); return v == 1 ? 1 : 0; }
/* Where each cube is drawn from. The light's place, except a light the
 * screen pass takes: RSX_LIGHT_SHADOWS_SCREEN_LIFT cm (live, 100) above it.
 * The game puts a torch's or a brazier's point light at the foot of the fire
 * (the 1-1 torch by the first stairs: 10-15 cm below the floor around it),
 * so the floor faces away from it and no shadow from there falls on the
 * floor; from about the flame's height a character's shadow lands on the
 * ground beside it. */
static float s_plc_org[PL_MAX_LIGHTS][3];
static float pl_lift(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_LIGHT_SHADOWS_SCREEN_LIFT", 100)); return (float)(v < 0 ? 0 : v > 300 ? 300 : v) * 0.01f; }

static int pl_prev_of(const float* v)
{
    for (int i = 0; i < s_plc_nprev; i++) {
        const float* p = s_plc_prev[i];
        const float dx = v[0] - p[0], dy = v[1] - p[1], dz = v[2] - p[2];
        if (!memcmp(&v[4], &p[4], 4 * sizeof(float)) && dx * dx + dy * dy + dz * dz < 1.0f) return i;
    }
    return -1;
}

/* A torch or a brazier the last batch shadowed and this one's lit draws
 * leave out is kept: the game gives each draw a few lights, and a torch
 * 3-12 m away drops out of every draw now and then (1-70 frames on the 1-1
 * walk; at 3-8 m often more than 20), so its shadows (and an enemy's near
 * it) came and went. It is kept for as many batches as the draws had it
 * before, at least PL_HOLD and at most PL_HOLD_MAX (4 s at 60 fps). It stays
 * where it was, moved by the camera's step: the lights are camera-relative
 * and world-aligned, and a light no one carries seen in both batches moved
 * by minus that step. Without such a light (the held torch was often the
 * only one left besides the player's glow) the last step is taken again, for
 * at most PL_HOLD batches; after that nothing is held. A light is not held
 * where this batch has one within 30 cm: the same light with another colour
 * (a flash that fades), which would take a slot each frame. Before the pick
 * (pl_lights_pick). */
#define PL_HOLD     20
#define PL_HOLD_MAX 240
static float s_pl_step[3];
static int s_pl_step_age = PL_HOLD + 1;   /* batches since the step was seen */
static void pl_hold(void)
{
    float step[3] = {0, 0, 0};
    int ns = 0;
    for (u32 i = 0; i < s_pl_nl; i++) {
        const int pv = pl_prev_of(s_pl_l[i].v);
        if (pv < 0 || s_plc_prev_carried[pv]) continue;
        for (int k = 0; k < 3; k++) step[k] += s_pl_l[i].v[k] - s_plc_prev[pv][k];
        ns++;
    }
    if (ns) {
        for (int k = 0; k < 3; k++) s_pl_step[k] = step[k] / (float)ns;
        s_pl_step_age = 0;
    } else if (s_pl_step_age <= PL_HOLD) {
        s_pl_step_age++;
    }
    if (s_pl_step_age > PL_HOLD) return;
    for (int p = 0; p < s_plc_nprev; p++) {
        const u32 seen = s_plc_prev_seen[p];
        const u32 most = seen < PL_HOLD ? PL_HOLD : seen > PL_HOLD_MAX ? PL_HOLD_MAX : seen;
        if (s_plc_prev_carried[p] || s_plc_prev_age[p] >= most) continue;
        float at[3];
        for (int k = 0; k < 3; k++) at[k] = s_plc_prev[p][k] + s_pl_step[k];
        int here = 0;
        for (u32 i = 0; i < s_pl_nl && !here; i++) {
            const float* v = s_pl_l[i].v;
            const float dx = v[0] - at[0], dy = v[1] - at[1], dz = v[2] - at[2];
            here = pl_prev_of(v) == p || dx * dx + dy * dy + dz * dz < 0.09f;
        }
        if (here || s_pl_nl == sizeof s_pl_l / sizeof s_pl_l[0]) continue;
        PlLight* h = &s_pl_l[s_pl_nl++];
        memcpy(h->v, s_plc_prev[p], sizeof h->v);
        for (int k = 0; k < 3; k++) h->v[k] = at[k];
        h->draws = 0;
        h->age = s_plc_prev_age[p] + 1u;
        h->seen = seen;
    }
}

/* A bank of the batch's own numbering (vp_record_cb's rule), or ~0u. */
static u32 pl_bank_new(void)
{
    if (s_vcb_n >= MAX_DRAWS) return ~0u;
    if (!(s_vcb_n & VP_CB_CHUNK_MASK) &&
        rc_arena_fit(&s_rc_vpcb, (u64)s_vcb_n * VP_CB_STRIDE, VP_CB_STRIDE) == ~0ull)
        return ~0u;
    return s_vcb_n++;
}

/* Face f's clip transform M (clip = M * (p, 1), p camera-relative) around
 * light position L: a 90 degree perspective, near n, far fa, D3D depth. */
static const float s_plc_F[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
static const float s_plc_U[6][3] = {{0,1,0},{0,1,0},{0,0,-1},{0,0,1},{0,1,0},{0,1,0}};
static const float s_plc_R[6][3] = {{0,0,-1},{0,0,1},{1,0,0},{1,0,0},{1,0,0},{-1,0,0}};
static void pl_face_matrix(int f, const float* L, float n, float fa, float M[4][4])
{
    const float (*F)[3] = s_plc_F, (*U)[3] = s_plc_U, (*R)[3] = s_plc_R;
    const float A = fa / (fa - n), B = -n * fa / (fa - n);
    const float* rows[3] = { R[f], U[f], F[f] };
    for (int r = 0; r < 3; r++) {
        const float* a = rows[r];
        M[r][0] = a[0]; M[r][1] = a[1]; M[r][2] = a[2];
        M[r][3] = -(a[0] * L[0] + a[1] * L[1] + a[2] * L[2]);
    }
    /* row 3 = forward (w = view depth); row 2 = A * forward + B (depth) */
    for (int c = 0; c < 4; c++) M[3][c] = M[2][c];
    for (int c = 0; c < 4; c++) M[2][c] = A * M[3][c] + (c == 3 ? B : 0.0f);
}

/* How many cubes the mode draws at most: 1 for the player's light; for
 * nearby lights RSX_LIGHT_SHADOWS_MAX (1-4), 4 by default, 1 on an
 * integrated GPU. */
static int pl_lights_max(int mode)
{
    if (mode < 2) return 1;
    static int mx = -1;
    PS3_KNOB(mx, ps3_env_int("RSX_LIGHT_SHADOWS_MAX", 0));
    const int v = mx > 0 ? mx : pl_igpu() ? 1 : PL_MAX_LIGHTS;
    return v > PL_MAX_LIGHTS ? PL_MAX_LIGHTS : v;
}

/* The batch's lights to shadow, nearest the camera first, into s_plc_light.
 * A light the last batch shadowed counts as 20% nearer for the choice, so two
 * lights at about the same distance do not take turns (a shadow that comes
 * and goes); the reach tests use the true distance. */
static int pl_lights_pick(int mode)
{
    const int want = pl_lights_max(mode);
    const float max_end = mode < 2 ? 6.0f : 12.0f, max_d = mode < 2 ? 8.0f : 20.0f;
    int n = 0;
    float dist[PL_MAX_LIGHTS];
    pl_hold();
    for (u32 i = 0; i < s_pl_nl; i++) {
        const float* v = s_pl_l[i].v;
        const float dt = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (!(v[7] > 0.0f && v[7] <= max_end && dt < max_d)) continue;
        const int pv = pl_prev_of(v);
        const float d = pv >= 0 ? dt * 0.8f : dt;
        int at = n;
        while (at > 0 && dist[at - 1] > d) at--;
        if (at >= want) continue;
        for (int j = (n < want ? n : want - 1); j > at; j--) {
            dist[j] = dist[j - 1];
            memcpy(s_plc_light[j], s_plc_light[j - 1], sizeof s_plc_light[j]);
            s_plc_age[j] = s_plc_age[j - 1];
            s_plc_seen[j] = s_plc_seen[j - 1];
        }
        dist[at] = d;
        memcpy(s_plc_light[at], v, sizeof s_plc_light[at]);
        s_plc_age[at] = s_pl_l[i].age;
        /* (seen goes on counting when a light comes back, as long as it is the same one) */
        s_plc_seen[at] = s_pl_l[i].age ? s_pl_l[i].seen : pv >= 0 ? (s_plc_prev_seen[pv] < 100000u ? s_plc_prev_seen[pv] + 1u : s_plc_prev_seen[pv]) : 1u;
        if (n < want) n++;
    }
    return n;
}

/* The lit draws whose text has the edit: the atlas at unit 15 and the cubes'
 * lights at fp_constants[124 + i], each its position and falloff end (the
 * receiver finds its light's cube by them; zero for none: the light is left
 * unshadowed). */
static void pl_cube_bind_lit(u32 n)
{
    const int ok = s_plc_have && s_plc_z >= 0 && GPU_VALID(s_zeta[s_plc_z].tex);
    const u32 par = (u32)s_d3d.vp_parity;
    float tmp[PL_MAX_LIGHTS * 4];
    memset(tmp, 0, sizeof tmp);
    /* A light the screen pass takes (not carried) is left out here: no cube
     * for the receiver to find, its term unshadowed. */
    const int scr = knob_pls();
    for (int l = 0; ok && l < s_plc_nlights; l++) {
        if (scr && !s_plc_carried[l]) continue;
        memcpy(&tmp[l * 4], &s_plc_light[l][0], 12);
        tmp[l * 4 + 3] = s_plc_light[l][7];
    }
    for (u32 i = 0; i < s_plc_nlit; i++) {
        const u32 slot = s_plc_lit[i];
        if (slot >= n || (slot >> VP_FPCB_CHUNK_SHIFT) >= s_fpcb_hi || !rsxc_light_edited(s_plc_lit_h[i])) continue;
        float* ids = (float*)fpcb_ptr(slot, par) + (FPCB_K + PL_ID_K) * 4;
        memcpy(ids, tmp, sizeof tmp);
        if (ok)
            srv_write(draw_srv(slot) + 15u, s_zeta[s_plc_z].tex, rc_ds_depth_srv(), GPU_SWIZZLE_IDENTITY);
    }
}

static int s_rf_thread_on(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_RF_THREAD", 0));
    return on > 0;
}
static void pl_cube_build(const D3D12DrawRecord* draws, u32 n, int mode);
static void pl_report(int nl);
/* At the end of the batch, on the FIFO thread, after the pre-pass (the
 * records' pipelines are set) and before the replay. */
static void pl_cube_prepare(const D3D12DrawRecord* draws, u32 n)
{
    s_plc_nd = s_plc_faces = 0;
    s_plc_have = 0;
    s_plc_nlights = 0;
    memset(s_plc_carried, 0, sizeof s_plc_carried);
    const int mode = s_pl_m;
    if (mode) {
        if (!s_rf_thread_on()) pl_cube_build(draws, n, mode);
        pl_cube_bind_lit(n);
        pl_report(s_plc_nlights);
    }
    s_pl_v_ready = s_pl_v_wait = 0;
    /* The batch's lists end here (pl_begin's slot test alone would miss a
     * batch whose first draw's slot is past the last one's). */
    s_pl_nl = 0;
    s_plc_n = s_plc_lost = 0;
    s_plc_nlit = 0;
    s_pl_last_slot = ~0u;
}

static void pl_cube_build(const D3D12DrawRecord* draws, u32 n, int mode)
{
    if (!s_plc_m || !s_plc_n) return;
    const int nl = pl_lights_pick(mode);
    if (!nl) return;
    static int face = -1;   /* RSX_LIGHT_SHADOWS_FACE=<texels> (live; 512): the faces' size */
    PS3_KNOB(face, ps3_env_int("RSX_LIGHT_SHADOWS_FACE", (int)PL_CUBE_FACE));
    const u32 fz = (u32)(face < 64 ? 64 : face > 2048 ? 2048 : face);
    const int rows = pl_lights_max(mode);   /* (the atlas keeps its size while the mode does) */
    s_plc_z = zeta_get(PL_CUBE_OFF, fz * 3u, fz * 2u * (u32)rows, 1);
    if (s_plc_z < 0) return;
    static int cut_cm = -1;   /* RSX_LIGHT_SHADOWS_CUT=<cm> (live, 140): the bearer cut of a carried light, across; 0 keeps the bearer */
    PS3_KNOB(cut_cm, ps3_env_int("RSX_LIGHT_SHADOWS_CUT", 140));
    const float cut = (float)cut_cm * 0.01f;
    /* A caster draws only into the faces a 2 m sphere around its first bone
     * reaches (outside one of a face's four side planes, or behind the light:
     * skipped). */
    const float cr = 2.0f, cr2 = cr * 1.41421356f;
    const u32 par = (u32)s_d3d.vp_parity;
    static float buf[RSX_MAX_VERTEX_CONSTANTS * 4 + 8];
    u8 carried[PL_MAX_LIGHTS] = {0};
    for (int l = 0; l < nl; l++) {
        const float* const Lt = s_plc_light[l];
        /* Someone carries the light when a character's first bone is within
         * 40 cm of it across and 2 m up or down (the player's light: 9-12 cm
         * across, about 1 m above it, in the Palace and the torch captures),
         * and keeps carrying it while within 60 cm: walking, the player's
         * light swings to 31 cm, and a frame that lost the bearer cut drew
         * the player's own shadow from it. Only then are the meshes within
         * the cut left out, its bearer's; a torch or a brazier keeps
         * everyone, so the player casts from it. */
        const int pv = pl_prev_of(Lt);
        const float keep = pv >= 0 && s_plc_prev_carried[pv] ? 0.36f : 0.16f;
        float lcut = 0.0f;
        for (u32 i = 0; i < s_plc_n; i++) {
            const float* t = s_plc_m[i].t;
            const float ax = t[0] - Lt[0], ay = t[1] - Lt[1], az = t[2] - Lt[2];
            if (ax * ax + az * az < keep && ay * ay < 4.0f) { lcut = cut; carried[l] = 1; break; }
        }
        /* The cube's place (s_plc_org): lifted for a light the screen pass takes */
        float L[8];
        memcpy(L, Lt, sizeof L);
        if (!carried[l] && knob_pls()) L[1] += pl_lift();
        memcpy(s_plc_org[l], L, sizeof s_plc_org[l]);
        float M[6][4][4];
        const float fa = L[7] + 1.0f;
        for (int f = 0; f < 6; f++) pl_face_matrix(f, L, 0.3f, fa, M[f]);
        for (u32 i = 0; i < s_plc_n && s_plc_nd < sizeof s_plc_d / sizeof s_plc_d[0]; i++) {
            const PlCubeMesh* m = &s_plc_m[i];
            const D3D12DrawRecord* dr = m->rec < n ? &draws[m->rec] : NULL;
            if (!dr || !dr->is_vp || dr->is_clear || dr->uvc || !dr->pso.v || dr->pso_serial != s_rf_serial) continue;
            if (dr->ctgt != 0 || !dr->zeta || dr->rt_w != 2048 || dr->rt_h != 2048) continue;   /* (still the shadow pass's) */
            const float dx = m->t[0] - L[0], dy = m->t[1] - L[1], dz = m->t[2] - L[2];
            if (dx * dx + dy * dy + dz * dz > (L[7] + 2.0f) * (L[7] + 2.0f)) continue;
            if (dx * dx + dz * dz < lcut * lcut) continue;
            PlCubeDraw* cd = &s_plc_d[s_plc_nd];
            cd->rec = m->rec;
            cd->light = (u8)l;
            int ok = 1, any = 0;
            for (int f = 0; f < 6 && ok; f++) {
                const float* F = s_plc_F[f]; const float* R = s_plc_R[f]; const float* U = s_plc_U[f];
                const float a = dx * F[0] + dy * F[1] + dz * F[2];
                const float b = dx * R[0] + dy * R[1] + dz * R[2];
                const float c = dx * U[0] + dy * U[1] + dz * U[2];
                if (a < -cr || a - b < -cr2 || a + b < -cr2 || a - c < -cr2 || a + c < -cr2) {
                    cd->bank[f] = ~0u;
                    continue;
                }
                const u32 bank = pl_bank_new();
                if (bank == ~0u) { ok = 0; break; }
                memcpy(buf, m->c, sizeof m->c);
                for (int j = 0; j < 4; j++)          /* c_j = column j of M */
                    for (int r = 0; r < 4; r++) buf[j * 4 + r] = M[f][r][j];
                float* vpx = &buf[RSX_MAX_VERTEX_CONSTANTS * 4];
                vpx[0] = vpx[1] = vpx[2] = vpx[3] = 1.0f;   /* posscale: identity */
                vpx[4] = vpx[5] = vpx[6] = vpx[7] = 0.0f;   /* posoffset: none */
                memcpy(vpcb_ptr(bank, par), buf, sizeof buf);
                cd->bank[f] = bank;
                s_plc_faces++;
                any = 1;
            }
            if (ok && any) s_plc_nd++;
            if (!ok) break;
        }
    }
    s_plc_nlights = nl;
    s_plc_have = 1;
    memcpy(s_plc_prev, s_plc_light, sizeof s_plc_prev);
    memcpy(s_plc_prev_carried, carried, sizeof carried);
    memcpy(s_plc_prev_age, s_plc_age, sizeof s_plc_age);
    memcpy(s_plc_prev_seen, s_plc_seen, sizeof s_plc_seen);
    memcpy(s_plc_carried, carried, sizeof carried);
    s_plc_nprev = nl;
}

/* The periodic line (every 1800 frames while the mode is on), from
 * pl_cube_prepare: the batch's lights, casters and faces, how many of the
 * table's lit programs have the receiver edit (made / skipped or failed / not
 * tried yet), and this batch's lit draws: on the edited pipeline, or on the
 * plain one while it builds in the background (variants queued and built so
 * far). */
static void pl_report(int nl)
{
    static u64 said;
    static int per = 1800;   /* RSX_LIGHT_SHADOWS_LOG=<frames> (live, 1800): the line's period */
    PS3_KNOB(per, ps3_env_int("RSX_LIGHT_SHADOWS_LOG", 1800));
    const u64 gap = per < 1 ? 1800u : (u64)per;
    if (said > s_d3d.frame_count + gap) said = s_d3d.frame_count;
    if (s_d3d.frame_count < said) return;
    said = s_d3d.frame_count + gap;
    int ed, sk, un;
    rsxc_light_stats(&ed, &sk, &un);
    char lt[112];
    if (nl > 0) snprintf(lt, sizeof lt, "%d light(s), nearest ends at %.2f m", nl, s_plc_light[0][7]);
    else if (s_pl_nl) {   /* lit draws with lights, none the mode takes: the nearest, by its distance and end */
        u32 at = 0;
        float dn = 1e30f;
        for (u32 i = 0; i < s_pl_nl; i++) {
            const float* v = s_pl_l[i].v;
            const float d = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (d < dn) { dn = d; at = i; }
        }
        snprintf(lt, sizeof lt, "no light within reach (%u in view, nearest %.1f m away, ends at %.1f m)", s_pl_nl, dn,
                 s_pl_l[at].v[7]);
    } else snprintf(lt, sizeof lt, "no light within reach (none in view)");
    fprintf(stderr, "[LIGHTSHADOWS] frame %llu: %s; %u caster meshes, %u face draws%s; atlas %ux%u; "
            "lit programs: %d edited, %d skipped, %d not tried; lit draws: %u edited, %u plain meanwhile "
            "(%u variants queued, %u built); screen pass ran in %u of %u scene batches that wanted it\n", (unsigned long long)s_d3d.frame_count, lt, s_plc_n, s_plc_faces,
            s_plc_lost ? " (more not kept)" : "", s_plc_z >= 0 && s_plc_have ? s_zeta[s_plc_z].hw : 0,
            s_plc_z >= 0 && s_plc_have ? s_zeta[s_plc_z].hh : 0, ed, sk, un, s_pl_v_ready, s_pl_v_wait,
            s_pl_v_queued, s_pl_v_done, s_pls_ran, s_pls_seen);
}

/* The debug view's pipeline (RSX_LIGHT_SHADOWS_VIEW=1): the atlas sampled as depth, one
 * table of one view, into the frame's colour target. */
static struct { gpu_layout layout; gpu_pipeline pso; gpu_table_pool pool; gpu_texture tex; int failed; } s_plv;

static int pl_view_ready(void)
{
    if (s_plv.pso.v) return 1;
    if (s_plv.failed || !s_rc_dev) return 0;
    s_plv.failed = 1;
    static const char vs[] =
        "struct O { float4 p : SV_POSITION; float2 uv : TEXCOORD; };\n"
        "O main(uint id : SV_VertexID) { O o; float2 t = float2((id << 1) & 2, id & 2);\n"
        "  o.uv = t; o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n";
    static const char ps[] =
        "Texture2D<float> t : register(t0); SamplerState s : register(s0);\n"
        "float4 main(float4 p : SV_POSITION, float2 uv : TEXCOORD) : SV_TARGET {\n"
        "  float d = t.SampleLevel(s, uv, 0);\n"
        "  float v = d >= 1.0 ? 0.0 : saturate(1.05 - 0.1 / max(1.0 - d / 1.1, 0.01));\n"
        "  float2 g = frac(uv * float2(3, 8));\n"
        "  float edge = (g.x < 0.004 || g.y < 0.006) ? 1.0 : 0.0;\n"
        "  return float4(lerp(float3(v, v, v), float3(1, 0, 0), edge), 1); }\n";
    gpu_layout_desc ld;
    memset(&ld, 0, sizeof ld);
    ld.nslots = 1;
    ld.slot[0] = lay_slot(GPU_SLOT_TABLE_TEX, 0, 1, GPU_VIS_PIXEL);
    ld.nstatic = 1;
    ld.statics[0] = pass_sampler(GPU_FILTER(0, 0, 0, 0), 0);
    gpu_shader vb = sc_shader_for(&ld, GPU_SC_VS, vs, sizeof vs - 1, "plcube_vs", NULL, GPU_SC_NO_CACHE);
    gpu_shader pb = {0};
    if (GPU_VALID(vb)) pb = sc_shader_for(&ld, GPU_SC_PS, ps, sizeof ps - 1, "plcube_ps", NULL, GPU_SC_NO_CACHE);
    if (GPU_VALID(pb)) s_plv.layout = lay_make(&ld);
    if (GPU_VALID(s_plv.layout)) {
        gpu_pipeline_desc pd;
        pass_desc(&pd, s_plv.layout, vb, pb, GPU_FORMAT_R8G8B8A8_UNORM, GPU_WRITE_ALL, 1);
        s_plv.pso = rc_pipeline(&pd, NULL);
    }
    sc_shader_drop(&vb);
    sc_shader_drop(&pb);
    if (s_plv.pso.v) {
        gpu_table_pool_desc tpd;
        memset(&tpd, 0, sizeof tpd);
        tpd.kind = GPU_TABLE_TEX;
        tpd.count = 1;
        tpd.nregions = 1;
        tpd.region[0].first = 0; tpd.region[0].tables = 1; tpd.region[0].size = 1;
        s_plv.pool = gpu_table_pool_create(s_rc_dev, &tpd);
    }
    if (!s_plv.pso.v || !GPU_VALID(s_plv.pool)) {
        fprintf(stderr, "[LIGHTSHADOWS] the debug view could not be made: %s\n", sc_msg("?"));
        return 0;
    }
    s_plv.failed = 0;
    return 1;
}

/* In the VP pass, before the batch's first draw (rf_vp_pass). */
static void pl_cube_pass(const RfJob* j, gpu_cmd* rc)
{
    if (!s_plc_have || s_plc_z < 0 || j->threaded) return;
    ZetaRT* z = &s_zeta[s_plc_z];
    if (!GPU_VALID(z->tex)) return;
    zeta_transition(s_plc_z, GPU_STATE_DEPTH_WRITE);
    gpu_pass tp;
    memset(&tp, 0, sizeof tp);
    tp.ds = zeta_dsv(s_plc_z);
    gpu_cmd_pass_begin(rc, &tp);
    gpu_cmd_clear_depth(rc, tp.ds, GPU_CLEAR_DEPTH | GPU_CLEAR_STENCIL, 1.0f, 0, NULL);
    gpu_cmd_set_layout(rc, s_d3d.vp_layout);
    gpu_cmd_set_table_pools(rc, s_rc_srv_pool, s_rc_samp_pool);
    if (s_vf_cap) gpu_cmd_bind_raw(rc, 4, rc_arena_base_par(&s_vf, 0, j->par));
    gpu_cmd_push_const1(rc, 5, 0, 0);
    s_vp_topo_strip = 0;   /* (a new command list: set it, the last batch's value means nothing here) */
    gpu_cmd_set_topology(rc, GPU_TOPO_TRIANGLELIST);
    if (GPU_VALID(j->ib))
        gpu_cmd_set_ib(rc, gpu_buffer_addr(s_rc_dev, j->ib) + (u64)j->par * j->icap * 4, j->icap * 4,
                       GPU_FORMAT_R32_UINT);
    const float sx = (float)z->hw / (float)z->w, fs = (float)(z->w / 3u) * sx;
    const u64 cb_par = (u64)j->par * s_rc_vpcb.half, fpcb_par = (u64)j->par * s_rc_fpcb.half;
    for (int l = 0; l < s_plc_nlights; l++)
    for (int f = 0; f < 6; f++) {
        const gpu_viewport vp = {(float)(f % 3) * fs, (float)(l * 2 + f / 3) * fs, fs, fs, 0.0f, 1.0f};
        const gpu_rect sc = {(int32_t)vp.x, (int32_t)vp.y, (int32_t)(vp.x + fs), (int32_t)(vp.y + fs)};
        gpu_cmd_set_viewport(rc, &vp);
        gpu_cmd_set_scissor(rc, &sc);
        for (u32 i = 0; i < s_plc_nd; i++) {
            const PlCubeDraw* cd = &s_plc_d[i];
            if (cd->light != l) continue;
            const D3D12DrawRecord* dr = &j->draws[cd->rec];
            const u32 bank = cd->bank[f];
            if (bank == ~0u) continue;   /* (culled: the caster can't reach this face) */
            gpu_cmd_set_pipeline(rc, dr->pso);
            gpu_cmd_bind_table(rc, 1, gpu_fast_table_ref(s_rc_dev, s_rc_srv_pool, draw_srv(cd->rec)));
            vp_bind_sampler_table(dr);
            gpu_cmd_bind_cb(rc, 0, s_rc_vpcb.va[bank >> VP_CB_CHUNK_SHIFT] + cb_par
                + (u64)(bank & VP_CB_CHUNK_MASK) * VP_CB_STRIDE);
            if ((dr->cb_slot >> VP_FPCB_CHUNK_SHIFT) < s_rc_fpcb.n)
                gpu_cmd_bind_cb(rc, 2, s_rc_fpcb.va[dr->cb_slot >> VP_FPCB_CHUNK_SHIFT] + fpcb_par
                    + (u64)(dr->cb_slot & VP_FPCB_CHUNK_MASK) * VP_FPCB_STRIDE);
            if ((dr->fetch == 2) != s_vp_topo_strip) {
                s_vp_topo_strip = dr->fetch == 2;
                gpu_cmd_set_topology(rc, s_vp_topo_strip ? GPU_TOPO_TRIANGLESTRIP : GPU_TOPO_TRIANGLELIST);
            }
            u32 first = 0;
            if (dr->fetch) {
                const u32 lo = dr->fdesc >> s_vf_shift << s_vf_shift;
                gpu_cmd_bind_raw(rc, 4, rc_arena_base_par(&s_vf, dr->fdesc >> s_vf_shift, j->par));
                gpu_cmd_push_const1(rc, 5, dr->fdesc - lo, 0);
            } else {
                const u32 ch = rc_arena_chunk(&s_vb, dr->vb_byte_offset);
                const u64 lo = ch >= RC_ARENA_MAX ? s_vb_big : (u64)ch * s_vb.half;
                gpu_cmd_set_vb(rc, 0, rc_arena_base_par(&s_vb, ch, j->par), (u32)rc_arena_size(&s_vb, ch), 256);
                first = (u32)((dr->vb_byte_offset - lo) / 256);
            }
            if (dr->index_count)
                gpu_cmd_draw_indexed(rc, dr->index_count, 1, dr->ib_first, (int32_t)first, 0);
            else
                gpu_cmd_draw(rc, dr->vertex_count, 1, first, 0);
        }
    }
    /* Readable from here on: the receivers and the debug view. */
    zeta_transition(s_plc_z, GPU_STATE_PIXEL_SHADER_RESOURCE);
}

/* After the frame's draws: the debug view (RSX_LIGHT_SHADOWS_VIEW=1). */
static void pl_cube_view(const RfJob* j, gpu_cmd* rc)
{
    if (!s_plc_have || s_plc_z < 0 || j->threaded) return;
    ZetaRT* z = &s_zeta[s_plc_z];
    if (!GPU_VALID(z->tex)) return;
    static int view = -1;
    PS3_KNOB(view, ps3_env_int("RSX_LIGHT_SHADOWS_VIEW", 0));
    if (view <= 0 || !pl_view_ready()) return;
    /* The debug view: the atlas in the frame's lower right corner. */
    if (s_plv.tex.id != z->tex.id) {   /* (written again only when the atlas is made again) */
        gpu_view_desc v;
        memset(&v, 0, sizeof v);
        v.kind = GPU_VIEW_SRV;
        v.dim = GPU_DIM_2D;
        v.mips = 1;
        v.texture = z->tex;
        v.format = rc_ds_depth_srv();
        gpu_table_write_tex(s_rc_dev, s_plv.pool, 0, &v);
        s_plv.tex = z->tex;
    }
    gpu_pass op;
    memset(&op, 0, sizeof op);
    op.nrt = 1;
    op.rt[0] = s_rc_rt_rtv[j->fi];
    gpu_cmd_pass_begin(rc, &op);
    gpu_cmd_set_layout(rc, s_plv.layout);
    gpu_cmd_set_pipeline(rc, s_plv.pso);
    const gpu_table_pool no_pool = {0};
    gpu_cmd_set_table_pools(rc, s_plv.pool, no_pool);
    gpu_cmd_bind_table(rc, 0, gpu_table_ref(s_rc_dev, s_plv.pool, 0));
    const float h = (float)s_d3d.host_h * 0.6f, w = h * (float)z->hw / (float)(z->hh ? z->hh : 1);
    const gpu_viewport vp = {(float)s_d3d.host_w - w - 8.0f, (float)s_d3d.host_h - h - 8.0f, w, h, 0.0f, 1.0f};
    const gpu_rect sc = {(int32_t)vp.x, (int32_t)vp.y, (int32_t)(vp.x + w), (int32_t)(vp.y + h)};
    gpu_cmd_set_viewport(rc, &vp);
    gpu_cmd_set_scissor(rc, &sc);
    gpu_cmd_set_topology(rc, GPU_TOPO_TRIANGLELIST);
    s_vp_topo_strip = 0;
    gpu_cmd_draw(rc, 3, 1, 0, 0);
}

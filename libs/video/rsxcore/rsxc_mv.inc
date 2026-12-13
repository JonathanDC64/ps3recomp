/* Motion vectors, part 1 (RSX_MV, off by default): which draw of the last
 * scene each draw of this one is, and that draw's vertex constants.
 *
 * A draw is the same object as one in the last scene when it draws the same
 * mesh: the same vertex program, fragment program, textures 0 and 1, vertex
 * arrays (offset, stride, format), index array and targets. Not its first and
 * count: a game can split one mesh's index list into draws differently from
 * frame to frame. Of the last scene's draws of that mesh, the match is the one
 * whose range [first, the next one's first) holds this draw's first; when
 * several start there (copies of one mesh placed apart), the one placed
 * nearest where this one stood then (c8-c10's w, moved by the camera's step).
 * In Demon's Souls that matches 98.6% of a fight's scene draws and all of a
 * cutscene's. A match too far off, or one a nearer draw took, is none
 * (RSX_MV_GUARD).
 *
 * The constants are kept on the CPU, from rsx_state, as the bank is written
 * (the banks are write-combined upload memory, slow to read back). A matched
 * draw's bank takes two numbers: its own constants, then its match's kept
 * ones. The draw's vertex-program twin reads both through b0, so the root
 * layout, and with it every pipeline's name, stays as it is.
 *
 * The last scene is the last batch with MV_SCENE_MIN or more candidate draws
 * (depth-tested, unblended, writing colour). A batch that only copies the
 * image to the screen keeps it. */

#define MV_SCENE_MIN  16
#define MV_NONE       0xFFFFFFFFu
#define MV_SELF       0xFFFFFFFEu   /* no match: the next number holds the bank's own constants */
#define MV_KEEP_F4    (RSX_MAX_VERTEX_CONSTANTS + 2)   /* constants, posscale, posoffset */
#define MV_KEEP_BYTES (MV_KEEP_F4 * 16u)
#define MV_KEEP_MAX   4096u                            /* banks kept a scene (34 MB at most) */
#define MV_JUMP       RSXC_MV_JUMP   /* a match further (m) than this from where the draw stood then is another object
                                      * (5 m, at 60 fps; RSX_MV_REACH, on, scales it by the time between scenes: mv_reach) */

typedef struct { u32 key, first, kept, shape; float t[3]; } MvDraw;
typedef struct {
    MvDraw* d; u32 n, cap;   /* the candidate draws, sorted by (key, first) once it is the last scene */
    u32* s; u32 sn, scap;    /* ... and their indices by shape then (mv_find_shape), sn of them */
    u32 nq;                  /* of them the unblended ones (a scene needs MV_SCENE_MIN of those) */
    float* k; u32 kn, kcap;  /* their banks' constants, MV_KEEP_F4 float4s each */
} MvTable;
static MvTable s_mv_tab[2];
static u32 s_mv_cur;         /* the table being built; the other is the last scene's */
static int s_mv_have;        /* the other table is a scene */
static u32 s_vcb_kept = MV_NONE;    /* the kept copy of bank s_vcb_last's constants, this batch */
static u32 s_vcb_mvprev = MV_NONE;  /* the last scene's kept bank in s_vcb_last + 1, or none */
static struct { u64 cand, hit, tie, twin, kept, jump, lost; double t; u32 scenes;
                u64 res[2][6];
                u64 beyond[2][3], thru; } s_mv_st;   /* res: RSX_MV_LOG's matches by how far off the step, single / copies;
                                                    * beyond: matches 5 m or more off, single / copies by <7.5, <10, more;
                                                    * thru: of them, let through by RSX_MV_REACH */
static int s_mv_no_target;   /* the velocity target could not be made (mvt_ready): no twins */

static void mv_cm_forget(void);   /* (below) */
static const float* mv_last_step(void);   /* (below: the last scene's camera step) */
static int ao_wants_mv(void);     /* (rsxc_ao.inc: RSX_AO's temporal pass turns RSX_MV on) */
static int taa_wants(void);        /* (rsxc_taa.inc: RSX_AA=3 turns RSX_MV on) */
static int mb_wants_mv(void);     /* (rsxc_mblur.inc: RSX_MBLUR turns RSX_MV on) */

static inline int mv_on(void)
{
    static int on = -1, was = 0;
    PS3_KNOB(on, ps3_env_int("RSX_MV", 0) || ao_wants_mv() || mb_wants_mv() || taa_wants() ? 1 : 0);
    if (on != was) {   /* turned on or off live: nothing from before counts */
        was = on;
        s_mv_have = 0;
        s_mv_tab[0].n = s_mv_tab[0].nq = s_mv_tab[0].kn = s_mv_tab[1].n = s_mv_tab[1].nq = s_mv_tab[1].kn = 0;
        mv_cm_forget();
    }
    return on;
}

static inline u32 mv_mix(u32 h, u32 v) { h ^= v; return h * 16777619u; }

/* A candidate: depth-tested, unblended, writing colour. Its key is never 0.
 * blended: the key of a blended one (the same test otherwise; RSX_MV_BLEND_LOG). */
static u32 mv_mesh_key3(const D3D12DrawRecord* dr, const rsx_state* st, u32 prim, int indexed, int blended, int progs)
{
    if (!(dr->depth & 1u) || (dr->blend != 0) != (blended != 0) || !(dr->cmask & 7u)) return 0;
    u32 h = 2166136261u;
    if (blended) h = mv_mix(h, 0xB1E0D000u);
    h = mv_mix(h, prim);
    h = mv_mix(h, (u32)indexed);
    if (progs) {   /* (0: the draw's shape, mv_find_shape) */
        h = mv_mix(h, (u32)dr->vs_idx);
        h = mv_mix(h, dr->fp_addr);
    }
    h = mv_mix(h, dr->tex[0].set ? dr->tex[0].raw : 0);
    h = mv_mix(h, dr->tex[1].set ? dr->tex[1].raw : 0);
    h = mv_mix(h, dr->rt_off);
    h = mv_mix(h, dr->zeta);
    if (indexed) { h = mv_mix(h, st->index_array_offset); h = mv_mix(h, st->index_array_dma); }
    for (int a = 0; a < RSX_MAX_VERTEX_ATTRIBS; a++) {
        const rsx_vertex_attrib* va = &st->vertex_attribs[a];
        if (!va->enabled) continue;
        h = mv_mix(h, (u32)a);
        h = mv_mix(h, va->offset);
        h = mv_mix(h, va->stride);
        h = mv_mix(h, va->format);
    }
    return h ? h : 1u;
}

static u32 mv_mesh_key2(const D3D12DrawRecord* dr, const rsx_state* st, u32 prim, int indexed, int blended)
{
    return mv_mesh_key3(dr, st, prim, indexed, blended, 1);
}

/* The fragment programs the batch has drawn as a solid surface so far (blend off, depth test and
 * depth writes on; noted by bd_note for every recorded draw). A title draws hair and similar edges
 * in two passes, the solid part and then the soft part blended with the same program; effects
 * (smoke, fog, glow, sparks) are drawn by blended programs only. So a blended draw of a program in
 * this set is the soft pass of an edge: RSX_MV_BLEND's twins and RSX_BLEND_DEPTH's copies
 * (rsxc_bdepth.inc) take only those. An open-addressed set, emptied for each batch (bd_reset). */
#define SOLID_FP_SLOTS 1024u
static u32 s_solid_fp[SOLID_FP_SLOTS];
static u32 s_solid_n;

static void solid_fp_reset(void)
{
    if (s_solid_n) memset(s_solid_fp, 0, sizeof s_solid_fp);
    s_solid_n = 0;
}

static inline u32 solid_fp_slot(u32 fp) { return (fp * 2654435761u) >> 22; }   /* (10 bits: SOLID_FP_SLOTS) */

static int solid_fp_has(u32 fp)
{
    if (!fp) return 0;
    for (u32 i = solid_fp_slot(fp), n = 0; n < SOLID_FP_SLOTS && s_solid_fp[i]; i = (i + 1u) & (SOLID_FP_SLOTS - 1u), n++)
        if (s_solid_fp[i] == fp) return 1;
    return 0;
}

static void solid_fp_note(const D3D12DrawRecord* dr)
{
    if (dr->is_clear || !dr->fp_addr || dr->blend || (dr->depth & 3u) != 3u) return;
    if (s_solid_n >= SOLID_FP_SLOTS * 3u / 4u) return;   /* (full enough: later ones are not noted) */
    u32 i = solid_fp_slot(dr->fp_addr);
    while (s_solid_fp[i]) {
        if (s_solid_fp[i] == dr->fp_addr) return;
        i = (i + 1u) & (SOLID_FP_SLOTS - 1u);
    }
    s_solid_fp[i] = dr->fp_addr;
    s_solid_n++;
}

/* RSX_MV_BLEND (live; 1, the default; 0: as before, blended draws have no velocity): the soft pass
 * of an edge (a blended draw whose program the batch drew solid before, s_solid_fp) of a mesh that
 * was in the last scene too has its twin when it blends by its own alpha (source alpha, one minus
 * source alpha, added): the velocity target takes the draw's velocity where its alpha is half or
 * more (fp_inject_mv), as a hair card or a cloth in front of the sky or the ground takes the
 * character's motion, not the background's. In Demon's Souls the player's armour and clothes alone
 * are 15-19 such draws a scene. A draw with another blend (a sum, a product: fire, glow), one with
 * no match (new in view, a particle with a place in the arrays of its own) and a blended draw of a
 * program never drawn solid (effects) stay as they were. An effect draws the same mesh at other
 * places from scene to scene, and its draws took one another's places as their last ones (one 2.6 m
 * from the camera, the player standing still, matched a place 3.3 m off each scene). RSX_MV_BLEND=2
 * (a diagnostic): every blended draw that blends by its own alpha, as before. RSX_MV_BLEND_LOG says
 * which of its blended movers are soft passes. */
static int mv_blend_on(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_MV_BLEND", 1));
    return v;
}

static int mv_blend_ok(const D3D12DrawRecord* dr)
{
    const u32 k = dr->blend_key;
    return dr->blend && (k & 1u) && ((k >> 1) & 0x1Fu) == GPU_BLEND_SRC_ALPHA && ((k >> 6) & 0x1Fu) == GPU_BLEND_INV_SRC_ALPHA &&
           ((k >> 21) & 7u) == GPU_BLEND_OP_ADD && (mv_blend_on() == 2 || solid_fp_has(dr->fp_addr));
}

static u32 mv_mesh_key(const D3D12DrawRecord* dr, const rsx_state* st, u32 prim, int indexed)
{
    if (dr->blend && !(mv_blend_on() && mv_blend_ok(dr))) return 0;
    return mv_mesh_key2(dr, st, prim, indexed, dr->blend != 0);
}

/* RSX_MV_BLEND_LOG=<n> (live; a diagnostic): of the blended, depth-tested draws that write colour
 * (which mv_mesh_key leaves without a twin), how many a scene have a match in the last scene
 * and how many of those moved by themselves (the match's place off where the camera's step
 * puts it by 2 cm or more); every n scenes a line, and the movers by (vertex program, fragment
 * program, blend, depth write) with how many a scene and how far they moved; a blended group is
 * "soft pass" when its program was drawn solid before in the batch (RSX_MV_BLEND gives those a
 * twin), "effect" otherwise. */
#define MVBL_MAX 768u
typedef struct { u32 key, first, vs, fp, bk, dz; float t[3]; } MvblDraw;
static struct {
    MvblDraw d[2][MVBL_MAX]; u32 n[2], cur;
    u32 scenes, cand, hit, mov, moving_far;
    struct { u32 vs, fp, bk, dz, sp, n; double res, dist; } g[64]; u32 ng;
} s_mvbl;

static void mvbl_note(const D3D12DrawRecord* dr, const rsx_state* st, u32 prim, u32 first, int indexed)
{
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_MV_BLEND_LOG", 0));
    if (lg <= 0) return;
    const u32 key = mv_mesh_key2(dr, st, prim, indexed, dr->blend != 0);
    if (!key) return;
    MvblDraw m;
    m.key = key; m.first = first; m.vs = (u32)dr->vs_idx; m.fp = dr->fp_addr; m.bk = dr->blend_key; m.dz = dr->depth;
    m.t[0] = st->vertex_constants[8][3]; m.t[1] = st->vertex_constants[9][3]; m.t[2] = st->vertex_constants[10][3];
    s_mvbl.cand++;
    const u32 c = s_mvbl.cur;
    if (s_mvbl.n[c] < MVBL_MAX) s_mvbl.d[c][s_mvbl.n[c]++] = m;
    const float* sp = mv_last_step();
    const float w[3] = { m.t[0] + sp[0], m.t[1] + sp[1], m.t[2] + sp[2] };
    const MvblDraw* best = NULL; float bd = 3.0e38f;
    for (u32 i = 0; i < s_mvbl.n[c ^ 1u]; i++) {
        const MvblDraw* p = &s_mvbl.d[c ^ 1u][i];
        if (p->key != key || p->first != first) continue;
        const float dx = p->t[0] - w[0], dy = p->t[1] - w[1], dz = p->t[2] - w[2];
        const float d = dx * dx + dy * dy + dz * dz;
        if (d < bd) { bd = d; best = p; }
    }
    if (!best) return;
    s_mvbl.hit++;
    const float res = sqrtf(bd);
    if (res < 0.02f || res >= MV_JUMP) return;
    s_mvbl.mov++;
    const float dist = sqrtf(m.t[0] * m.t[0] + m.t[1] * m.t[1] + m.t[2] * m.t[2]);
    const u32 kind = dr->blend ? (solid_fp_has(m.fp) ? 2u : 1u) : 0u;   /* (0 opaque, 1 effect, 2 soft pass) */
    u32 i = 0;
    while (i < s_mvbl.ng && !(s_mvbl.g[i].vs == m.vs && s_mvbl.g[i].fp == m.fp && s_mvbl.g[i].bk == m.bk && s_mvbl.g[i].dz == m.dz &&
                              s_mvbl.g[i].sp == kind)) i++;
    if (i == s_mvbl.ng) {
        if (i == 64) return;
        s_mvbl.ng++;
        s_mvbl.g[i].vs = m.vs; s_mvbl.g[i].fp = m.fp; s_mvbl.g[i].bk = m.bk; s_mvbl.g[i].dz = m.dz; s_mvbl.g[i].sp = kind;
        s_mvbl.g[i].n = 0; s_mvbl.g[i].res = s_mvbl.g[i].dist = 0.0;
    }
    s_mvbl.g[i].n++; s_mvbl.g[i].res += res; s_mvbl.g[i].dist += dist;
}

/* A scene ended (mv_batch_end): the blended draws of it become the last scene's. */
static void mvbl_scene(void)
{
    static int lg = -1;
    PS3_KNOB(lg, ps3_env_int("RSX_MV_BLEND_LOG", 0));
    if (lg <= 0) return;
    s_mvbl.scenes++;
    s_mvbl.cur ^= 1u;
    s_mvbl.n[s_mvbl.cur] = 0;
    if (s_mvbl.scenes < (u32)lg) return;
    const double n = (double)s_mvbl.scenes;
    fprintf(stderr, "[MVB] %u scenes: %.1f blended or opaque candidate draws a scene, %.1f matched, %.1f of them moved on their own%c",
            s_mvbl.scenes, s_mvbl.cand / n, s_mvbl.hit / n, s_mvbl.mov / n, 10);
    for (u32 i = 0; i < s_mvbl.ng; i++)
        fprintf(stderr, "[MVB]   vs %d fp 0x%X blend 0x%X depth %u%s: %.2f a scene, moved %.3f m, %.1f m from the camera%c",
                (int)s_mvbl.g[i].vs, s_mvbl.g[i].fp, s_mvbl.g[i].bk, s_mvbl.g[i].dz,
                s_mvbl.g[i].sp == 2u ? " soft pass" : s_mvbl.g[i].sp == 1u ? " effect" : "", s_mvbl.g[i].n / n,
                s_mvbl.g[i].res / s_mvbl.g[i].n, s_mvbl.g[i].dist / s_mvbl.g[i].n, 10);
    s_mvbl.scenes = s_mvbl.cand = s_mvbl.hit = s_mvbl.mov = 0;
    s_mvbl.ng = 0;
}

static inline int mv_less(u32 ka, u32 fa, u32 kb, u32 fb) { return ka < kb || (ka == kb && fa < fb); }
static int mv_cmp(const void* a, const void* b)
{
    const MvDraw* x = (const MvDraw*)a; const MvDraw* y = (const MvDraw*)b;
    return mv_less(x->key, x->first, y->key, y->first) ? -1
         : mv_less(y->key, y->first, x->key, x->first) ? 1 : 0;
}

/* The last scene's match for a draw: its kept bank, or MV_NONE. Of several
 * copies of the mesh (the same key and range), the one whose place was
 * nearest where this one's would have been then: its place now moved by the
 * last scene's camera step (a still object's place, less the camera's, moves
 * by the camera's step). *res: that distance (m). */
static u32 mv_find(u32 key, u32 first, const float t[3], float* res, u32* copies)
{
    const MvTable* p = &s_mv_tab[s_mv_cur ^ 1u];
    u32 lo = 0, hi = p->n;   /* the first entry after (key, first) */
    while (lo < hi) {
        const u32 m = (lo + hi) / 2;
        if (mv_less(key, first, p->d[m].key, p->d[m].first)) hi = m; else lo = m + 1;
    }
    if (!lo || p->d[lo - 1].key != key) return MV_NONE;
    const u32 f = p->d[lo - 1].first;
    const float* sp = mv_last_step();
    const float w[3] = { t[0] + sp[0], t[1] + sp[1], t[2] + sp[2] };
    u32 best = lo - 1, n = 0;
    float bd = 3.0e38f;
    for (u32 i = lo; i-- > 0 && p->d[i].key == key && p->d[i].first == f; n++) {
        const float dx = p->d[i].t[0] - w[0], dy = p->d[i].t[1] - w[1], dz = p->d[i].t[2] - w[2];
        const float d = dx * dx + dy * dy + dz * dz;
        if (d < bd) { bd = d; best = i; }
    }
    if (n > 1) s_mv_st.tie++;
    *res = sqrtf(bd); *copies = n;
    return p->d[best].kept;
}

/* RSX_MV_SHAPE (live; 1, the default; 0 off, as before): a draw with no match
 * by its key takes one of the same mesh drawn by other programs in the last
 * scene. Demon's Souls switches the player's every draw (the same buffers,
 * textures and place) to other vertex and fragment programs as the camera
 * comes near a wall and goes back: once each way a turn of the camera around
 * the player in the Nexus. With no match, each draw was drawn as standing
 * still (MV_SELF), its own constants with the place moved by the camera's
 * step; a skinned mesh's bones hold its place less the camera's as well,
 * so the player moved with the camera for that scene: the whole character
 * blurred as the background, one frame, each switch. The two programs read
 * the same constants (a kept bank differs from the draw's in as many
 * registers as an ordinary match's: 15 against 12 on average). */
#define MV_SHAPE_REACH 0.25f   /* m: a match further from where the draw stood then is another object */
static int mv_shape_on(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_MV_SHAPE", 1));
    return v;
}

/* The registers of a kept bank of the last scene and the draw's constants
 * that differ by more than 1 cm and 5%. */
static u32 mv_bank_diff(u32 kept, const rsx_state* st)
{
    const float* k = s_mv_tab[s_mv_cur ^ 1u].k + (size_t)kept * MV_KEEP_F4 * 4u;
    u32 n = 0;
    for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++)
        for (int l = 0; l < 4; l++) {
            const float a = k[r * 4 + l], b = st->vertex_constants[r][l];
            const float m = fabsf(a) > fabsf(b) ? fabsf(a) : fabsf(b);
            if (!(fabsf(a - b) <= 0.01f + 0.05f * m)) { n++; break; }
        }
    return n;
}

/* The match by shape (mv_shape): of the last scene's draws of the same mesh by
 * other programs, MV_SHAPE_REACH or nearer where this one would have stood
 * then (as mv_find), the nearest with the same first; else, as the other
 * programs may draw the mesh in other ranges, the one whose bank is nearest
 * the draw's constants. Its kept bank, or MV_NONE. */
static u32 mv_find_shape(u32 shape, u32 key, u32 first, const float t[3], const rsx_state* st, float* res)
{
    const MvTable* p = &s_mv_tab[s_mv_cur ^ 1u];
    u32 lo = 0, hi = p->sn;   /* the first index of the shape */
    while (lo < hi) {
        const u32 m = (lo + hi) / 2;
        if (p->d[p->s[m]].shape < shape) lo = m + 1; else hi = m;
    }
    const float* sp = mv_last_step();
    const float w[3] = { t[0] + sp[0], t[1] + sp[1], t[2] + sp[2] };
    u32 best = MV_NONE, bdiff = ~0u, same = 0;
    float bd = MV_SHAPE_REACH * MV_SHAPE_REACH;
    for (u32 i = lo; i < p->sn && p->d[p->s[i]].shape == shape; i++) {
        const MvDraw* m = &p->d[p->s[i]];
        if (m->key == key) continue;
        const float dx = m->t[0] - w[0], dy = m->t[1] - w[1], dz = m->t[2] - w[2];
        const float d = dx * dx + dy * dy + dz * dz;
        if (d >= MV_SHAPE_REACH * MV_SHAPE_REACH) continue;
        if (m->first == first) {
            if (!same || d < bd) { same = 1; bd = d; best = m->kept; }
        } else if (!same && m->kept != best) {
            const u32 df = mv_bank_diff(m->kept, st);
            if (df < bdiff) { bdiff = df; bd = d; best = m->kept; }
        }
    }
    *res = sqrtf(bd);
    return best;
}

static const MvDraw* s_mv_sort;   /* (mv_scmp's table) */
static int mv_scmp(const void* a, const void* b)
{
    const u32 x = s_mv_sort[*(const u32*)a].shape, y = s_mv_sort[*(const u32*)b].shape;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* mv_batch_end, a scene: its draws' indices by shape (none when there is no room). */
static void mv_shape_index(MvTable* b)
{
    b->sn = 0;
    if (!mv_shape_on() || !b->n) return;
    if (b->n > b->scap) {
        u32* ns = (u32*)realloc(b->s, (size_t)b->n * sizeof *ns);
        if (!ns) return;
        b->s = ns; b->scap = b->n;
    }
    for (u32 i = 0; i < b->n; i++) b->s[i] = i;
    s_mv_sort = b->d;
    qsort(b->s, b->n, sizeof *b->s, mv_scmp);
    b->sn = b->n;
}

/* RSX_MV_GUARD (live; 1, the default; 0 off, tests): matches that cannot be
 * the same object are none. Of copies of a mesh, the game draws some only
 * every few scenes (far enemies: every third), and one back in view has its
 * nearest copy of the last scene, metres off, as its match: its velocity for
 * that scene is the distance between the two, a streak or a warp of the blur's
 * whole length. So a match MV_JUMP or more off where the draw stood then (the
 * fastest object seen moved 3.4 m a scene) is none (mv_note), and of draws
 * that took the same match (the same mesh, range and kept bank), all but the
 * nearest are drawn without their twin (mv_claims). */
static float mv_reach(void);   /* (below, after s_mv_cm) */

static int mv_guard(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_MV_GUARD", 1));
    return v;
}

/* Before the draw's bank: its key and its match (dr->mv_prev). */
static void mv_note(D3D12DrawRecord* dr, const rsx_state* st, u32 prim, u32 first, int indexed)
{
    dr->mv = 0; dr->mv_prev = MV_NONE; dr->mv_key = 0; dr->mv_first = first; dr->mv_res = 0.0f; dr->mv_shape = 0;
    if (!st || !mv_on()) return;
    const double t0 = perf_now();
    mvbl_note(dr, st, prim, first, indexed);
    dr->mv_key = mv_mesh_key(dr, st, prim, indexed);
    if (dr->mv_key) {
        s_mv_st.cand++;
        if (mv_shape_on()) dr->mv_shape = mv_mesh_key3(dr, st, prim, indexed, dr->blend != 0, 0);
        if (s_mv_have) {
            const float t[3] = { st->vertex_constants[8][3], st->vertex_constants[9][3],
                                 st->vertex_constants[10][3] };
            float res = 0.0f; u32 cp = 0;
            dr->mv_prev = mv_find(dr->mv_key, first, t, &res, &cp);
            if (dr->mv_prev == MV_NONE && dr->mv_shape) {   /* the same mesh by other programs (RSX_MV_SHAPE) */
                dr->mv_prev = mv_find_shape(dr->mv_shape, dr->mv_key, first, t, st, &res);
                cp = 1u;
            }
            if (dr->mv_prev != MV_NONE) {
                s_mv_st.hit++;
                const int b = res < 0.01f ? 0 : res < 0.1f ? 1 : res < 0.5f ? 2 : res < 1.0f ? 3 : res < 3.0f ? 4 : 5;
                s_mv_st.res[cp > 1u][b]++;
                dr->mv_res = res;
                if (res >= MV_JUMP) {
                    s_mv_st.beyond[cp > 1u][res < 7.5f ? 0 : res < 10.0f ? 1 : 2]++;
                    if (!mv_guard()) {}
                    else if (res >= mv_reach()) { dr->mv_prev = MV_NONE; s_mv_st.jump++; }
                    else s_mv_st.thru++;
                }
            }
        }
        /* Unmatched (new in view): a twin all the same, its last constants
         * its own moved by the camera (mv_write_prev), so the scene's draws
         * need not change pipelines between the two kinds. */
        if (dr->mv_prev == MV_NONE && !dr->blend) dr->mv_prev = MV_SELF;   /* (a blended one stays as it was) */
    }
    s_mv_st.t += perf_now() - t0;
}

/* A bank's constants as vp_record_cb writes them (the debug rewrites aside):
 * MV_KEEP_F4 float4s at k, written in order (k may be the upload heap). */
static void mv_fill(float* k, const rsx_state* st)
{
    memcpy(k, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16);
    float x[8];   /* (the viewport epilogue's) */
    x[0] = x[1] = x[3] = 1.0f;
    x[4] = x[5] = x[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { x[2] = st->viewport_scale[2]; x[6] = st->viewport_offset[2]; }
    else                               { x[2] = 1.0f;                   x[6] = 0.0f; }
    memcpy(k + RSX_MAX_VERTEX_CONSTANTS * 4, x, sizeof x);
}

/* A copy of the bank's constants in the table being built. MV_NONE when it
 * is full. */
static u32 mv_keep(const rsx_state* st)
{
    MvTable* b = &s_mv_tab[s_mv_cur];
    if (b->kn >= b->kcap) {
        if (b->kcap >= MV_KEEP_MAX) return MV_NONE;
        const u32 nc = b->kcap ? b->kcap * 2u : 256u;
        float* nk = (float*)realloc(b->k, (size_t)nc * MV_KEEP_BYTES);
        if (!nk) return MV_NONE;
        b->k = nk; b->kcap = nc;
    }
    mv_fill(b->k + (size_t)b->kn * MV_KEEP_F4 * 4u, st);
    s_mv_st.kept++;
    return b->kn++;
}

/* The scene's camera (step c). Every candidate of a Demon's Souls scene has
 * the same c0-c3 (the camera's rotation and projection, a column each: clip =
 * x*c0 + y*c1 + z*c2 + c3, so the w lanes of c0-c2 are the camera's forward;
 * a 0.1 near plane and a far plane 3000 out, rsxc_scene.inc reads the lens;
 * c8-c10 hold the object's place less the camera's),
 * and its matches agree on one camera step,
 * their kept c8-c10 w less their own (89-100% of them within 1 cm). So a draw
 * with no match is drawn as if it stood still: its "last" constants are its
 * own with the last scene's c0-c3 and its place moved by the step. */
#define MV_STEP_N     1024u
#define MV_CUT_COS    RSXC_MV_CUT_COS   /* a camera cut: it turned more than 25 degrees in a scene ... */
#define MV_CUT_STEP   RSXC_MV_CUT_STEP  /* ... or moved more than 2 m (rsxc_mv_cut, rsxc_shader.c, has the test) */
static struct {
    float cam[2][16]; int have[2];   /* per table: its batch's c0-c3 (its first candidate's) */
    float lcam[16]; int lok;         /* the last batch's c0-c3, when it had a candidate */
    float step[3];                   /* the last scene's camera step: the median of its matches' */
    float now[3]; int now_ok;        /* this batch's (mv_pick's) */
    float d[3][MV_STEP_N]; u32 nd;   /* this batch's matches' steps */
    u32 same, diff;                  /* its candidates with its c0-c3, and not */
    u32 turn[7];                     /* RSX_MV_LOG: the camera's turn a batch: <0.5, <1, <2, <4, <8, <25 degrees, a cut */
    double t[2], lt;                 /* when each table's batch first had a camera, and the last batch's (perf_now) */
    float pdeg, pstep;               /* the last batch's turn (degrees) and step (m), 0 after a cut or none */
    u32 widened;                     /* RSX_MV_LOG: batches the rate-scaled cut let through (past 25 degrees or 2 m) */
    int cut;                         /* mv_pick: the camera cut since the last batch */
    u32 gap;                         /* batches with no scene since the last scene */
    float m[16]; int m_ok;           /* mv_pick: a far point's last place from this one's (mv_far) */
    u32 bn;                          /* batches ended while RSX_MV was on (this batch is bn + 1) */
    double st;                       /* when the last scene's batch first had a camera (0: not known) */
    u32 sn;                          /* the number of the last batch that became a scene (0: none):
                                      * the scene this batch's twins measure velocity from */
    double same_s, within_s, mag_s; u32 scenes, cuts, gaps;   /* RSX_MV_LOG */
} s_mv_cm;

static const float* mv_last_step(void) { return s_mv_cm.step; }

static void mv_cm_reset(void)   /* the scene being built is dropped */
{
    s_mv_cm.have[s_mv_cur] = 0;
    s_mv_cm.same = s_mv_cm.diff = s_mv_cm.nd = 0;
    s_mv_cm.now_ok = 0;
}

static void mv_cm_forget(void)   /* RSX_MV turned on or off: no scene before counts */
{
    s_mv_cm.have[0] = s_mv_cm.have[1] = s_mv_cm.lok = 0;
    s_mv_cm.pdeg = s_mv_cm.pstep = 0.0f;
    memset(s_mv_cm.step, 0, sizeof s_mv_cm.step);
    s_mv_cm.gap = 0;
    s_mv_cm.cut = s_mv_cm.m_ok = 0;   /* (no far-point matrix from before: RfJob's mv_far) */
    s_mv_cm.sn = 0; s_mv_cm.bn++;     /* (no batch before follows on from this one) */
    mv_cm_reset();
}

/* RSX_MV_REACH (live; default 1, 0 off: always MV_JUMP): the guard's reach as a speed, MV_JUMP a 60th of a
 * second, scaled by the time since the last scene up to twice that at 30 fps (rsxc_mv_reach). At 60 fps or more it
 * is MV_JUMP, so only a base below 60 changes. Worked out once a batch, at its first candidate: the time of its
 * camera, or now. */
static float mv_reach(void)
{
    static int on = -1;
    PS3_KNOB(on, ps3_env_int("RSX_MV_REACH", 1));
    if (!on) return MV_JUMP;
    static u32 bn = 0xFFFFFFFFu;
    static float r = MV_JUMP;
    if (bn != s_mv_cm.bn) {
        bn = s_mv_cm.bn;
        const double now = s_mv_cm.have[s_mv_cur] ? s_mv_cm.t[s_mv_cur] : perf_now();
        r = rsxc_mv_reach(s_mv_cm.st > 0.0 ? now - s_mv_cm.st : 0.0);
    }
    return r;
}

static void mv_cm_note(const D3D12DrawRecord* dr, const rsx_state* st)
{
    const float* c = &st->vertex_constants[0][0];
    float* const cam = s_mv_cm.cam[s_mv_cur];
    if (!s_mv_cm.have[s_mv_cur]) { memcpy(cam, c, 64); s_mv_cm.have[s_mv_cur] = 1; s_mv_cm.same++; s_mv_cm.t[s_mv_cur] = perf_now(); }
    else if (!memcmp(cam, c, 64)) s_mv_cm.same++;
    else s_mv_cm.diff++;
    if (dr->mv_prev == MV_SELF || dr->mv_prev == MV_NONE || dr->blend || s_mv_cm.nd >= MV_STEP_N) return;
    const float* k = s_mv_tab[s_mv_cur ^ 1u].k + (size_t)dr->mv_prev * MV_KEEP_F4 * 4u;
    for (int a = 0; a < 3; a++) s_mv_cm.d[a][s_mv_cm.nd] = k[(8 + a) * 4 + 3] - st->vertex_constants[8 + a][3];
    s_mv_cm.nd++;
}

static int mv_fcmp(const void* a, const void* b)
{
    const float x = *(const float*)a, y = *(const float*)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* r = the inverse of the 4x4 a (rows), 0 when it has none. */
static int mv_inv4(const float* a, double* r)
{
    double m[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++) m[i][j] = j < 4 ? (double)a[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int i = c + 1; i < 4; i++) if (fabs(m[i][c]) > fabs(m[p][c])) p = i;
        if (fabs(m[p][c]) < 1e-12) return 0;
        if (p != c) for (int j = 0; j < 8; j++) { const double t = m[c][j]; m[c][j] = m[p][j]; m[p][j] = t; }
        const double iv = 1.0 / m[c][c];
        for (int j = 0; j < 8; j++) m[c][j] *= iv;
        for (int i = 0; i < 4; i++) {
            if (i == c || m[i][c] == 0.0) continue;
            const double f = m[i][c];
            for (int j = 0; j < 8; j++) m[i][j] -= f * m[c][j];
        }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) r[i * 4 + j] = m[i][4 + j];
    return 1;
}

/* mv_pick, before its twins: this batch's camera step, whether the camera cut
 * since the last batch, and mv_far's matrix: the last batch's camera x (moved
 * by the step) x the inverse of this one's, which takes a point on the far
 * plane (so far out that the step barely moves it) to its last clip place.
 * Any batch with a candidate has the camera, a scene or not (a vista can have
 * fewer than MV_SCENE_MIN candidates: its pixels are all far). */
static void mv_cm_pick(void)
{
    const u32 n = s_mv_cm.nd, cu = s_mv_cur;
    s_mv_cm.now_ok = 0; s_mv_cm.cut = 0; s_mv_cm.m_ok = 0;
    if (n) {
        static float t[MV_STEP_N];
        for (int a = 0; a < 3; a++) {
            memcpy(t, s_mv_cm.d[a], n * sizeof *t);
            qsort(t, n, sizeof *t, mv_fcmp);
            s_mv_cm.now[a] = t[n / 2];
        }
        s_mv_cm.now_ok = 1;
    }
    if (!s_mv_cm.have[cu] || !s_mv_cm.lok) { s_mv_cm.pdeg = s_mv_cm.pstep = 0.0f; return; }   /* no camera here, or none the batch before */
    float c[16], l[16];   /* the matrices, rows (c0-c3 are their columns) */
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            c[i * 4 + j] = s_mv_cm.cam[cu][j * 4 + i];
            l[i * 4 + j] = s_mv_cm.lcam[j * 4 + i];
        }
    /* clip w's row: the camera's forward */
    const double fc = sqrt((double)c[12] * c[12] + (double)c[13] * c[13] + (double)c[14] * c[14]);
    const double fl = sqrt((double)l[12] * l[12] + (double)l[13] * l[13] + (double)l[14] * l[14]);
    const double co = (fc > 0.0 && fl > 0.0)
                    ? ((double)c[12] * l[12] + (double)c[13] * l[13] + (double)c[14] * l[14]) / (fc * fl) : 1.0;
    /* (matches with an older scene than the last batch measure more than a batch's step) */
    const float* st = (s_mv_cm.now_ok && !s_mv_cm.gap) ? s_mv_cm.now : s_mv_cm.step;
    const double sn = sqrt((double)st[0] * st[0] + (double)st[1] * st[1] + (double)st[2] * st[2]);
    /* rate: the real time between the two batches' first draws, in 60ths of a second, rounded (1 at 60 fps
     * whatever its jitter, 2 at 30, at most 3). rsxc_mv_cut says what it does to the cut test. */
    const double dtb = s_mv_cm.t[cu] - s_mv_cm.lt;
    const int rate = dtb > 0.0 ? (dtb * 60.0 < 1.5 ? 1 : dtb * 60.0 < 2.5 ? 2 : 3) : 1;
    int widened = 0;
    const int is_cut = rsxc_mv_cut(co, sn, s_mv_cm.pdeg, s_mv_cm.pstep, rate, &widened);
    s_mv_cm.widened += (u32)widened;
    { const double deg = acos(co < -1.0 ? -1.0 : co > 1.0 ? 1.0 : co) * 57.29578;
      s_mv_cm.turn[is_cut ? 6 : deg < 0.5 ? 0 : deg < 1.0 ? 1 : deg < 2.0 ? 2 : deg < 4.0 ? 3 : deg < 8.0 ? 4 : 5]++;
      s_mv_cm.pdeg = is_cut ? 0.0f : (float)deg; s_mv_cm.pstep = is_cut ? 0.0f : (float)sn; }
    if (is_cut) {
        s_mv_cm.cut = 1; s_mv_cm.cuts++;
        static int lg = -1, said = 0;
        PS3_KNOB(lg, ps3_env_int("RSX_MV_LOG", 0));
        if (lg > 0 && said < 32 && ++said)
            fprintf(stderr, "[MV] camera cut: turned %.0f degrees, moved %.2f%c",
                    acos(co < -1.0 ? -1.0 : co > 1.0 ? 1.0 : co) * 57.29578, sn, 10);
        return;
    }
    double ci[16];
    if (!mv_inv4(c, ci)) return;
    double lt[16];   /* l x T(step): a point's last clip place from its place now */
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) lt[i * 4 + j] = l[i * 4 + j];
        lt[i * 4 + 3] += (double)l[i * 4 + 0] * st[0] + (double)l[i * 4 + 1] * st[1] + (double)l[i * 4 + 2] * st[2];
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double v = 0.0;
            for (int k = 0; k < 4; k++) v += lt[i * 4 + k] * ci[k * 4 + j];
            s_mv_cm.m[i * 4 + j] = (float)v;
        }
    s_mv_cm.m_ok = 1;
}

/* mv_batch_end, a scene: its step becomes the last scene's (and the log's). */
static void mv_cm_scene(void)
{
    /* (not the cut's jump, nor several batches' step; with none measured, none, not an older scene's) */
    if (s_mv_cm.cut || s_mv_cm.gap || !s_mv_cm.now_ok) memset(s_mv_cm.step, 0, sizeof s_mv_cm.step);
    else memcpy(s_mv_cm.step, s_mv_cm.now, sizeof s_mv_cm.step);
    if (s_mv_cm.gap) s_mv_cm.gaps++;
    if (s_mv_cm.same + s_mv_cm.diff) {
        s_mv_cm.scenes++;
        s_mv_cm.same_s += (double)s_mv_cm.same / (double)(s_mv_cm.same + s_mv_cm.diff);
        if (s_mv_cm.nd && s_mv_cm.now_ok) {
            u32 w = 0;
            for (u32 i = 0; i < s_mv_cm.nd; i++) {
                float e = 0.0f;
                for (int a = 0; a < 3; a++) { const float x = s_mv_cm.d[a][i] - s_mv_cm.now[a]; e += x * x; }
                if (e < 0.01f * 0.01f) w++;
            }
            s_mv_cm.within_s += (double)w / (double)s_mv_cm.nd;
            s_mv_cm.mag_s += sqrt((double)s_mv_cm.now[0] * s_mv_cm.now[0] + (double)s_mv_cm.now[1] * s_mv_cm.now[1] +
                                  (double)s_mv_cm.now[2] * s_mv_cm.now[2]);
        }
    }
    s_mv_cm.same = s_mv_cm.diff = s_mv_cm.nd = 0;
}

/* After the draw has its bank: a candidate goes in the table being built,
 * with its bank's constants kept (once a bank). */
static void mv_add(const D3D12DrawRecord* dr, const rsx_state* st)
{
    if (!dr->mv_key) return;
    const double t0 = perf_now();
    mv_cm_note(dr, st);
    if (s_vcb_kept == MV_NONE) s_vcb_kept = mv_keep(st);
    MvTable* b = &s_mv_tab[s_mv_cur];
    if (s_vcb_kept != MV_NONE) {
        if (b->n >= b->cap) {
            const u32 nc = b->cap ? b->cap * 2u : 1024u;
            MvDraw* nd = (MvDraw*)realloc(b->d, (size_t)nc * sizeof *nd);
            if (nd) { b->d = nd; b->cap = nc; }
        }
        if (b->n < b->cap) {
            MvDraw* m = &b->d[b->n++];
            m->key = dr->mv_key; m->first = dr->mv_first; m->kept = s_vcb_kept; m->shape = dr->mv_shape;
            if (!dr->blend) b->nq++;
            m->t[0] = st->vertex_constants[8][3];
            m->t[1] = st->vertex_constants[9][3];
            m->t[2] = st->vertex_constants[10][3];
        }
    }
    s_mv_st.t += perf_now() - t0;
}

/* vp_record_cb, a new twin bank's second number (at k, the upload heap): its
 * match's kept constants, or its own (MV_SELF). */
static void mv_write_prev(float* k, u32 prev, const rsx_state* st)
{
    if (prev != MV_SELF) {
        memcpy(k, s_mv_tab[s_mv_cur ^ 1u].k + (size_t)prev * MV_KEEP_F4 * 4u, MV_KEEP_BYTES);
        return;
    }
    float h[16];
    mv_fill(k, st);
    if (!s_mv_have || !s_mv_cm.have[s_mv_cur ^ 1u]) return;   /* no last scene: it shows no motion */
    memcpy(h, s_mv_cm.cam[s_mv_cur ^ 1u], sizeof h);   /* (k is write-combined: written, never read) */
    memcpy(k, h, sizeof h);
    for (int a = 0; a < 3; a++) k[(8 + a) * 4 + 3] = st->vertex_constants[8 + a][3] + s_mv_cm.step[a];
}

/* The draw is drawn with its twin pipeline (dr->mv bit 1, mv_pick's). */
static inline u32 dr_mvt(const D3D12DrawRecord* dr) { return (dr->mv >> 1) & 1u; }

static int mv_claim_cmp(const void* a, const void* b)
{
    const D3D12DrawRecord* x = *(D3D12DrawRecord* const*)a;
    const D3D12DrawRecord* y = *(D3D12DrawRecord* const*)b;
    if (x->mv_prev != y->mv_prev) return x->mv_prev < y->mv_prev ? -1 : 1;
    if (x->mv_key != y->mv_key) return x->mv_key < y->mv_key ? -1 : 1;
    if (x->mv_first != y->mv_first) return x->mv_first < y->mv_first ? -1 : 1;
    return x->mv_res < y->mv_res ? -1 : x->mv_res > y->mv_res ? 1 : 0;
}

/* mv_pick (RSX_MV_GUARD): of the draws that took one match, the nearest keeps
 * it; the others get bit 4 (no twin pipeline: their velocity is what is under
 * them, as a draw's whose twin is not built yet). */
static void mv_claims(D3D12DrawRecord* draws, u32 n)
{
    static D3D12DrawRecord** v; static u32 cap;
    if (n > cap) {
        D3D12DrawRecord** nv = (D3D12DrawRecord**)realloc(v, (size_t)n * sizeof *nv);
        if (!nv) return;
        v = nv; cap = n;
    }
    u32 m = 0;
    for (u32 d = 0; d < n; d++) {
        D3D12DrawRecord* dr = &draws[d];
        if ((dr->mv & 1u) && dr->mv_key && dr->mv_prev < MV_SELF) v[m++] = dr;
    }
    if (m < 2) return;
    qsort(v, m, sizeof *v, mv_claim_cmp);
    for (u32 i = 1; i < m; i++)
        if (v[i]->mv_prev == v[i - 1]->mv_prev && v[i]->mv_key == v[i - 1]->mv_key &&
            v[i]->mv_first == v[i - 1]->mv_first) { v[i]->mv |= 4u; s_mv_st.lost++; }
}

/* The draw pre-pass, before its pipelines: the target the scene goes to this
 * batch, the one most twin-bank draws (dr->mv bit 0) are drawn into, with
 * MV_SCENE_MIN or more. Its twin-bank draws that have it as their only
 * colour target and write its red and green get their twin pipeline (bit 1).
 * Returns its offset, or 0 (none: no twins, as in a camera cut). */
static u32 mv_pick(D3D12DrawRecord* draws, u32 n)
{
    if (!mv_on()) return 0;
    u32 off[8], cnt[8], k = 0, t = 0, best = 0;
    for (u32 d = 0; d < n && d < MAX_DRAWS; d++) {
        D3D12DrawRecord* dr = &draws[d];
        dr->mv &= 1u;
        if (!(dr->mv & 1u) || !dr->is_vp || dr->is_clear || !dr->rt_off) continue;
        u32 i = 0;
        while (i < k && off[i] != dr->rt_off) i++;
        if (i == k) { if (k == 8) continue; off[k] = dr->rt_off; cnt[k++] = 0; }
        if (++cnt[i] > best) { best = cnt[i]; t = off[i]; }
    }
    mv_cm_pick();
    if (s_mv_cm.cut || s_mv_cm.gap) return 0;   /* a camera cut, or the last scene is older than the last batch */
    if (mv_guard()) mv_claims(draws, n < MAX_DRAWS ? n : MAX_DRAWS);
    if (s_mv_no_target) return 0;
    if (best < MV_SCENE_MIN) return 0;
    u32 why[6] = {0};   /* RSX_MV_LOG: the draws on t left out, by reason */
    for (u32 d = 0; d < n && d < MAX_DRAWS; d++) {
        D3D12DrawRecord* dr = &draws[d];
        if (!(dr->mv & 1u) || !dr->is_vp || dr->is_clear || dr->rt_off != t) continue;
        const int w = !dr->fp_addr ? 0 : dr_num_rts(dr) != 1 ? 1 : (dr->cmask & 3u) != 3u ? 2
                    : dr_uvclamp(dr) ? 4 : 5;
        why[w]++;
        if (w == 5 && !(dr->mv & 4u)) dr->mv |= 2u;
    }
    { static int lg = -1, said = 0;
      PS3_KNOB(lg, ps3_env_int("RSX_MV_LOG", 0));
      if (lg > 0 && said < 8 && ++said)
          fprintf(stderr, "[MV] scene target 0x%08X: %u twin draws; left out: %u no fp, %u MRT,"
                  " %u not writing RG, %u blended, %u clamped%c", t, why[5], why[0], why[1], why[2],
                  why[3], why[4], 10); }
    return t;
}

/* The end of a batch's records (rf_after1): a scene becomes the last scene. */
static void mv_batch_end(void)
{
    s_vcb_kept = s_vcb_mvprev = MV_NONE;
    if (!mv_on()) return;
    MvTable* b = &s_mv_tab[s_mv_cur];
    const u32 me = ++s_mv_cm.bn;
    s_mv_cm.lok = s_mv_cm.have[s_mv_cur];   /* this batch's camera is the next one's last */
    if (s_mv_cm.lok) { memcpy(s_mv_cm.lcam, s_mv_cm.cam[s_mv_cur], sizeof s_mv_cm.lcam); s_mv_cm.lt = s_mv_cm.t[s_mv_cur]; }
    if (b->nq >= MV_SCENE_MIN) {
        s_mv_cm.sn = me;
        s_mv_cm.st = s_mv_cm.have[s_mv_cur] ? s_mv_cm.t[s_mv_cur] : 0.0;
        mv_cm_scene();
        mvbl_scene();
        qsort(b->d, b->n, sizeof *b->d, mv_cmp);
        mv_shape_index(b);
        s_mv_cur ^= 1u;
        s_mv_cm.have[s_mv_cur] = 0;
        s_mv_cm.gap = 0;
        s_mv_have = 1;
        s_mv_st.scenes++;
        /* RSX_MV_LOG=<n>: every n scenes, what matched and what it cost. */
        static int lg = -1;
        PS3_KNOB(lg, ps3_env_int("RSX_MV_LOG", 0));
        if (lg > 0 && s_mv_st.scenes >= (u32)lg) {
            const double n = (double)s_mv_st.scenes;
            fprintf(stderr, "[MV] %u scenes: %.0f candidate draws a scene, %.1f%% matched"
                    " (%.1f%% of them by placement; %.1f a scene too far, %.1f another's), %.0f twin banks and %.0f kept banks a scene,"
                    " %.3f ms a scene%c",
                    s_mv_st.scenes, (double)s_mv_st.cand / n,
                    s_mv_st.cand ? 100.0 * (double)s_mv_st.hit / (double)s_mv_st.cand : 0.0,
                    s_mv_st.hit ? 100.0 * (double)s_mv_st.tie / (double)s_mv_st.hit : 0.0,
                    (double)s_mv_st.jump / n, (double)s_mv_st.lost / n,
                    (double)s_mv_st.twin / n, (double)s_mv_st.kept / n, s_mv_st.t * 1000.0 / n, 10);
            fprintf(stderr, "[MV] matches off the step by <1 cm, <10 cm, <50 cm, <1 m, <3 m, more: single"
                    " %llu %llu %llu %llu %llu %llu, copies %llu %llu %llu %llu %llu %llu%c",
                    (unsigned long long)s_mv_st.res[0][0], (unsigned long long)s_mv_st.res[0][1],
                    (unsigned long long)s_mv_st.res[0][2], (unsigned long long)s_mv_st.res[0][3],
                    (unsigned long long)s_mv_st.res[0][4], (unsigned long long)s_mv_st.res[0][5],
                    (unsigned long long)s_mv_st.res[1][0], (unsigned long long)s_mv_st.res[1][1],
                    (unsigned long long)s_mv_st.res[1][2], (unsigned long long)s_mv_st.res[1][3],
                    (unsigned long long)s_mv_st.res[1][4], (unsigned long long)s_mv_st.res[1][5], 10);
            if (s_mv_cm.scenes)
                fprintf(stderr, "[MV] camera: %.1f%% of a scene's candidates have its c0-c3, %.1f%% of its matches"
                        " are within 1 cm of its step, a %.3f step a scene, %u camera cuts, %u scenes after batches with no scene%c",
                        100.0 * s_mv_cm.same_s / s_mv_cm.scenes, 100.0 * s_mv_cm.within_s / s_mv_cm.scenes,
                        s_mv_cm.mag_s / s_mv_cm.scenes, s_mv_cm.cuts, s_mv_cm.gaps, 10);
            fprintf(stderr, "[MV] camera turn a batch, degrees: <0.5 %u, <1 %u, <2 %u, <4 %u, <8 %u, <25 or more %u, a cut %u (%u let through by the rate)%c",
                    s_mv_cm.turn[0], s_mv_cm.turn[1], s_mv_cm.turn[2], s_mv_cm.turn[3], s_mv_cm.turn[4], s_mv_cm.turn[5], s_mv_cm.turn[6], s_mv_cm.widened, 10);
            fprintf(stderr, "[MV] matches 5 m or more off: <7.5 m, <10 m, more: single %llu %llu %llu, copies %llu %llu %llu; let through by the reach"
                    " (RSX_MV_REACH) %llu, dropped %llu%c",
                    (unsigned long long)s_mv_st.beyond[0][0], (unsigned long long)s_mv_st.beyond[0][1],
                    (unsigned long long)s_mv_st.beyond[0][2], (unsigned long long)s_mv_st.beyond[1][0],
                    (unsigned long long)s_mv_st.beyond[1][1], (unsigned long long)s_mv_st.beyond[1][2], (unsigned long long)s_mv_st.thru,
                    (unsigned long long)s_mv_st.jump, 10);
            memset(s_mv_cm.turn, 0, sizeof s_mv_cm.turn); s_mv_cm.widened = 0;
            s_mv_cm.scenes = s_mv_cm.cuts = s_mv_cm.gaps = 0; s_mv_cm.same_s = s_mv_cm.within_s = s_mv_cm.mag_s = 0.0;
            memset(&s_mv_st, 0, sizeof s_mv_st);
        }
    }
    else {
        mv_cm_reset();
        if (s_mv_have && s_mv_cm.gap < 0xFFFFu) s_mv_cm.gap++;
    }
    s_mv_tab[s_mv_cur].n = s_mv_tab[s_mv_cur].nq = s_mv_tab[s_mv_cur].kn = 0;
}

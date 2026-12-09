/*
 * ps3recomp rsxcore - a batch's 3D scene: its target, its depth and its
 * camera, for the passes that work on the 3D picture (ambient occlusion,
 * temporal anti-aliasing, the upscalers, contact shadows). Nothing here draws.
 *
 * The cameras come from the guest's constants as the draws are recorded
 * (sc_note, for each new constant bank: the banks are GPU memory, slow for
 * the CPU to read). A batch's distinct perspective cameras go in a short
 * list per frame half, as the banks do, and each draw notes its own (cam).
 *
 * scene_pick looks at a batch's draw records after the pre-pass, as aa_pick
 * does:
 *  - T, the scene target: the largest offscreen colour target that the
 *    batch's last draw into the display buffer samples (the display copy's
 *    source), at least a quarter of the display, RGBA8 or FP16;
 *  - the scene: the depth-tested draws into T before that copy, at least
 *    SC_MIN_SCENE of them;
 *  - its depth: the depth surface of the last scene draw that writes depth;
 *  - its camera: c0-c3 of the last opaque scene draw (depth written, no
 *    blend, the same depth surface) whose matrix passes the checks below.
 *
 * The camera. c0-c3 are the clip transform's columns (clip = x*c0 + y*c1 +
 * z*c2 + c3), so its rows are M[r][j] = c[j*4 + r]. A perspective camera's:
 *  - row 3 (w): the camera's forward (a unit vector) and, in w, minus its
 *    place along it; row 3 of a place is its view depth;
 *  - row 2 (z): row 3 times a, less b in w, so the stored depth is
 *    (a - b / view depth) * zs + zo, zs and zo the viewport's z lane (kept in
 *    the bank after the constants);
 *  - rows 0 and 1 (x, y): the lens, at right angles to each other and, but
 *    for the centre's offset (a jitter), to the forward.
 * A matrix that is not like that (a 2D pass, an orthographic shadow view, a
 * view without its projection) is no camera. A batch with no camera gets
 * none of the passes that need one: no lens is guessed.
 *
 * What it gives (SceneCam): the lens fx, fy (NDC across per unit at view
 * depth 1, which is 1 / tan(half the field of view)); cx, cy (the centre's
 * offset in NDC); the view depth of a stored depth d, zk[0] / (zk[1] - d);
 * near and far (the view depths at stored depth 0 and 1; far 0 is at
 * infinity); the camera's place and forward; the clip transform's rows, and
 * the inverse that takes (NDC x, NDC y, stored depth, 1) to a place
 * (homogeneous).
 *
 * RSX_SCENE_LOG=1 (live): a line when the batch's scene changes (its target,
 * its depth, the reason it has none, or the lens, rounded; not the far
 * plane, which the constants' float precision moves by about 0.2% at 3000
 * near 0.1); 2: every presented batch with enough draws. With it off, and
 * no pass asking, no camera is noted and scene_pick is not called.
 *
 * sc_note is the FIFO thread's (vp_record_cb). scene_pick and scene_log are
 * the replay's (rf_vp_pass's thread), as aa_pick, and read the list of their
 * batch's frame half (RfJob's par).
 */

enum { SC_RUN, SC_NO_COPY, SC_SMALL, SC_FORMAT, SC_NO_SCENE, SC_NO_DEPTH, SC_NO_CAMERA };
static const char* const s_sc_why[] = {
    "", "no display copy", "the display copy's source is small", "the scene target is neither RGBA8 nor FP16",
    "no 3D scene", "the scene has no depth surface", "no opaque scene draw's c0-c3 is a perspective camera",
};

#define SC_MIN_SCENE 16   /* depth-tested draws into T that make a 3D frame (as aa_pick's AA_MIN_SCENE) */
#define SC_CAMS 16        /* distinct perspective cameras a batch keeps */

static int zeta_find(u32 off);

/* A camera as its draws were recorded: c0-c3 and the viewport's z lane. */
typedef struct { float c[16]; float zs, zo; } ScCam;
static struct { ScCam cam[2][SC_CAMS]; u32 n[2]; } s_sc_rec;   /* per frame half (vp_parity) */
static u32 s_vcb_cam;   /* bank s_vcb_last's camera: its index + 1 in the batch's list, or 0 */

typedef struct {
    int   t;              /* T's off_rt slot */
    int   z;              /* the scene's depth surface (s_zeta) */
    u32   nscene;         /* depth-tested draws into T before the display copy */
    u32   last;           /* the last of them (op) */
    u32   cam_draw;       /* the draw whose c0-c3 gave the camera (op) */
    u32   w, h;           /* T's host size */
    float fx, fy, cx, cy; /* the lens */
    float zk[2];          /* view depth = zk[0] / (zk[1] - stored depth) */
    float znear, zfar;    /* the view depths at stored depth 0 and 1; zfar 0: at infinity */
    float pos[3], fwd[3]; /* the camera's place and forward */
    float m[16];          /* the clip transform, rows */
    float mi[16];         /* (NDC x, NDC y, stored depth, 1) to a place (homogeneous), rows */
    float c[16];          /* the picked record's c0-c3, as recorded (RSX_AO matches it with RSX_MV's) */
} SceneCam;

static int knob_scene_log(void) { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_SCENE_LOG", 0)); return v; }

static int knob_jitter(void);
static int knob_ao(void);
static int taa_wants(void);   /* (rsxc_taa.inc: TAA needs the cameras) */
static int knob_cs(void);

/* Whether draws note their cameras: some pass or the log wants the scene. */
static int sc_on(void) { return knob_scene_log() > 0 || knob_jitter() > 0 || knob_ao() > 0 || taa_wants() || knob_cs() > 0; }

/* vp_record_cb, for a new bank: its camera's place in this batch's list (+1),
 * or 0 when c0-c3 are plainly no perspective camera (row 3's xyz not a unit
 * vector, or row 2 not along it; scene_camera tests the rest) or the list is
 * full. */
static u32 sc_note(const rsx_state* st)
{
    if (!sc_on()) return 0;
    const float* c = &st->vertex_constants[0][0];
    const float l = c[3] * c[3] + c[7] * c[7] + c[11] * c[11];
    if (!(l > 0.96f && l < 1.04f) || !(c[2] * c[3] + c[6] * c[7] + c[10] * c[11] > 0.0f)) return 0;
    const float zs = st->viewport_scale[2] != 0.0f ? st->viewport_scale[2] : 1.0f;
    const float zo = st->viewport_scale[2] != 0.0f ? st->viewport_offset[2] : 0.0f;
    const u32 p = (u32)s_d3d.vp_parity & 1u;
    ScCam* L = s_sc_rec.cam[p];
    for (u32 i = s_sc_rec.n[p]; i-- > 0; )   /* the newest first: a batch's draws come in runs */
        if (L[i].zs == zs && L[i].zo == zo && !memcmp(L[i].c, c, sizeof L[i].c)) return i + 1;
    if (s_sc_rec.n[p] >= SC_CAMS) return 0;
    ScCam* e = &L[s_sc_rec.n[p]++];
    memcpy(e->c, c, sizeof e->c);
    e->zs = zs; e->zo = zo;
    return s_sc_rec.n[p];
}

/* RSX_CS (rsxc_cs.inc): each new bank's c0-c3 and viewport z lane, kept in
 * CPU memory as sc_note keeps the cameras. cs_begin reads them for the shadow
 * pass's draws. The bank itself is the write-combined upload heap, uncached
 * for the CPU: reading the shadow pass's banks there cost about 2.8 ms a
 * frame on D3D12. An entry counts only when its stamp is its frame half's
 * (cs_bank_get); otherwise cs_begin reads the bank, as before. Made at
 * contact shadows' first bank. */
typedef struct { float c[16]; float zs, zo; u32 stamp; } CsBank;
static struct { CsBank* e[2]; u32 stamp[2]; } s_cs_bank;   /* per frame half (vp_parity) */
static void cs_bank_note(u32 bank, const rsx_state* st)
{
    if (!knob_cs() || bank >= VP_CB_BANKS) return;
    const u32 p = (u32)s_d3d.vp_parity & 1u;
    if (!s_cs_bank.e[p] && !(s_cs_bank.e[p] = (CsBank*)calloc(VP_CB_BANKS, sizeof(CsBank)))) return;
    CsBank* e = &s_cs_bank.e[p][bank];
    memcpy(e->c, &st->vertex_constants[0][0], sizeof e->c);
    e->zs = st->viewport_scale[2] != 0.0f ? st->viewport_scale[2] : 1.0f;   /* (as the bank's z lane) */
    e->zo = st->viewport_scale[2] != 0.0f ? st->viewport_offset[2] : 0.0f;
    e->stamp = s_cs_bank.stamp[p];
}
/* A bank changed after its note (the debug projection fallback): read it. */
static void cs_bank_drop(u32 bank)
{
    const u32 p = (u32)s_d3d.vp_parity & 1u;
    if (s_cs_bank.e[p] && bank < VP_CB_BANKS) s_cs_bank.e[p][bank].stamp = 0;
}
/* Bank `bank` of frame half `par` as noted, or NULL (read the bank). */
static const CsBank* cs_bank_get(u32 bank, u32 par)
{
    const u32 p = par & 1u;
    if (!s_cs_bank.e[p] || bank >= VP_CB_BANKS) return NULL;
    const CsBank* e = &s_cs_bank.e[p][bank];
    return e->stamp && e->stamp == s_cs_bank.stamp[p] ? e : NULL;
}

/* The frame's records end (parity flipped): the next batch's list starts empty. */
static void sc_frame_next(void)
{
    const u32 p = (u32)s_d3d.vp_parity & 1u;
    s_sc_rec.n[p] = 0;
    s_vcb_cam = 0;
    if (!++s_cs_bank.stamp[p]) s_cs_bank.stamp[p] = 1;   /* (this half's noted banks are stale; 0 is never a stamp) */
}

static double sc_dot3(const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* The camera a draw recorded. 1 when its c0-c3 are a perspective camera;
 * sc's camera fields are then set. */
static int scene_camera(const ScCam* rec, SceneCam* sc)
{
    const float* c = rec->c;
    double M[4][4];
    for (int r = 0; r < 4; r++)
        for (int j = 0; j < 4; j++) M[r][j] = c[j * 4 + r];
    const double* f = M[3];
    const double lf = sqrt(sc_dot3(f, f));
    if (!(fabs(lf - 1.0) <= 0.02)) return 0;
    /* rows 0 and 1, less their part along the forward (the centre's offset) */
    double e[2][3], o[2], l[2];
    for (int r = 0; r < 2; r++) {
        o[r] = sc_dot3(M[r], f) / (lf * lf);
        for (int k = 0; k < 3; k++) e[r][k] = M[r][k] - o[r] * f[k];
        l[r] = sqrt(sc_dot3(e[r], e[r]));
        if (!(l[r] > 1e-3) || !(fabs(o[r]) < 0.5)) return 0;
    }
    if (fabs(sc_dot3(e[0], e[1])) > 0.02 * l[0] * l[1]) return 0;
    const double shape = l[1] / l[0];
    if (!(shape > 0.25 && shape < 4.0)) return 0;
    /* row 2 = a x row 3, less b in w */
    const double a = sc_dot3(M[2], f) / (lf * lf);
    double res[3];
    for (int k = 0; k < 3; k++) res[k] = M[2][k] - a * f[k];
    if (!(a > 0.0) || sqrt(sc_dot3(res, res)) > 0.02 * a) return 0;
    const double b = a * M[3][3] - M[2][3];
    if (!(b > 0.0)) return 0;
    const double zs = rec->zs, zo = rec->zo;
    const double k0 = b * zs, k1 = a * zs + zo;
    const double zn = k0 / k1;
    if (!(zn > 1e-4 && zn < 100.0)) return 0;
    const double fd = k1 - 1.0;   /* the far plane's: none (at infinity) when stored depth 1 is never reached */
    double zf = 0.0;
    if (fabs(fd) > 1e-7 * fabs(k1) && k0 / fd > zn) zf = k0 / fd;
    /* the place: rows 0, 1 and 3 give 0 there */
    const double A[3][3] = {{M[0][0], M[0][1], M[0][2]}, {M[1][0], M[1][1], M[1][2]}, {M[3][0], M[3][1], M[3][2]}};
    const double bv[3] = {-M[0][3], -M[1][3], -M[3][3]};
    const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1])
                     - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0])
                     + A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    if (fabs(det) < 1e-12) return 0;
    double P[3];
    for (int k = 0; k < 3; k++) {
        double T[3][3];
        memcpy(T, A, sizeof T);
        for (int r = 0; r < 3; r++) T[r][k] = bv[r];
        P[k] = (T[0][0] * (T[1][1] * T[2][2] - T[1][2] * T[2][1])
              - T[0][1] * (T[1][0] * T[2][2] - T[1][2] * T[2][0])
              + T[0][2] * (T[1][0] * T[2][1] - T[1][1] * T[2][0])) / det;
    }
    float mf[16];
    for (int r = 0; r < 4; r++)
        for (int j = 0; j < 4; j++) mf[r * 4 + j] = (float)M[r][j];
    double Mi[16];
    if (!mv_inv4(mf, Mi)) return 0;
    memcpy(sc->m, mf, sizeof mf);
    memcpy(sc->c, rec->c, sizeof sc->c);
    /* Mi x S, S taking (x, y, d, 1) to (x, y, (d - zo) / zs, 1) */
    for (int r = 0; r < 4; r++) {
        sc->mi[r * 4 + 0] = (float)Mi[r * 4 + 0];
        sc->mi[r * 4 + 1] = (float)Mi[r * 4 + 1];
        sc->mi[r * 4 + 2] = (float)(Mi[r * 4 + 2] / zs);
        sc->mi[r * 4 + 3] = (float)(Mi[r * 4 + 3] - Mi[r * 4 + 2] * zo / zs);
    }
    sc->fx = (float)l[0]; sc->fy = (float)l[1];
    sc->cx = (float)o[0]; sc->cy = (float)o[1];
    sc->zk[0] = (float)k0; sc->zk[1] = (float)k1;
    sc->znear = (float)zn; sc->zfar = (float)zf;
    for (int k = 0; k < 3; k++) { sc->pos[k] = (float)P[k]; sc->fwd[k] = (float)(f[k] / lf); }
    return 1;
}

/* This batch's scene: 1 with sc filled, or 0 with *why set (sc->t is T's
 * slot when there is one). Needs the pre-pass's tex_rt; par is the batch's
 * frame half. */
static int scene_pick(const D3D12DrawRecord* draws, u32 ndraws, u32 par, SceneCam* sc, int* why)
{
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    memset(sc, 0, sizeof *sc);
    sc->t = sc->z = -1;
    int t = -1;
    u32 dc = 0;
    for (u32 d = n; d-- > 0; ) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->rt_off || !(dr->cmask & 7u)) continue;
        u64 best = 0;
        for (int u = 0; u < RSX_FP_UNITS; u++) {
            const int s = dr->tex_rt[u];
            if (s < 0) continue;
            const u64 ar = (u64)s_d3d.off_rt[s].w * s_d3d.off_rt[s].h;
            if (ar > best) { best = ar; t = s; }
        }
        if (t >= 0) { dc = d; break; }
    }
    if (t < 0) { *why = SC_NO_COPY; return 0; }
    sc->t = t;
    const OffRT* T = &s_d3d.off_rt[t];
    if ((u64)T->w * T->h * 4u < (u64)s_d3d.width * s_d3d.height) { *why = SC_SMALL; return 0; }
    if (T->dxgi != GPU_FORMAT_R8G8B8A8_UNORM && T->dxgi != GPU_FORMAT_R16G16B16A16_FLOAT) {
        *why = SC_FORMAT; return 0;
    }
    sc->w = off_rt_own_hw(T); sc->h = off_rt_own_hh(T);
    int zd = -1;
    for (u32 d = 0; d < dc; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->rt_off != T->off || !(dr->depth & 1u)) continue;
        sc->nscene++;
        sc->last = d;
        if (dr->depth & 2u) zd = (int)d;
    }
    if (sc->nscene < SC_MIN_SCENE) { *why = SC_NO_SCENE; return 0; }
    if (zd < 0 || !draws[zd].zfmt || (sc->z = zeta_find(draws[zd].zeta)) < 0) { *why = SC_NO_DEPTH; return 0; }
    const u32 zeta = draws[zd].zeta, nc = s_sc_rec.n[par & 1u];
    u32 tried = 0;   /* the list's cameras already found wanting */
    for (int d = zd; d >= 0; d--) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->cam || dr->cam > nc || (tried >> (dr->cam - 1) & 1u) || !dr->is_vp || dr->is_clear ||
            dr->rt_off != T->off || (dr->depth & 3u) != 3u || dr->blend || !(dr->cmask & 7u) || dr->zeta != zeta)
            continue;
        if (scene_camera(&s_sc_rec.cam[par & 1u][dr->cam - 1], sc)) { sc->cam_draw = (u32)d; return 1; }
        tried |= 1u << (dr->cam - 1);
    }
    *why = SC_NO_CAMERA;
    return 0;
}

/* RSX_SCENE_LOG: the batch's scene, when it changes (1) or every batch (2). */
static void scene_log(const SceneCam* sc, int ok, int why, u32 ndraws)
{
    static u32 key[8];
    static int valid, said;
    const int lv = knob_scene_log();
    if (lv <= 0) { valid = 0; return; }
    const double fovx = ok ? 2.0 * atan(1.0 / sc->fx) * 57.29577951308232 : 0.0;
    const double fovy = ok ? 2.0 * atan(1.0 / sc->fy) * 57.29577951308232 : 0.0;
    const u32 k[8] = {sc->t >= 0 ? s_d3d.off_rt[sc->t].off : 0u, (u32)sc->z, (u32)why,
                      (u32)(fovy * 100.0 + 0.5), ok ? (u32)(sc->fy / sc->fx * 1000.0f + 0.5f) : 0u,
                      ok ? (u32)(sc->znear * 10000.0f + 0.5f) : 0u, ok && sc->zfar > 0.0f ? 1u : 0u,
                      ok ? (u32)((sc->cx + 1.0f) * 10000.0f + 0.5f) ^ (u32)((sc->cy + 1.0f) * 10000.0f + 0.5f) << 16 : 0u};
    if (lv == 1) {
        if (valid && !memcmp(k, key, sizeof k)) return;
        memcpy(key, k, sizeof k);
        valid = 1;
        if (said > 200) return;
        if (said++ == 200) { printf("[SCENE] further changes not logged (RSX_SCENE_LOG=2 logs every batch)\n"); return; }
    }
    if (!ok) {
        printf("[SCENE] none (%u ops): %s\n", ndraws, s_sc_why[why]);
        return;
    }
    char far_s[32];
    if (sc->zfar > 0.0f) snprintf(far_s, sizeof far_s, "%.1f", sc->zfar);
    else snprintf(far_s, sizeof far_s, "at infinity");
    printf("[SCENE] T=0x%08X %ux%u, depth slot %d, %u scene draws (last op %u of %u), camera from op %u: "
           "FOV %.3f x %.3f degrees (shape %.4f, T's %.4f), centre %+.5f %+.5f, near %.4f, far %s, "
           "depth = %.6g / (%.6g - d), at (%.2f %.2f %.2f) facing (%.3f %.3f %.3f)\n",
           s_d3d.off_rt[sc->t].off, sc->w, sc->h, sc->z, sc->nscene, sc->last, ndraws, sc->cam_draw, fovx, fovy,
           sc->fy / sc->fx, sc->h ? (double)sc->w / sc->h : 0.0, sc->cx, sc->cy, sc->znear, far_s, sc->zk[0],
           sc->zk[1], sc->pos[0], sc->pos[1], sc->pos[2], sc->fwd[0], sc->fwd[1], sc->fwd[2]);
}

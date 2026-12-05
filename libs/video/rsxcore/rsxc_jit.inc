/*
 * ps3recomp rsxcore - RSX_JITTER: the scene drawn a fraction of a pixel off,
 * a different fraction each frame, for a temporal pass (TAA, an upscaler) to
 * gather into more than one sample a pixel.
 *
 * Each batch with a scene (scene_pick) takes the next point of a Halton(2,3)
 * sequence, centred on the pixel: an offset (ox, oy) in T's host pixels, each
 * in [-0.5, 0.5), x right and y down. The scene's draws are moved by it in
 * clip space: their bank's posoffset x and y lanes (vpx[4], vpx[5], otherwise
 * 0) get it in NDC, which the vertex epilogue adds times w
 * (pos.xy += w * offset), so a point moves by the same part of a pixel at any
 * depth. The c0-c3 the camera is read from stay as the guest wrote them.
 * A draw's twin bank (RSX_MV) gets the same offset, so a matched draw's
 * velocity leaves the jitter out; a reader of the far fill (MV_UNSET) takes
 * the batch's offset (RfJob jit) out itself.
 *
 * The scene's draws are those whose vertex program reads c0-c3, with a camera
 * (dr->cam) of the scene camera's shape (within 1%), drawn into T or, with no
 * colour written, into T's depth. Shadow maps, reflections, the menus'
 * cameras and the passes over the whole target are not. A bank such a draw
 * shares with one that is not (VP_CB_REUSE: the next draw has the same
 * constants) is left as it is and counted, and so is a draw whose viewport is
 * not all of T.
 *
 * On the FIFO thread, after the pre-pass (tex_rt) and before the hand-off:
 * the batch's banks (s_rf_par's half) are not on the GPU yet. They are
 * write-combined memory: written here, never read.
 *
 * RSX_JITTER=<phases> (live; 0 off, the default; 1 = 8; else 2..64): the
 * sequence's length. RSX_JITTER_TEST="ox,oy" (live, tests): no offset and
 * that one, by turns, instead. RSX_JITTER_LOG=1 (live): a line at the first batch
 * and every 300th after, with the counts since the last line.
 */

#define JIT_LOG_EVERY 300u

static int taa_wants(void);   /* (rsxc_taa.inc: RSX_AA=3 turns the jitter on, 8 phases, unless RSX_JITTER is set) */
static u32 up_phases(u32 w, u32 h);   /* (rsxc_up.inc: while upscaling with FSR or DLSS, FSR's phase count) */
static int knob_jitter(void)
{
    static int v = -1;
    PS3_KNOB(v, getenv("RSX_JITTER") && *getenv("RSX_JITTER") ? ps3_env_int("RSX_JITTER", 0) : taa_wants() ? 8 : 0);
    return v;
}

static struct {
    u32   i;                 /* sequence points taken */
    float px[2];             /* the last batch's offset (T host pixels); 0 0: none */
    u32   batches, none, draws, banks, twins, mixed, mixed_d, part, shape;   /* RSX_JITTER_LOG */
    u32   flips;             /* guest flips in the command stream (d3d12_fifo_flip) */
    u32   lflip;             /* flips at the last batch with a scene */
    int   lheld;             /* the last batch with a scene kept the offset before it (RSX_JITTER_FLIP) */
    u32   again, unseen;     /* RSX_JITTER_LOG: batches with a scene in a flip that already had one; flips with none */
} s_jit;

/* RSX_JITTER_FLIP (live; 0, the default: a step a batch with a scene): a second batch with a scene in the same
 * guest flip keeps the first one's offset, so a drawn frame is one point of the sequence however it is split.
 * Only one batch in a row keeps it: with no flips in the stream to count, the sequence still moves. */
static int jit_flip_on(void)
{
    static int v = -1;
    PS3_KNOB(v, ps3_env_int("RSX_JITTER_FLIP", 0));
    return v;
}

/* This batch's banks: 1 a scene draw's, 2 another draw's, 4 moved, 8 its twin moved,
 * 16 counted as shared. */
static u8 s_jit_bank[VP_CB_BANKS];

/* The radical inverse of i in base b. */
static float jit_halton(u32 i, u32 b)
{
    float f = 1.0f, r = 0.0f;
    while (i) { f /= (float)b; r += f * (float)(i % b); i /= b; }
    return r;
}

static int jit_reads_c03(const D3D12DrawRecord* dr)
{
    return (dr->vs_idx >= 0 && dr->vs_idx < s_d3d.vp_vs_n) ? s_d3d.vp_vs[dr->vs_idx].uses_c03
                                                           : s_d3d.vp_uses_c03;
}

/* VP_CB_REUSE while the jitter is on: a draw binds the last bank only when it
 * goes to the same target and its vertex program reads c0-c3 as the bank's
 * maker's did. A pass over a whole target right after the scene's last draws
 * (the same constants, another program) then gets a bank of its own, left
 * unmoved, and the scene's draws keep theirs. 0 while the jitter is off: the
 * banks are as before. */
static u64 s_vcb_jk;
static u64 jit_bank_key(const D3D12DrawRecord* dr)
{
    if (knob_jitter() <= 0 || !dr) return 0;
    return (u64)dr->rt_off << 1 | (u64)(jit_reads_c03(dr) != 0);
}

static void jit_log(const SceneCam* sc)
{
    static int lv = -1;
    PS3_KNOB(lv, ps3_env_int("RSX_JITTER_LOG", 0));
    if (lv <= 0 || (s_jit.batches != 1u && s_jit.batches % JIT_LOG_EVERY)) return;
    fprintf(stderr, "[JIT] batch %u: (%+.3f, %+.3f) px on %ux%u; moved %u draws in %u banks (%u twins); "
                    "left: %u shared banks (%u draws), %u part-viewport, %u other shape; %u batches with no scene; "
            "%u flips with a scene twice, %u flips with none%c",
            s_jit.batches, s_jit.px[0], s_jit.px[1], sc->w, sc->h, s_jit.draws, s_jit.banks, s_jit.twins,
            s_jit.mixed, s_jit.mixed_d, s_jit.part, s_jit.shape, s_jit.none, s_jit.again, s_jit.unseen, 10);
    s_jit.again = s_jit.unseen = 0;
    s_jit.draws = s_jit.banks = s_jit.twins = s_jit.mixed = s_jit.mixed_d = s_jit.part = s_jit.shape = 0;
    s_jit.none = 0;
}

/* The batch's jitter: its scene's draws moved, s_jit.px set (0 0 when none). */
static void jit_apply(const D3D12DrawRecord* draws, u32 ndraws, u32 par)
{
    s_jit.px[0] = s_jit.px[1] = 0.0f;
    const int ph = knob_jitter();
    static int zoom = -1;
    PS3_KNOB(zoom, getenv("DBG_ZOOM") ? 1 : 0);   /* (its own use of the lanes) */
    if (ph <= 0 || zoom) return;
    SceneCam sc;
    int why = SC_RUN;
    if (!scene_pick(draws, ndraws, par, &sc, &why)) { s_jit.none++; return; }
    s_jit.batches++;
    int hold = 0;   /* RSX_JITTER_FLIP: this batch keeps the last offset */
    { const u32 fl = s_jit.flips;
      if (s_jit.batches > 1u) {
          if (fl == s_jit.lflip) { s_jit.again++; hold = jit_flip_on() && !s_jit.lheld && s_jit.i > 0u; }
          else s_jit.unseen += fl - s_jit.lflip - 1u;
      }
      s_jit.lflip = fl; s_jit.lheld = hold; }
    const OffRT* T = &s_d3d.off_rt[sc.t];
    const u32 thw = off_rt_own_hw(T), thh = off_rt_own_hh(T);   /* (the scene's, not T''s) */
    if (!thw || !thh) return;
    const u32 n = ndraws < MAX_DRAWS ? ndraws : MAX_DRAWS;
    const u32 nc = s_sc_rec.n[par & 1u], zeta = draws[sc.cam_draw].zeta;
    const float shape = sc.fy / sc.fx;

    float o[2];
    { static const char* te;
      double a = 0.0, b = 0.0;
      PS3_KNOB(te, getenv("RSX_JITTER_TEST"));
      if (te && sscanf(te, "%lf,%lf", &a, &b) == 2) {   /* the centre, then (a, b), by turns */
          const int on = (int)(s_jit.i++ & 1u);
          o[0] = on ? (float)a : 0.0f; o[1] = on ? (float)b : 0.0f;
      }
      else {
          u32 len = ph == 1 ? 8u : (u32)(ph > 64 ? 64 : ph < 2 ? 2 : ph);
          { static const char* ej; PS3_KNOB(ej, getenv("RSX_JITTER"));
            const u32 up = ej && *ej ? 0u : up_phases(thw, thh);   /* RSX_UPSCALE: FSR's length (rsxc_up.inc) */
            if (up) len = up; }
          const u32 k = (hold ? s_jit.i - 1u : s_jit.i++) % len + 1u;   /* (point 0 is the centre: skipped) */
          o[0] = jit_halton(k, 2u) - 0.5f;
          o[1] = jit_halton(k, 3u) - 0.5f;
      } }
    const float jx = 2.0f * o[0] / (float)thw, jy = -2.0f * o[1] / (float)thh;

    u8 camok[SC_CAMS] = {0};   /* 0 not tested yet, 1 the scene's shape, 2 another */
    for (u32 d = 0; d < n; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->vcb_slot >= VP_CB_BANKS) continue;
        u8 want = 2;
        if (dr->cam && dr->cam <= nc && jit_reads_c03(dr) &&
            (dr->rt_off == T->off || (!(dr->cmask & 0xFu) && dr->zeta == zeta))) {
            u8* k = &camok[dr->cam - 1];
            if (!*k) {
                SceneCam c2;
                *k = (scene_camera(&s_sc_rec.cam[par & 1u][dr->cam - 1], &c2) &&
                      fabsf(c2.fy / c2.fx - shape) < 0.01f * shape) ? 1 : 2;
            }
            if (*k != 1) s_jit.shape++;
            else if (dr->vp_w && (dr->vp_x || dr->vp_y || dr->vp_w != T->w || dr->vp_h != T->h)) s_jit.part++;
            else want = 1;
        }
        s_jit_bank[dr->vcb_slot] |= want;
    }
    for (u32 d = 0; d < n; d++) {
        const D3D12DrawRecord* dr = &draws[d];
        if (!dr->is_vp || dr->is_clear || dr->vcb_slot >= VP_CB_BANKS) continue;
        u8* f = &s_jit_bank[dr->vcb_slot];
        if ((*f & 3u) == 3u) {
            s_jit.mixed_d++;
            if (!(*f & 16u)) { *f |= 16u; s_jit.mixed++; }
            static int lv = -1, said;
            PS3_KNOB(lv, ps3_env_int("RSX_JITTER_LOG", 0));
            if (lv >= 2 && said < 60) { said++;   /* RSX_JITTER_LOG=2: the first shared banks' draws */
                fprintf(stderr, "[JIT] shared bank %u: draw %u/%u rt %s cam %u%s c03 %d cmask %X zeta %s depth %X "
                                "blend %d vp %u,%u %ux%u verts %u mv %u%c",
                        dr->vcb_slot, d, n, dr->rt_off == T->off ? "T" : dr->rt_off ? "other" : "display", dr->cam,
                        dr->cam && dr->cam <= nc ? (camok[dr->cam - 1] == 1 ? "(scene)" :
                                                    camok[dr->cam - 1] == 2 ? "(other)" : "(-)") : "",
                        jit_reads_c03(dr), dr->cmask, dr->zeta == zeta ? "T's" : "other", dr->depth, dr->blend,
                        dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, dr->vertex_count, dr->mv, 10);
            }
            continue;
        }
        if (*f != 1u && !(*f & 4u)) continue;
        if (!(*f & 4u)) {
            float* x = (float*)(vpcb_ptr(dr->vcb_slot, par) + RSX_MAX_VERTEX_CONSTANTS * 16);
            x[4] = jx; x[5] = jy;
            *f |= 4u;
            s_jit.banks++;
        }
        if ((dr->mv & 1u) && !(*f & 8u) && dr->vcb_slot + 1u < VP_CB_BANKS) {
            float* x = (float*)(vpcb_ptr(dr->vcb_slot + 1u, par) + RSX_MAX_VERTEX_CONSTANTS * 16);
            x[4] = jx; x[5] = jy;
            *f |= 8u;
            s_jit.twins++;
        }
        s_jit.draws++;
    }
    for (u32 d = 0; d < n; d++)
        if (draws[d].vcb_slot < VP_CB_BANKS) s_jit_bank[draws[d].vcb_slot] = 0;
    s_jit.px[0] = o[0]; s_jit.px[1] = o[1];
    jit_log(&sc);
}

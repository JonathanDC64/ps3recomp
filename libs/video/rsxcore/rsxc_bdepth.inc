/* -------------------------------------------------------------------------
 * RSX_BLEND_DEPTH=1 (live, default 0): soft edges give their depth to the
 * passes that read the depth buffer.
 *
 * A title draws hair and similar edges in two passes: the solid part with
 * depth writes on, then the soft part blended, with depth writes off and the
 * alpha test on. The depth buffer then holds what is behind the soft part,
 * and a later pass that reads it takes the edge for what is behind it.
 * Demon's Souls's depth of field makes its mask from the scene depth (fp
 * 0xB41501, the alpha of the scene target), so a ponytail against the sky
 * gets the sky's far blur.
 *
 * With this on, the soft draws are noted as they are recorded. When a later
 * draw samples their depth surface, depth-only copies of them are recorded
 * first: the same vertices, constants, textures and alpha test, no colour, no
 * blend, depth writes on. The colours of the soft draws and of every draw
 * between them and the copies are the title's; only the depth the later
 * passes read changes. Every later reader of that depth sees the edges: the
 * depth of field mask, and soft particles drawn after them. (Writing depth in
 * the soft draws themselves would change how the layers of hair and the
 * particles drawn after them cover each other.)
 *
 * The copies share their original's constant blocks, so an occlusion query
 * matched by those blocks counts both (only the sun probe counts, and a
 * strand of hair in front of the sun counts twice).
 *
 * Which draws: blended, depth test on, depth writes off, alpha test on, and
 * a fragment program the same batch drew before as a solid surface (blend
 * off, depth writes on). Smoke, sparks and glow are drawn by blended programs
 * only and are left alone: smoke that wrote depth would leave the scenery
 * behind it unblurred.
 *
 * The copies take the original's constant blocks (cb_slot, vcb_slot), so a
 * copy sits at a record index whose own blocks are not used. Copies go before
 * the draw that samples the surface: the trigger is moved up by their number
 * once it is recorded, the last record of the batch as before.
 * -----------------------------------------------------------------------*/
#define BD_FP 64    /* solid programs noted per batch */
#define BD_Q  256   /* soft draws waiting for their copies */
static struct {
    u32 fp[BD_FP];
    int nfp;
    u32 q[BD_Q];    /* their record indices */
    int nq;
    u32 zeta;       /* their depth surface */
    u32 logged;     /* RSX_BLEND_DEPTH_LOG: the last count logged */
} s_bd;

static int bd_on(void)
{
    static int on = 0;
    PS3_KNOB(on, ps3_env_int("RSX_BLEND_DEPTH", 0) != 0);
    return on;
}

/* A new batch (render_frame resets the records). */
static void bd_reset(void)
{
    s_bd.nfp = 0;
    s_bd.nq = 0;
}

static int bd_solid(u32 fp)
{
    for (int i = 0; i < s_bd.nfp; i++)
        if (s_bd.fp[i] == fp) return 1;
    return 0;
}

/* Record i (the one being recorded) samples depth surface z. */
static int bd_samples(const D3D12DrawRecord* dr, u32 z)
{
    for (int u = 0; u < RSX_FP_UNITS; u++)
        if (dr->tex[u].set && dr->tex[u].raw == z) return 1;
    return 0;
}

/* The copies of the waiting draws, before the record being recorded (index
 * draw_count, not counted yet). A clear of their surface since the first of
 * them drops them: their depth would land on the cleared buffer. */
static void bd_copy(void)
{
    static int lg = -1;
    const u32 i = s_d3d.draw_count, n = (u32)s_bd.nq;
    s_bd.nq = 0;
    if (i + n + 1u > MAX_DRAWS) return;
    for (u32 k = s_bd.q[0] + 1u; k < i; k++) {
        const D3D12DrawRecord* c = &s_d3d.draws[k];
        if (c->is_clear && c->zeta == s_bd.zeta && (c->clr_flags & 3u)) return;
    }
    s_d3d.draws[i + n] = s_d3d.draws[i];
    for (u32 k = 0; k < n; k++) {
        D3D12DrawRecord* c = &s_d3d.draws[i + k];
        *c = s_d3d.draws[s_bd.q[k]];
        c->blend = 0;
        c->blend_key = 0;
        c->cmask = 0;           /* (a depth-only pass: rsxc_pipeline honours a 0 mask) */
        c->depth |= 2u;
        c->mv = c->mv_key = 0;
    }
    s_d3d.draw_count += n;
    PS3_KNOB(lg, ps3_env_int("RSX_BLEND_DEPTH_LOG", 0));
    if (lg && n != s_bd.logged) {
        s_bd.logged = n;
        fprintf(stderr, "[BLEND_DEPTH] %u copies before op %u (fp %X)%c", n, i + n,
                s_d3d.draws[i + n].fp_addr, 10);
    }
}

/* Each VP draw, recorded but not counted yet (dr = draws[draw_count]). The
 * caller counts draws[draw_count] after this, and does not use dr again. */
static void bd_note(D3D12DrawRecord* dr)
{
    if (!bd_on() || dr->is_clear || !dr->fp_addr) return;
    if (s_bd.nq && bd_samples(dr, s_bd.zeta)) {
        bd_copy();
        dr = &s_d3d.draws[s_d3d.draw_count];   /* (it may have moved up) */
    }
    if (!dr->blend && (dr->depth & 3u) == 3u) {
        if (s_bd.nfp < BD_FP && !bd_solid(dr->fp_addr)) s_bd.fp[s_bd.nfp++] = dr->fp_addr;
        return;
    }
    if (!dr->blend || (dr->depth & 3u) != 1u || !((dr->alpha_ctl >> 16) & 1u) || !dr->zfmt) return;
    if (!bd_solid(dr->fp_addr)) return;
    if (s_bd.nq && dr->zeta != s_bd.zeta) s_bd.nq = 0;   /* (another surface: the old ones' reader never came) */
    if (s_bd.nq == BD_Q) return;
    s_bd.zeta = dr->zeta;
    s_bd.q[s_bd.nq++] = s_d3d.draw_count;
}

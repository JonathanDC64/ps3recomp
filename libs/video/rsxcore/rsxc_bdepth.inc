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
 * passes read changes. (Writing depth in the soft draws themselves would
 * change how the layers of hair and the particles drawn after them cover each
 * other.)
 *
 * RSX_BLEND_DEPTH_FP=<hex fp>[,...] (live; the port names Demon's Souls's
 * depth of field mask, 0xB41501): the copies go before the first later draw
 * of one of these programs that samples the surface, so the readers before
 * it see the depth the title wrote. Demon's Souls's light shafts (0x01584081)
 * and two more of its effects read the scene depth after the hair and before
 * the mask; with the copies before them they read the edges' depth too, which
 * the title never gives them (a report: the tutorial's light shafts showed
 * only with Sharp hair on). Unset: the first later draw of any program that
 * samples it.
 *
 * Which draws: blended, depth test on, depth writes off, alpha test on, and
 * a fragment program the same batch drew before as a solid surface (blend
 * off, depth writes on; s_solid_fp, rsxc_mv.inc). Smoke, sparks and glow are
 * drawn by blended programs only and are left alone: smoke that wrote depth
 * would leave the scenery behind it unblurred.
 *
 * RSX_BLEND_DEPTH_ALPHA=<0..255> (live, default 128): a copy writes depth only
 * where the soft draw's alpha is above this, so only where it covers more of
 * what is behind it than it lets through. A map's programs serve solid walls
 * and see-through cards alike, so a faint card (a beam of light, dust) drawn
 * with one passed the test above; with the title's own alpha test (above 0)
 * its faintest texels gave their depth, and what stood behind the card took
 * its distance in the depth of field's mask. Hair is drawn in one blended
 * pass whose program the body's solid parts share, so the mesh cannot tell
 * them apart (measured: no soft draw's mesh was drawn solid); the strands'
 * alpha can. 0, or a title test that asks as much: the title's own test.
 *
 * The copies take the original's constant blocks (cb_slot, vcb_slot), so a
 * copy sits at a record index whose own blocks are not used; one that asks
 * more alpha than the title gets its own b1 block (cb_slot), a copy of the
 * original's with the alpha test raised, at a record index the reader leaves
 * free (bd_copy_alpha). An occlusion query counts a copy as the original
 * when it shares its block (only the sun probe counts, and a strand of hair
 * in front of the sun counts twice), as the reader when it has its own.
 * Copies go before the draw that samples the surface: the trigger is moved
 * up by their number once it is recorded, the last record of the batch as
 * before.
 * -----------------------------------------------------------------------*/
#define BD_Q  256   /* soft draws waiting for their copies */
#define BD_FP_MAX 8 /* RSX_BLEND_DEPTH_FP's programs */
static struct {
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

static int bd_alpha(void)
{
    static int a = 128;
    PS3_KNOB(a, ps3_env_int("RSX_BLEND_DEPTH_ALPHA", 128));
    return a < 0 ? 0 : a > 255 ? 255 : a;
}

/* A new batch (render_frame resets the records). */
static void bd_reset(void)
{
    s_bd.nq = 0;
    solid_fp_reset();
}

/* 1 if program fp's draws get the copies before them (RSX_BLEND_DEPTH_FP;
 * unset: every program's). */
static int bd_reader(u32 fp)
{
    static u32 s_fp[BD_FP_MAX];
    static int n;
    static unsigned gen;
    if (gen != ps3_env_gen) {
        gen = ps3_env_gen;
        n = 0;
        const char* e = getenv("RSX_BLEND_DEPTH_FP");
        while (e && *e && n < BD_FP_MAX) {
            char* end = NULL;
            const unsigned long v = strtoul(e, &end, 16);
            if (end == e) break;
            if (v) s_fp[n++] = (u32)v;
            e = end;
            while (*e == ',' || *e == ' ') e++;
        }
    }
    if (!n) return 1;
    for (int i = 0; i < n; i++) if (s_fp[i] == fp) return 1;
    return 0;
}

/* Record i (the one being recorded) samples depth surface z. */
static int bd_samples(const D3D12DrawRecord* dr, u32 z)
{
    for (int u = 0; u < RSX_FP_UNITS; u++)
        if (dr->tex[u].set && dr->tex[u].raw == z) return 1;
    return 0;
}

/* Copy c's alpha test to RSX_BLEND_DEPTH_ALPHA when that asks more than the
 * title's "above ref": its own b1 block at record index `slot` (free: see
 * bd_copy), the original's with the test raised. Left on the original's
 * block when the title's test asks as much, is another test, or a block
 * cannot be had. */
static void bd_copy_alpha(D3D12DrawRecord* c, u32 slot)
{
    const u32 want = (u32)bd_alpha(), func = (c->alpha_ctl >> 8) & 0xFFu;
    if (want <= (c->alpha_ctl & 0xFFu) || (func != 4u && func != 6u)) return;   /* (GREATER, GEQUAL) */
    const u32 par = (u32)s_d3d.vp_parity;
    if (c->cb_slot >= MAX_DRAWS || slot >= MAX_DRAWS ||
        (c->cb_slot >> VP_FPCB_CHUNK_SHIFT) >= s_fpcb_hi || !fpcb_fit(slot)) return;
    u8* b = fpcb_ptr(slot, par);
    memcpy(b, fpcb_ptr(c->cb_slot, par), VP_FPCB_STRIDE);
    float* at = (float*)b + FPCB_ALPHA * 4;
    at[1] = (float)want / 255.0f;
    at[2] = 4.0f;   /* GREATER */
    s_fpk_n[slot] = s_fpk_n[c->cb_slot];
    late_note(slot, c);
    c->alpha_ctl = (c->alpha_ctl & ~0xFFFFu) | (4u << 8) | want;
    c->cb_slot = slot;
}

/* The copies of the waiting draws, before the record being recorded (index
 * draw_count, not counted yet). A clear of their surface since the first of
 * them drops them: their depth would land on the cleared buffer. The reader
 * keeps its block (cb_slot i) and the next record takes i + n + 1, so
 * records i + 1 .. i + n have none: copy k may take i + 1 + k. */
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
        bd_copy_alpha(c, i + 1u + k);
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
 * caller counts draws[draw_count] after this, and does not use dr again.
 * Notes the batch's solid programs (s_solid_fp) with the knob off too:
 * RSX_MV_BLEND reads them. */
static void bd_note(D3D12DrawRecord* dr)
{
    if (dr->is_clear || !dr->fp_addr) return;
    if (!bd_on()) { solid_fp_note(dr); return; }
    if (s_bd.nq && bd_samples(dr, s_bd.zeta) && bd_reader(dr->fp_addr)) {
        bd_copy();
        dr = &s_d3d.draws[s_d3d.draw_count];   /* (it may have moved up) */
    }
    if (!dr->blend && (dr->depth & 3u) == 3u) { solid_fp_note(dr); return; }
    if (!dr->blend || (dr->depth & 3u) != 1u || !((dr->alpha_ctl >> 16) & 1u) || !dr->zfmt) return;
    if (!solid_fp_has(dr->fp_addr)) return;
    {
        /* RSX_BLEND_DEPTH_LOG=2: each kind of soft draw (program, blend, alpha test), once */
        static int lg = -1;
        PS3_KNOB(lg, ps3_env_int("RSX_BLEND_DEPTH_LOG", 0));
        static u32 seen[64][3];
        static int ns;
        int f = lg < 2 || ns == 64;
        for (int j = 0; j < ns && !f; j++)
            f = seen[j][0] == dr->fp_addr && seen[j][1] == dr->blend_key && seen[j][2] == dr->alpha_ctl;
        if (!f) {
            seen[ns][0] = dr->fp_addr; seen[ns][1] = dr->blend_key; seen[ns][2] = dr->alpha_ctl;
            ns++;
            fprintf(stderr, "[BLEND_DEPTH] soft draw: fp %X blend %X alpha test %X, %u vertices, vp %d (op %u)%c",
                    dr->fp_addr, dr->blend_key, dr->alpha_ctl, dr->vertex_count, (int)dr->vs_idx,
                    s_d3d.draw_count, 10);
        }
    }
    if (s_bd.nq && dr->zeta != s_bd.zeta) s_bd.nq = 0;   /* (another surface: the old ones' reader never came) */
    if (s_bd.nq == BD_Q) return;
    s_bd.zeta = dr->zeta;
    s_bd.q[s_bd.nq++] = s_d3d.draw_count;
}

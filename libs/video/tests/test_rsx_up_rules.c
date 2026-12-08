/* RSX_UPSCALE's rules and the upscaler and frame generation rules (rsxc_up_rules.h). The window-resize rules: when a
 * batch waits for the render targets, which pairs of sizes an upscaler is asked for, and the [UPSCALE] line that says
 * DLSS is back. The upscaler and frame generation rules: which AA engine runs, which frame generation engine makes
 * frames and why not, for every pairing of the AA choice, the Upscaler's scale, the frame generation engine and
 * whether HDR output blocks it (and the renderer, a failed upscaler, the display and the cap). The rows, the counter's
 * FG line and the [FG] log all read these answers, so a pairing that breaks fails here. No renderer or GPU.
 *   cmake --build build --target test_rsx_up_rules && ctest --test-dir build -R rsx_up_rules
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "rsxc_up_rules.h"

static UprIn base(int aa, int fg)
{
    UprIn in;
    memset(&in, 0, sizeof in);
    in.aa = aa;
    in.fg = fg;
    in.dlss_backend = 1;
    in.fg_gpu = 1;
    in.fg_files = 1;
    in.fg_most = 4;
    in.refresh_mhz = 144000;
    return in;
}

/* the counter's line for an answer, as rsxc_fg_counter_line makes it */
static const char* counter(const UprIn* in, const UprOut* o, int base_fps)
{
    static char line[64];
    const int maker = in->fg == FG_MAKER_FSR || in->fg == FG_MAKER_DLSS ? in->fg : 0;
    if (!fg_counter_text(line, sizeof line, maker, maker ? o->fg_why : FG_WHY_NONE, o->fg_mult, base_fps, in->refresh_mhz))
        line[0] = 0;
    return line;
}

/* The rules as the docs say them, written out apart from rsxc_up_rules.h, for the sweep. */
static void expect(const UprIn* in, UprOut* e)
{
    memset(e, 0, sizeof *e);
    const int aa = in->aa >= 1 && in->aa <= 5 ? in->aa : 0;
    const int named_up = aa == 4 || aa == 5;
    e->up_why = !named_up ? 0 : aa == 5 && !in->dlss_backend ? UP_WHY_BACKEND : in->up_fail;
    e->aa_run = named_up && e->up_why ? 3 : aa;
    e->upscale = in->scale_pct > 0 && in->scale_pct < 100 && (e->aa_run == 3 || e->aa_run == 4 || e->aa_run == 5);
    /* (DLSS's floor goes with the choice on a renderer that has DLSS, running or not: the renderer keeps the scale for
     * TAA in its place) */
    e->scale_pct = e->upscale ? (aa == 5 && in->dlss_backend && in->scale_pct < 33 ? 33 : in->scale_pct < 25 ? 25 : in->scale_pct) : 100;
    e->dlaa = e->aa_run == 5 && !e->upscale;
    if (in->fg != 1 && in->fg != 2) return;
    if ((in->fg == 2 && !in->dlss_backend) || !in->fg_gpu || !in->fg_files || in->fg_fail) {
        e->fg_why = FG_WHY_ENGINE;
        return;
    }
    if (in->hdr_blocks) { e->fg_why = FG_WHY_HDR; return; }
    int mult;
    if (in->fg_mult >= 2) {
        const int most = in->fg == 1 ? 2 : in->fg_most < 2 ? 2 : in->fg_most;
        mult = in->fg_mult > most ? most : in->fg_mult;
    } else if (in->cap_mhz <= 0) {
        mult = in->refresh_mhz >= 119403 ? 2 : 0;   /* (120 Hz less 0.5%: 119.88 Hz counts as 120) */
    } else {
        mult = in->cap_mhz * 2 <= in->refresh_mhz * 1.005 ? 2 : 0;
        if (in->fg == 2 && in->cap_mhz >= 45000)
            for (int m = in->fg_most; m > 2; m--)
                if (in->cap_mhz * (double)m <= in->refresh_mhz * 1.005) { mult = m; break; }
    }
    if (mult < 2) { e->fg_why = FG_WHY_PAST_DISPLAY; return; }
    const int takes = in->fg == 1 ? (aa == 3 || aa == 4 || aa == 5) : (aa == 4 || aa == 5);
    if (!takes) { e->fg_why = FG_WHY_NO_AA; return; }
    if (in->fg == 2 && e->aa_run == 3) { e->fg_why = FG_WHY_NO_INPUTS; return; }
    e->fg_run = in->fg;
    e->fg_mult = mult;
}

static int same(const UprOut* a, const UprOut* b)
{
    return a->aa_run == b->aa_run && a->up_why == b->up_why && a->upscale == b->upscale &&
           a->scale_pct == b->scale_pct && a->dlaa == b->dlaa && a->fg_run == b->fg_run && a->fg_why == b->fg_why &&
           a->fg_mult == b->fg_mult;
}

/* Every AA x scale x FG engine x HDR-blocks pairing, on renderers with and without DLSS, a failed upscaler, two displays
 * and caps. */
static int sweep(void)
{
    static const int scales[] = {0, 20, 30, 67, 100};
    static const int fails[] = {UP_WHY_NONE, UP_WHY_FILES, UP_WHY_GPU, UP_WHY_START};
    static const int hz[] = {60000, 119402, 119403, 144000};
    static const int caps[] = {0, 29970, 59940};
    static const int mults[] = {0, 2, 4};
    static const int mosts[] = {2, 4, 6};
    int n = 0, bad = 0;
    for (int aa = -1; aa <= 6; aa++)
    for (unsigned si = 0; si < sizeof scales / sizeof *scales; si++)
    for (int fg = 0; fg <= 2; fg++)
    for (int hdr = 0; hdr <= 1; hdr++)
    for (int dlss_be = 0; dlss_be <= 1; dlss_be++)
    for (unsigned fi = 0; fi < sizeof fails / sizeof *fails; fi++)
    for (unsigned hi = 0; hi < sizeof hz / sizeof *hz; hi++)
    for (unsigned ci = 0; ci < sizeof caps / sizeof *caps; ci++)
    for (unsigned mi = 0; mi < sizeof mults / sizeof *mults; mi++)
    for (unsigned oi = 0; oi < sizeof mosts / sizeof *mosts; oi++)
    for (int ready = 0; ready <= 7; ready++) {   /* (bits: files, GPU, started) */
        UprIn in = base(aa, fg);
        in.scale_pct = scales[si];
        in.hdr_blocks = hdr;
        in.dlss_backend = dlss_be;
        in.up_fail = fails[fi];
        in.refresh_mhz = hz[hi];
        in.cap_mhz = caps[ci];
        in.fg_mult = mults[mi];
        in.fg_files = ready & 1;
        in.fg_gpu = (ready >> 1) & 1;
        in.fg_fail = !((ready >> 2) & 1);
        in.fg_most = mosts[oi];
        const UprOut o = upr_decide(&in);
        UprOut e;
        expect(&in, &e);
        n++;
        if (!same(&o, &e)) {
            if (bad++ < 10)
                printf("pairing aa %d scale %d fg %d hdr %d dlss_be %d fail %d hz %d cap %d mult %d files %d: "
                       "got run %d why %d up %d pct %d dlaa %d fg %d/%d x%d, want run %d why %d up %d pct %d dlaa %d fg %d/%d x%d\n",
                       aa, in.scale_pct, fg, hdr, dlss_be, in.up_fail, in.refresh_mhz, in.cap_mhz, in.fg_mult, ready,
                       o.aa_run, o.up_why, o.upscale, o.scale_pct, o.dlaa, o.fg_run, o.fg_why, o.fg_mult,
                       e.aa_run, e.up_why, e.upscale, e.scale_pct, e.dlaa, e.fg_run, e.fg_why, e.fg_mult);
        }
        /* what every reader takes from an answer holds together */
        assert(o.fg_run == FG_MAKER_NONE || o.fg_why == FG_WHY_NONE);
        assert(o.fg_run == FG_MAKER_NONE || o.fg_mult >= 2);
        assert(fg == 0 ? o.fg_why == FG_WHY_NONE && o.fg_run == 0 : o.fg_run == fg || o.fg_why != FG_WHY_NONE);
        assert(o.up_why == UP_WHY_NONE || o.aa_run == UPR_AA_TAA);
        assert(o.up_why == UP_WHY_NONE || upr_why_text(o.up_why)[0]);
        assert(o.fg_why == FG_WHY_NONE || fg_why_text(o.fg_why)[0]);
        const char* line = counter(&in, &o, 60);
        assert(fg == 0 ? !line[0] : line[0] != 0);   /* the counter has a line exactly when frame generation is asked for */
        assert(!o.fg_run || !strncmp(line, "Base 60 \xC2\xB7 ", 10));
        assert(strlen(line) <= 32);
    }
    printf("rsx_up_rules: %d pairings, %d wrong\n", n, bad);
    return bad;
}

static UprOut run(const UprIn* in) { return upr_decide(in); }

int main(void)
{
    const int aas[] = {UPR_AA_OFF, UPR_AA_FXAA, UPR_AA_SMAA, UPR_AA_TAA, UPR_AA_FSR, UPR_AA_DLSS};

    /* the AA engine: FSR and DLSS where they can run, TAA in their place where they cannot, and the reason (FSR runs
     * on every renderer, DLSS on the ones that have it: not a Mac) */
    for (int i = 0; i < 6; i++) {
        UprIn in = base(aas[i], 0);
        assert(run(&in).aa_run == aas[i] && run(&in).up_why == UP_WHY_NONE);
        in.dlss_backend = 0;
        assert(run(&in).aa_run == (aas[i] == UPR_AA_DLSS ? UPR_AA_TAA : aas[i]));
        assert(run(&in).up_why == (aas[i] == UPR_AA_DLSS ? UP_WHY_BACKEND : UP_WHY_NONE));
    }
    {
        UprIn in = base(UPR_AA_DLSS, 0);
        in.up_fail = UP_WHY_GPU;
        UprOut o = run(&in);
        assert(o.aa_run == UPR_AA_TAA && o.up_why == UP_WHY_GPU && !o.dlaa);
        assert(!strcmp(upr_why_text(o.up_why), "this graphics card cannot run it (it needs an NVIDIA RTX card)"));
        in.up_fail = UP_WHY_NONE;
        assert(run(&in).dlaa);                                  /* DLSS at native is DLAA */
        in.scale_pct = 67;
        o = run(&in);
        assert(!o.dlaa && o.upscale && o.scale_pct == 67);
        in.scale_pct = 25;
        assert(run(&in).scale_pct == UPR_PCT_DLSS_MIN);          /* DLSS stops at Ultra Performance */
        in.up_fail = UP_WHY_FILES;
        assert(run(&in).aa_run == UPR_AA_TAA && run(&in).scale_pct == UPR_PCT_DLSS_MIN);   /* (TAA in its place keeps it, as up_pct) */
        in.up_fail = UP_WHY_NONE;
        in.aa = UPR_AA_FSR;
        assert(run(&in).scale_pct == 25);
        in.aa = UPR_AA_SMAA;
        assert(!run(&in).upscale && run(&in).scale_pct == 100);  /* the scale needs a temporal AA */
    }

    /* FSR frame generation: TAA, FSR, DLSS and DLAA give it inputs; Off, FXAA and SMAA do not */
    for (int i = 0; i < 6; i++) {
        for (int dlaa = 0; dlaa <= 1; dlaa++) {
            UprIn in = base(aas[i], FG_MAKER_FSR);
            in.scale_pct = dlaa ? 0 : 67;
            const UprOut o = run(&in);
            if (aas[i] >= UPR_AA_TAA) {
                assert(o.fg_run == FG_MAKER_FSR && o.fg_why == FG_WHY_NONE && o.fg_mult == 2);
                assert(!strcmp(counter(&in, &o, 72), "Base 72 \xC2\xB7 FSR FG x2"));
            } else {
                assert(o.fg_run == 0 && o.fg_why == FG_WHY_NO_AA);
                assert(!strcmp(counter(&in, &o, 72), "FSR FG off (set an Upscaler)"));
            }
            assert(upr_fg_takes(FG_MAKER_FSR, aas[i]) == (aas[i] >= UPR_AA_TAA));
        }
    }

    /* DLSS frame generation needs FSR or DLSS (DLAA too) as the Upscaler: TAA is not enough */
    for (int i = 0; i < 6; i++) {
        UprIn in = base(aas[i], FG_MAKER_DLSS);
        const UprOut o = run(&in);
        if (aas[i] == UPR_AA_FSR || aas[i] == UPR_AA_DLSS) {
            assert(o.fg_run == FG_MAKER_DLSS && o.fg_mult == 2);
        } else {
            assert(o.fg_run == 0 && o.fg_why == FG_WHY_NO_AA);
            assert(!strcmp(counter(&in, &o, 60), "DLSS FG off (needs FSR/DLSS)"));
        }
        assert(upr_fg_takes(FG_MAKER_DLSS, aas[i]) == (aas[i] == UPR_AA_FSR || aas[i] == UPR_AA_DLSS));
    }
    {   /* DLSS named but not running (TAA in its place): the frames come with no inputs */
        UprIn in = base(UPR_AA_DLSS, FG_MAKER_DLSS);
        in.up_fail = UP_WHY_DRIVER;
        const UprOut o = run(&in);
        assert(o.aa_run == UPR_AA_TAA && o.fg_run == 0 && o.fg_why == FG_WHY_NO_INPUTS);
        assert(!strcmp(counter(&in, &o, 60), "DLSS FG paused (no picture)"));
        in.fg = FG_MAKER_FSR;   /* (FSR's takes TAA's) */
        assert(run(&in).fg_run == FG_MAKER_FSR);
    }

    /* HDR output that blocks the engine (fg_hdr_blocks): no frames from it, whatever the AA. HDR output that does not
     * (FSR 3.1 in scRGB or HDR10, DLSS in HDR10) is hdr_blocks 0: every other test and the sweep's half without it */
    for (int i = 0; i < 6; i++)
        for (int fg = 1; fg <= 2; fg++) {
            UprIn in = base(aas[i], fg);
            in.hdr_blocks = 1;
            const UprOut o = run(&in);
            assert(o.fg_run == 0 && o.fg_why == FG_WHY_HDR);
            assert(!strcmp(counter(&in, &o, 60), fg == 1 ? "FSR FG off (HDR)" : "DLSS FG off (HDR)"));
        }

    /* Auto under 120 Hz: with no cap no frames (2x would pass the display); 119.88 Hz counts as 120; a cap that fits
     * twice still makes 2x */
    {
        UprIn in = base(UPR_AA_TAA, FG_MAKER_FSR);
        const int under[] = {60000, 75000, 100000, 119000};
        for (int i = 0; i < 4; i++) {
            in.refresh_mhz = under[i];
            const UprOut o = run(&in);
            assert(o.fg_run == 0 && o.fg_why == FG_WHY_PAST_DISPLAY);
        }
        in.refresh_mhz = 60000;
        { const UprOut o = run(&in); assert(!strcmp(counter(&in, &o, 60), "FSR FG off (60 Hz display)")); }
        in.refresh_mhz = 119880;
        assert(run(&in).fg_mult == 2);
        in.refresh_mhz = 120000;
        assert(run(&in).fg_mult == 2);
        in.refresh_mhz = 60000;
        in.cap_mhz = 29970;   /* the game's own 30 fps mode: 2x is 60 */
        assert(run(&in).fg_mult == 2);
        in.refresh_mhz = 100000;
        in.cap_mhz = 59940;   /* 120 shown on 100 Hz: none */
        assert(run(&in).fg_why == FG_WHY_PAST_DISPLAY);
        in.fg_mult = 2;       /* a fixed amount is made all the same */
        assert(run(&in).fg_run == FG_MAKER_FSR && run(&in).fg_mult == 2);
        in.fg = FG_MAKER_DLSS;
        in.aa = UPR_AA_DLSS;
        in.fg_mult = 6;       /* more than the GPU makes: its most */
        assert(run(&in).fg_mult == 4);
    }

    /* the engine itself: a renderer without DLSS, no GPU for it, files missing, a failed start */
    for (int k = 0; k < 4; k++) {
        UprIn in = base(UPR_AA_DLSS, FG_MAKER_DLSS);
        if (k == 0) in.dlss_backend = 0;
        if (k == 1) in.fg_gpu = 0;
        if (k == 2) in.fg_files = 0;
        if (k == 3) in.fg_fail = 1;
        const UprOut o = run(&in);
        assert(o.fg_run == 0 && o.fg_why == FG_WHY_ENGINE);
        assert(!strcmp(counter(&in, &o, 60), "DLSS FG could not start"));
    }
    /* FSR's frame generation needs no DLSS in the renderer (a Mac's Vulkan): FSR or TAA feed it there */
    {
        UprIn in = base(UPR_AA_FSR, FG_MAKER_FSR);
        in.dlss_backend = 0;
        in.fg_mult = 2;
        UprOut o = run(&in);
        assert(o.fg_run == FG_MAKER_FSR && o.fg_mult == 2 && o.fg_why == FG_WHY_NONE);
        in.aa = UPR_AA_TAA;
        o = run(&in);
        assert(o.fg_run == FG_MAKER_FSR && o.fg_why == FG_WHY_NONE);
        in.aa = UPR_AA_DLSS;   /* DLSS cannot run there: TAA in its place, which FSR's frame generation takes */
        o = run(&in);
        assert(o.aa_run == UPR_AA_TAA && o.up_why == UP_WHY_BACKEND && o.fg_run == FG_MAKER_FSR);
    }

    /* the renderer's order frame by frame (fgm_why): HDR, no amount, the menu, the AA, the window, the inputs */
    assert(fg_why_pick(1, 0, 0, 1, 0, 0, 1) == FG_WHY_HDR);
    assert(fg_why_pick(0, 0, 0, 1, 0, 0, 1) == FG_WHY_PAST_DISPLAY);
    assert(fg_why_pick(0, 0, 3, 1, 0, 0, 1) == FG_WHY_ENGINE);
    assert(fg_why_pick(0, 2, 0, 1, 0, 0, 1) == FG_WHY_MENU);
    assert(fg_why_pick(0, 2, 0, 0, 0, 0, 1) == FG_WHY_NO_AA);
    assert(fg_why_pick(0, 2, 0, 0, 1, 0, 1) == FG_WHY_NOT_FRONT);
    assert(fg_why_pick(0, 2, 0, 0, 1, 1, 1) == FG_WHY_NO_INPUTS);
    assert(fg_why_pick(0, 2, 0, 0, 1, 1, 0) == FG_WHY_NONE);

    /* frame generation Off: nothing to say, whatever else */
    {
        UprIn in = base(UPR_AA_OFF, 0);
        in.hdr_blocks = 1;
        in.refresh_mhz = 60000;
        const UprOut o = run(&in);
        assert(o.fg_run == 0 && o.fg_why == FG_WHY_NONE && !counter(&in, &o, 60)[0]);
    }

    /* the menu's question (upr_fg_rule): HDR blocking first, then the AA; FSR takes TAA, DLSS does not */
    for (int aa = 0; aa <= 5; aa++)
        for (int fg = 0; fg <= 2; fg++) {
            assert(upr_fg_rule(fg, aa, 1) == (fg ? FG_WHY_HDR : FG_WHY_NONE));
            assert(upr_fg_rule(fg, aa, 0) == (fg && !upr_fg_takes(fg, aa) ? FG_WHY_NO_AA : FG_WHY_NONE));
        }
    assert(upr_fg_rule(FG_MAKER_FSR, UPR_AA_TAA, 0) == FG_WHY_NONE && upr_fg_rule(FG_MAKER_DLSS, UPR_AA_TAA, 0) == FG_WHY_NO_AA);

    {   /* RSX_UPSCALE after a window resize */
        /* the window goes from 2434x1369 to 1280x720 at 67%: the display buffers first, the targets a batch later */
        assert(!up_rule_settled(1, 127, 67));   /* that batch: targets at the old scale, no upscaler */
        assert(up_rule_settled(1, 67, 67));     /* the next */
        assert(up_rule_settled(0, 127, 0));     /* off */
        assert(up_rule_settled(1, 100, 0));     /* the UI's size not known yet */

        /* the stale pair of that batch (1626x914 into 1280x720) is never made; the settled one is */
        assert(!up_rule_sizes_ok(1626, 914, 1280, 720));
        assert(!up_rule_sizes_ok(1280, 800, 1280, 720));
        assert(up_rule_sizes_ok(858, 482, 1280, 720));
        assert(up_rule_sizes_ok(1280, 720, 1280, 720));   /* DLAA */
        assert(!up_rule_sizes_ok(0, 0, 1280, 720));

        /* the line: said once per state, and "again" when only "cannot run" -> "can" */
        UpLine l = {0};
        int again;
        assert(up_rule_line(&l, 5, 67, 1626, 914, 2434, 1369, 1, &again) && !again);
        assert(!up_rule_line(&l, 5, 67, 1626, 914, 2434, 1369, 1, &again));
        assert(up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 0, &again) && !again);   /* a failed feature: TAA */
        assert(!up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 0, &again));            /* (still, not said again) */
        assert(up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 1, &again) && again);    /* DLSS is back at the same sizes */
        assert(!up_rule_line(&l, 5, 67, 858, 482, 1280, 720, 1, &again));
        assert(up_rule_line(&l, 5, 67, 1715, 965, 2560, 1440, 1, &again) && !again); /* a new size is a new line */
        assert(up_rule_line(&l, 4, 67, 1715, 965, 2560, 1440, 1, &again) && !again); /* so is another engine */
    }

    if (sweep()) return 1;
    printf("rsx_up_rules: ok\n");
    return 0;
}

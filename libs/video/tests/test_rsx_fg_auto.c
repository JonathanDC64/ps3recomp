/* Frame generation's Auto (rsxc_fg_auto.h): which multiplier fits a display and a frame rate cap, the frame time
 * the drawn rate is held to with no cap, and the cap the port's DES_FPS and DES_VSYNC come to. No renderer or GPU:
 * the state around the rules (the 2 s hold, the engines) is in rsxc_fg.inc.
 *   cmake --build build --target test_rsx_fg_auto && ctest --test-dir build -R rsx_fg_auto
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "rsxc_fg_auto.h"

/* the rule, for a display in Hz, a cap in fps (0: none) and the engine's most multiplier */
static int pick(double hz, double cap, int most)
{
    return fg_auto_multiplier((int)(hz * 1000.0 + 0.5), (int)(cap * 1000.0 + 0.5), most, 0, 0);
}

/* A game for the gate: capable of `cap` scene frames a second left to itself (0: loading, nothing drawn), held to
 * `hold` (the drawn rate frames made are held to) while the gate says GEN. The calls come every 100 ms, as the
 * rule's own do. Returns the gate's answers' history in the counters. */
typedef struct { FgGate g; int64_t t; double drawn; int gen; int gens, probes; } GateSim;

static void gate_run(GateSim* s, double secs, double cap, double hold, int refresh_mhz)
{
    const int64_t end = s->t + (int64_t)(secs * 1e6);
    while (s->t < end) {
        const double rate = s->gen && hold > 0 && hold < cap ? hold : cap;
        s->drawn += rate * 0.1;
        s->t += 100000;
        const int was = s->g.state;
        s->gen = fg_gate_step(&s->g, s->t, (uint64_t)s->drawn, refresh_mhz);
        if (s->g.state == FG_GATE_PROBE && was != FG_GATE_PROBE) s->probes++;
        if (s->g.state == FG_GATE_GEN && was != FG_GATE_GEN) s->gens++;
    }
}

static void gate_tests(void)
{
    const int hz144 = 144000;
    /* the user's game: draws 270 on a 144 Hz display with nothing made: never generates, never probes */
    GateSim a;
    memset(&a, 0, sizeof a);
    gate_run(&a, 120, 270, 69, hz144);
    assert(a.gens == 0 && a.probes == 0 && a.gen == 0 && a.g.state == FG_GATE_WATCH);
    assert(a.g.rate_mhz > 260000 && a.g.rate_mhz < 280000);
    /* a game at 100: two windows (and the settle) and frames are made; probes at 8 s, then 16, 32, 64, 120, 120 */
    GateSim b;
    memset(&b, 0, sizeof b);
    gate_run(&b, 2, 100, 69, hz144);
    assert(b.gen == 0);                      /* (the settle and the first window: 1.5 s; the second ends at 2.5 s) */
    gate_run(&b, 1, 100, 69, hz144);
    assert(b.gen == 1 && b.gens == 1);
    gate_run(&b, 7, 100, 69, hz144);
    assert(b.probes == 0 && b.gen == 1);     /* 8 s from GEN's start: not yet */
    gate_run(&b, 2, 100, 69, hz144);
    assert(b.probes == 1);                   /* the probe ran (100 is under 95% of 144) and went back to frames */
    assert(b.gen == 1 && b.g.state == FG_GATE_GEN && b.g.gap == 16000000);
    gate_run(&b, 400, 100, 69, hz144);
    assert(b.g.gap == FG_GATE_MAX_US);
    assert(b.probes <= 1 + 400 / 16);        /* (the gaps grow: far fewer probes than at the first gap) */
    assert(b.probes >= 6);
    /* the same game gets faster (a quieter scene, 200): the next probe finds it reaches the display, frames stop */
    gate_run(&b, 130, 200, 69, hz144);
    assert(b.gen == 0 && b.g.state == FG_GATE_WATCH);
    /* ... and holds at none while it stays there */
    gate_run(&b, 60, 200, 69, hz144);
    assert(b.gen == 0 && b.g.state == FG_GATE_WATCH);
    /* ... until it slows again: two windows under 90% */
    gate_run(&b, 3.5, 90, 69, hz144);
    assert(b.gen == 1);
    /* hysteresis: 130 fps on 144 Hz is 90.3%: no frames made at all; 125 is 86.8%: made, and the probe keeps them */
    GateSim c;
    memset(&c, 0, sizeof c);
    gate_run(&c, 60, 130, 69, hz144);
    assert(c.gens == 0 && c.gen == 0);
    GateSim d;
    memset(&d, 0, sizeof d);
    gate_run(&d, 60, 125, 69, hz144);
    assert(d.gen == 1 && d.probes >= 2 && d.g.state != FG_GATE_WATCH);
    /* 138 in a probe (95.8% of 144): reaches; 136 (94.4%): does not */
    GateSim e;
    memset(&e, 0, sizeof e);
    gate_run(&e, 5, 100, 69, hz144);
    assert(e.gen == 1);
    gate_run(&e, 12, 138, 69, hz144);
    assert(e.gen == 0 && e.g.state == FG_GATE_WATCH);
    GateSim f;
    memset(&f, 0, sizeof f);
    gate_run(&f, 5, 100, 69, hz144);
    gate_run(&f, 12, 136, 69, hz144);
    assert(f.gen == 1);
    /* a game that is loading (no scene frames) is not judged: no frames made for it, a probe in it does not count as a miss */
    GateSim h;
    memset(&h, 0, sizeof h);
    gate_run(&h, 30, 0, 69, hz144);
    assert(h.gens == 0 && h.gen == 0);
    gate_run(&h, 5, 100, 69, hz144);
    gate_run(&h, 7.5, 0, 69, hz144);         /* a load starts just before the first probe */
    gate_run(&h, 2, 0, 69, hz144);
    assert(h.gen == 1 && h.g.gap == FG_GATE_FIRST_US);   /* (no verdict, so the gap did not double) */
    /* a display that is not known counts as 60 Hz: a game at 100 reaches it */
    GateSim k;
    memset(&k, 0, sizeof k);
    gate_run(&k, 30, 100, 69, 0);
    assert(k.gens == 0);
}

int main(void)
{
    /* the user's case: 144 Hz, unlocked: 2x with the drawn rate held (was 165 drawn, 330 shown, all wasted) */
    assert(pick(144, 0, 6) == 2);
    assert(fg_auto_limit_us(144000) == 7234);   /* 144 - 144^2/3600 = 138.24 shown (69.12 drawn at 2x) */
    assert(fg_auto_limit_us(120000) == 8621);   /* 116 shown (58 drawn) */
    assert(fg_auto_limit_us(0) == 0);
    /* under 120 Hz with no cap: none; from 120 Hz (a /1.001 mode too): 2x */
    assert(pick(100, 0, 6) == 0);
    assert(pick(119.88, 0, 6) == 2);
    assert(pick(60, 0, 6) == 0);
    assert(pick(240, 0, 6) == 2);
    assert(pick(165, 0, 6) == 2);
    /* capped: the highest M with cap x M <= refresh x 1.005 */
    assert(pick(144, 60, 6) == 2);        /* 120 fits, 180 does not */
    assert(pick(144, 30, 6) == 2);        /* 4x would fit (120), but under 45 drawn: 2x */
    assert(pick(144, 30, 3) == 2);        /* under 45 drawn: 2x */
    assert(pick(144, 30, 2) == 2);        /* FSR 3.1: 2x only */
    assert(pick(144, 165, 6) == 0);       /* past the display */
    assert(pick(144, 72.5, 6) == 0);
    assert(pick(144, 72, 6) == 2);        /* 144 = 144 */
    assert(pick(144, 144, 6) == 0);
    assert(pick(144, 50, 6) == 2);        /* 150 does not fit */
    assert(pick(120, 60, 6) == 2);
    assert(pick(120, 59.94, 6) == 2);
    assert(pick(120, 29.97, 6) == 2);     /* the game's own 30 fps mode: 2x (4x fits, but under 45 drawn) */
    assert(pick(119.88, 60, 6) == 2);     /* the /1.001 mode: 120 against 119.88 x 1.005 = 120.48 */
    assert(pick(143.856, 72, 6) == 2);
    assert(pick(60, 30, 6) == 2);
    assert(pick(60, 60, 6) == 0);
    assert(pick(240, 30, 8) == 2);        /* 240 fits eight times; under 45 drawn: 2x */
    assert(pick(240, 30, 4) == 2);
    assert(pick(240, 60, 6) == 4);
    /* Auto makes 3x or more only from 45 fps drawn (a fixed amount still forces more, rsxc_fg.inc) */
    assert(pick(144, 30, 6) == 2);        /* 30 cap: 2x, 60 shown */
    assert(pick(144, 60, 6) == 2);        /* 60 cap at 144 Hz: 2x (3x does not fit) */
    assert(pick(144, 48, 6) == 3);        /* 48 cap at 144 Hz: 3x, 144 shown */
    assert(pick(240, 60, 6) == 4);        /* 60 cap at 240 Hz: 4x */
    assert(pick(144, 44.9, 6) == 2);
    assert(pick(144, 45, 6) == 3);        /* 135 fits */
    assert(fg_auto_multiplier(144000, 0, 6, 40000, 0) == 2);    /* 40 drawn, unlocked: 2x */
    assert(fg_auto_multiplier(240000, 0, 6, 40000, 0) == 2);    /* (uncapped is 2x at most whatever the rate) */
    /* hysteresis on the measured rate: 3x or more is kept down to 42 fps, and taken from 45 */
    assert(fg_auto_multiplier(144000, 46000, 6, 0, 0) == 3);
    assert(fg_auto_multiplier(144000, 43000, 6, 0, 3) == 3);    /* in force: kept above 42 */
    assert(fg_auto_multiplier(144000, 43000, 6, 0, 2) == 2);    /* not in force: needs 45 */
    assert(fg_auto_multiplier(144000, 41000, 6, 0, 3) == 2);    /* below 42: back to 2x */
    /* a display that is not known counts as 60 Hz */
    assert(fg_auto_multiplier(0, 30000, 6, 0, 0) == 2);
    assert(fg_auto_multiplier(0, 0, 6, 0, 0) == 0);
    /* an engine that makes no frame */
    assert(fg_auto_multiplier(144000, 30000, 1, 0, 0) == 0);
    assert(fg_auto_multiplier(144000, 0, 0, 0, 0) == 0);

    /* the cap the port's frame pacing gives: DES_FPS and DES_VSYNC, the display's refresh and its mode */
    assert(fg_cap_mhz(NULL, NULL, 144000, 144000) == 29970);            /* the game's own 30 fps mode */
    assert(fg_cap_mhz("", "1", 144000, 144000) == 29970);
    assert(fg_cap_mhz("30", "1", 144000, 144000) == 29970);             /* 30, real frame time: the PS3's vblank */
    assert(fg_cap_mhz("60", "1", 144000, 144000) == 59940);
    assert(fg_cap_mhz("120", "1", 144000, 144000) == 120000);
    assert(fg_cap_mhz("165", "0", 144000, 144000) == 165000);
    assert(fg_cap_mhz("unlocked", "1", 144000, 144000) == 0);
    assert(fg_cap_mhz("unlocked", "0", 144000, 144000) == 0);
    assert(fg_cap_mhz("20", "1", 144000, 144000) == 29970);             /* out of range: ignored as the port does */
    assert(fg_cap_mhz("600", "1", 144000, 144000) == 29970);
    /* even frames: the rate goes to what the display divides */
    assert(fg_cap_mhz("60", "even", 144000, 144000) == 72000);          /* 144 / 2 */
    assert(fg_cap_mhz("30", "even", 144000, 144000) == 28800);          /* 144 / 5 */
    assert(fg_cap_mhz("unlocked", "even", 144000, 144000) == 144000);
    assert(fg_cap_mhz("120", "even", 144000, 144000) == 144000);
    assert(fg_cap_mhz(NULL, "even", 144000, 144000) == 29970);          /* 144 Hz is not a multiple of 59.94 */
    assert(fg_cap_mhz(NULL, "even", 119880, 120000) == 29970);          /* 119.88 = 2 x 59.94: every 4th refresh */
    assert(fg_cap_mhz(NULL, "even", 120000, 120000) == 30000);          /* 120 is within 0.6% of 2 x 59.94 */
    assert(fg_cap_mhz("60", "even", 143856, 144000) == 71928);
    /* vrr: over the mode's rate less its refresh / 3600 the port holds it, so there is no cap of the game's */
    assert(fg_cap_mhz("unlocked", "vrr", 144000, 144000) == 0);
    assert(fg_cap_mhz("165", "vrr", 144000, 144000) == 0);
    assert(fg_cap_mhz("120", "vrr", 144000, 144000) == 120000);
    assert(fg_cap_mhz("60", "vrr", 144000, 144000) == 59940);
    assert(fg_cap_mhz(NULL, "vrr", 144000, 144000) == 29970);

    /* the two together, on the monitor of the user's report (144 Hz) */
    assert(pick(144, fg_cap_mhz("unlocked", "0", 144000, 144000) / 1000.0, 6) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("165", "0", 144000, 144000), 6, 0, 0) == 0);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("60", "1", 144000, 144000), 6, 0, 0) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("30", "1", 144000, 144000), 6, 0, 0) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("60", "even", 144000, 144000), 6, 0, 0) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("30", "even", 144000, 144000), 6, 0, 0) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("30", "even", 144000, 144000), 4, 0, 0) == 2);

    /* the 45 fps rule counts what the game DRAWS: with a cap the lower of the cap and the measured rate */
    assert(fg_auto_multiplier(240000, 60000, 4, 40000, 0) == 2);   /* capped at 60 on 240 Hz, drawing 40: 2x, not 4x */
    assert(fg_auto_multiplier(240000, 60000, 4, 58000, 0) == 4);   /* drawing 58: 4x */
    assert(fg_auto_multiplier(240000, 60000, 4, 0, 0) == 4);       /* nothing measured yet: the cap stands for it */
    assert(fg_auto_multiplier(240000, 60000, 4, 70000, 0) == 4);   /* (a measurement over the cap: the cap) */
    assert(fg_auto_multiplier(180000, 60000, 4, 44000, 3) == 3);   /* in force: 44 is over the 42 to leave, stays */
    assert(fg_auto_multiplier(180000, 60000, 4, 44000, 0) == 2);   /* not in force: 44 is under the 45 to enter */
    assert(fg_auto_multiplier(180000, 60000, 4, 45000, 0) == 3);
    assert(fg_auto_multiplier(180000, 60000, 4, 41000, 3) == 2);   /* under 42: back to 2x */
    /* ... fed by 1 s windows of the scene frames drawn */
    {
        FgRate r;
        memset(&r, 0, sizeof r);
        double drawn = 0;
        int64_t t = 0;
        for (int i = 0; i < 25; i++) {   /* 2.5 s at 40 fps */
            drawn += 4.0;
            t += 100000;
            fg_rate_step(&r, t, (uint64_t)drawn);
        }
        assert(r.rate_mhz > 38000 && r.rate_mhz < 42000);
        assert(fg_auto_multiplier(240000, 60000, 4, r.rate_mhz, 0) == 2);
        for (int i = 0; i < 26; i++) {   /* 2.6 s at 58 (windows end at 1.1 s, 2.1 s ...: the last two are 58) */
            drawn += 5.8;
            t += 100000;
            fg_rate_step(&r, t, (uint64_t)drawn);
        }
        assert(r.rate_mhz > 56000 && r.rate_mhz < 60000);
        assert(fg_auto_multiplier(240000, 60000, 4, r.rate_mhz, 2) == 4);
        const int was = r.rate_mhz;
        for (int i = 0; i < 20; i++) {   /* a pause (loading): under 8 frames a window, not judged, the rate stays */
            drawn += 0.2;
            t += 100000;
            fg_rate_step(&r, t, (uint64_t)drawn);
        }
        assert(r.rate_mhz == was);
    }

    gate_tests();
    printf("test_rsx_fg_auto: ok\n");
    return 0;
}

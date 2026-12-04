/* Frame generation's Auto (rsxc_fg_auto.h): which multiplier fits a display and a frame rate cap, the frame time
 * the drawn rate is held to with no cap (with V-Sync on only), the gap and no-inputs rules, and the cap the port's
 * DES_FPS and DES_VSYNC come to. No renderer or GPU:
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

int main(void)
{
    /* no cap: nothing is measured. 2x from a 120 Hz display (a /1.001 mode too), none under it, whatever the game draws */
    assert(pick(144, 0, 6) == 2);                                   /* the user's 144 Hz, unlocked */
    assert(fg_auto_multiplier(144000, 0, 6, 270000, 0) == 2);       /* (it draws 270 on its own: 2x all the same) */
    assert(fg_auto_multiplier(144000, 0, 6, 0, 0) == 2);            /* (nothing measured yet) */
    assert(pick(60, 0, 6) == 0);                                    /* 60 Hz: 2x would pass the display */
    assert(fg_auto_multiplier(60000, 0, 6, 30000, 0) == 0);
    assert(fg_auto_multiplier(0, 0, 6, 0, 0) == 0);                 /* a display not known counts as 60 Hz */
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

    /* the hold on the drawn rate with V-Sync on (unset, 1, even, vrr) only, never with it off */
    assert(fg_auto_hold_us(144000, "0") == 0);
    assert(fg_auto_hold_us(144000, NULL) == fg_auto_limit_us(144000) && fg_auto_limit_us(144000) > 0);
    assert(fg_auto_hold_us(144000, "") > 0);
    assert(fg_auto_hold_us(144000, "1") > 0);
    assert(fg_auto_hold_us(144000, "even") > 0);
    assert(fg_auto_hold_us(144000, "vrr") > 0);

    /* a gap: more than 100 ms between two game frames (exactly 100 ms is not one); none before the first frame */
    assert(fg_gap(1, 1 + FG_GAP_US + 1));
    assert(!fg_gap(1, 1 + FG_GAP_US));
    assert(!fg_gap(1, 1 + 16667));
    assert(!fg_gap(0, 5000000));

    /* DLSS frame generation stays on through 60 game frames without inputs in a row, not the 61st; the rule never
     * turns it on */
    assert(fg_noinput_keep(1, 0));
    assert(fg_noinput_keep(1, FG_NOINPUT_KEEP - 1));
    assert(!fg_noinput_keep(1, FG_NOINPUT_KEEP));
    assert(!fg_noinput_keep(0, 0));
    assert(FG_NOINPUT_KEEP == 60 && FG_GAP_US == 100000);

    printf("test_rsx_fg_auto: ok\n");
    return 0;
}

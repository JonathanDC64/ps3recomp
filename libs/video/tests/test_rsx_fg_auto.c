/* Frame generation's Auto (rsxc_fg_auto.h): which multiplier fits a display and a frame rate cap, the frame time
 * the drawn rate is held to with no cap, and the cap the port's DES_FPS and DES_VSYNC come to. No renderer or GPU:
 * the state around the rules (the 2 s hold, the engines) is in rsxc_fg.inc.
 *   cmake --build build --target test_rsx_fg_auto && ctest --test-dir build -R rsx_fg_auto
 */
#include <assert.h>
#include <stdio.h>

#include "rsxc_fg_auto.h"

/* the rule, for a display in Hz, a cap in fps (0: none) and the engine's most multiplier */
static int pick(double hz, double cap, int most)
{
    return fg_auto_multiplier((int)(hz * 1000.0 + 0.5), (int)(cap * 1000.0 + 0.5), most);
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
    assert(pick(144, 30, 6) == 4);        /* 120 fits, 150 does not */
    assert(pick(144, 30, 3) == 3);        /* the engine's most */
    assert(pick(144, 30, 2) == 2);        /* FSR 3.1: 2x only */
    assert(pick(144, 165, 6) == 0);       /* past the display */
    assert(pick(144, 72.5, 6) == 0);
    assert(pick(144, 72, 6) == 2);        /* 144 = 144 */
    assert(pick(144, 144, 6) == 0);
    assert(pick(144, 50, 6) == 2);        /* 150 does not fit */
    assert(pick(120, 60, 6) == 2);
    assert(pick(120, 59.94, 6) == 2);
    assert(pick(120, 29.97, 6) == 4);     /* the game's own 30 fps mode: 119.88 */
    assert(pick(119.88, 60, 6) == 2);     /* the /1.001 mode: 120 against 119.88 x 1.005 = 120.48 */
    assert(pick(143.856, 72, 6) == 2);
    assert(pick(60, 30, 6) == 2);
    assert(pick(60, 60, 6) == 0);
    assert(pick(240, 30, 8) == 8);        /* 240 fits eight times */
    assert(pick(240, 30, 4) == 4);
    assert(pick(240, 60, 6) == 4);
    /* a display that is not known counts as 60 Hz */
    assert(fg_auto_multiplier(0, 30000, 6) == 2);
    assert(fg_auto_multiplier(0, 0, 6) == 0);
    /* an engine that makes no frame */
    assert(fg_auto_multiplier(144000, 30000, 1) == 0);
    assert(fg_auto_multiplier(144000, 0, 0) == 0);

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
    assert(fg_auto_multiplier(144000, fg_cap_mhz("165", "0", 144000, 144000), 6) == 0);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("60", "1", 144000, 144000), 6) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("30", "1", 144000, 144000), 6) == 4);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("60", "even", 144000, 144000), 6) == 2);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("30", "even", 144000, 144000), 6) == 5);
    assert(fg_auto_multiplier(144000, fg_cap_mhz("30", "even", 144000, 144000), 4) == 4);

    printf("test_rsx_fg_auto: ok\n");
    return 0;
}

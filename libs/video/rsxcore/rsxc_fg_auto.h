/*
 * ps3recomp rsxcore - frame generation's amount: the rules of "Auto" (RSX_FG_MULT=0), with nothing of the
 * renderer in them so a test can run them (tests/test_rsx_fg_auto.c). rsxc_fg.inc has the state around them
 * (the 2 s hold, the knob, the log line) and the engines.
 *
 * Auto makes as many frames as the display can show of the frames the game draws: the highest multiplier M
 * (the frame rate cap x M) that fits the display's refresh. Frames made past the refresh are all wasted (a
 * 144 Hz display, the rate unlocked and 165 fps drawn: 2x went to 330 shown). When even 2x does not fit, no
 * frames are made, and the reason says so.
 *
 * Millihertz everywhere, as the display functions give them. Header only, C99.
 */
#ifndef RSXC_FG_AUTO_H
#define RSXC_FG_AUTO_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Why no frames are made (rsxc_fg_why). 0: nothing to say (frames are made, or frame generation is off). */
enum {
    FG_WHY_NONE = 0,
    FG_WHY_PAST_DISPLAY,   /* 2x does not fit the display (the cap x 2 is past the refresh) */
    FG_WHY_HDR,            /* HDR output is scRGB, which DLSS frame generation does not take */
    FG_WHY_NOT_FRONT,      /* the window is not the one in front (DLSS frame generation makes no frame then) */
    FG_WHY_NO_INPUTS,      /* menus, movies, loading: no depth and motion this frame (or no temporal upscaler) */
    FG_WHY_ENGINE          /* the engine did not start, or cannot run here */
};

/* The slack of the rule: a cap x M up to 0.5% past the refresh still fits, which takes a /1.001 mode (119.88 Hz,
 * 143.86 Hz) as its round rate. */
#define FG_AUTO_SLACK_NUM 1005
#define FG_AUTO_SLACK_DEN 1000
/* The game's own frame rate: the PS3's vblank, 59.94 Hz, and its 30 fps mode flips every other one. */
#define FG_PS3_VBLANK_MHZ 59940

/* The multiplier Auto wants: 0 for none, else 2 up to `most` (the engine's: FSR 2, DLSS the GPU's most).
 * refresh_mhz: the display (0: not known, taken as 60 Hz). cap_mhz: the game's frame rate cap, 0 for none
 * (unlocked): uncapped takes 2x from 120 Hz, with the drawn rate held (fg_auto_limit_us). */
static inline int fg_auto_multiplier(int refresh_mhz, int cap_mhz, int most)
{
    const int64_t r = refresh_mhz > 0 ? refresh_mhz : 60000;
    if (most < 2) return 0;
    if (cap_mhz <= 0) return r * FG_AUTO_SLACK_NUM >= 120000LL * FG_AUTO_SLACK_DEN ? 2 : 0;
    for (int m = most; m >= 2; m--)
        if ((int64_t)cap_mhz * m * FG_AUTO_SLACK_DEN <= r * FG_AUTO_SLACK_NUM) return m;
    return 0;
}

/* With no cap, the frame time (microseconds) the frames shown are held to: the refresh a little under,
 * refresh - refresh^2 / 3600 (Reflex's own advice: 116 at 120 Hz, 138.24 at 144 Hz). It is Reflex's frame limit
 * with DLSS frame generation, which counts the frames shown (the drawn ones come m times slower); our own wait
 * for FSR holds m of these between the frames drawn. 0 when there is none to give. */
static inline unsigned fg_auto_limit_us(int refresh_mhz)
{
    if (refresh_mhz <= 0) return 0;
    const double hz = refresh_mhz / 1000.0;
    const double shown = hz - hz * hz / 3600.0;
    if (shown <= 1.0) return 0;
    return (unsigned)(1.0e6 / shown + 0.5);
}

/* DES_VSYNC as the port reads it: unset or empty is on, "even", "vrr", else a number (0 off). */
enum { FG_SYNC_OFF = 0, FG_SYNC_ON, FG_SYNC_EVEN, FG_SYNC_VRR };
static inline int fg_sync_parse(const char* v)
{
    if (!v || !*v) return FG_SYNC_ON;
    if (!strcmp(v, "even")) return FG_SYNC_EVEN;
    if (!strcmp(v, "vrr")) return FG_SYNC_VRR;
    return atoi(v) ? FG_SYNC_ON : FG_SYNC_OFF;
}

/* The frame rate cap the game runs at, in mHz, 0 for none: what the port's DES_FPS and DES_VSYNC (the shared
 * environment, read live) come to, as its frame pacing applies them (des_options.cpp pacing_for):
 *   DES_FPS unset or 0: the game's own 30 fps mode, one frame every other vblank of the PS3's 59.94 Hz;
 *   30 (real frame time) the same, 60 the PS3's 59.94 Hz itself, 31..500 that rate;  "unlocked": none;
 *   V-sync "even": the rate goes to the nearest the display divides (refresh / n), the game's own mode to the
 *     display's vblanks when the display is a multiple of 59.94 Hz (within 0.6%), else as with 1;
 *   V-sync "vrr": a rate over the display mode's refresh less refresh/3600 (138 at 144 Hz) is held there by
 *     the port, so it counts as none here: our own hold (fg_auto_limit_us) is what keeps it inside.
 * refresh_mhz: the display's refresh; mode_mhz: its mode in whole Hz (for vrr), 0 when not known. */
static inline int fg_cap_mhz(const char* fps_env, const char* vsync_env, int refresh_mhz, int mode_mhz)
{
    int fps = 0, unlocked = 0;
    if (fps_env && !strcmp(fps_env, "unlocked")) {
        unlocked = 1;
    } else {
        fps = fps_env ? atoi(fps_env) : 0;
        if (fps < 30 || fps > 500) fps = 0;
    }
    const int sync = fg_sync_parse(vsync_env);
    const int ps3_30 = !unlocked && (fps == 0 || (fps == 30 && sync != FG_SYNC_EVEN));
    const int r = refresh_mhz;
    int cap;   /* the rate the game is held to, mHz */
    if (ps3_30) cap = FG_PS3_VBLANK_MHZ / 2;
    else if (unlocked) cap = 0;
    else if (fps == 60) cap = FG_PS3_VBLANK_MHZ;   /* (60 mode on the PS3's own vblank) */
    else cap = fps * 1000;
    if (sync == FG_SYNC_VRR && !ps3_30 && r > 0) {
        const int top = mode_mhz > 0 ? mode_mhz : r;
        const int top_cap = (int)(top / 1000.0 * (1.0 - top / 3600000.0)) * 1000;
        if (unlocked || cap > top_cap) return 0;
    } else if (sync == FG_SYNC_EVEN && r > 0) {
        if (ps3_30) {
            const int m = (r + FG_PS3_VBLANK_MHZ / 2) / FG_PS3_VBLANK_MHZ;
            if (m >= 1 && abs(r - m * FG_PS3_VBLANK_MHZ) * 1000LL <= m * (int64_t)FG_PS3_VBLANK_MHZ * 6LL) cap = r / (2 * m);
        } else {
            const double x = (double)r / ((unlocked ? 1000000.0 : fps * 1000.0));
            const int held = x < 1.5 ? 1 : (int)(x + 0.5);
            cap = r / held;
        }
    }
    return cap;
}

#endif

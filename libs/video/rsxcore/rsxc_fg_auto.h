/*
 * ps3recomp rsxcore - frame generation's amount: the rules of "Auto" (RSX_FG_MULT=0), with nothing of the
 * renderer in them so a test can run them (tests/test_rsx_fg_auto.c). rsxc_fg.inc has the state around them
 * (the 2 s hold, the knob, the log line) and the engines.
 *
 * Auto makes as many frames as the display can show of the frames the game draws: the highest multiplier M
 * (the frame rate cap x M) that fits the display's refresh. With no frame rate cap it is 2x from a 120 Hz display
 * (nothing is measured: a player who wants more than the refresh shows takes a fixed amount, with V-Sync off). When
 * even 2x does not fit, no frames are made, and the reason says so.
 *
 * Millihertz everywhere, as the display functions give them. Header only, C99.
 */
#ifndef RSXC_FG_AUTO_H
#define RSXC_FG_AUTO_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Why no frames are made (rsxc_fg_why). 0: nothing to say (frames are made, or frame generation is off). */
enum {
    FG_WHY_NONE = 0,
    FG_WHY_PAST_DISPLAY,   /* 2x does not fit the display (the cap x 2 is past the refresh) */
    FG_WHY_HDR,            /* HDR output the engine does not take (DLSS: scRGB when HDR10 was refused), or RSX_FG_HDR=0 */
    FG_WHY_NOT_FRONT,      /* the window is not the one in front (DLSS frame generation makes no frame then) */
    FG_WHY_NO_INPUTS,      /* menus, movies, loading: no depth and motion this frame (or no temporal upscaler) */
    FG_WHY_ENGINE,         /* the engine did not start, or cannot run here */
    FG_WHY_MENU,           /* a menu of our own UI (the F1 menu) is open: frame generation waits for it to close */
    FG_WHY_NO_AA           /* the anti-aliasing gives the engine no inputs (FSR's engine takes TAA, FSR and DLSS; DLSS's FSR and DLSS) */
};

/* The slack of the rule: a cap x M up to 0.5% past the refresh still fits, which takes a /1.001 mode (119.88 Hz,
 * 143.86 Hz) as its round rate. */
#define FG_AUTO_SLACK_NUM 1005
#define FG_AUTO_SLACK_DEN 1000
/* The game's own frame rate: the PS3's vblank, 59.94 Hz, and its 30 fps mode flips every other one. */
#define FG_PS3_VBLANK_MHZ 59940

/* Auto makes 3x or more only for a game that DRAWS 45 fps or more: below that, at most 2x (a 30 fps cap: 2x,
 * 60 shown, never 4x). A fixed amount (RSX_FG_MULT) still forces more. The rate is the one measured (drawn_mhz);
 * with a cap it is the lower of the cap and the measured one (a game under its cap draws less than the cap says),
 * and the cap alone while nothing is measured yet. Once 3x or more is in force the rate has to fall under
 * FG_AUTO_MULTI_KEEP_MHZ to leave it, so a game near 45 does not flap. */
#define FG_AUTO_MULTI_MHZ      45000
#define FG_AUTO_MULTI_KEEP_MHZ 42000

/* The multiplier Auto wants: 0 for none, else 2 up to `most` (the engine's: FSR 2, DLSS the GPU's most; 2 when the
 * game draws under 45 fps).
 * refresh_mhz: the display (0: not known, taken as 60 Hz). cap_mhz: the game's frame rate cap, 0 for none
 * (unlocked): uncapped takes 2x from 120 Hz (the drawn rate is held with V-Sync on: fg_auto_hold_us). drawn_mhz: the rate the
 * game draws at, measured (0: not known: the cap stands for it, and with no cap there is no limit from it).
 * prev: the multiplier in force now (0: none). */
static inline int fg_auto_multiplier(int refresh_mhz, int cap_mhz, int most, int drawn_mhz, int prev)
{
    const int64_t r = refresh_mhz > 0 ? refresh_mhz : 60000;
    if (most < 2) return 0;
    const int rate = cap_mhz > 0 ? (drawn_mhz > 0 && drawn_mhz < cap_mhz ? drawn_mhz : cap_mhz) : drawn_mhz;
    if (most > 2 && rate > 0 && rate < (prev >= 3 ? FG_AUTO_MULTI_KEEP_MHZ : FG_AUTO_MULTI_MHZ)) most = 2;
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

/* ---- The rate the game really draws at (with a frame rate cap) ----
 *
 * Scene frames per second, in windows of one second; a window with too few frames in it (loading, a pause) is not
 * judged. The state is the caller's; microseconds and a count of the scene frames drawn so far. */
#define FG_RATE_WIN_US      1000000
#define FG_RATE_MIN_FRAMES        8   /* frames in a window for it to count (4 s of a game at 8 fps would not) */

/* One window of the drawn rate: 0 while it is open, else it ends: 1 with too few
 * frames in it to judge (*rate_mhz 0), 2 with its rate in *rate_mhz. The next window begins at now. */
static inline int fg_window_step(int64_t* t_win, uint64_t* n_win, int64_t now, uint64_t drawn, int64_t* rate_mhz)
{
    if (now - *t_win < FG_RATE_WIN_US) return 0;
    const int64_t dt = now - *t_win;
    const uint64_t n = drawn - *n_win;
    const int enough = n >= FG_RATE_MIN_FRAMES;
    *rate_mhz = enough ? (int64_t)n * 1000000000LL / dt : 0;
    *t_win = now;
    *n_win = drawn;
    return enough ? 2 : 1;
}

/* With a frame rate cap: the rate the game really draws at (scene frames per second, windows of 1 s;
 * a window with too few frames is not judged and leaves the last rate). Zeroed to start. The state is the caller's. */
typedef struct FgRate {
    int      armed;
    int64_t  t_win;
    uint64_t n_win;
    int      rate_mhz;       /* the last judged window's rate (mHz), 0 when none yet */
} FgRate;

static inline void fg_rate_step(FgRate* r, int64_t now, uint64_t drawn)
{
    if (!r->armed) {
        r->armed = 1;
        r->t_win = now;
        r->n_win = drawn;
        return;
    }
    int64_t rate = 0;
    if (fg_window_step(&r->t_win, &r->n_win, now, drawn, &rate) == 2) r->rate_mhz = (int)rate;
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

/* The hold on the drawn rate (fg_auto_limit_us) only when the presents are synced to the display (V-Sync on, even or
 * vrr): with V-Sync off nothing holds the rate under the refresh, so the frames above it are shown, which is what a
 * player who benchmarks wants (the frames shown may tear). 0: no hold. */
static inline unsigned fg_auto_hold_us(int refresh_mhz, const char* vsync_env)
{
    return fg_sync_parse(vsync_env) == FG_SYNC_OFF ? 0u : fg_auto_limit_us(refresh_mhz);
}

/* A gap of this long between two game frames (a load, a long stall) is not a frame to make anything between: the
 * frame after it starts the history again (a reset), and no frame is made between it and the one before. */
#define FG_GAP_US 100000
static inline int fg_gap(int64_t prev_us, int64_t now_us)
{
    return prev_us > 0 && now_us - prev_us > FG_GAP_US;
}

/* Which split target gives a HUD-less picture: RGBA8 always, FP16 only with HDR output on (the scene target is promoted to
 * FP16 then, rsxc_hdr.inc: the target at the split holds what the title's highlights add above 1). */
static inline int fg_hl_source_ok(int is_rgba8, int is_fp16, int hdr_on)
{
    return is_rgba8 || (is_fp16 && hdr_on);
}

/* The HUD-less picture is drawn by the frame's own HDR blit from the split target alone. The frame is the display copy
 * (the split target, clamped to 1 by its RGBA8 buffer) plus what the target holds above 1 (the blit's T); from the
 * target alone that is the same number: min(x, 1) + max(x - 1, 0) = x (x >= 0). This is the frame's value for a pixel
 * outside the HUD; reading the target as the frame and as T both would count its highlights twice. */
static inline float fg_hl_frame_value(float display_copy, float t)
{
    return (display_copy > 1.0f ? 1.0f : display_copy) + (t > 1.0f ? t - 1.0f : 0.0f);
}
static inline float fg_hl_picture_value(float split_target)
{
    return split_target < 0.0f ? 0.0f : split_target;
}

/* DLSS frame generation is not switched off for a game frame that has no inputs (each off and on costs seconds
 * without interpolation): it stays on through this many in a row, none of them making a frame, then goes off until a
 * frame with inputs comes. run: the game frames without inputs in a row so far (this one not counted). */
#define FG_NOINPUT_KEEP 60
static inline int fg_noinput_keep(int is_on, unsigned run)
{
    return is_on && run < FG_NOINPUT_KEEP;
}

/* The frame rate cap the game runs at, in mHz, 0 for none: what the port's DES_FPS and DES_VSYNC (the shared
 * environment, read live) come to, as its frame pacing applies them (des_options.cpp pacing_for):
 *   DES_FPS unset or 0: the game's own 30 fps mode, one frame every other vblank of the PS3's 59.94 Hz;
 *   30 (real frame time) the same, 60 the PS3's 59.94 Hz itself, 31..500 that rate;  "unlocked": none;
 *   V-sync "even": the rate goes to the nearest the display divides (refresh / n), the game's own mode to the
 *     display's vblanks when the display is a multiple of 59.94 Hz (within 0.6%), else as with 1;
 *   V-sync "vrr": a rate over the display mode's refresh less refresh/3600 (138 at 144 Hz) is held there by
 *     the port, so it counts as none here: our own hold (fg_auto_hold_us) is what keeps it inside.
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

/* ---- The words for the frame rate counter (the port's, under the big number) ----
 *
 * One short line, with the engine's name ("DLSS FG", "FSR FG"): while frames are made "Base 170 \xC2\xB7 DLSS FG x2" (the
 * game's own rate, a middle dot, the amount), else the state ("DLSS FG paused (menu)", "FSR FG off (60 Hz display)"), each
 * about 28 characters at most. The long reasons are in the [FG] log lines and Settings' help (rsxc_fg_why_text). */
#define FG_MAKER_NONE 0   /* frame generation is Off in Settings */
#define FG_MAKER_FSR  1
#define FG_MAKER_DLSS 2

static inline const char* fg_maker_name(int maker)
{
    return maker == FG_MAKER_DLSS ? "DLSS FG" : maker == FG_MAKER_FSR ? "FSR FG" : "FG";
}

/* A code's state in a few words, to follow the engine's name: "paused (menu)". refresh_mhz is the display (the "past
 * the display" case names it; 0: not known), maker the engine (what the Upscaler has to be differs). Empty for no code. */
static inline void fg_why_short(char* out, size_t n, int why, int refresh_mhz, int maker)
{
    if (!out || n == 0) return;
    out[0] = 0;
    switch (why) {
    case FG_WHY_PAST_DISPLAY:
        if (refresh_mhz > 0) snprintf(out, n, "off (%d Hz display)", (int)((refresh_mhz + 500) / 1000));
        else snprintf(out, n, "off (slow display)");
        break;
    case FG_WHY_HDR:        snprintf(out, n, "off (HDR)"); break;
    case FG_WHY_NOT_FRONT:  snprintf(out, n, "paused (not in front)"); break;
    case FG_WHY_NO_INPUTS:  snprintf(out, n, "paused (no picture)"); break;
    case FG_WHY_ENGINE:     snprintf(out, n, "could not start"); break;
    case FG_WHY_MENU:       snprintf(out, n, "paused (menu)"); break;
    case FG_WHY_NO_AA:      snprintf(out, n, maker == FG_MAKER_DLSS ? "off (needs FSR/DLSS)" : "off (set an Upscaler)"); break;
    default: break;
    }
}

/* The counter's line: 1 when there is one in out, 0 when there is none to show (frame generation Off in Settings,
 * maker 0; or no reason and no amount known yet). why 0 and mult >= 2: frames are made, base_fps the game's rate. */
static inline int fg_counter_text(char* out, size_t n, int maker, int why, int mult, int base_fps, int refresh_mhz)
{
    if (!out || n == 0) return 0;
    out[0] = 0;
    if (maker != FG_MAKER_FSR && maker != FG_MAKER_DLSS) return 0;
    if (why == FG_WHY_NONE) {
        if (mult < 2) return 0;
        snprintf(out, n, "Base %d \xC2\xB7 %s x%d", base_fps < 0 ? 0 : base_fps, fg_maker_name(maker), mult);
        return 1;
    }
    char state[40];
    fg_why_short(state, sizeof state, why, refresh_mhz, maker);
    if (!state[0]) return 0;
    snprintf(out, n, "%s %s", fg_maker_name(maker), state);
    return 1;
}

#endif

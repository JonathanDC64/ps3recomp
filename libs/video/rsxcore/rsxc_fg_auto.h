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
    FG_WHY_ENGINE,         /* the engine did not start, or cannot run here */
    FG_WHY_REACHES         /* no frame rate cap, and the game reaches the display's rate on its own (fg_gate_step) */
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
 * (unlocked): uncapped takes 2x from 120 Hz, with the drawn rate held (fg_auto_limit_us). drawn_mhz: the rate the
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

/* ---- With no frame rate cap: only when the game cannot reach the display's rate on its own ----
 *
 * Frames made for a game that already draws at the display's rate show nothing the display could not show, and
 * cost the drawn rate (the rate is held under the display for them, fg_auto_limit_us). So with no cap Auto makes
 * frames only while the game, left to itself, draws below the display's refresh. The game left to itself is
 * measured, never assumed: the frames it draws per second (scene frames, not menus or loading) while none are made.
 * While frames are made the drawn rate is held, so it says nothing about what the game could do; a short probe
 * (made frames off, the hold off) every so often measures it again, and the gaps between probes grow while the
 * game stays under the display's rate.
 *
 *   WATCH  no frames made, the drawn rate measured (windows of 1 s). Under FG_GATE_LOW_PCT of the refresh in
 *          two windows in a row: GEN. Windows with too few frames (loading, a pause) say nothing.
 *   GEN    frames made. FG_GATE_FIRST_US after it began (and then each gap): PROBE.
 *   PROBE  frames off for one window (after a settle of FG_GATE_SETTLE_US). At FG_GATE_REACH_PCT of the refresh or
 *          more: WATCH (and the gap starts again at its first). Less: GEN, the gap doubled up to FG_GATE_MAX_US.
 * The two percentages apart (90 and 95) are the hysteresis: a game near the display's rate does not flap.
 * The state is the caller's (FgGate, zeroed to start); microseconds and a count of the scene frames drawn so far. */
#define FG_GATE_WIN_US      1000000
#define FG_GATE_SETTLE_US    400000
#define FG_GATE_FIRST_US    8000000
#define FG_GATE_MAX_US    120000000
#define FG_GATE_MIN_FRAMES        8   /* frames in a window for it to count (4 s of a game at 8 fps would not) */
#define FG_GATE_LOW_PCT          90
#define FG_GATE_REACH_PCT        95

enum { FG_GATE_WATCH = 0, FG_GATE_GEN, FG_GATE_PROBE };

/* One window of the drawn rate (the gate's and the capped rate's): 0 while it is open, else it ends: 1 with too few
 * frames in it to judge (*rate_mhz 0), 2 with its rate in *rate_mhz. The next window begins at now. */
static inline int fg_window_step(int64_t* t_win, uint64_t* n_win, int64_t now, uint64_t drawn, int64_t* rate_mhz)
{
    if (now - *t_win < FG_GATE_WIN_US) return 0;
    const int64_t dt = now - *t_win;
    const uint64_t n = drawn - *n_win;
    const int enough = n >= FG_GATE_MIN_FRAMES;
    *rate_mhz = enough ? (int64_t)n * 1000000000LL / dt : 0;
    *t_win = now;
    *n_win = drawn;
    return enough ? 2 : 1;
}

/* With a frame rate cap: the rate the game really draws at (scene frames per second, windows of 1 s as the gate's;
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

typedef struct FgGate {
    int      state;
    int      armed;          /* the window below has begun (the settle is over) */
    int      low;            /* WATCH: windows in a row under FG_GATE_LOW_PCT */
    int64_t  t_win;          /* when the window begins (while not armed: when the settle ends) */
    uint64_t n_win;          /* frames drawn at the window's begin */
    int64_t  next_probe;     /* GEN: when the next probe is */
    int64_t  gap;            /* the gap the next probe will have after a failed one */
    int      rate_mhz;       /* the last window's rate (mHz), 0 when none yet */
} FgGate;

/* 1: frames are made now (GEN), 0: not (WATCH, or the probe). refresh_mhz: the display's (0: taken as 60 Hz). */
static inline int fg_gate_step(FgGate* g, int64_t now, uint64_t drawn, int refresh_mhz)
{
    const int64_t r = refresh_mhz > 0 ? refresh_mhz : 60000;
    if (g->state == FG_GATE_GEN) {
        if (now < g->next_probe) return 1;
        g->state = FG_GATE_PROBE;
        g->armed = 0;
        g->t_win = now + FG_GATE_SETTLE_US;
        return 0;
    }
    if (!g->armed) {
        if (g->t_win == 0) g->t_win = now + FG_GATE_SETTLE_US;   /* (the start: the settle first as well) */
        if (now < g->t_win) return 0;
        g->armed = 1;
        g->t_win = now;
        g->n_win = drawn;
        return 0;
    }
    int64_t rate = 0;   /* mHz */
    const int win = fg_window_step(&g->t_win, &g->n_win, now, drawn, &rate);
    if (!win) return 0;
    const int enough = win == 2;
    g->rate_mhz = (int)rate;
    if (g->state == FG_GATE_WATCH) {
        g->low = enough && rate * 100 < r * FG_GATE_LOW_PCT ? g->low + 1 : 0;
        if (g->low >= 2) {
            g->state = FG_GATE_GEN;
            g->low = 0;
            g->armed = 0;
            if (g->gap < FG_GATE_FIRST_US) g->gap = FG_GATE_FIRST_US;
            g->next_probe = now + FG_GATE_FIRST_US;
            return 1;
        }
        return 0;
    }
    /* PROBE: the verdict */
    g->armed = 0;
    if (!enough) {   /* (nothing was drawn to measure: loading, a pause: not a failure, look again soon) */
        g->state = FG_GATE_GEN;
        g->next_probe = now + FG_GATE_FIRST_US / 2;
        return 1;
    }
    if (rate * 100 >= r * FG_GATE_REACH_PCT) {
        g->state = FG_GATE_WATCH;
        g->low = 0;
        g->gap = FG_GATE_FIRST_US;
        g->t_win = now;   /* (the window carries on: the game runs as it did) */
        g->armed = 1;
        return 0;
    }
    g->state = FG_GATE_GEN;
    g->gap = g->gap < FG_GATE_FIRST_US ? FG_GATE_FIRST_US : g->gap * 2 > FG_GATE_MAX_US ? FG_GATE_MAX_US : g->gap * 2;
    g->next_probe = now + g->gap;
    return 1;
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

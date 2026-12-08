/*
 * ps3recomp rsxcore - the rules that need no renderer, so a test can run them (tests/test_rsx_up_rules.c, ctest
 * rsx_up_rules). Header only, C99 (and C++). Two sets:
 *
 * RSX_UPSCALE's window-resize rules (rsxc_up.inc and rsxc_dlss.inc have the state around them). A window resize
 * reaches the renderer in two steps: the display buffers (ui_res_apply) take the new UI size first, and the render
 * targets follow one batch later (rsx_scale_apply, the scale the new size derives). For that one batch the render
 * size is the old one against the new output size, and an upscaler made for that pair fails (DLSS: NGX 0xBAD00005
 * when the render size is the larger). up_rule_*.
 *
 * The upscaler and frame generation rules: from plain inputs (the AA choice, the Upscaler's scale, the frame
 * generation engine, whether HDR output blocks it, what the renderer and GPU can run, the files, the display and the
 * frame rate cap) which AA engine really runs, which frame generation engine makes frames, and why not. Nothing of
 * the renderer is in here, so a test runs every pairing. The renderer takes its answers from here (rsxc_fg.inc:
 * fg_aa_ok, fgm_why; rsxc_dlss.inc: rsxc_up_why_text), so the menu's rows, the counter's FG line
 * (rsxc_fg_counter_line) and the [FG] log say the same thing. upr_decide puts them together for one set of choices;
 * the renderer's own state (the 2 s hold on Auto, the window in front, a frame with no depth and motion, the F1 menu)
 * is the per-frame part that fg_why_pick also takes. upr_*, fg_why_*, UP_WHY_*.
 *
 * RSX_AA: 0 Off, 1 FXAA, 2 SMAA, 3 TAA, 4 FSR 3.1, 5 DLSS (DLAA at native).
 */
#ifndef RSXC_UP_RULES_H
#define RSXC_UP_RULES_H

#include <stdint.h>
#include <string.h>

#include "rsxc_fg_auto.h"

/* The render targets are at the scale the UI's size asks for (or RSX_UPSCALE is off, or the UI's size is not
 * known yet: nothing to wait for). A batch that is not settled runs TAA at the render size and tries no upscaler,
 * and no failure is remembered for it. */
static inline int up_rule_settled(int on, uint32_t scale_pct, uint32_t scale_wanted)
{
    return !on || !scale_wanted || scale_pct == scale_wanted;
}

/* An upscaler's pair of sizes can be made: the render size is not past the output on either axis (equal sizes are
 * DLAA). */
static inline int up_rule_sizes_ok(uint32_t w, uint32_t h, uint32_t ow, uint32_t oh)
{
    return w && h && ow && oh && w <= ow && h <= oh;
}

/* The [UPSCALE] line: said again when the engine, the percent, the sizes or whether the upscaler can run changed.
 * `again` is set when only the last one did, from "cannot run" to "can" (the line then says the upscaler is back). */
typedef struct {
    int      shown, mode, pct, ok;
    uint32_t rw, rh, uw, uh;
} UpLine;

static inline int up_rule_line(UpLine* s, int mode, int pct, uint32_t rw, uint32_t rh, uint32_t uw, uint32_t uh, int ok,
                               int* again)
{
    *again = 0;
    if (s->shown && s->mode == mode && s->pct == pct && s->rw == rw && s->rh == rh && s->uw == uw && s->uh == uh &&
        s->ok == ok)
        return 0;
    *again = s->shown && !s->ok && ok && s->mode == mode && s->pct == pct && s->rw == rw && s->rh == rh &&
             s->uw == uw && s->uh == uh;
    s->shown = 1; s->mode = mode; s->pct = pct; s->rw = rw; s->rh = rh; s->uw = uw; s->uh = uh; s->ok = ok;
    return 1;
}

/* RSX_AA's values. */
enum { UPR_AA_OFF = 0, UPR_AA_FXAA, UPR_AA_SMAA, UPR_AA_TAA, UPR_AA_FSR, UPR_AA_DLSS };

/* Why the upscaler RSX_AA names (4 FSR, 5 DLSS) is not running: set where it fails, cleared when it ran (ffx_run,
 * dlss_run); rsxc_up_why (rsxc_dlss.inc) tells a menu, upr_why_text the words. TAA runs in its place. */
enum { UP_WHY_NONE, UP_WHY_BACKEND, UP_WHY_FILES, UP_WHY_RUNTIME, UP_WHY_GPU, UP_WHY_DRIVER, UP_WHY_START };

/* RSX_AA as the renderer reads it (aa_mode): 1..5, anything else 0. */
static inline int upr_aa(int v) { return v >= 1 && v <= 5 ? v : 0; }

/* The AA choice is one the frame generation engine takes its inputs from: FSR's any temporal one (TAA, FSR, DLSS
 * or DLAA), DLSS's the two upscalers (FSR, DLSS or DLAA). Off, FXAA and SMAA give neither one depth and motion. */
static inline int upr_fg_takes(int maker, int aa)
{
    aa = upr_aa(aa);
    if (maker == FG_MAKER_DLSS) return aa == UPR_AA_FSR || aa == UPR_AA_DLSS;
    if (maker == FG_MAKER_FSR) return aa >= UPR_AA_TAA;
    return 0;
}

/* Why no frames are made (FG_WHY_*, rsxc_fg_auto.h), in the order a game frame is judged by the renderer (fgm_why):
 * HDR output that blocks the engine, then no amount (held < 2: a fixed amount the engine cannot make is the engine's,
 * else 2x does not fit the display), the F1 menu, an AA the engine takes nothing from, the window not in front, a frame
 * with no depth and motion. hdr_blocks: fg_hdr_blocks (rsxc_fg.inc): HDR output is on and this engine does not take it
 * (DLSS's with a scRGB swap chain, as HDR10 was refused or RSX_HDR_PQ=2; either one with RSX_FG_HDR=0); FSR 3.1 takes
 * scRGB and HDR10, so HDR output alone does not block it. held: the multiplier in force; fixed: RSX_FG_MULT (0 Auto). */
static inline int fg_why_pick(int hdr_blocks, int held, int fixed, int menu, int aa_ok, int front, int no_inputs)
{
    if (hdr_blocks) return FG_WHY_HDR;
    if (held < 2) return fixed >= 2 ? FG_WHY_ENGINE : FG_WHY_PAST_DISPLAY;
    if (menu) return FG_WHY_MENU;
    if (!aa_ok) return FG_WHY_NO_AA;
    if (!front) return FG_WHY_NOT_FRONT;
    if (no_inputs) return FG_WHY_NO_INPUTS;
    return FG_WHY_NONE;
}

/* The words for an FG_WHY_* code, plain (the [FG] log lines, Settings' help; the counter has fg_why_short). */
static inline const char* fg_why_text(int why)
{
    switch (why) {
    case FG_WHY_PAST_DISPLAY: return "the frame rate times two is past the display's refresh";
    case FG_WHY_HDR:          return "HDR output is on, in a form this engine cannot make frames from";
    case FG_WHY_NOT_FRONT:    return "the game window is not in front";
    case FG_WHY_NO_INPUTS:    return "no game picture to make frames from (menu, movie or loading)";
    case FG_WHY_ENGINE:       return "frame generation could not start here";
    case FG_WHY_MENU:         return "the F1 menu is open (frame generation waits for it to close)";
    case FG_WHY_NO_AA:        return "frame generation needs an Upscaler: TAA, FSR or DLSS (DLSS frame generation: FSR or DLSS)";
    default:                  return "";
    }
}

/* The words for an UP_WHY_* code, plain, to read after "<engine> is not running: " ("" for none). */
static inline const char* upr_why_text(int why)
{
    switch (why) {
    case UP_WHY_BACKEND: return "it needs an NVIDIA card, on Windows or Linux";
    case UP_WHY_FILES:   return "its files are missing";
    case UP_WHY_RUNTIME: return "the Microsoft Visual C++ runtime it needs is missing";
    case UP_WHY_GPU:     return "this graphics card cannot run it (it needs an NVIDIA RTX card)";
    case UP_WHY_DRIVER:  return "the graphics driver is too old for it: update the driver";
    case UP_WHY_START:   return "it could not start (the log says why)";
    default:             return "";
    }
}

/* DLSS goes down to Ultra Performance (3x) and no further: a smaller scale is this with it. */
#define UPR_PCT_DLSS_MIN 33

/* The scale in use for RSX_UPSCALE's percent (25..99; 0 off) with RSX_AA aa (up_pct): DLSS's floor while DLSS is the
 * choice on a renderer that has it (dlss_backend), running or not (TAA in its place keeps the scale). */
static inline int upr_pct(int pct, int aa, int dlss_backend)
{
    return pct > 0 && pct < UPR_PCT_DLSS_MIN && upr_aa(aa) == UPR_AA_DLSS && dlss_backend ? UPR_PCT_DLSS_MIN : pct;
}

/* The choices and what is there. Zero for anything not known; refresh 0 counts as 60 Hz (fg_auto_multiplier). */
typedef struct UprIn {
    int aa;           /* RSX_AA */
    int scale_pct;    /* RSX_UPSCALE as the renderer takes it: 0 native, 25..99 below it */
    int fg;           /* FG_MAKER_*: RSX_FG's engine (0 Off) */
    int fg_mult;      /* RSX_FG_MULT: 0 Auto, else the fixed amount */
    int hdr_blocks;   /* HDR output keeps this engine from making frames (fg_hdr_blocks), not just on */
    int dlss_backend; /* the renderer has NVIDIA's DLSS and its frame generation (D3D12, and Vulkan on Windows and
                       * Linux; not a Mac). FSR 3.1's upscaler and frame generation run on every renderer. */
    int up_fail;      /* UP_WHY_* the named upscaler's load or start left (files, runtime, GPU, driver, start); 0 none */
    int fg_gpu;       /* the GPU can run the frame generation engine (DLSS's: an RTX 40 or newer; FSR's: any) */
    int fg_files;     /* its files are there */
    int fg_fail;      /* it did not start */
    int fg_most;      /* the most it makes (FSR 2, DLSS the GPU's); 0: not known (taken as 2) */
    int refresh_mhz;  /* the display */
    int cap_mhz;      /* the frame rate cap (fg_cap_mhz), 0 none */
    int drawn_mhz;    /* the rate the game draws at, measured; 0 not known */
} UprIn;

typedef struct UprOut {
    int aa_run;       /* the AA engine that runs: RSX_AA, or TAA (3) where FSR or DLSS cannot */
    int up_why;       /* UP_WHY_*: why the named upscaler is not the one that runs */
    int upscale;      /* the 3D picture is drawn below the window's size (a scale and a temporal AA) */
    int scale_pct;    /* the scale in use: 100 native; with DLSS the choice, not under UPR_PCT_DLSS_MIN (upr_pct) */
    int dlaa;         /* DLSS at native: DLAA */
    int fg_run;       /* FG_MAKER_* that makes frames, 0 none */
    int fg_why;       /* FG_WHY_*: why it does not (0 with frame generation Off) */
    int fg_mult;      /* the amount made, 0 none */
} UprOut;

/* One set of choices, judged as a game frame with depth and motion, the window in front and no menu open. */
static inline UprOut upr_decide(const UprIn* in)
{
    UprOut o;
    memset(&o, 0, sizeof o);
    const int aa = upr_aa(in->aa);
    o.aa_run = aa;
    if (aa == UPR_AA_FSR || aa == UPR_AA_DLSS) {
        if (aa == UPR_AA_DLSS && !in->dlss_backend) o.up_why = UP_WHY_BACKEND;
        else if (in->up_fail > UP_WHY_NONE && in->up_fail <= UP_WHY_START) o.up_why = in->up_fail;
        if (o.up_why) o.aa_run = UPR_AA_TAA;
    }
    o.upscale = in->scale_pct > 0 && in->scale_pct < 100 && o.aa_run >= UPR_AA_TAA;
    o.scale_pct = 100;
    if (o.upscale) {
        o.scale_pct = upr_pct(in->scale_pct < 25 ? 25 : in->scale_pct, aa, in->dlss_backend);
    }
    o.dlaa = o.aa_run == UPR_AA_DLSS && !o.upscale;

    const int maker = in->fg == FG_MAKER_FSR || in->fg == FG_MAKER_DLSS ? in->fg : FG_MAKER_NONE;
    if (maker == FG_MAKER_NONE) return o;
    if ((maker == FG_MAKER_DLSS && !in->dlss_backend) || !in->fg_gpu || !in->fg_files || in->fg_fail) {
        o.fg_why = FG_WHY_ENGINE;
        return o;
    }
    const int most = maker == FG_MAKER_FSR ? 2 : in->fg_most >= 2 ? in->fg_most : 2;
    const int held = in->fg_mult >= 2 ? (in->fg_mult > most ? most : in->fg_mult)
                                      : fg_auto_multiplier(in->refresh_mhz, in->cap_mhz, most, in->drawn_mhz, 0);
    /* DLSS's frame generation takes the upscalers' inputs only: with the named one not running (TAA in its place)
     * the frames come with none, as the renderer finds frame by frame */
    const int no_inputs = maker == FG_MAKER_DLSS && o.aa_run == UPR_AA_TAA;
    o.fg_why = fg_why_pick(in->hdr_blocks, held, in->fg_mult, 0, upr_fg_takes(maker, aa), 1, no_inputs);
    if (o.fg_why == FG_WHY_NONE) {
        o.fg_run = maker;
        o.fg_mult = held;
    }
    return o;
}

/* For a menu's notes, before the game runs (rsxc_up_rule_fg_why): the rules for these choices alone, with the engine taken
 * as ready on a renderer that has it and a fixed 2x (so the display does not matter): FG_WHY_NONE, FG_WHY_HDR or
 * FG_WHY_NO_AA.
 * hdr_blocks as in fg_why_pick (the caller says whether HDR output would block this engine). */
static inline int upr_fg_rule(int maker, int aa, int hdr_blocks)
{
    UprIn in;
    memset(&in, 0, sizeof in);
    in.aa = aa;
    in.fg = maker;
    in.fg_mult = 2;
    in.hdr_blocks = hdr_blocks;
    in.dlss_backend = in.fg_gpu = in.fg_files = 1;
    return upr_decide(&in).fg_why;
}

#endif

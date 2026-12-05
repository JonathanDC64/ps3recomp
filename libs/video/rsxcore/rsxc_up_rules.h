/*
 * ps3recomp rsxcore - RSX_UPSCALE's rules that need no renderer, so a test can run them
 * (tests/test_rsx_up_rules.c). rsxc_up.inc and rsxc_dlss.inc have the state around them.
 *
 * A window resize reaches the renderer in two steps: the display buffers (ui_res_apply) take the new UI size
 * first, and the render targets follow one batch later (rsx_scale_apply, the scale the new size derives). For
 * that one batch the render size is the old one against the new output size, and an upscaler made for that pair
 * fails (DLSS: NGX 0xBAD00005 when the render size is the larger). Header only, C99.
 */
#ifndef RSXC_UP_RULES_H
#define RSXC_UP_RULES_H

#include <stdint.h>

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

#endif

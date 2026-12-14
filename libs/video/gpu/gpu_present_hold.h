/*
 * ps3recomp - the portable renderer's GPU layer: holding frames n refreshes by asking for their present times
 *
 * Interval n (2 to 4: RSX_VSYNC=n, the port's DES_VSYNC=even) keeps each frame on the display n refreshes.
 * Where a swap chain can wait for a present to go up (present_wait), gpu_vk_swap.c's present_gate does it.
 * Where it cannot but can ask for the time a present goes up (VK_GOOGLE_display_timing: every Android
 * device), each present asks for the vsync n refreshes after the one the last present asked for, a quarter
 * refresh early; the system shows the frame at the first vsync at or after that time. So a frame that comes
 * a little late still goes up in its place, where at once it would go up a refresh late and the next a
 * refresh early (shown for n + 1, then n - 1).
 *
 * A frame that went up later than asked (the past presents' times say so a frame or two later) moves the
 * frames after it later by the refreshes it missed, once for the frames already asked for. So the hold
 * grows to what the frames need. A hold of more than n + 2 refreshes ahead of the present comes back a
 * refresh at a time: after a long frame the game's frames come at their own pace again, and they would
 * otherwise wait on the long one for good. The times the system reports put the aim on its vsyncs.
 *
 * Times in nanoseconds on one clock (CLOCK_MONOTONIC on Android). No Vulkan here: test_present_hold.c runs
 * it on numbers.
 */
#ifndef GPU_PRESENT_HOLD_H
#define GPU_PRESENT_HOLD_H

#include <stdint.h>

typedef struct gpu_present_hold {
    int64_t  next;       /* the vsync the next present aims at; 0 = none (the next present starts again) */
    uint64_t last_id;    /* the last present asked for */
    uint64_t moved_id;   /* the presents up to this one were asked for before the last move: theirs is its lateness */
    uint32_t moves;      /* moves later (a frame missed its vsync), */
    uint32_t backs;      /* and refreshes come back (the hold was more than n + 2 refreshes) */
} gpu_present_hold;

static inline int64_t gpu_present_hold_floor_div(int64_t a, int64_t b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

/* A past present's times: the time asked for (0: none, it was not held) and when it went up (0: not known). */
static inline void gpu_present_hold_seen(gpu_present_hold* h, int64_t period, uint64_t id, int64_t asked,
                                         int64_t shown)
{
    if (!h->next || !asked || !shown || period <= 0) return;
    /* on the display's grid: the vsync nearest the aim */
    h->next = shown + gpu_present_hold_floor_div(h->next - shown + period / 2, period) * period;
    if (id <= h->moved_id) return;
    const int64_t aimed = asked + period / 4;
    if (shown > aimed + period / 2) {
        h->next += (shown - aimed + period / 2) / period * period;
        h->moved_id = h->last_id;
        h->moves++;
    }
}

/* The refreshes at the display's refresh now (period) that last as long as n refreshes at the refresh its mode
 * says (mode; 0: not known, n as it is), to 8 at most: the time the hold was asked for, kept. A phone told the frame
 * rate runs its screen slower than the mode (120 Hz at 30 Hz for 30 frames a second) and faster again while it is
 * touched: n of those refreshes would hold each frame n times as long. Below 2, nothing to hold. */
static inline uint32_t gpu_present_hold_refreshes(uint32_t n, int64_t mode, int64_t period)
{
    if (mode <= 0 || period <= 0) return n;
    const int64_t r = ((int64_t)n * mode + period / 2) / period;
    return r < 1 ? 1u : r > 8 ? 8u : (uint32_t)r;
}

/* The time the present with this id asks for, at now: the vsync it aims at less a quarter refresh. */
static inline int64_t gpu_present_hold_ask(gpu_present_hold* h, int64_t period, uint32_t n, int64_t now,
                                           uint64_t id)
{
    if (period <= 0 || n < 2) {
        h->next = 0;
        return 0;
    }
    if (!h->next) {
        h->next = now + 2 * period;   /* (on the grid once a present's time comes back) */
    } else {
        while (h->next - period / 4 > now + (int64_t)(n + 2) * period) {
            h->next -= period;
            h->backs++;
        }
        if (h->next - period / 4 < now) {   /* fell behind (a stall): from the next refresh */
            h->next += gpu_present_hold_floor_div(now - (h->next - period / 4) + period - 1, period) * period;
            h->moved_id = h->last_id;
            h->moves++;
        }
    }
    const int64_t ask = h->next - period / 4;
    h->last_id = id;
    h->next += (int64_t)n * period;
    return ask;
}

#endif

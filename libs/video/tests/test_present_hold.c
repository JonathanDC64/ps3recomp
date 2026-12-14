/* The present hold (gpu_present_hold.h): the times interval n asks for where a swap chain can ask for a
 * present's time but not wait for one (VK_GOOGLE_display_timing on Android). Numbers only: a display model
 * shows each frame at the first vsync at or after the later of the time asked for and the time it is ready.
 *   cmake --build build --target test_present_hold && ctest --test-dir build -R present_hold
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gpu_present_hold.h"

#define P 16666667ll   /* 60 Hz */

/* the display: the first vsync (phase ph) at or after t */
static int64_t vsync_at(int64_t t, int64_t ph)
{
    return ph + -gpu_present_hold_floor_div(-(t - ph), P) * P;
}

/* A run of frames presented every n refreshes, the k-th of every `every` `late_ns` late (0: none), ready
 * gpu_ns after its present; the hold on (or off: shown at the first vsync it is ready for). The system's
 * times come back `fb` frames later. Returns how many frames stayed up other than n refreshes after the
 * first `warm`; *moves gets the hold's moves. */
static int run(int hold_on, uint32_t n, int frames, int every, int64_t late_ns, int64_t gpu_ns, int fb, int warm,
               uint32_t* moves)
{
    gpu_present_hold h;
    memset(&h, 0, sizeof h);
    static int64_t asked[4096], shown[4096];
    const int64_t ph = 5000000;   /* the display's phase, not known to the hold at first */
    int off = 0;
    for (int i = 0; i < frames; i++) {
        const int64_t call = 1000000000ll + (int64_t)i * n * P + (every && i % every == every - 1 ? late_ns : 0);
        if (i >= fb) gpu_present_hold_seen(&h, P, (uint64_t)(i - fb + 1), asked[i - fb], shown[i - fb]);
        asked[i] = hold_on ? gpu_present_hold_ask(&h, P, n, call, (uint64_t)(i + 1)) : 0;
        const int64_t ready = call + gpu_ns;
        int64_t up = vsync_at(ready > asked[i] ? ready : asked[i], ph);
        if (i && up < shown[i - 1] + P) up = shown[i - 1] + P;   /* (one frame a vsync at most) */
        shown[i] = up;
        if (i > warm && shown[i] - shown[i - 1] != (int64_t)n * P) off++;
    }
    if (moves) *moves = h.moves;
    return off;
}

int main(void)
{
    gpu_present_hold h;
    setvbuf(stdout, NULL, _IONBF, 0);   /* (the numbers show before a failed assert) */

    /* below interval 2: nothing asked, and the hold starts again */
    memset(&h, 0, sizeof h);
    h.next = 123;
    assert(gpu_present_hold_ask(&h, P, 1, 1000, 1) == 0 && h.next == 0);
    assert(gpu_present_hold_ask(&h, 0, 2, 1000, 1) == 0);   /* (no refresh known) */

    /* n refreshes of the mode's, at the refresh the display runs now: 4 of 120 Hz are 1 of 30 Hz, 2 of 60 Hz,
     * 4 of 120 Hz (a mode read in whole hertz, 59 for 59.94, still gives 2); nothing known keeps n */
    assert(gpu_present_hold_refreshes(4, 8333333, 33291000) == 1);
    assert(gpu_present_hold_refreshes(4, 8333333, 16645000) == 2);
    assert(gpu_present_hold_refreshes(4, 8333333, 8322000) == 4);
    assert(gpu_present_hold_refreshes(2, 1000000000 / 59, 16683000) == 2);
    assert(gpu_present_hold_refreshes(3, 0, 16683000) == 3 && gpu_present_hold_refreshes(3, 16683000, 0) == 3);
    assert(gpu_present_hold_refreshes(4, 33333333, 4166666) == 8);   /* (at most 8) */

    /* the first: two refreshes ahead, a quarter early; then n refreshes apart */
    memset(&h, 0, sizeof h);
    int64_t a1 = gpu_present_hold_ask(&h, P, 2, 1000000000ll, 1);
    assert(a1 == 1000000000ll + 2 * P - P / 4);
    int64_t a2 = gpu_present_hold_ask(&h, P, 2, 1000000000ll + 2 * P, 2);
    assert(a2 - a1 == 2 * P && h.moves == 0 && h.backs == 0);

    /* a time come back: the aim goes on the display's grid (the nearest vsync) */
    memset(&h, 0, sizeof h);
    a1 = gpu_present_hold_ask(&h, P, 2, 0, 1);
    gpu_present_hold_seen(&h, P, 1, a1, a1 + P / 4 + 3000000);   /* up 3 ms after the aim: the grid's phase */
    a2 = gpu_present_hold_ask(&h, P, 2, 2 * P, 2);
    assert(a2 == a1 + 3000000 + 2 * P && h.moves == 0);

    /* a frame up a refresh late moves the frames after it, once for those already asked for */
    memset(&h, 0, sizeof h);
    a1 = gpu_present_hold_ask(&h, P, 2, 0, 1);
    a2 = gpu_present_hold_ask(&h, P, 2, 2 * P, 2);
    const int64_t a3 = gpu_present_hold_ask(&h, P, 2, 4 * P, 3);
    gpu_present_hold_seen(&h, P, 1, a1, a1 + P / 4 + P);       /* frame 1: a refresh late */
    assert(h.moves == 1 && h.moved_id == 3);
    gpu_present_hold_seen(&h, P, 2, a2, a2 + P / 4 + P);       /* frame 2 after it: the same move */
    gpu_present_hold_seen(&h, P, 3, a3, a3 + P / 4 + P);
    assert(h.moves == 1);
    const int64_t a4 = gpu_present_hold_ask(&h, P, 2, 6 * P, 4);
    assert(a4 == a3 + 3 * P);                                  /* 2 refreshes after frame 3's place, moved one */
    gpu_present_hold_seen(&h, P, 4, a4, a4 + P / 4 + P);       /* frame 4, asked after the move, late again: moves */
    assert(h.moves == 2);

    /* a hold more than n + 2 refreshes ahead comes back a refresh at a time */
    memset(&h, 0, sizeof h);
    gpu_present_hold_ask(&h, P, 2, 0, 1);
    h.next += 6 * P;   /* (a long frame moved it) */
    const int64_t ab = gpu_present_hold_ask(&h, P, 2, 2 * P, 2);
    assert(ab <= 2 * P + 4 * P && ab > 2 * P + 3 * P && h.backs > 0);

    /* a stall: the aim gone by, so from the next refresh after now, a move */
    memset(&h, 0, sizeof h);
    gpu_present_hold_ask(&h, P, 2, 0, 1);
    const int64_t as = gpu_present_hold_ask(&h, P, 2, 40 * P, 2);
    assert(as >= 40 * P && as < 41 * P && h.moves == 1);

    /* The display model. Every 10th frame half a refresh late (8 ms), ready 14 ms after its present (the
     * vsync 21.7 ms after): now, the late frame goes up a refresh late and the next a refresh early; held,
     * every frame stays up 2 refreshes. */
    uint32_t mv = 0;
    const int off_now = run(0, 2, 600, 10, 8000000, 14000000, 2, 20, NULL);
    const int off_held = run(1, 2, 600, 10, 8000000, 14000000, 2, 20, &mv);
    printf("late every 10th: not held %d frames off 2 refreshes, held %d (%u moves)\n", off_now, off_held, mv);
    assert(off_now >= 100 && off_held == 0 && mv <= 2);
    /* steady frames: nothing off either way, no moves */
    assert(run(0, 2, 600, 0, 0, 14000000, 2, 20, NULL) == 0);
    assert(run(1, 2, 600, 0, 0, 14000000, 2, 20, &mv) == 0 && mv == 0);
    /* late by more than the hold's room (30 ms): the first such frame goes up late, the hold moves a refresh
     * later, and the later late frames fit */
    const int off_big = run(1, 2, 600, 10, 30000000, 14000000, 2, 20, &mv);
    printf("30 ms late every 10th: held %d frames off (%u moves)\n", off_big, mv);
    assert(off_big <= 2 && mv == 1);
    /* interval 3 (20 fps), late by more than a refresh: inside the hold's room */
    const int off3 = run(1, 3, 600, 7, 20000000, 10000000, 1, 40, &mv);
    printf("interval 3, 20 ms late every 7th: held %d frames off (%u moves)\n", off3, mv);
    assert(off3 == 0 && mv <= 3);
    printf("present hold: all passed\n");
    return 0;
}

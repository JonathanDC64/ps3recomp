/*
 * test_mv_cut -- the motion vectors' camera cut test (rsxc_mv_cut, libs/video/rsxcore/rsxc_mv.inc), with no
 * GPU and no scene: a turn and a step a batch in, cut or not out. The limits are 25 degrees and 2 m a batch
 * at 60 fps; at a base of 30 fps (rate 2) they are scaled, but only for a camera that was already moving and
 * a turn and step that continue it (at most twice the last one's plus a margin). Prints a line a case and
 * "test_mv_cut: N passed, M failed"; exit 1 on a failure. Also the pairing reach (rsxc_mv_reach, RSX_MV_REACH):
 * 5 m at 60 fps or faster, twice that at 30 or slower, in between by the time.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>

/* The runtime's guest memory base, which the library links against and no case here uses. */
uint8_t* vm_base = NULL;

int rsxc_mv_cut(double co, double sn, double pdeg, double pstep, int rate, int* widened);
float rsxc_mv_reach(double dt);

static int s_pass, s_fail;

static double cosd(double deg) { return cos(deg / 57.29577951308232); }

/* One batch: the turn and step in, the last batch's, the rate; the answer wanted (1 a cut) and widened. */
static void check(const char* name, double deg, double step, double pdeg, double pstep, int rate, int want, int want_wide)
{
    int wide = -1;
    const int got = rsxc_mv_cut(cosd(deg), step, pdeg, pstep, rate, &wide);
    const int ok = got == want && wide == want_wide;
    printf("%s %s: %.0f degrees, %.2f m (last %.0f, %.2f), rate %d: cut %d (wanted %d), widened %d (wanted %d)\n",
           ok ? "ok  " : "FAIL", name, deg, step, pdeg, pstep, rate, got, want, wide, want_wide);
    if (ok) s_pass++; else s_fail++;
}

int main(void)
{
    /* The old limits, at 60 fps (rate 1) whatever the last batch did: nothing is scaled. */
    check("60 fps, 24 degrees", 24, 0.1, 20, 0.1, 1, 0, 0);
    check("60 fps, 26 degrees", 26, 0.1, 20, 0.1, 1, 1, 0);
    check("60 fps, 26 degrees from rest", 26, 0.1, 0, 0, 1, 1, 0);
    check("60 fps, 2.5 m", 5, 2.5, 5, 2.4, 1, 1, 0);
    check("60 fps, 45 degrees while moving at 20", 45, 0.1, 20, 0.1, 1, 1, 0);
    /* 30 fps, a steady stick turn: not a cut, at 20 degrees (under the old limit) and at 30 (over it). */
    check("30 fps, steady 20 degrees", 20, 0.1, 20, 0.1, 2, 0, 0);
    check("30 fps, steady 30 degrees", 30, 0.1, 30, 0.1, 2, 0, 1);
    check("30 fps, ramp 13 to 30 degrees", 30, 0.1, 13, 0.1, 2, 0, 1);
    check("30 fps, 49 degrees after 30", 49, 0.1, 30, 0.1, 2, 0, 1);
    check("30 fps, 51 degrees after 30", 51, 0.1, 30, 0.1, 2, 1, 0);
    /* A shot change or a warp: from rest, or a jump in one batch. */
    check("30 fps, rest, then 37 degrees", 37, 0.04, 0, 0, 2, 1, 0);
    check("30 fps, rest, then 66 degrees", 66, 0.04, 0, 0, 2, 1, 0);
    check("30 fps, moving at 10, then 45", 45, 0.1, 10, 0.1, 2, 1, 0);
    check("30 fps, moving at 5, then 30", 30, 0.1, 5, 0.1, 2, 1, 0);
    check("30 fps, rest, then 3 m", 5, 3.0, 0, 0, 2, 1, 0);
    check("30 fps, stepping 0.3 m, then 3 m", 5, 3.0, 5, 0.3, 2, 1, 0);
    check("30 fps, stepping 1.5 m, then 3.5 m", 5, 3.5, 5, 1.5, 2, 0, 1);
    /* Three batches' time (a slow frame): the limit is 75 degrees, and still a consistent turn. */
    check("20 fps, steady 60 degrees", 60, 0.1, 40, 0.1, 3, 0, 1);
    check("20 fps, 80 degrees after 40", 80, 0.1, 40, 0.1, 3, 1, 0);
    check("rate 9 is 3", 74, 0.1, 40, 0.1, 9, 0, 1);
    /* A null widened pointer is fine. */
    { const int got = rsxc_mv_cut(cosd(37), 0.04, 0, 0, 2, 0); printf("%s null widened\n", got ? "ok  " : "FAIL"); if (got) s_pass++; else s_fail++; }
    /* The pairing reach (RSX_MV_REACH): the time between scenes (s) in, metres out. */
    { static const struct { const char* name; double dt; float want; } r[] = {
          { "reach, no time known", 0.0, 5.0f }, { "reach, negative time", -1.0, 5.0f },
          { "reach, 120 fps", 1.0 / 120.0, 5.0f }, { "reach, 60 fps", 1.0 / 60.0, 5.0f },
          { "reach, 60 fps with 1.5 ms of timer noise", 0.0182, 5.0f }, { "reach, 50 fps", 1.0 / 50.0, 6.0f },
          { "reach, 40 fps", 1.0 / 40.0, 7.5f }, { "reach, 30 fps", 1.0 / 30.0, 10.0f },
          { "reach, 20 fps", 1.0 / 20.0, 10.0f }, { "reach, a 2 s stall", 2.0, 10.0f } };
      for (unsigned i = 0; i < sizeof r / sizeof r[0]; i++) {
          const float got = rsxc_mv_reach(r[i].dt);
          const int ok = fabsf(got - r[i].want) < 0.01f;
          printf("%s %s: %.2f m (wanted %.2f)\n", ok ? "ok  " : "FAIL", r[i].name, got, r[i].want);
          if (ok) s_pass++; else s_fail++;
      }
      const float nan_in = rsxc_mv_reach(NAN);
      printf("%s reach, NaN: %.2f m\n", nan_in == 5.0f ? "ok  " : "FAIL", nan_in);
      if (nan_in == 5.0f) s_pass++; else s_fail++; }
    printf("test_mv_cut: %d passed, %d failed\n", s_pass, s_fail);
    return s_fail ? 1 : 0;
}

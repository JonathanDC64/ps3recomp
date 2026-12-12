
#include <time.h>
#include "ps3emu/ps3_knob.h"

/* Debug gates on the per-draw and per-texture-bind paths. A getenv on each
 * call was ~3% of the FIFO thread in a heavy view (~200k lookups a second). */
static int knob_vtx_dump(void)   { static int v = -1; PS3_KNOB(v, getenv("VTX_DUMP") ? 1 : 0); return v; }
static int dbg_movie_bind(void) { static int v = -1; PS3_KNOB(v, getenv("MOVIE_BIND") ? 1 : 0); return v; }
static int dbg_texfmt(void)     { static int v = -1; PS3_KNOB(v, getenv("TEXFMTDBG") ? 1 : 0); return v; }
/* RSX_PRESENT=0: render every frame but never Present it. Behind the lock
 * screen DWM holds each back buffer 250-500 ms without reporting occlusion,
 * so an unattended test run measures DWM instead of the game; this makes it
 * measure the game. Live (console setenv). */
static int knob_present(void)   { static int v = -1; PS3_KNOB(v, ps3_env_int("RSX_PRESENT", 1)); return v; }
#include "rsx_d3d12_backend.h"
#include "rsx_primitives.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_bc_decode.h"
#include "rsx_texture_override.h"
#include "rsx_texture_pack.h"
#include "rsx_load_hint.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

/* RSX_SCALE=<percent> (default 100, 50-800): render the display buffers and
 * the offscreen colour and depth targets at that multiple of their guest size
 * (docs/37); blit_to_window fits the display buffer to the window. The knob is
 * live: render_frame remakes the targets at the next batch (rsx_scale_apply),
 * and until then rsx_scale_pct stays at the scale they were made at. A target
 * whose larger side is
 * RSX_SCALE_MIN (default 64; with RSX_FX on, RSX_FX_SCALE_MIN, see rsx_fx_on)
 * or less stays at its guest size: Demon's Souls's exposure chain (64x64,
 * then 16x16 targets the title reads back) must keep its texel counts.
 * Each target keeps its guest size (w, h; what matching and
 * the guest's viewport use) and its host size (hw, hh; the resource). */
static int up_on(void);            /* (rsxc_up.inc: RSX_UPSCALE) */
static u32 up_scale_wanted(void);
static u32 rsx_scale_wanted(void)
{
    static int p = -1;
    PS3_KNOB(p, ps3_env_int("RSX_SCALE", 100));
    const u32 up = up_scale_wanted();   /* RSX_UPSCALE: the scale it derives from the UI's size, else 0 */
    if (up) return up;
    return (u32)(p < 50 ? 50 : p > 800 ? 800 : p);
}
static u32 s_scale_pct;   /* the scale the targets are at */
static u32 rsx_scale_pct(void)
{
    if (!s_scale_pct) {
        s_scale_pct = rsx_scale_wanted();
        if (s_scale_pct != 100) printf("[D3D12] RSX_SCALE: render targets at %u%%\n", s_scale_pct);
    }
    return s_scale_pct;
}
/* RSX_FX=1 (live, default 0): the fragment-program variants of dr_fxv
 * (rsxc_fp.inc). They read a scaled
 * target of the post chain at the game's step, which the targets of
 * RSX_SCALE_MIN or less (not scaled) do not need but the DoF pair
 * (640x360) does: RSX_FX_SCALE_MIN (default RSX_SCALE_MIN's value) is the
 * threshold while RSX_FX is on, so the port can name a smaller one. */
static int rsx_fx_on(void)
{
    static int on = 0;
    PS3_KNOB(on, ps3_env_int("RSX_FX", 0) != 0);
    return on;
}
static u32 rsx_scale_min_wanted(void)
{
    static int lo = 64;
    PS3_KNOB(lo, rsx_fx_on() ? ps3_env_int("RSX_FX_SCALE_MIN", ps3_env_int("RSX_SCALE_MIN", 64))
                             : ps3_env_int("RSX_SCALE_MIN", 64));
    return (u32)lo;
}
/* RSX_FX_SCALE_MAX=<percent> (live, default 200, 100-800): with RSX_FX on, the
 * targets of the band the FX threshold opens (larger side above
 * RSX_FX_SCALE_MIN, at most RSX_SCALE_MIN) are made at the lesser of RSX_SCALE
 * and this, not the full scale: the blur's pair at 300% would be 1920x1080
 * with 16 samples for each of its taps; below 100% they keep their guest size
 * (rt_host_pct). The band is empty (top 0) with RSX_FX off
 * or an FX threshold at or above RSX_SCALE_MIN, and then so is the cap (0). */
static u32 rsx_scale_band_wanted(void)
{
    static int top = 0;
    PS3_KNOB(top, rsx_fx_on() ? ps3_env_int("RSX_SCALE_MIN", 64) : 0);
    return rsx_fx_on() && (u32)top > rsx_scale_min_wanted() ? (u32)top : 0u;
}
static u32 rsx_scale_cap_wanted(void)
{
    static int cap = 200;
    PS3_KNOB(cap, ps3_env_int("RSX_FX_SCALE_MAX", 200));
    return rsx_scale_band_wanted() ? (u32)(cap < 100 ? 100 : cap > 800 ? 800 : cap) : 0u;
}
static int s_scale_min = -1;   /* the threshold the targets were made at (rsx_scale_apply moves it) */
static u32 s_scale_band, s_scale_cap;   /* and the band's top and cap (0: no band) */
static u32 rsx_scale_min(void)
{
    if (s_scale_min < 0) {
        s_scale_min = (int)rsx_scale_min_wanted();
        s_scale_band = rsx_scale_band_wanted();
        s_scale_cap = rsx_scale_cap_wanted();
    }
    return (u32)s_scale_min;
}
/* The scale a target of guest size w x h is made at, in percent: 100 when it
 * is not scaled (RSX_SCALE 100%, or its larger side at most the threshold); in
 * the band, at most the cap, and 100 below 100% (the band is for the effects
 * above 100%). */
static u32 rt_host_pct(u32 w, u32 h)
{
    const u32 pct = rsx_scale_pct(), big = w > h ? w : h;
    if (pct == 100 || big <= rsx_scale_min()) return 100;
    if (s_scale_band && big <= s_scale_band) return pct < 100 ? 100 : pct > s_scale_cap ? s_scale_cap : pct;
    return pct;
}
static u32 rt_host_dim(u32 w, u32 h, u32 n)
{
    const u32 pct = rt_host_pct(w, h);
    if (pct == 100) return n;
    u64 v = ((u64)n * pct + 50) / 100;
    return (u32)(v < 1 ? 1 : v > 16384 ? 16384 : v);
}

/* RSX_ASPECT=<w:h, WxH or a number> (default unset: the display buffer's own
 * shape, 1280x720): the shape the frame is shown at. blit_to_window stretches
 * the frame to the largest rectangle of that shape in the window, so a title
 * that draws a wider view into its 1280x720 buffers (Demon's Souls's
 * DES_ASPECT) fills a 21:9 or 32:9 window, as RPCS3's "Stretch To Display
 * Area" does. The window's first size takes the same shape. Live. A value
 * outside 0.5-8, or one that does not read as a number, is the buffer's
 * shape. */
static float rsx_aspect_parse(const char* s)
{
    char* end = NULL;
    double a;
    if (!s || !*s) return 0.0f;
    a = strtod(s, &end);
    if (end && (*end == ':' || *end == 'x' || *end == 'X' || *end == '/')) {
        const double b = strtod(end + 1, NULL);
        a = b > 0.0 ? a / b : 0.0;
    }
    return a >= 0.5 && a <= 8.0 ? (float)a : 0.0f;
}
static float rsx_aspect(void)
{
    static float a = -1.0f, said = 0.0f;
    PS3_KNOB(a, rsx_aspect_parse(getenv("RSX_ASPECT")));
    if (a != said) {
        said = a;
        if (a > 0.0f) printf("[D3D12] RSX_ASPECT: the frame is shown at %.4f:1\n", (double)a);
        else printf("[D3D12] RSX_ASPECT off: the frame keeps its own shape\n");
    }
    return a;
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wtsapi32.h>         /* session lock notifications (s_session_locked) */
#include <dwmapi.h>           /* DWM_TIMING_INFO (dwmapi.dll is loaded, not linked) */

/* No graphics API's header (step C8b): the instance file includes its
 * backend's, and the display's HDR is rsxc_display_win.c's. */
#pragma comment(lib, "wtsapi32.lib")
#else
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <glob.h>
#endif
#include "rsx_window_icon.h"   /* (after SDL.h: rsx_window_icon_sdl) */


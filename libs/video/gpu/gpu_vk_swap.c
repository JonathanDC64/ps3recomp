/*
 * ps3recomp - the portable renderer's GPU layer: the Vulkan backend's swap chains
 *
 * A window's surface and swap chain. Its images are textures (made again
 * after each resize), as on D3D12; their size is the window's (Vulkan's
 * surfaces say it), and there may be more of them than asked
 * (gpu_swap_image_count).
 *
 * Presenting: interval 0 is IMMEDIATE (tearing; RSX_VSYNC=0), 1 or more is
 * FIFO (RSX_VSYNC=1); never MAILBOX. With swapchain_maintenance1 the mode
 * changes per present; without it the swap chain is made again at the next
 * acquire. Statistics come from present_id and present_wait. Intervals 2
 * to 4 (RSX_VSYNC=2-4) hold the frame before that many refreshes, as DXGI's
 * sync interval does, with present_wait (present_gate, step VC2).
 *
 * The semaphores: an acquire's semaphore is waited for by the first submit
 * with GPU_SUBMIT_ACQUIRE_WAIT; the present's own empty submit (after every
 * submit of the frame, GPU_SUBMIT_PRESENT_SIGNAL or not) signals the
 * image's done semaphore, and the present waits for that (the empty submit
 * waits for the acquire too if no submit did).
 *
 * From the render thread. Built with PS3RECOMP_RSX_HAL and
 * PS3RECOMP_RSX_HAL_VULKAN; the window is an HWND on Windows and an
 * SDL_Window* (made with SDL_WINDOW_VULKAN) elsewhere.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* clock_gettime under -std=c99 */
#endif
#if defined(PS3RECOMP_RSX_HAL) && defined(PS3RECOMP_RSX_HAL_VULKAN)

#include "gpu_vk_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#endif
#if defined(__ANDROID__)
#include <android/native_window.h>   /* ANativeWindow_setFrameRate (android_rate) */
#include <dlfcn.h>
#endif

const char* const* gpu_vk_surface_extensions(void)
{
#ifdef _WIN32
    static const char* const k[] = {"VK_KHR_win32_surface", NULL};
#elif defined(__APPLE__)
    static const char* const k[] = {"VK_EXT_metal_surface", NULL};   /* (SDL's, on a Mac) */
#elif defined(__ANDROID__)
    static const char* const k[] = {"VK_KHR_android_surface", NULL};   /* (SDL's, on a phone) */
#else
    static const char* const k[] = {"VK_KHR_xlib_surface", "VK_KHR_xcb_surface", "VK_KHR_wayland_surface", NULL};
#endif
    return k;
}

static gpu_vk_swap* swap_of(gpu_vk_device* dd, gpu_swapchain sc)
{
    return gpu_vk_slot_valid(&dd->swap_slots, sc.id) ? &dd->swap[GPU_HANDLE_INDEX(sc.id)] : NULL;
}

static int64_t now_ticks(void)
{
#ifdef _WIN32
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (int64_t)q.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
#endif
}

/* ---- step VC2 ---- */
static int64_t ticks_per_s(void)
{
#ifdef _WIN32
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (int64_t)f.QuadPart;
#else
    return 1000000000ll;
#endif
}

/* The refresh period of the display the window is on, in now_ticks units;
 * 0 when the system does not say. Whole hertz, as the display mode has it
 * (59.94 Hz reads 59): close enough for present_gate, which aims a quarter
 * of a refresh before a vblank. */
static int64_t refresh_ticks(void* window)
{
    int hz = 0;
#ifdef _WIN32
    MONITORINFOEXA mi;
    DEVMODEA dm;
    memset(&mi, 0, sizeof mi);
    memset(&dm, 0, sizeof dm);
    mi.cbSize = sizeof mi;
    dm.dmSize = sizeof dm;
    const HMONITOR m = MonitorFromWindow((HWND)window, MONITOR_DEFAULTTONEAREST);
    if (m && GetMonitorInfoA(m, (MONITORINFO*)&mi) && EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
        hz = (int)dm.dmDisplayFrequency;
#else
    const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow((SDL_Window*)window));
    if (dm) hz = (int)(dm->refresh_rate + 0.5f);
#endif
    return hz >= 20 && hz <= 1000 ? ticks_per_s() / hz : 0;
}

/* Until now_ticks reaches t: sleeps, then yields for the last millisecond. */
static void wait_until(int64_t t)
{
    const int64_t ms = ticks_per_s() / 1000;
    for (;;) {
        const int64_t left = t - now_ticks();
        if (left <= 0) return;
#ifdef _WIN32
        if (left > 2 * ms) Sleep((DWORD)(left / ms - 1));
        else SwitchToThread();
#else
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = left > 2 * ms ? (long)(left - ms) : 0;
        nanosleep(&ts, NULL);
#endif
    }
}

/* Interval n (2 to 4) before a FIFO present: the frame before stays on the
 * display n refreshes, as DXGI's sync interval n holds it. The last
 * present's time on the display comes from present_wait: waited for here,
 * it is now; if it was up already, the first vblank on the grid of those
 * seen at or after its present. This present is then queued n refreshes
 * less a quarter after it, so FIFO shows it at the n-th vblank (a display
 * with a variable refresh shows it at once: the frame before stayed n less
 * a quarter). A window the compositor does not show never says: after one
 * wait that timed out the gate is off until a present is seen again. Costs
 * nothing below interval 2; at 2-4, one vkWaitForPresentKHR and the wait it
 * is for. */
static int ll_mode_set(gpu_vk_device* dd, gpu_vk_swap* s);   /* (below: NVIDIA Reflex on Vulkan) */

static void present_gate(gpu_vk_device* dd, gpu_vk_swap* s, uint32_t n)
{
    if (!(dd->base.caps.bits & GPU_CAP_PRESENT_WAIT) || s->present_id <= s->chain_id0 || !s->period || !s->sc)
        return;
    const int64_t p = s->period, t0 = now_ticks();
    const uint64_t ns = (uint64_t)((n + 2) * p) * 1000000000ull / (uint64_t)ticks_per_s();
    const VkResult r = dd->vk.vkWaitForPresentKHR(dd->device, s->sc, s->present_id, s->gate_miss ? 0 : ns);
    const int64_t t1 = now_ticks();
    if (r != VK_SUCCESS) {
        if (r == VK_TIMEOUT) s->gate_miss = 1;
        else gpu_vk_lost_note(dd, r);
        return;
    }
    s->gate_miss = 0;
    int64_t shown = t1;
    if (t1 - t0 > p / 16) {
        s->vblank = t1;   /* (waited for: it went up just now) */
    } else if (s->vblank && s->queued_at > s->vblank) {
        const int64_t k = (s->queued_at - s->vblank + p - 1) / p;
        shown = s->vblank + k * p;
        if (shown > t1) shown = t1;
    }
    s->done_id = s->present_id;
    s->done_qpc = shown;
    wait_until(shown + (int64_t)n * p - p / 4);
    s->gate_n++;
    s->gate_ticks += now_ticks() - t0;
}

/* RSX_HOLD_STATS=1 (a diagnostic, read once): where a present's time on the display can be read back
 * (VK_GOOGLE_display_timing), every 300 presents print how long frames took from the present to the screen
 * and how many refreshes each stayed up, held (DES_VSYNC=even) or not (V-sync on: then each present asks
 * for no time, only for its time back). */
static int hold_stats_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("RSX_HOLD_STATS");
        on = e && *e == '1';
    }
    return on;
}

static void hold_stats_seen(gpu_vk_swap* s, uint64_t id, int64_t shown)
{
    if (!shown || id <= s->hs_last_id) return;
    const int64_t call = s->hs_call[id & 63];
    const int64_t lat = shown - call;
    if (call && lat > 0 && lat < 1000000000ll) {
        s->hs_lat_sum += (double)lat;
        if (lat > s->hs_lat_max) s->hs_lat_max = lat;
        s->hs_lat_n++;
    }
    if (s->hs_last_id && id == s->hs_last_id + 1 && s->dt_period > 0) {
        int64_t k = (shown - s->hs_last_shown + s->dt_period / 2) / s->dt_period;
        if (k > 4) k = 4;
        if (k >= 0) s->hs_iv[k]++;
    }
    s->hs_last_id = id;
    s->hs_last_shown = shown;
}

/* A present asked for (id, at now; ask: the time asked for, 0 none): noted, and the window printed. */
static void hold_stats_present(gpu_vk_swap* s, uint32_t id, int64_t now, int64_t ask, uint32_t n)
{
    s->hs_call[id & 63] = now;
    if (ask > 0) {
        const int64_t a = ask + s->dt_period / 4 - now;
        s->hs_ahead_sum += (double)a;
        if (a > s->hs_ahead_max) s->hs_ahead_max = a;
        s->hs_ahead_n++;
    }
    if (++s->hold_n % 300) return;
    const double ms = 1e3 / (double)ticks_per_s();
    printf("[VK] hold stats (interval %u): present to screen %.1f ms, at most %.1f (%u); aimed ahead %.1f ms, at "
           "most %.1f; on screen 1/2/3/4+ refreshes %u/%u/%u/%u (0: %u); moves %u, back %u; of %u held times read back %u could have "
           "gone up a refresh sooner, reads %.0f us each\n", n,
           s->hs_lat_n ? s->hs_lat_sum * ms / s->hs_lat_n : 0.0, (double)s->hs_lat_max * ms, s->hs_lat_n,
           s->hs_ahead_n ? s->hs_ahead_sum * ms / s->hs_ahead_n : 0.0, (double)s->hs_ahead_max * ms, s->hs_iv[1],
           s->hs_iv[2], s->hs_iv[3], s->hs_iv[4], s->hs_iv[0], s->hold.moves, s->hold.backs, s->hold_seen,
           s->hold_early, (double)s->hold_read_ticks * 1e6 / (double)ticks_per_s() / s->hold_n);
    fflush(stdout);
    s->hs_lat_sum = s->hs_ahead_sum = 0;
    s->hs_lat_max = s->hs_ahead_max = 0;
    s->hs_lat_n = s->hs_ahead_n = 0;
    memset(s->hs_iv, 0, sizeof s->hs_iv);
}

/* V-sync on (interval 0-1) with RSX_HOLD_STATS: the past presents' times read back; returns 1 when this
 * present asks for its time back (with no time asked for). */
static int present_times_only(gpu_vk_device* dd, gpu_vk_swap* s, uint32_t n)
{
    if (!hold_stats_on() || !dd->has_display_timing || !s->dt_period || !s->sc) return 0;
    VkPastPresentationTimingGOOGLE past[16];
    uint32_t k = 16;
    const VkResult r = dd->vk.vkGetPastPresentationTimingGOOGLE(dd->device, s->sc, &k, past);
    for (uint32_t i = 0; (r == VK_SUCCESS || r == VK_INCOMPLETE) && i < k; i++)
        hold_stats_seen(s, past[i].presentID, (int64_t)past[i].actualPresentTime);
    s->dt_id++;
    hold_stats_present(s, s->dt_id, now_ticks(), 0, n);
    return 1;
}

/* Step AH: interval n (2 to 4) where no present_wait can hold it but a present may ask for its time on the
 * display (VK_GOOGLE_display_timing: Android). gpu_present_hold.h says how the times are chosen; here the
 * past presents' times are read back and this present's asked for. It asks for three images: one shown, one
 * waiting for its time, one drawn into (with two, each frame's acquire would wait for the one before to go
 * up). Returns the time to ask for, in now_ticks; 0 for none. RSX_HOLD_STATS=1: hold_stats_on. */
static int64_t present_hold(gpu_vk_device* dd, gpu_vk_swap* s, uint32_t n)
{
    if (!dd->has_display_timing || !s->dt_period || !s->sc) return 0;
    /* n counts refreshes of the display's mode (s->period, the one the port paced for): the same time at the
     * refresh it runs now (android_refresh) */
    const uint32_t asked = n;
    n = gpu_present_hold_refreshes(n, s->period * 1000000000ll / ticks_per_s(), s->dt_period);
    if (n < 2) {   /* (one refresh is a frame's time: V-sync does it) */
        s->hold.next = 0;
        return 0;
    }
    if (s->hold.next) {
        VkPastPresentationTimingGOOGLE past[16];
        uint32_t k = 16;
        const int64_t t0 = now_ticks();
        const VkResult r = dd->vk.vkGetPastPresentationTimingGOOGLE(dd->device, s->sc, &k, past);
        s->hold_read_ticks += now_ticks() - t0;
        for (uint32_t i = 0; (r == VK_SUCCESS || r == VK_INCOMPLETE) && i < k; i++) {
            if (past[i].presentID <= s->dt_id0) continue;
            gpu_present_hold_seen(&s->hold, s->dt_period, past[i].presentID, (int64_t)past[i].desiredPresentTime,
                                  (int64_t)past[i].actualPresentTime);
            hold_stats_seen(s, past[i].presentID, (int64_t)past[i].actualPresentTime);
            s->hold_seen++;
            if (past[i].earliestPresentTime && past[i].actualPresentTime >=
                                                   past[i].earliestPresentTime + (uint64_t)s->dt_period / 2)
                s->hold_early++;
        }
    } else {
        s->dt_id0 = s->dt_id;   /* (a hold begins: the times of presents before it are not its) */
    }
    const int64_t now = now_ticks();
    const int64_t t = gpu_present_hold_ask(&s->hold, s->dt_period, n, now, (uint64_t)s->dt_id + 1);
    if (t <= 0) return 0;
    s->dt_id++;
    if (hold_stats_on()) hold_stats_present(s, s->dt_id, now, t, n);
    static int said = 0;
    if (!said++)
        printf("[VK] present hold: interval %u held by asking for present times (%u refreshes of %.3f ms, %u "
               "images%s)\n", asked, n, (double)s->dt_period / 1e6, s->nimages, s->nimages < 3 ? ", 3 asked" : "");
    if (s->nimages < 3 && s->hold_images < 3) {
        s->hold_images = 3;
        s->recreate = 1;   /* (the new chain from the next acquire) */
    }
    return t;
}

static VkFormat vkfmt_of(gpu_format f)
{
    switch (f) {
    case GPU_FORMAT_R8G8B8A8_UNORM:     return VK_FORMAT_R8G8B8A8_UNORM;
    case GPU_FORMAT_B8G8R8A8_UNORM:     return VK_FORMAT_B8G8R8A8_UNORM;
    case GPU_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case GPU_FORMAT_R10G10B10A2_UNORM:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default:                            return VK_FORMAT_UNDEFINED;
    }
}

static VkColorSpaceKHR cs_of(uint32_t colour_space)
{
    switch (colour_space) {
    case GPU_COLOR_SCRGB: return VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
    case GPU_COLOR_HDR10: return VK_COLOR_SPACE_HDR10_ST2084_EXT;
    default:              return VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }
}

static int surface_has(gpu_vk_device* dd, const gpu_vk_swap* s, VkFormat f, VkColorSpaceKHR cs)
{
    VkSurfaceFormatKHR list[64];
    uint32_t n = 64;
    const VkResult r = vkGetPhysicalDeviceSurfaceFormatsKHR(dd->phys, s->surface, &n, list);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return 0;
    for (uint32_t i = 0; i < n; i++)
        if (list[i].format == f && list[i].colorSpace == cs) return 1;
    return 0;
}

/* swapchain_maintenance1: can a FIFO swap chain also present IMMEDIATE? */
static int modes_compatible(gpu_vk_device* dd, const gpu_vk_swap* s)
{
    if (!dd->has_swap_maint1 || !dd->has_surface_caps2 || !s->has_immediate) return 0;
    VkSurfacePresentModeKHR pm;
    VkPhysicalDeviceSurfaceInfo2KHR si;
    VkPresentModeKHR modes[16];
    VkSurfacePresentModeCompatibilityKHR pc;
    VkSurfaceCapabilities2KHR c2;
    memset(&pm, 0, sizeof pm);
    memset(&si, 0, sizeof si);
    memset(&pc, 0, sizeof pc);
    memset(&c2, 0, sizeof c2);
    pm.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR;
    pm.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    si.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
    si.pNext = &pm;
    si.surface = s->surface;
    pc.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR;
    pc.presentModeCount = 16;
    pc.pPresentModes = modes;
    c2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    c2.pNext = &pc;
    if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(dd->phys, &si, &c2) != VK_SUCCESS) return 0;
    for (uint32_t i = 0; i < pc.presentModeCount && i < 16; i++)
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) return 1;
    return 0;
}

#ifdef _WIN32
/* Whether this surface can be held exclusively, on the display the window is on. */
static int excl_supported(gpu_vk_device* dd, const gpu_vk_swap* s)
{
    VkSurfaceFullScreenExclusiveWin32InfoEXT fw;
    VkPhysicalDeviceSurfaceInfo2KHR si;
    VkSurfaceCapabilitiesFullScreenExclusiveEXT fc;
    VkSurfaceCapabilities2KHR c2;
    memset(&fw, 0, sizeof fw);
    memset(&si, 0, sizeof si);
    memset(&fc, 0, sizeof fc);
    memset(&c2, 0, sizeof c2);
    fw.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT;
    fw.hmonitor = MonitorFromWindow((HWND)s->window, MONITOR_DEFAULTTONEAREST);
    si.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
    si.pNext = &fw;
    si.surface = s->surface;
    fc.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_FULL_SCREEN_EXCLUSIVE_EXT;
    c2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    c2.pNext = &fc;
    return vkGetPhysicalDeviceSurfaceCapabilities2KHR(dd->phys, &si, &c2) == VK_SUCCESS && fc.fullScreenExclusiveSupported;
}
#endif

/* The presents' fences (maintenance1): once they signal, the presents are
 * done with their semaphores. */
static void presents_wait(gpu_vk_device* dd, gpu_vk_swap* s)
{
    for (uint32_t i = 0; i < GPU_VK_PRESENT_FENCES; i++)
        if (s->fence_pending[i]) {
            dd->vk.vkWaitForFences(dd->device, 1, &s->present_fence[i], VK_TRUE, 2000000000ull);
            s->fence_pending[i] = 0;
        }
}

/* The images' textures and the semaphores go (the GPU idle, the presents
 * done: the caller's). */
static void chain_drop(gpu_vk_device* dd, gpu_vk_swap* s)
{
    gpu_vk_lock(&dd->lock);
    for (uint32_t i = 0; i < GPU_VK_MAX_IMAGES; i++)
        if (GPU_VALID(s->image[i])) {
            if (gpu_vk_slot_valid(&dd->tex_slots, s->image[i].id)) gpu_vk_tex_free_now(dd, s->image[i].id);
            s->image[i].id = 0;
        }
    gpu_vk_unlock(&dd->lock);
    for (uint32_t i = 0; i <= GPU_VK_MAX_IMAGES; i++)
        if (s->acquire_sem[i]) {
            dd->vk.vkDestroySemaphore(dd->device, s->acquire_sem[i], NULL);
            s->acquire_sem[i] = VK_NULL_HANDLE;
        }
    for (uint32_t i = 0; i < GPU_VK_MAX_IMAGES; i++) {
        if (s->image_sem[i]) dd->vk.vkDestroySemaphore(dd->device, s->image_sem[i], NULL);
        if (s->done_sem[i]) dd->vk.vkDestroySemaphore(dd->device, s->done_sem[i], NULL);
        s->image_sem[i] = s->done_sem[i] = VK_NULL_HANDLE;
        if (s->blit_fence[i]) dd->vk.vkDestroyFence(dd->device, s->blit_fence[i], NULL);
        s->blit_fence[i] = VK_NULL_HANDLE;
        s->blit_cb[i] = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < GPU_VK_PRESENT_FENCES; i++) {
        if (s->present_fence[i]) dd->vk.vkDestroyFence(dd->device, s->present_fence[i], NULL);
        s->present_fence[i] = VK_NULL_HANDLE;
        s->fence_pending[i] = 0;
    }
    if (s->blit_pool) dd->vk.vkDestroyCommandPool(dd->device, s->blit_pool, NULL);   /* (and its recorders) */
    s->blit_pool = VK_NULL_HANDLE;
    s->nimages = 0;
    s->current = -1;
}

/* ---- step L1 ---- */
/* Can an RGBA8 swap chain be a BGRA8 one with the frame blitted in: the
 * surface has BGRA8 images that take a copy, and the device blits between
 * the two. An RGBA8 swap chain is sRGB whatever colour space it had: when HDR
 * goes off, the resize to RGBA8 comes before the colour space's change back
 * (issue #952: the scRGB one still set, and no swap chain on a Mac). */
static int shadow_ok(gpu_vk_device* dd, const gpu_vk_swap* s, const VkSurfaceCapabilitiesKHR* caps)
{
    VkFormatProperties src, dst;
    if (s->vkfmt != VK_FORMAT_R8G8B8A8_UNORM ||
        !(caps->supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !surface_has(dd, s, VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR))
        return 0;
    vkGetPhysicalDeviceFormatProperties(dd->phys, VK_FORMAT_R8G8B8A8_UNORM, &src);
    vkGetPhysicalDeviceFormatProperties(dd->phys, VK_FORMAT_B8G8R8A8_UNORM, &dst);
    return (src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
           (dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
}

/* The present's blit of image idx (the core's, GENERAL in its PRESENT state)
 * into the swap chain's, which ends in PRESENT_SRC. Its last blit is done
 * first (the image's fence), so its recorder is free. */
static int shadow_record(gpu_vk_device* dd, gpu_vk_swap* s, uint32_t idx)
{
    const VkImage from = dd->tex[GPU_HANDLE_INDEX(s->image[idx].id)].image;
    const VkCommandBuffer cb = s->blit_cb[idx];
    dd->vk.vkWaitForFences(dd->device, 1, &s->blit_fence[idx], VK_TRUE, 2000000000ull);
    dd->vk.vkResetFences(dd->device, 1, &s->blit_fence[idx]);
    dd->vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dd->vk.vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return 0;
    VkImageMemoryBarrier2 b[2];
    VkDependencyInfo di;
    memset(b, 0, sizeof b);
    memset(&di, 0, sizeof di);
    for (int i = 0; i < 2; i++) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b[i].subresourceRange.levelCount = b[i].subresourceRange.layerCount = 1;
        b[i].dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
    }
    b[0].image = from;   /* the frame's writes, then the blit reads */
    b[0].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b[0].srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    b[0].oldLayout = b[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[1].image = s->vkimage[idx];   /* after the acquire (this submit waits for it at the blit) */
    b[1].srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
    b[1].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.imageMemoryBarrierCount = 2;
    di.pImageMemoryBarriers = b;
    dd->vk.vkCmdPipelineBarrier2(cb, &di);
    VkImageBlit r;
    memset(&r, 0, sizeof r);
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.srcOffsets[1].x = r.dstOffsets[1].x = (int32_t)s->width;
    r.srcOffsets[1].y = r.dstOffsets[1].y = (int32_t)s->height;
    r.srcOffsets[1].z = r.dstOffsets[1].z = 1;
    dd->vk.vkCmdBlitImage(cb, from, VK_IMAGE_LAYOUT_GENERAL, s->vkimage[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          1, &r, VK_FILTER_NEAREST);
    b[1].srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;   /* then the present */
    b[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b[1].dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    b[1].dstAccessMask = 0;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b[1];
    dd->vk.vkCmdPipelineBarrier2(cb, &di);
    return dd->vk.vkEndCommandBuffer(cb) == VK_SUCCESS;
}

/* The swap chain, made (again) for the window's size now: 0, -1 on a
 * failure, or 1 while the window is minimized (step VW): no swap chain and
 * no images until it is shown again, when the next acquire makes them. */
static int chain_make(gpu_vk_device* dd, gpu_vk_swap* s)
{
    VkSurfaceCapabilitiesKHR caps;
    const VkResult capr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(dd->phys, s->surface, &caps);
    if (capr != VK_SUCCESS) {
        if (capr == VK_ERROR_SURFACE_LOST_KHR) s->surface_lost = 1;   /* (step VC2: surface_again) */
        gpu_vk_lost_note(dd, capr);
        return -1;
    }
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        ext.width = s->width < caps.minImageExtent.width ? caps.minImageExtent.width : s->width;
        ext.height = s->height < caps.minImageExtent.height ? caps.minImageExtent.height : s->height;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
#if defined(__ANDROID__)
    /* The swap chain is made unrotated (preTransform below), so its images are the window's way round. Drivers differ
     * in which way round they report the size of a turned window (a phone whose panel is upright, held sideways), so
     * the window says: landscape images for a landscape window (docs/200). */
    {
        int ww = 0, wh = 0;
        if (s->window) SDL_GetWindowSizeInPixels((SDL_Window*)s->window, &ww, &wh);
        const VkExtent2D seen = ext;
        if (ww > 0 && wh > 0 && ((ww > wh) != (ext.width > ext.height)) && ext.width != ext.height) {
            ext.width = seen.height;
            ext.height = seen.width;
        }
        printf("[VK] swap chain %ux%u: the surface says %ux%u turned 0x%x, the window is %dx%d\n", ext.width,
               ext.height, seen.width, seen.height, (unsigned)caps.currentTransform, ww, wh);
    }
#endif
    if (!ext.width || !ext.height) {   /* (minimized) */
        /* The old one goes too (its images went with chain_drop), so no
         * acquire is made on it. */
        if (s->sc) dd->vk.vkDestroySwapchainKHR(dd->device, s->sc, NULL);
        s->sc = VK_NULL_HANDLE;
        return 1;
    }

    /* scRGB is RGBA16F's colour space where the surface has nothing else for it. */
    VkFormat chain_fmt = s->vkfmt;
    s->shadow = 0;
    if (!surface_has(dd, s, s->vkfmt, s->cs)) {
        if (s->vkfmt == VK_FORMAT_R16G16B16A16_SFLOAT && dd->has_colorspace &&
            surface_has(dd, s, s->vkfmt, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)) {
            s->cs = VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
            s->colour_space = GPU_COLOR_SCRGB;
        } else if (surface_has(dd, s, s->vkfmt, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) {
            s->cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            s->colour_space = GPU_COLOR_SRGB;
        } else if (shadow_ok(dd, s, &caps)) {   /* (step L1: BGRA8, the frame blitted in) */
            static int said;
            if (!said++) printf("[VK] the window takes no RGBA8 images: its swap chain is BGRA8, each frame copied in\n");
            chain_fmt = VK_FORMAT_B8G8R8A8_UNORM;
            s->cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            s->colour_space = GPU_COLOR_SRGB;
            s->shadow = 1;
        } else {
            static int said;
            if (!said++) printf("[VK] the window takes no swap chain of format %u\n", (unsigned)s->format);
            /* The old one goes too: its images went with chain_drop, so no
             * acquire may be made on it (issue #952). */
            if (s->sc) dd->vk.vkDestroySwapchainKHR(dd->device, s->sc, NULL);
            s->sc = VK_NULL_HANDLE;
            return -1;
        }
    }
    {
        VkPresentModeKHR modes[16];
        uint32_t n = 16;
        s->has_immediate = 0;
        const VkResult r = vkGetPhysicalDeviceSurfacePresentModesKHR(dd->phys, s->surface, &n, modes);
        if (r == VK_SUCCESS || r == VK_INCOMPLETE)
            for (uint32_t i = 0; i < n; i++)
                if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) s->has_immediate = 1;
    }
    s->modes_switch = (uint32_t)modes_compatible(dd, s);
    s->mode = s->want_immediate && s->has_immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t count = s->buffers > caps.minImageCount ? s->buffers : caps.minImageCount;
    if (count < s->hold_images) count = s->hold_images;   /* (step AH: present_hold) */
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > GPU_VK_MAX_IMAGES) count = GPU_VK_MAX_IMAGES;

    VkSwapchainCreateInfoKHR ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = s->surface;
    ci.minImageCount = count;
    ci.imageFormat = chain_fmt;
    ci.imageColorSpace = s->cs;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = caps.supportedUsageFlags & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
#if defined(__ANDROID__)
    /* Identity, so the compositor turns the picture: with the device's own transform it comes out turned 90 degrees
     * (docs/200). */
    ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#else
    ci.preTransform = caps.currentTransform;
#endif
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                            : (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha &
                                                            (~caps.supportedCompositeAlpha + 1u));
    ci.presentMode = s->mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = s->sc;
    const VkPresentModeKHR both[2] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
    VkSwapchainPresentModesCreateInfoKHR pm;
    memset(&pm, 0, sizeof pm);
    if (s->modes_switch) {
        pm.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR;
        pm.presentModeCount = 2;
        pm.pPresentModes = both;
        ci.pNext = &pm;
    }
#ifdef VK_NV_low_latency2
    VkSwapchainLatencyCreateInfoNV lci;   /* (GPU_CAP_LOW_LATENCY: Reflex's modes take only such a swap chain) */
    memset(&lci, 0, sizeof lci);
    if (dd->has_low_latency) {
        lci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
        lci.latencyModeEnable = VK_TRUE;
        lci.pNext = (void*)ci.pNext;
        ci.pNext = &lci;
    }
#endif
#ifdef _WIN32
    if (s->excl_held && s->sc) dd->vk.vkReleaseFullScreenExclusiveModeEXT(dd->device, s->sc);   /* (before it is retired) */
    s->excl_held = 0;
    /* Unless the program takes the display itself (swap_exclusive), the driver
     * may not take it on its own: Fullscreen is a borderless window. */
    VkSurfaceFullScreenExclusiveInfoEXT fse;
    VkSurfaceFullScreenExclusiveWin32InfoEXT fw;
    memset(&fse, 0, sizeof fse);
    memset(&fw, 0, sizeof fw);
    if (dd->has_fse) {
        fse.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT;
        fse.fullScreenExclusive = s->excl_app ? VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT
                                              : VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
        fse.pNext = (void*)ci.pNext;
        ci.pNext = &fse;
        if (s->excl_app) {
            fw.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT;
            fw.hmonitor = MonitorFromWindow((HWND)s->window, MONITOR_DEFAULTTONEAREST);
            fw.pNext = fse.pNext;
            fse.pNext = &fw;
        }
    }
#endif
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    const VkResult r = dd->vk.vkCreateSwapchainKHR(dd->device, &ci, NULL, &sc);
    if (s->sc) dd->vk.vkDestroySwapchainKHR(dd->device, s->sc, NULL);   /* (retired either way) */
    s->sc = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) {
        if (r == VK_ERROR_SURFACE_LOST_KHR) s->surface_lost = 1;
        gpu_vk_lost_note(dd, r);
        return -1;
    }
    s->sc = sc;
    s->width = ext.width;
    s->height = ext.height;

    VkImage imgs[GPU_VK_MAX_IMAGES];
    uint32_t n = GPU_VK_MAX_IMAGES;
    if (dd->vk.vkGetSwapchainImagesKHR(dd->device, sc, &n, imgs) != VK_SUCCESS) return -1;
    gpu_texture_desc td;
    memset(&td, 0, sizeof td);
    td.width = ext.width;
    td.height = ext.height;
    td.layers = 1;
    td.mips = 1;
    td.format = s->format;
    td.samples = 1;
    td.use = GPU_USE_RT | GPU_USE_SAMPLED | GPU_USE_COPY_SRC | GPU_USE_COPY_DST;
    td.state = GPU_STATE_PRESENT;
    VkSemaphoreCreateInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fi;
    memset(&fi, 0, sizeof fi);
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (s->shadow) {   /* (step L1: the blits' recorders, one an image) */
        VkCommandPoolCreateInfo pi;
        VkCommandBufferAllocateInfo ai;
        memset(&pi, 0, sizeof pi);
        memset(&ai, 0, sizeof ai);
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = dd->qfamily;
        if (dd->vk.vkCreateCommandPool(dd->device, &pi, NULL, &s->blit_pool) != VK_SUCCESS) return -1;
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = s->blit_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = n;
        if (dd->vk.vkAllocateCommandBuffers(dd->device, &ai, s->blit_cb) != VK_SUCCESS) return -1;
        td.name = "swap chain image (RGBA8, blitted)";
    }
    for (uint32_t i = 0; i < n; i++) {
        s->vkimage[i] = imgs[i];
        if (s->shadow) {
            VkFenceCreateInfo bf = fi;
            bf.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            s->image[i] = gpu_vk_texture_create(&dd->base, &td);
            if (dd->vk.vkCreateFence(dd->device, &bf, NULL, &s->blit_fence[i]) != VK_SUCCESS) return -1;
        } else
            s->image[i] = gpu_vk_tex_add(dd, imgs[i], VK_NULL_HANDLE, &td, GPU_VK_TEX_SWAP, 0);
        if (!GPU_VALID(s->image[i]) ||
            dd->vk.vkCreateSemaphore(dd->device, &si, NULL, &s->done_sem[i]) != VK_SUCCESS)
            return -1;
        s->image_sem[i] = VK_NULL_HANDLE;
    }
    /* The presents' fences, a ring of their own: a fence per image made each present wait for that image's present
     * before to let go, often not yet done (about 0.3 ms a present on NVIDIA, and frame generation presents several
     * times a frame). The present's done_sem is the image's, free again once the image is acquired. */
    for (uint32_t i = 0; dd->has_swap_maint1 && i < GPU_VK_PRESENT_FENCES; i++)
        if (dd->vk.vkCreateFence(dd->device, &fi, NULL, &s->present_fence[i]) != VK_SUCCESS) return -1;
    s->fence_next = 0;
    for (uint32_t i = 0; i <= n; i++)
        if (dd->vk.vkCreateSemaphore(dd->device, &si, NULL, &s->acquire_sem[i]) != VK_SUCCESS) return -1;
    s->nimages = n;
    s->next_sem = n + 1;   /* free acquire semaphores: a stack */
    s->current = -1;
    s->waited = s->signalled = 0;
    s->recreate = 0;
    if (!s->has_immediate) dd->base.caps.bits &= ~(uint32_t)GPU_CAP_TEARING;
    s->period = refresh_ticks(s->window);   /* (step VC2: present_gate; a new chain, maybe a new display) */
    s->vblank = 0;
    s->chain_id0 = s->present_id;
    /* (step AH: present_hold starts again on a new chain, with its display's refresh; now_ticks are ns where
     * presents ask for their time) */
    memset(&s->hold, 0, sizeof s->hold);
    s->dt_period = 0;
    if (dd->has_display_timing) {
        VkRefreshCycleDurationGOOGLE rc;
        memset(&rc, 0, sizeof rc);
        if (dd->vk.vkGetRefreshCycleDurationGOOGLE(dd->device, s->sc, &rc) == VK_SUCCESS)
            s->dt_period = (int64_t)rc.refreshDuration;
        if (s->dt_period < 1000000 || s->dt_period > 50000000) s->dt_period = s->period;   /* (1000 Hz to 20 Hz) */
    }
    if (s->ll_mode) ll_mode_set(dd, s);   /* (Reflex's mode is the swap chain's: set again on the new one) */
#ifdef _WIN32
    s->excl_held = s->excl_app && IsWindowVisible((HWND)s->window) && GetForegroundWindow() == (HWND)s->window
                && dd->vk.vkAcquireFullScreenExclusiveModeEXT(dd->device, s->sc) == VK_SUCCESS;
#endif
    return 0;
}

/* Made again: the GPU idle first, and the presents done (step VW: not while
 * a minimized window has none, at each acquire then). */
static int chain_again(gpu_vk_device* dd, gpu_vk_swap* s)
{
    if (s->sc || s->nimages) {
        dd->vk.vkDeviceWaitIdle(dd->device);
        presents_wait(dd, s);
        chain_drop(dd, s);
    }
    return chain_make(dd, s);
}

#if defined(__APPLE__)
/* A Mac's surface is a Metal view that SDL puts in the window, which AppKit
 * makes on the window's thread only (the first one, plat.h's plat_main):
 * SDL runs it there, and this waits. */
typedef struct { SDL_Window* window; VkInstance instance; VkSurfaceKHR surface; bool made; } surface_on_window;
static void SDLCALL surface_make_there(void* p)
{
    surface_on_window* c = (surface_on_window*)p;
    c->made = SDL_Vulkan_CreateSurface(c->window, c->instance, NULL, &c->surface);
}
#endif

#if defined(__ANDROID__)
/* The phone's window under SDL's: Android takes it away in the background and gives a new one on return. */
static void* android_window_of(void* window)
{
    return SDL_GetPointerProperty(SDL_GetWindowProperties((SDL_Window*)window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER,
                                  NULL);
}

/* The rate the game makes frames at, for the display: DES_FPS as the port sets it (also read by frame generation,
 * rsxc_fg.inc). Unset or 0 is the game's own 30, "unlocked" no rate at all (0: the display picks). */
static float android_rate_wanted(void)
{
    const char* v = getenv("DES_FPS");
    if (v && strcmp(v, "unlocked") == 0) return 0.0f;
    const int n = v && *v ? atoi(v) : 0;
    return n >= 1 && n <= 1000 ? (float)n : 30.0f;
}

/* A phone whose screen runs at 90 or 120 Hz shows 30 frames a second unevenly unless it is told the rate: told, it
 * picks a refresh the rate divides (Android 11's ANativeWindow_setFrameRate), when it can switch without a flash.
 * Told again for a new window and when DES_FPS changes. RSX_FRAME_RATE_HINT=0 (diagnostic) tells nothing.
 * After a switch the display's refresh is not the one the swap chain started with: android_refresh. */
static void android_rate(gpu_vk_swap* s)
{
    static int on = -1;
    if (on < 0) {
        const char* v = getenv("RSX_FRAME_RATE_HINT");
        on = !(v && strcmp(v, "0") == 0);
    }
    /* (libnativewindow's, loaded with Vulkan: looked up, so nothing more is linked) */
    typedef int32_t (*set_rate_fn)(ANativeWindow*, float, int8_t);
    static set_rate_fn set_rate;
    if (on > 0 && !set_rate) {
        void* lib = dlopen("libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
        set_rate = (set_rate_fn)dlsym(lib ? lib : RTLD_DEFAULT, "ANativeWindow_setFrameRate");
        if (!set_rate) {
            printf("[VK] no ANativeWindow_setFrameRate: the display is not told the frame rate\n");
            on = 0;
        }
    }
    if (!on || !s->android_window || s->android_away) return;
    if (s->android_rate_win == s->android_window && s->android_rate_n++ % 120u) return;
    const float want = android_rate_wanted();
    if (s->android_rate_win != s->android_window || want != s->android_rate) {
        const int r = set_rate((ANativeWindow*)s->android_window, want,
                               (int8_t)ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
        if (want != s->android_rate || !s->android_rate_win)
            printf("[VK] frame rate told to the display: %.0f%s (%d)\n", want, want > 0.0f ? "" : " (none)", r);
        s->android_rate_win = s->android_window;
        s->android_rate = want;
        s->android_rate_n = 1;
    }
}

/* The display's refresh, looked at again every 10 acquires (a third of a second at 30 frames a second), for the
 * present hold (step AH): a phone picks its refresh after the rate is told, and some raise it while the screen is
 * touched and lower it after (a Samsung S25 between 30 and 120 Hz every few seconds). The first 8 changes are logged. */
static void android_refresh(gpu_vk_device* dd, gpu_vk_swap* s)
{
    if (!dd->has_display_timing || !s->sc || !s->dt_period || s->android_refresh_n++ % 10u) return;
    VkRefreshCycleDurationGOOGLE rc;
    memset(&rc, 0, sizeof rc);
    if (dd->vk.vkGetRefreshCycleDurationGOOGLE(dd->device, s->sc, &rc) != VK_SUCCESS) return;
    const int64_t p = (int64_t)rc.refreshDuration;
    const int64_t d = p > s->dt_period ? p - s->dt_period : s->dt_period - p;
    if (p < 1000000 || p > 50000000 || d * 50 <= s->dt_period) return;
    if (s->android_refresh_said < 8) {
        s->android_refresh_said++;
        printf("[VK] the display's refresh is now %.3f ms (was %.3f)%s\n", (double)p / 1e6, (double)s->dt_period / 1e6,
               s->android_refresh_said == 8 ? " (later changes not logged)" : "");
    }
    s->dt_period = p;
    memset(&s->hold, 0, sizeof s->hold);
}
#endif

/* The window's surface, one the queue can present to; none on failure. */
static VkSurfaceKHR surface_make(gpu_vk_device* dd, void* window)
{
    VkSurfaceKHR surface = VK_NULL_HANDLE;
#ifdef _WIN32
    VkWin32SurfaceCreateInfoKHR wi;
    memset(&wi, 0, sizeof wi);
    wi.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
    wi.hinstance = GetModuleHandleA(NULL);
    wi.hwnd = (HWND)window;
    if (vkCreateWin32SurfaceKHR(dd->instance, &wi, NULL, &surface) != VK_SUCCESS) return VK_NULL_HANDLE;
#elif defined(__APPLE__)
    surface_on_window c = {(SDL_Window*)window, dd->instance, VK_NULL_HANDLE, false};
    if (!SDL_RunOnMainThread(surface_make_there, &c, true) || !c.made) return VK_NULL_HANDLE;
    surface = c.surface;
#else
    if (!SDL_Vulkan_CreateSurface((SDL_Window*)window, dd->instance, NULL, &surface)) return VK_NULL_HANDLE;
#endif
    VkBool32 ok = VK_FALSE;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(dd->phys, dd->qfamily, surface, &ok) != VK_SUCCESS || !ok) {
        vkDestroySurfaceKHR(dd->instance, surface, NULL);
        return VK_NULL_HANDLE;
    }
    return surface;
}

/* Step VC2: the window's surface was lost (VK_ERROR_SURFACE_LOST_KHR): a
 * new one from the same window, and a swap chain on it. 0 when made; -1 when
 * not yet (a minimized window has no images), and then the next acquire
 * tries again. When the surface or its swap chain cannot be made, the swap
 * chain gives up: no image, and GPU_PRESENT_SURFACE_LOST from every present. */
static int surface_again(gpu_vk_device* dd, gpu_vk_swap* s)
{
    dd->vk.vkDeviceWaitIdle(dd->device);
    presents_wait(dd, s);
    chain_drop(dd, s);
    if (s->sc) dd->vk.vkDestroySwapchainKHR(dd->device, s->sc, NULL);   /* (before its surface) */
    s->sc = VK_NULL_HANDLE;
    if (s->surface) vkDestroySurfaceKHR(dd->instance, s->surface, NULL);
#if defined(__ANDROID__)
    s->android_window = android_window_of(s->window);
#endif
    s->surface = surface_make(dd, s->window);
    s->surface_lost = 0;
    if (s->surface && chain_make(dd, s) == 0) {
        printf("[VK] the window's surface was lost; made again\n");
#if defined(__ANDROID__)
        s->android_away = 0;
#endif
        return 0;
    }
    if (s->surface && !s->surface_lost) return -1;
#if defined(__ANDROID__)
    /* An app sent to the background (the Home button) has no window until it is back: nothing is shown meanwhile,
     * and each acquire tries again, so the picture returns with the window Android gives back. */
    if (!s->android_away) printf("[VK] the window's surface is gone (the app in the background): made again on its return\n");
    s->android_away = 1;
    s->surface_lost = 1;
    return -1;
#endif
    s->surface_dead = 1;
    printf("[VK] the window's surface was lost and cannot be made again: nothing more is shown in it\n");
    return -1;
}

#if defined(__ANDROID__)
/* Step AW: the game's first swap chain on a window Android has not given (yet). SDL's window has no ANativeWindow from
 * Android's surfaceDestroyed to the next surfaceCreated: an app started while the screen still turns (after a settings
 * page held upright) or sent to the background. A swap chain made then fails, and the start falls back to the legacy
 * renderer, which fails the same way ("Vulkan failed to start: ... (swap chain)"). This waits until SDL holds a
 * window again (Android's Java thread sets it), at most ANDROID_WINDOW_WAIT_MS, which is only there so that a window
 * that never comes still ends in the start's error. 1 once there. */
#define ANDROID_WINDOW_WAIT_MS 10000u
static int android_window_wait(void* window)
{
    const Uint64 t0 = SDL_GetTicks();
    int said = 0;
    while (!android_window_of(window)) {
        if (!said++) printf("[VK] Android has not given the window its surface yet: the swap chain waits for it\n");
        if (SDL_GetTicks() - t0 >= ANDROID_WINDOW_WAIT_MS) {
            printf("[VK] Android gave the window no surface in %u ms: no swap chain\n", ANDROID_WINDOW_WAIT_MS);
            return 0;
        }
        SDL_Delay(5);
    }
    if (said) printf("[VK] the window's surface came after %llu ms\n", (unsigned long long)(SDL_GetTicks() - t0));
    return 1;
}

/* The first surface (step AW): on Android's window once it has one. A surface that cannot be made says why (SDL's
 * reason, and whether Android's window was there); when the window went away meanwhile, made again on the next one,
 * a few times at most. A window that is there and still takes no surface is not tried again. */
static VkSurfaceKHR android_surface_make(gpu_vk_device* dd, void* window)
{
    for (int attempt = 1; attempt <= 3; attempt++) {
        if (!android_window_wait(window)) return VK_NULL_HANDLE;
        void* const was = android_window_of(window);
        SDL_ClearError();
        const VkSurfaceKHR surface = surface_make(dd, window);
        if (surface) {
            if (attempt > 1) printf("[VK] the window's surface made at try %d\n", attempt);
            return surface;
        }
        void* const now = android_window_of(window);
        printf("[VK] the window's surface could not be made (try %d): %s; Android's window %s\n", attempt,
               *SDL_GetError() ? SDL_GetError() : "the queue cannot present to it",
               now == was ? "is the same" : now ? "is a new one" : "went away");
        if (now == was) break;   /* (the same window: trying again gives the same) */
    }
    return VK_NULL_HANDLE;
}
#endif

gpu_swapchain gpu_vk_swap_create(gpu_device* d, const gpu_swapchain_desc* desc)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_swapchain r = {0};
    const VkFormat vkfmt = vkfmt_of(desc->format);
    if (!dd->has_surface || !desc->window || !vkfmt) return r;
#if defined(__ANDROID__)
    const VkSurfaceKHR surface = android_surface_make(dd, desc->window);
#else
    const VkSurfaceKHR surface = surface_make(dd, desc->window);
#endif
    if (!surface) return r;
    gpu_vk_lock(&dd->lock);
    r.id = gpu_vk_slot_alloc(&dd->swap_slots);
    gpu_vk_unlock(&dd->lock);
    if (!r.id) {
        vkDestroySurfaceKHR(dd->instance, surface, NULL);
        return r;
    }
    gpu_vk_swap* const s = &dd->swap[GPU_HANDLE_INDEX(r.id)];
    memset(s, 0, sizeof *s);
    s->surface = surface;
    s->window = desc->window;
#if defined(__ANDROID__)
    s->android_window = android_window_of(desc->window);
#endif
    s->buffers = desc->buffers ? (desc->buffers < GPU_VK_MAX_IMAGES ? desc->buffers : GPU_VK_MAX_IMAGES) : 2u;
    s->width = desc->width;
    s->height = desc->height;
    s->format = desc->format;
    s->vkfmt = vkfmt;
    s->colour_space = desc->colour_space;
    s->cs = cs_of(desc->colour_space);
    s->current = -1;
    int made = chain_make(dd, s);
#if defined(__ANDROID__)
    /* (step AW) The surface lost while the swap chain was made: Android took the window away meanwhile. A new surface
     * on the window Android gives back, as surface_again does for a running game; a few times at most. */
    for (int again = 0; made < 0 && s->surface_lost && again < 3; again++) {
        printf("[VK] the window's surface was lost while its swap chain was made: made again on Android's next window\n");
        if (!android_window_wait(s->window)) break;
        made = surface_again(dd, s);
    }
    if (made < 0) printf("[VK] the swap chain could not be made (the surface %s)\n", s->surface_lost ? "lost" : "there");
#endif
    if (made < 0) {   /* (step VW: a minimized window's has its images once it is shown) */
        gpu_vk_swap_destroy(d, r);
        r.id = 0;
    }
    return r;
}

void gpu_vk_swap_destroy(gpu_device* d, gpu_swapchain sc)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    if (!s) return;
    dd->vk.vkDeviceWaitIdle(dd->device);
    presents_wait(dd, s);
    chain_drop(dd, s);
    if (s->sc) dd->vk.vkDestroySwapchainKHR(dd->device, s->sc, NULL);
    if (s->surface) vkDestroySurfaceKHR(dd->instance, s->surface, NULL);
    memset(s, 0, sizeof *s);
    gpu_vk_lock(&dd->lock);
    gpu_vk_slot_free(&dd->swap_slots, sc.id);
    gpu_vk_unlock(&dd->lock);
}

/* The window's size now (width and height are used only where the surface
 * leaves the size to the swap chain), in the format asked. */
int gpu_vk_swap_resize(gpu_device* d, gpu_swapchain sc, uint32_t width, uint32_t height, gpu_format format)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    const VkFormat vkfmt = vkfmt_of(format);
    if (!s || !vkfmt) return -1;
    /* (Exclusive fullscreen asks for a resize at the same size, which D3D12 needs. A new swap chain here would only make
     * the display switch twice.) */
    if (s->excl_app && s->sc && !s->recreate && width == s->width && height == s->height && format == s->format) return 0;
    s->width = width;
    s->height = height;
    s->format = format;
    s->vkfmt = vkfmt;
    return chain_again(dd, s) < 0 ? -1 : 0;   /* (minimized: the images come at an acquire once it is shown) */
}

/* A VK_SUBOPTIMAL_KHR that only says the swap chain is not turned the panel's way. Android's says so at every acquire
 * and present while the phone is held sideways, as the chain is made unrotated on purpose (chain_make's preTransform);
 * making it again would not change that. A new window size still comes as VK_ERROR_OUT_OF_DATE_KHR (docs/200). */
static int suboptimal_is_transform(const gpu_vk_device* dd, const gpu_vk_swap* s)
{
    (void)dd;
    (void)s;
#if defined(__ANDROID__)
    return 1;
#else
    return 0;
#endif
}

uint32_t gpu_vk_swap_acquire(gpu_device* d, gpu_swapchain sc, gpu_texture* image)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    gpu_texture none = {0};
    if (image) *image = none;
    if (!s) return 0;
    if (s->current >= 0) {
        if (image) *image = s->image[s->current];
        return (uint32_t)s->current;
    }
    if (s->surface_dead) return 0;   /* (step VC2: surface_again) */
#if defined(__ANDROID__)
    /* The window was taken away or replaced (the background, the Home button): the surface is made again from the
     * window there is now, whatever the driver says of the old one. */
    if (!s->surface_lost && android_window_of(s->window) != s->android_window) s->surface_lost = 1;
#endif
    /* (no images: a swap chain whose making failed part way, made again) */
    if (!s->surface_lost && (s->recreate || !s->sc || !s->nimages)) chain_again(dd, s);
    if (s->surface_lost) surface_again(dd, s);
#if defined(__ANDROID__)
    if (!s->surface_lost) {
        android_rate(s);
        android_refresh(dd, s);
    }
#endif
    for (int tries = 0; s->sc && s->nimages && tries < 2; tries++) {
        const VkSemaphore sem = s->acquire_sem[s->next_sem - 1];
        uint32_t idx = 0;
        const VkResult r = dd->vk.vkAcquireNextImageKHR(dd->device, s->sc, 2000000000ull, sem, VK_NULL_HANDLE, &idx);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            if (r == VK_SUBOPTIMAL_KHR && !suboptimal_is_transform(dd, s)) s->recreate = 1;
            /* The image's last acquire semaphore is free again (its waits
             * are done: the image came back). */
            s->acquire_sem[--s->next_sem] = VK_NULL_HANDLE;
            if (s->image_sem[idx]) s->acquire_sem[s->next_sem++] = s->image_sem[idx];
            s->image_sem[idx] = sem;
            s->current = (int32_t)idx;
            s->waited = s->signalled = 0;
            if (image) *image = s->image[idx];
            return idx;
        }
        if (r == VK_ERROR_SURFACE_LOST_KHR) {
            surface_again(dd, s);
            continue;
        }
        if (r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT) {
            s->excl_held = 0;   /* (Alt+Tab: a new swap chain, borderless until the window is back) */
        } else if (r != VK_ERROR_OUT_OF_DATE_KHR) {
            gpu_vk_lost_note(dd, r);
            return 0;
        }
        if (chain_again(dd, s) && s->surface_lost) surface_again(dd, s);
    }
    return 0;
}

uint32_t gpu_vk_swap_image_count(gpu_device* d, gpu_swapchain sc)
{
    gpu_vk_swap* const s = swap_of(GPU_VK_DEV(d), sc);
    return s ? s->nimages : 0u;
}

gpu_texture gpu_vk_swap_image(gpu_device* d, gpu_swapchain sc, uint32_t index)
{
    gpu_vk_swap* const s = swap_of(GPU_VK_DEV(d), sc);
    gpu_texture none = {0};
    return s && index < s->nimages ? s->image[index] : none;
}

void gpu_vk_swap_submit_sems(gpu_vk_device* dd, const gpu_submit_desc* how, VkSemaphoreSubmitInfo* wait,
                             uint32_t* nwait, VkSemaphoreSubmitInfo* sig, uint32_t* nsig)
{
    if (!how || !(how->flags & (GPU_SUBMIT_ACQUIRE_WAIT | GPU_SUBMIT_PRESENT_SIGNAL))) return;
    gpu_vk_swap* const s = swap_of(dd, how->swapchain);
    if (!s || s->current < 0) return;
    /* (step L1: with the frame blitted in, the blit waits for the acquire;
     * the core's submits draw into images of the backend's) */
    if ((how->flags & GPU_SUBMIT_ACQUIRE_WAIT) && !s->waited && !s->shadow) {
        memset(&wait[*nwait], 0, sizeof wait[*nwait]);
        wait[*nwait].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait[*nwait].semaphore = s->image_sem[s->current];
        wait[*nwait].stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        (*nwait)++;
        s->waited = 1;
    }
    /* ---- step VC1 ---- */
    /* PRESENT_SIGNAL signals nothing here: a binary semaphore is signalled
     * once, and the first such submit need not be the last (the core says it
     * on every submit of a frame). The present's own empty submit signals
     * it, after all of them. */
    (void)sig;
    (void)nsig;
}

/* ---- NVIDIA Reflex on Vulkan (GPU_CAP_LOW_LATENCY, VK_NV_low_latency2) ---- */
static int ll_mode_set(gpu_vk_device* dd, gpu_vk_swap* s)
{
#ifdef VK_NV_low_latency2
    VkLatencySleepModeInfoNV mi;
    memset(&mi, 0, sizeof mi);
    mi.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
    mi.lowLatencyMode = s->ll_mode ? VK_TRUE : VK_FALSE;
    mi.lowLatencyBoost = s->ll_mode >= 2 ? VK_TRUE : VK_FALSE;
    mi.minimumIntervalUs = s->ll_mode ? s->ll_us : 0;
    return dd->vk.vkSetLatencySleepModeNV(dd->device, s->sc, &mi) == VK_SUCCESS ? 0 : 1;
#else
    (void)dd; (void)s;
    return 1;
#endif
}

/* gpu_swap_images: the new count from the next acquire's chain_again (nothing when it is the count asked already). */
int gpu_vk_swap_images(gpu_device* d, gpu_swapchain sc, uint32_t count)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    if (!s || !count) return 1;
    if (count > GPU_VK_MAX_IMAGES) count = GPU_VK_MAX_IMAGES;
    if (count == s->buffers) return 0;
    s->buffers = count;
    if (s->sc) s->recreate = 1;
    return 0;
}

int gpu_vk_swap_latency(gpu_device* d, gpu_swapchain sc, uint32_t op, uint64_t a, uint64_t b, uint64_t* out)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    if (!(dd->base.caps.bits & GPU_CAP_LOW_LATENCY) || !s || dd->lost) return 1;
#ifdef VK_NV_low_latency2
    switch (op) {
    case GPU_LATENCY_MODE:
        s->ll_mode = a > 2 ? 2u : (uint32_t)a;
        s->ll_us = b > 1000000 ? 1000000u : (uint32_t)b;
        return s->sc ? ll_mode_set(dd, s) : 0;   /* (no swap chain while minimized: set on the next) */
    case GPU_LATENCY_SLEEP: {
        if (!s->sc || !s->ll_mode) return 1;
        VkLatencySleepInfoNV li;
        memset(&li, 0, sizeof li);
        li.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
        li.signalSemaphore = dd->ll_sem;
        li.value = dd->ll_value + 1;
        if (dd->vk.vkLatencySleepNV(dd->device, s->sc, &li) != VK_SUCCESS) return 1;
        dd->ll_value++;
        return 0;
    }
    case GPU_LATENCY_WAIT: {
        VkSemaphoreWaitInfo wi;
        memset(&wi, 0, sizeof wi);
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1;
        wi.pSemaphores = &dd->ll_sem;
        wi.pValues = &dd->ll_value;
        return dd->vk.vkWaitSemaphores(dd->device, &wi, a * 1000ull) == VK_SUCCESS ? 0 : 1;
    }
    case GPU_LATENCY_MARKER: {
        if (!s->sc) return 1;
        VkSetLatencyMarkerInfoNV mk;
        memset(&mk, 0, sizeof mk);
        mk.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
        mk.presentID = b;
        mk.marker = (VkLatencyMarkerNV)a;
        dd->vk.vkSetLatencyMarkerNV(dd->device, s->sc, &mk);
        return 0;
    }
    case GPU_LATENCY_NEXT_ID:
        if (out) *out = s->present_id_kept > s->present_id + 1 ? s->present_id_kept : s->present_id + 1;
        return 0;
    case GPU_LATENCY_PRESENT_ID:
        s->present_id_kept = a;
        return 0;
    case GPU_LATENCY_OUT_OF_BAND: {
        if (!dd->queue2 || !dd->vk.vkQueueNotifyOutOfBandNV) return 1;
        VkOutOfBandQueueTypeInfoNV ob;
        memset(&ob, 0, sizeof ob);
        ob.sType = VK_STRUCTURE_TYPE_OUT_OF_BAND_QUEUE_TYPE_INFO_NV;
        gpu_vk_lock(&dd->qlock2);
        ob.queueType = VK_OUT_OF_BAND_QUEUE_TYPE_RENDER_NV;
        dd->vk.vkQueueNotifyOutOfBandNV(dd->queue2, &ob);
        ob.queueType = VK_OUT_OF_BAND_QUEUE_TYPE_PRESENT_NV;
        dd->vk.vkQueueNotifyOutOfBandNV(dd->queue2, &ob);
        gpu_vk_unlock(&dd->qlock2);
        return 0;
    }
    case GPU_LATENCY_SUBMIT_ID:
        dd->ll_submit_id = a;
        return 0;
    case GPU_LATENCY_TIMES: {
        if (!s->sc || !out) return 1;
        VkLatencyTimingsFrameReportNV fr[64];
        VkGetLatencyMarkerInfoNV gi;
        memset(fr, 0, sizeof fr);
        memset(&gi, 0, sizeof gi);
        for (uint32_t i = 0; i < 64; i++) fr[i].sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV;
        gi.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV;
        gi.timingCount = 64;
        gi.pTimings = fr;
        dd->vk.vkGetLatencyTimingsNV(dd->device, s->sc, &gi);
        for (uint32_t i = gi.timingCount < 64 ? gi.timingCount : 64; i-- > 0;) {   /* (the latest with both ends) */
            const VkLatencyTimingsFrameReportNV* const f = &fr[i];
            if (!f->simStartTimeUs || f->gpuRenderEndTimeUs <= f->simStartTimeUs) continue;
            out[0] = f->gpuRenderEndTimeUs - f->simStartTimeUs;
            out[1] = f->gpuRenderEndTimeUs > f->gpuRenderStartTimeUs ? f->gpuRenderEndTimeUs - f->gpuRenderStartTimeUs
                                                                     : 0;
            return 0;
        }
        return 1;
    }
    default:
        return 1;
    }
#else
    (void)op; (void)a; (void)b; (void)out;
    return 1;
#endif
}

/* gpu.h's codes (step VC2): GPU_PRESENTED (out of date and suboptimal too:
 * the next acquire makes it again); GPU_PRESENT_LOST on a lost device;
 * GPU_PRESENT_SURFACE_LOST once the window's surface cannot be made again
 * (one lost is made again here, and this frame is GPU_PRESENT_FAILED);
 * GPU_PRESENT_FAILED with no image acquired or another failure. */
int gpu_vk_swap_present(gpu_device* d, gpu_swapchain sc, uint32_t interval, uint32_t flags)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    (void)flags;
    if (!s) return GPU_PRESENT_FAILED;
    if (s->surface_dead) return GPU_PRESENT_SURFACE_LOST;
    if (dd->lost) return GPU_PRESENT_LOST;
    if (s->current < 0 || !s->sc) return GPU_PRESENT_FAILED;
    const uint32_t idx = (uint32_t)s->current;
    const int imm = interval == 0 && s->has_immediate && (dd->base.caps.bits & GPU_CAP_TEARING);
    VkPresentModeKHR mode = imm ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    s->want_immediate = (uint32_t)imm;
    int64_t held = 0;
    int timed = 0;   /* (RSX_HOLD_STATS with V-sync on: the present's time read back, none asked for) */
    if (interval >= 2) {
        present_gate(dd, s, interval > 4 ? 4u : interval);   /* (step VC2: RSX_VSYNC=2-4) */
        held = present_hold(dd, s, interval > 4 ? 4u : interval);   /* (step AH: where there is no gate) */
    } else {
        s->hold.next = 0;
        if (!imm) timed = present_times_only(dd, s, interval);
    }
    const uint32_t fk = s->fence_next;   /* (the ring's: the present 16 before, long let go as a rule) */
    if (s->fence_pending[fk]) {
        dd->vk.vkWaitForFences(dd->device, 1, &s->present_fence[fk], VK_TRUE, 2000000000ull);
        s->fence_pending[fk] = 0;
    }
    if (s->present_fence[fk]) dd->vk.vkResetFences(dd->device, 1, &s->present_fence[fk]);
    const int blit = s->shadow && !s->signalled && shadow_record(dd, s, idx);   /* (step L1) */
    /* GPU_PRESENT_QUEUE2: the present and its empty submit on the second queue (one on the first would wait for
     * everything submitted there) */
    const int q2 = (flags & GPU_PRESENT_QUEUE2) && dd->queue2;
    VkQueue const queue = q2 ? dd->queue2 : dd->queue;
    gpu_vk_mutex* const ql = q2 ? &dd->qlock2 : &dd->qlock;
    gpu_vk_lock(ql);
    if (!s->signalled) {   /* (step VC1: always, gpu_vk_swap_submit_sems says why) */
        VkSemaphoreSubmitInfo w, g;
        VkCommandBufferSubmitInfo cbi;
        VkSubmitInfo2 si;
        memset(&w, 0, sizeof w);
        memset(&g, 0, sizeof g);
        memset(&cbi, 0, sizeof cbi);
        memset(&si, 0, sizeof si);
        w.sType = g.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        w.semaphore = s->image_sem[idx];
        w.stageMask = blit ? VK_PIPELINE_STAGE_2_BLIT_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        g.semaphore = s->done_sem[idx];
        g.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        cbi.commandBuffer = s->blit_cb[idx];
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        si.waitSemaphoreInfoCount = s->waited ? 0u : 1u;
        si.pWaitSemaphoreInfos = &w;
        si.commandBufferInfoCount = blit ? 1u : 0u;
        si.pCommandBufferInfos = &cbi;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = &g;
        dd->vk.vkQueueSubmit2(queue, 1, &si, blit ? s->blit_fence[idx] : VK_NULL_HANDLE);
        s->waited = s->signalled = 1;
    }
    VkPresentInfoKHR pi;
    VkPresentIdKHR pid;
    VkSwapchainPresentModeInfoKHR pm;
    VkSwapchainPresentFenceInfoKHR pf;
    uint64_t id = 0;
    const void** tail = &pi.pNext;
    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s->done_sem[idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s->sc;
    pi.pImageIndices = &idx;
    if (dd->has_present_id) {
        id = ++s->present_id;
        if (s->present_id_kept > id) id = s->present_id = s->present_id_kept;   /* (GPU_LATENCY_PRESENT_ID) */
        memset(&pid, 0, sizeof pid);
        pid.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        *tail = &pid;
        tail = &pid.pNext;
    }
    if (s->modes_switch) {
        memset(&pm, 0, sizeof pm);
        pm.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR;
        pm.swapchainCount = 1;
        pm.pPresentModes = &mode;
        *tail = &pm;
        tail = &pm.pNext;
        s->mode = mode;
    } else if (mode != s->mode) {
        s->recreate = 1;   /* (the new mode from the next acquire) */
    }
    s->present_id_kept = 0;
    if (s->present_fence[fk]) {
        memset(&pf, 0, sizeof pf);
        pf.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR;
        pf.swapchainCount = 1;
        pf.pFences = &s->present_fence[fk];
        *tail = &pf;
        tail = &pf.pNext;
    }
    VkPresentTimesInfoGOOGLE pt;
    VkPresentTimeGOOGLE ptm;
    if (held > 0 || timed) {
        memset(&pt, 0, sizeof pt);
        ptm.presentID = s->dt_id;
        ptm.desiredPresentTime = held > 0 ? (uint64_t)held : 0;
        pt.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
        pt.swapchainCount = 1;
        pt.pTimes = &ptm;
        *tail = &pt;
        tail = &pt.pNext;
    }
    const VkResult r = dd->vk.vkQueuePresentKHR(queue, &pi);
    gpu_vk_unlock(ql);
    s->queued_at = now_ticks();
    s->current = -1;
    const int code = gpu_vk_present_code(r);
    if (code == GPU_PRESENTED) {
        if (s->present_fence[fk]) {
            s->fence_pending[fk] = 1;
            s->fence_next = (fk + 1) % GPU_VK_PRESENT_FENCES;
        }
        if (r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT) s->excl_held = 0;
        if (r != VK_SUCCESS && !(r == VK_SUBOPTIMAL_KHR && suboptimal_is_transform(dd, s))) s->recreate = 1;
        return GPU_PRESENTED;
    }
    gpu_vk_lost_note(dd, r);
    if (code == GPU_PRESENT_SURFACE_LOST) {
        s->surface_lost = 1;
        return surface_again(dd, s) == 0 || !s->surface_dead ? GPU_PRESENT_FAILED : GPU_PRESENT_SURFACE_LOST;
    }
    return code;
}

/* gpu_swap_exclusive. Taking the display needs a swap chain made for it, which
 * the next acquire makes (chain_make takes the display); after that, a display
 * lost to Alt+Tab is asked for again here. */
int gpu_vk_swap_exclusive(gpu_device* d, gpu_swapchain sc, int on)
{
#ifdef _WIN32
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    if (!s || !dd->has_fse) return 0;
    if (on < 0) return (int)s->excl_held;
    if (!on) {
        if (s->excl_held && s->sc) dd->vk.vkReleaseFullScreenExclusiveModeEXT(dd->device, s->sc);
        s->excl_held = 0;
        if (s->excl_app) {
            s->excl_app = 0;
            s->recreate = 1;
        }
        return 0;
    }
    if (!s->excl_app) {
        if (!excl_supported(dd, s)) return 0;
        s->excl_app = 1;
        s->recreate = 1;
        return 0;
    }
    if (!s->excl_held && s->sc && !s->recreate)
        s->excl_held = dd->vk.vkAcquireFullScreenExclusiveModeEXT(dd->device, s->sc) == VK_SUCCESS;
    return (int)s->excl_held;
#else
    (void)d; (void)sc; (void)on;
    return 0;
#endif
}

/* ---- step VC2 ---- */
/* What a present's (or an acquire's) VkResult means, as gpu.h's codes. */
int gpu_vk_present_code(VkResult r)
{
    switch (r) {
    case VK_SUCCESS:
    case VK_SUBOPTIMAL_KHR:
    case VK_ERROR_OUT_OF_DATE_KHR:   /* (made again at the next acquire) */
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:   /* (Alt+Tab) */
        return GPU_PRESENTED;
    case VK_ERROR_DEVICE_LOST:      return GPU_PRESENT_LOST;
    case VK_ERROR_SURFACE_LOST_KHR: return GPU_PRESENT_SURFACE_LOST;
    default:                        return GPU_PRESENT_FAILED;
    }
}

/* present_wait: the newest present that reached the display, and when this
 * call saw it (sync_qpc); refresh counts are V3's (present timing). The last
 * four presents are asked oldest first. One that has not reached the display
 * waits out even a zero timeout (about 0.3 ms on NVIDIA), and none after it
 * has (the swap chain's present id only goes up), so a call waits out one at
 * most, not one for each present still queued (four with a hidden window). */
int gpu_vk_swap_stats(gpu_device* d, gpu_swapchain sc, gpu_present_stats* out)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    if (!s || !s->sc || !(dd->base.caps.bits & GPU_CAP_PRESENT_WAIT) || !s->present_id) return 1;
    gpu_vk_lock(&dd->qlock);
    const uint64_t was = s->done_id;
    uint64_t id = s->present_id > 3 ? s->present_id - 3 : 1;
    if (id <= s->done_id) id = s->done_id + 1;
    if (id <= s->chain_id0) id = s->chain_id0 + 1;
    for (; id <= s->present_id; id++) {
        if (dd->vk.vkWaitForPresentKHR(dd->device, s->sc, id, 0) != VK_SUCCESS) {
            s->stats_misses++;
            break;
        }
        s->done_id = id;
    }
    if (s->done_id != was) s->done_qpc = now_ticks();
    gpu_vk_unlock(&dd->qlock);
    if (!s->done_id) return 1;
    memset(out, 0, sizeof *out);
    out->present_count = (uint32_t)s->done_id;
    out->last_present_count = (uint32_t)s->present_id;
    out->sync_qpc = s->done_qpc;
    return 0;
}

/* A new colour space makes the swap chain again (the GPU must be idle, as
 * for swap_resize); scRGB is RGBA16F with EXTENDED_SRGB_LINEAR. 1 if taken. */
int gpu_vk_swap_hdr(gpu_device* d, gpu_swapchain sc, uint32_t colour_space, const gpu_hdr_metadata* meta)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    gpu_vk_swap* const s = swap_of(dd, sc);
    if (!s || !s->sc) return 0;
    if (colour_space != s->colour_space) {
        const VkColorSpaceKHR cs = cs_of(colour_space);
        if (colour_space != GPU_COLOR_SRGB && !(dd->base.caps.bits & GPU_CAP_HDR_SCRGB)) return 0;
        /* As DXGI has them: scRGB on RGBA16F, HDR10 on R10G10B10A2. */
        if ((colour_space == GPU_COLOR_SCRGB && s->format != GPU_FORMAT_R16G16B16A16_FLOAT) ||
            (colour_space == GPU_COLOR_HDR10 && s->format != GPU_FORMAT_R10G10B10A2_UNORM))
            return 0;
        if (!surface_has(dd, s, s->vkfmt, cs)) return 0;
        s->colour_space = colour_space;
        s->cs = cs;
        if (chain_again(dd, s) < 0) return 0;
    }
    if (meta) {
        if (!(dd->base.caps.bits & GPU_CAP_HDR_METADATA)) return 0;
        VkHdrMetadataEXT md;
        memset(&md, 0, sizeof md);
        md.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
        md.displayPrimaryRed.x = meta->red[0];
        md.displayPrimaryRed.y = meta->red[1];
        md.displayPrimaryGreen.x = meta->green[0];
        md.displayPrimaryGreen.y = meta->green[1];
        md.displayPrimaryBlue.x = meta->blue[0];
        md.displayPrimaryBlue.y = meta->blue[1];
        md.whitePoint.x = meta->white[0];
        md.whitePoint.y = meta->white[1];
        md.maxLuminance = meta->max_nits;
        md.minLuminance = meta->min_nits;
        md.maxContentLightLevel = meta->max_cll;
        md.maxFrameAverageLightLevel = meta->max_fall;
        dd->vk.vkSetHdrMetadataEXT(dd->device, 1, &s->sc, &md);
    }
    return 1;
}

/* The surface's own list. Off Windows that is the whole answer: Mesa's
 * Wayland windows list scRGB when the compositor manages colour (whether or
 * not the display is in HDR); gamescope's layer, for its X11 windows, only
 * while its output is HDR. */
int gpu_vk_swap_hdr_offered(gpu_device* d, gpu_swapchain sc, uint32_t colour_space)
{
    gpu_vk_device* const dd = GPU_VK_DEV(d);
    const gpu_vk_swap* const s = swap_of(dd, sc);
    if (!s || !s->surface) return 0;
    if (colour_space == GPU_COLOR_SRGB) return 1;
    if (!(dd->base.caps.bits & GPU_CAP_HDR_SCRGB)) return 0;
    if (colour_space == GPU_COLOR_SCRGB)
        return surface_has(dd, s, VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
    if (colour_space == GPU_COLOR_HDR10)
        return surface_has(dd, s, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT);
    return 0;
}

#endif /* PS3RECOMP_RSX_HAL && PS3RECOMP_RSX_HAL_VULKAN */

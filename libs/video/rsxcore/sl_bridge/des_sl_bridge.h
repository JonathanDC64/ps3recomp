/*
 * des_sl_bridge.h: the calls between the renderer (rsxc_fg.inc, RSX_FG=2) and
 * the Streamline bridge DLL (des_sl_bridge.dll, bridge_sl.cpp). This source is
 * ours (MIT). The bridge is compiled against NVIDIA's Streamline headers, which
 * are not in this repository: it is built on the player's PC (or a dev PC) from
 * the SDK folder (build_sl_bridge.cmake) and never shipped. NVIDIA's DLLs
 * (sl.interposer.dll, sl.common.dll, sl.dlss_g.dll, sl.reflex.dll, sl.pcl.dll,
 * nvngx_dlssg.dll) are not linked: the bridge loads sl.interposer.dll at run
 * time from the folder it is given, and Streamline loads its plugins from there.
 *
 * The header names nothing of NVIDIA's: Direct3D objects travel as void*, and
 * the rest is plain C, so the renderer builds without any NVIDIA header. The
 * renderer loads the bridge at run time and looks the calls up by name.
 *
 * The order:
 *   des_sl_api; des_sl_init (once, before the swap chain is made; the device
 *   may exist already: manual hooking); des_sl_device; des_sl_upgrade on the
 *   DXGI factory, whose proxy then makes the swap chain; des_sl_reflex.
 *   Per frame: des_sl_frame (a new frame token) right after the last Present,
 *   des_sl_sleep + DES_SL_SIM_START; at the AA split des_sl_inputs (constants,
 *   depth and motion, copied by Streamline then and there); before the Present
 *   des_sl_hudless (optional), des_sl_options when the mode or count changes,
 *   DES_SL_RENDER_END / DES_SL_PRESENT_START, the Present through the proxy
 *   swap chain, DES_SL_PRESENT_END.
 *   At the end: des_sl_options(0, ..) with the GPU idle, the swap chain
 *   released, then des_sl_shutdown before the device goes.
 * All calls from the renderer's threads under the renderer's frame generation
 * lock (one at a time).
 */
#ifndef DES_SL_BRIDGE_H
#define DES_SL_BRIDGE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The calls' version; bumped when a call or a struct changes. The renderer
 * refuses a bridge that says another number. */
#define DES_SL_API 1

/* des_sl_marker's markers (Reflex's PCL markers). */
#define DES_SL_SIM_START     0
#define DES_SL_SIM_END       1
#define DES_SL_RENDER_START  2
#define DES_SL_RENDER_END    3
#define DES_SL_PRESENT_START 4
#define DES_SL_PRESENT_END   5

/* Streamline's log lines, passed on (level 0 info, 1 warning, 2 error). */
typedef void (*DesSlLog)(int level, const char* msg);

/* The bridge's version (DES_SL_API). */
int des_sl_api(void);

/* Loads <dir>\sl.interposer.dll and starts Streamline (manual hooking,
 * frame-based tagging, command-list state tracking off; DLSS frame generation,
 * Reflex and PCL; plugins from dir). log_dir: where Streamline may write its
 * log, or NULL; verbose: 0 default, 1 verbose; log: Streamline's lines to the
 * renderer's log, or NULL. Wide strings stay valid while the bridge is used.
 * 1: started. */
int des_sl_init(const wchar_t* dir, const wchar_t* log_dir, int verbose, DesSlLog log);

/* Tells Streamline the device (an ID3D12Device*, the native one) and asks if
 * DLSS frame generation and Reflex can run on the adapter with this LUID
 * (8 bytes). 1: DLSS frame generation can run (des_sl_why says why not). */
int des_sl_device(void* d3d12_device, const void* luid, unsigned luid_size);

/* slUpgradeInterface: *iface (an IDXGIFactory*) is replaced by Streamline's
 * proxy. The proxy owns the reference it was given: AddRef before when the
 * native one is still needed. 1: done. */
int des_sl_upgrade(void** iface);

/* Loads (1) or unloads (0) the DLSS frame generation plugin (slSetFeatureLoaded) while Streamline stays started:
 * for a swap chain that is made again, when frame generation is switched on or off with no restart. The swap chain
 * is released before, and made again after, in both directions; unloaded, the DXGI factory proxy makes plain swap
 * chains. Optional for the renderer (a bridge without it is still version DES_SL_API: the swap chain is made
 * again with the plugin loaded). 1: done. */
int des_sl_feature(int loaded);

/* slGetNativeInterface: the native interface behind a proxy (a reference
 * taken). 1: done. */
int des_sl_native(void* proxy, void** native);

/* Reflex: mode 0 off, 1 low latency, 2 low latency with boost;
 * frame_limit_us 0 for none. 1: set. */
int des_sl_reflex(int mode, unsigned frame_limit_us);

/* A new frame token for frame_index (the renderer's own count, +1 per
 * frame). NULL on failure. The token stays valid until the next call. */
void* des_sl_frame(unsigned frame_index);

/* Reflex's sleep for the frame (call before DES_SL_SIM_START). */
void des_sl_sleep(void* token);

/* A PCL marker (DES_SL_*) for the frame. */
void des_sl_marker(void* token, int marker);

/* des_sl_inputs' arguments. size is sizeof(DesSlInputs) as the caller knows it.
 * Matrices are as Streamline wants them: row major, for row vectors (v * M),
 * with no jitter in them. */
typedef struct DesSlInputs {
    unsigned size;
    void*    cmd;              /* ID3D12GraphicsCommandList*: Streamline records its copies here */
    void*    depth;            /* ID3D12Resource*, one channel, render size */
    unsigned depth_state;      /* its D3D12_RESOURCE_STATES now */
    void*    motion;           /* ID3D12Resource*, xy = motion to the previous frame */
    unsigned motion_state;
    unsigned rw, rh;           /* render size (the extent of depth and motion) */
    float    view_to_clip[16];
    float    clip_to_view[16];
    float    clip_to_prev_clip[16];
    float    prev_clip_to_clip[16];
    float    jit_x, jit_y;     /* this frame's jitter, pixels */
    float    mv_x, mv_y;       /* scale that takes the stored motion to -1..1 of the screen */
    float    pos[3], up[3], right[3], fwd[3];
    float    znear, zfar;      /* zfar may be huge (an infinite far plane) */
    float    fov_v;            /* vertical field of view, radians */
    float    aspect;           /* view width / height */
    int      depth_inverted;   /* 1: near is 1.0 */
    int      reset;            /* 1: no history (a cut, a new size) */
} DesSlInputs;

/* The frame's constants and its depth and motion (lifecycle "only valid now":
 * Streamline copies them on cmd). 1: given. */
int des_sl_inputs(void* token, const DesSlInputs* in);

/* The HUD-less picture for the frame (an ID3D12Resource* the size of the back
 * buffer, in state, valid until the Present), and the picture's rectangle in
 * the back buffer (x, y, w, h; also given as the back buffer's extent when
 * it does not fill it). bw, bh: the back buffer's size. hudless may be NULL
 * (only the extent is given then). 1: given. */
int des_sl_hudless(void* token, void* cmd, void* hudless, unsigned state, unsigned x, unsigned y, unsigned w,
                   unsigned h, unsigned bw, unsigned bh);

/* DLSS frame generation: mode 0 off, 1 on; frames = made frames per rendered
 * frame (1 = x2, 2 = x3, 3 = x4; clamped to the GPU's most). Flags: 1 keep
 * its resources while off. 1: set. */
int des_sl_options(int mode, unsigned frames, unsigned flags);

/* What DLSS frame generation says now. */
typedef struct DesSlState {
    unsigned           size;
    unsigned           status;       /* Streamline's DLSSGStatus bits, 0 = fine */
    unsigned           max_frames;   /* the most made frames per rendered frame (1 on RTX 40, 3+ on RTX 50) */
    unsigned           presented;    /* frames actually presented for the last rendered one */
    unsigned           min_wh;       /* the smallest width or height it runs at */
    unsigned long long vram;         /* its estimated video memory, bytes (0 unknown) */
} DesSlState;
int des_sl_state(DesSlState* s);

/* Reflex's latest latency report, microseconds (0 when there is none). */
typedef struct DesSlLatency {
    unsigned           size;
    unsigned long long frame;        /* the report's frame index */
    double             sim_us;       /* simulation start to end */
    double             render_us;    /* render submit start to end */
    double             present_us;   /* present start to end */
    double             gpu_us;       /* the GPU's active render time */
    double             total_us;     /* simulation start to the GPU's render end */
} DesSlLatency;
int des_sl_latency(DesSlLatency* l);

/* Ends Streamline (generation off, the swap chain released and the GPU idle
 * before; the device still there) and unloads it. */
void des_sl_shutdown(void);

/* The last failure, short, for the log. */
const char* des_sl_why(void);

#ifdef __cplusplus
}
#endif

#endif

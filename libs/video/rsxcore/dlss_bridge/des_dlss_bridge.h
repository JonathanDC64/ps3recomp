/*
 * des_dlss_bridge.h: the calls between the renderer (rsxc_dlss.inc) and the
 * DLSS bridge DLL (des_dlss_bridge.dll, bridge.c). This source is ours (MIT); a
 * built DLL also contains NVIDIA's NGX library under NVIDIA's licence, so it is
 * built on the player's PC and never shipped. The header names nothing
 * of NVIDIA's: Direct3D objects travel as void*, and everything else is plain
 * C, so the renderer builds without any NVIDIA header. The bridge is the only
 * code that includes them (and it is built only where the SDK is at hand, see
 * build_bridge.cmake); the renderer loads it at run time and looks the calls
 * up by name with GetProcAddress.
 *
 * The order the calls are made in (measured: the other way hangs the GPU,
 * DXGI_ERROR_DEVICE_HUNG):
 *   des_dlss_api, des_dlss_init (once), then
 *   des_dlss_create (records on the command list), that list is executed and
 *   waited for before the feature is released, then des_dlss_eval per frame,
 *   and des_dlss_release only after the GPU is idle (the caller waits).
 * One feature at a time. All calls come from one thread.
 */
#ifndef DES_DLSS_BRIDGE_H
#define DES_DLSS_BRIDGE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The calls' version; bumped when a call or DesDlssEval changes. The renderer
 * refuses a bridge that says another number. 2: render and output sizes
 * (DLSS below native: w x h in, out_w x out_h out) and a quality percent. */
#define DES_DLSS_API 2

/* des_dlss_create's flags. */
#define DES_DLSS_HDR            1u   /* the colour is linear and may go above 1 (an FP16 scene) */
#define DES_DLSS_AUTO_EXPOSURE  2u   /* DLSS finds the exposure itself (always wanted here) */
#define DES_DLSS_DEPTH_INVERTED 4u   /* near is 1.0 (the game's is not) */
#define DES_DLSS_MV_JITTERED    8u   /* the motion vectors carry the jitter (ours do not) */

/* des_dlss_create's flags, bits 8-15: the DLSS model (NVIDIA's render preset) asked for on every quality mode, as
 * NVIDIA numbers its letters: 5 E and 6 F (the older CNN models), 10 J, 11 K (transformer), 12 L, 13 M; 0 asks for
 * none (NVIDIA's default for the mode). A bridge built before these bits ignores them, so NVIDIA's default runs;
 * des_dlss_preset (an optional export) tells the renderer that this one takes them. Not a version change. */
#define DES_DLSS_PRESET_SHIFT   8u
#define DES_DLSS_PRESET_MASK    0xFF00u
#define DES_DLSS_PRESET(n)      (((unsigned)(n) & 0xFFu) << DES_DLSS_PRESET_SHIFT)

/* des_dlss_eval's arguments. size is sizeof(DesDlssEval) as the caller knows it. */
typedef struct DesDlssEval {
    unsigned size;
    void*    cmd;      /* ID3D12GraphicsCommandList* the work is recorded on */
    void*    color;    /* ID3D12Resource*: the scene, render size, in NON_PIXEL_SHADER_RESOURCE */
    void*    depth;    /* ID3D12Resource*: depth (any one-channel format), same state */
    void*    motion;   /* ID3D12Resource*: motion vectors, same state; stored * mv_x / mv_y is in pixels, pointing to the previous frame */
    void*    out;      /* ID3D12Resource*: the result, an unordered-access texture in UNORDERED_ACCESS */
    unsigned w, h;     /* render size */
    unsigned out_w, out_h;   /* output size (the size of out; the feature's) */
    float    jit_x, jit_y;   /* this frame's jitter, in render pixels */
    float    mv_x, mv_y;     /* the motion vectors' scale to pixels (never 0) */
    float    frame_ms;       /* time since the last frame, milliseconds */
    int      reset;          /* 1: the history is not valid (a cut, a new size) */
} DesDlssEval;

/* The bridge's version (DES_DLSS_API). */
int des_dlss_api(void);

/* Starts NGX on the D3D12 device (an ID3D12Device*). ngx_dir: the folder with
 * nvngx_dlss.dll; data_dir: where NGX may write its log and cache. Both are
 * wide strings that stay valid for as long as the bridge is used. 1: DLSS can
 * run here (an RTX GPU and a driver that has it); 0: not (des_dlss_why says why). */
int des_dlss_init(void* d3d12_device, const wchar_t* ngx_dir, const wchar_t* data_dir);

/* Makes the feature for the render size w x h and the output size out_w x
 * out_h, on the command list (an ID3D12GraphicsCommandList*), which records
 * the work. pct: the render size as a percent of the output's, which picks
 * DLSS's quality value: 100 DLAA (the sizes are equal), 67 and above Quality,
 * 58 Balanced, 50 Performance, 33 Ultra Performance; another percent the
 * nearest of those. flags: DES_DLSS_*. 1: made. */
int des_dlss_create(void* cmd_list, unsigned w, unsigned h, unsigned out_w, unsigned out_h, unsigned pct,
                    unsigned flags);

/* One frame, recorded on e->cmd. 1: recorded. */
int des_dlss_eval(const DesDlssEval* e);

/* Frees the feature (see the order above). Harmless when there is none. */
void des_dlss_release(void);

/* Ends NGX (after des_dlss_release, with the GPU idle). */
void des_dlss_shutdown(void* d3d12_device);

/* The last failure, short, for the log. */
const char* des_dlss_why(void);

/* Why des_dlss_init said no, as a number the renderer can turn into a sentence for the player (DES_DLSS_WHY_*; 0
 * after a start that worked). An optional export: a bridge built before it is not asked for it (the renderer then
 * reads des_dlss_why's text). Not a version change: nothing else about the calls moved. */
#define DES_DLSS_WHY_NONE   0
#define DES_DLSS_WHY_START  1   /* NGX did not start, no capability list, or DLSS is not available for a reason NGX does not call the card */
#define DES_DLSS_WHY_DRIVER 2   /* the graphics driver is too old for DLSS */
#define DES_DLSS_WHY_GPU    3   /* NGX started and says this graphics card does not support DLSS (FeatureNotSupported) */
int des_dlss_why_code(void);

/* The model the last des_dlss_create asked NGX for (DES_DLSS_PRESET's number; 0: none, NVIDIA's default). An
 * optional export: a bridge without it never asks for one. */
int des_dlss_preset(void);

#ifdef __cplusplus
}
#endif

#endif

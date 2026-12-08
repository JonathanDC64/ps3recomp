/*
 * des_dlss_vk.h: the calls between the Vulkan renderer and the DLSS bridge's Vulkan half (bridge_vk.c). This
 * source is ours (MIT); a built bridge also contains NVIDIA's NGX library under NVIDIA's licence, so it is built
 * on the player's PC and never shipped (build_bridge.cmake), like the D3D12 half (des_dlss_bridge.h).
 *
 * Where the calls live: on Windows in the same des_dlss_bridge.dll as the D3D12 calls; on Linux in
 * des_dlss_bridge.so (the Vulkan half alone). The renderer loads the bridge at run time and looks the calls up by
 * name. The header names nothing of NVIDIA's and nothing of Vulkan's: Vulkan handles travel as void* (dispatchable
 * ones) and uint64_t (the others), so a renderer builds without any NVIDIA header.
 *
 * DLSS upscaling / DLAA and DLSS frame generation, through NGX directly (no Streamline). The order:
 *   des_dlss_vk_api;
 *   des_dlss_vk_instance_extensions before the instance is made, des_dlss_vk_device_extensions before the device
 *   is made (NGX needs them turned on);
 *   des_dlss_vk_init once, after the device is made;
 *   per feature: create (recorded on a command buffer, which is submitted and waited for), eval per frame,
 *   release after the GPU is idle (the caller waits);
 *   des_dlss_vk_shutdown, with the GPU idle, before the device is destroyed.
 * One feature of each kind at a time. All calls from one thread.
 */
#ifndef DES_DLSS_VK_H
#define DES_DLSS_VK_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The calls' version; bumped when a call or a struct changes in a way the other side cannot follow. The renderer
 * refuses a bridge that says another. Not bumped for what either side can tell: a struct that grows at its end (its
 * size says which fields the caller knows), a new call the renderer looks up as optional (des_dlssg_vk_most). */
#define DES_DLSS_VK_API 1

/* Features, as a mask (the extension lists, des_dlss_vk_init's answer, des_dlss_vk_why_code). */
#define DES_DLSS_VK_SR 1u   /* DLSS upscaling / DLAA */
#define DES_DLSS_VK_FG 2u   /* DLSS frame generation */

/* des_dlss_vk_create's flags: the D3D12 half's values (des_dlss_bridge.h), the model in bits 8-15 included. */
#define DES_DLSS_VK_HDR            1u
#define DES_DLSS_VK_AUTO_EXPOSURE  2u
#define DES_DLSS_VK_DEPTH_INVERTED 4u
#define DES_DLSS_VK_MV_JITTERED    8u
#define DES_DLSS_VK_PRESET_SHIFT   8u
#define DES_DLSS_VK_PRESET_MASK    0xFF00u

/* Why a feature did not start (des_dlss_vk_why_code): the D3D12 half's numbers (DES_DLSS_WHY_*). */
#define DES_DLSS_VK_WHY_NONE   0
#define DES_DLSS_VK_WHY_START  1   /* NGX did not start, no capability list, or not available for a reason NGX does not call the card */
#define DES_DLSS_VK_WHY_DRIVER 2   /* the graphics driver is too old */
#define DES_DLSS_VK_WHY_GPU    3   /* NGX started and says this graphics card does not support it */

/* An image NGX reads or writes: 2D, one mip, one layer, colour aspect (depth is a one-channel colour image here),
 * in VK_IMAGE_LAYOUT_GENERAL when the work runs. */
typedef struct DesVkImage {
    unsigned long long image;   /* VkImage */
    unsigned long long view;    /* VkImageView */
    unsigned           format;  /* VkFormat */
    unsigned           w, h;
} DesVkImage;

/* des_dlss_vk_eval's arguments. size is sizeof(DesDlssVkEval) as the caller knows it. */
typedef struct DesDlssVkEval {
    unsigned   size;
    void*      cmd;                    /* VkCommandBuffer the work is recorded on */
    DesVkImage color, depth, motion;   /* render size; read */
    DesVkImage out;                    /* output size, a storage image; written */
    unsigned   w, h;                   /* render size */
    float      jit_x, jit_y;           /* this frame's jitter, in render pixels */
    float      mv_x, mv_y;             /* the motion vectors' scale to pixels (never 0) */
    float      frame_ms;               /* time since the last frame, milliseconds */
    int        reset;                  /* 1: the history is not valid (a cut, a new size) */
} DesDlssVkEval;

/* des_dlssg_vk_eval's arguments. size is sizeof(DesDlssgVkEval) as the caller knows it. */
typedef struct DesDlssgVkEval {
    unsigned   size;
    void*      cmd;                    /* VkCommandBuffer */
    DesVkImage backbuffer;             /* the finished frame (with the HUD), output size; read */
    DesVkImage depth, motion;          /* read */
    DesVkImage out;                    /* the made frame, output size, a storage image; written */
    float      mv_x, mv_y;             /* the motion vectors' scale to [-1, 1] (1 / size for pixel vectors) */
    float      jit_x, jit_y;
    float      view_to_clip[16], clip_to_view[16], clip_to_prev_clip[16], prev_clip_to_clip[16];  /* row major */
    float      near_z, far_z, fov_y, aspect;
    int        depth_inverted, hdr, reset;
    DesVkImage hudless;                /* the same picture before the HUD was drawn, output size; read. image 0:
                                        * none (the frame is made from the whole picture, HUD included) */
    unsigned   rect_x, rect_y, rect_w, rect_h;   /* the picture's rectangle in backbuffer, hudless and out (black bars
                                                  * around it are left alone); rect_w or rect_h 0: the whole image */
    /* (from here on: a caller whose size ends before a field has not set it) */
    unsigned   multi_count;            /* the frames made between this backbuffer and the last: 1 (2x), up to
                                        * des_dlssg_vk_most - 1 (3 for 4x); 0 as 1 */
    unsigned   multi_index;            /* which of them this call makes: 1 to multi_count, in order; 0 as 1 */
} DesDlssgVkEval;

/* The calls' version (DES_DLSS_VK_API). */
int des_dlss_vk_api(void);

/* The last failure, short, for the log. */
const char* des_dlss_vk_why(void);

/* Why des_dlss_vk_init left out a feature (one of DES_DLSS_VK_SR / _FG): DES_DLSS_VK_WHY_*, 0 when it runs. */
int des_dlss_vk_why_code(unsigned feature);

/* The instance / device extensions NGX needs for the features asked (DES_DLSS_VK_*): up to cap names into names
 * (they stay valid while the bridge is loaded), without repeats. The count, or -1 (des_dlss_vk_why). The device's
 * list needs the instance and the physical device it will be made on. */
int des_dlss_vk_instance_extensions(unsigned features, const char** names, int cap);
int des_dlss_vk_device_extensions(void* instance, void* physical_device, unsigned features, const char** names, int cap);

/* Starts NGX on the device. gipa / gdpa: vkGetInstanceProcAddr / vkGetDeviceProcAddr. ngx_dir: the folder with
 * NVIDIA's model files; data_dir: where NGX may write its log and cache. Both stay valid while the bridge is used.
 * The features that can run here (DES_DLSS_VK_*); 0: none (des_dlss_vk_why_code says why). */
unsigned des_dlss_vk_init(void* instance, void* physical_device, void* device, void* gipa, void* gdpa,
                          const wchar_t* ngx_dir, const wchar_t* data_dir);

/* DLSS for the render size w x h and the output size out_w x out_h, recorded on cmd (a VkCommandBuffer). pct: the
 * render size as a percent of the output's, which picks DLSS's quality value as on D3D12 (100 DLAA, 67 Quality,
 * 58 Balanced, 50 Performance, 33 Ultra Performance, else the nearest). flags: DES_DLSS_VK_*. 1: made. */
int des_dlss_vk_create(void* cmd, unsigned w, unsigned h, unsigned out_w, unsigned out_h, unsigned pct, unsigned flags);
int des_dlss_vk_eval(const DesDlssVkEval* e);   /* one frame, recorded on e->cmd; 1: recorded */
void des_dlss_vk_release(void);                  /* harmless when there is none */
/* The model the last des_dlss_vk_create asked for (0: NVIDIA's default). */
int des_dlss_vk_preset(void);

/* Frame generation for the output size w x h; backbuffer_format a VkFormat. Each eval makes one frame between the
 * last backbuffer and this one; presenting and pacing are the caller's. More than one (multi_count n): n evals with
 * the same arguments but multi_index 1 to n, in order, each into its own out, make the n frames between them. A
 * reset's eval is multi_index 1 (NVIDIA's rule: the reset is not read at another index). */
int des_dlssg_vk_create(void* cmd, unsigned w, unsigned h, unsigned backbuffer_format);
int des_dlssg_vk_eval(const DesDlssgVkEval* e);
void des_dlssg_vk_release(void);
/* The most frames shown for each one drawn: 2 (one made frame per pair), up to 4 where the card makes three (an
 * RTX 50 series); 0 when frame generation is not started. Optional: a bridge without it makes 2. */
int des_dlssg_vk_most(void);

/* Ends NGX on the device (releases both features first). */
void des_dlss_vk_shutdown(void* device);

#ifdef __cplusplus
}
#endif

#endif

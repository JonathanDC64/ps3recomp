/*
 * ps3recomp - BC1-3 (DXT1/3/5) blocks decoded to RGBA8 on the CPU
 *
 * For a GPU that cannot sample block-compressed textures (no GPU_CAP_BC, e.g. a phone's Mali): the renderer
 * decodes a texture's blocks as it uploads them and makes the texture RGBA8 instead. A GPU that can sample BC
 * never calls this. Output channels are R, G, B, A in byte order, as a BC texture samples.
 */
#ifndef PS3RECOMP_RSX_BC_DECODE_H
#define PS3RECOMP_RSX_BC_DECODE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* kind: 1 BC1 (8 bytes a block), 2 BC2, 3 BC3 (16 bytes a block). */

/* One 4x4 block to 16 RGBA8 texels, row by row (texel x of row y at out[(y * 4 + x) * 4]). */
void rsx_bc_decode_block(int kind, const uint8_t* block, uint8_t out[64]);

/* A w x h image of blocks (rows of ((w + 3) / 4) blocks, src_row_bytes apart) to RGBA8 rows dst_pitch bytes
 * apart. Blocks that overhang the right or bottom edge are clipped. */
void rsx_bc_decode_image(int kind, const uint8_t* src, uint32_t src_row_bytes, uint32_t w, uint32_t h,
                         uint8_t* dst, uint32_t dst_pitch);

#ifdef __cplusplus
}
#endif

#endif

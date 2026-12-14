/* BC1-3 blocks to RGBA8 (rsx_bc_decode.h). */
#include "rsx_bc_decode.h"

#include <string.h>

static uint32_t le16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }

/* A 5:6:5 colour widened to 8 bits by bit replication. */
static void expand565(uint32_t v, uint8_t c[3])
{
    const uint32_t r = (v >> 11) & 31u, g = (v >> 5) & 63u, b = v & 31u;
    c[0] = (uint8_t)((r << 3) | (r >> 2));
    c[1] = (uint8_t)((g << 2) | (g >> 4));
    c[2] = (uint8_t)((b << 3) | (b >> 2));
}

/* The colour half of a block: palette of four, then two index bits a texel. force4: BC2 and BC3 always use
 * the four-colour mode; BC1 does only when colour0 > colour1, else three colours and transparent black. */
static void decode_colour(const uint8_t* b, int force4, uint8_t out[64], int write_alpha)
{
    const uint32_t c0 = le16(b), c1 = le16(b + 2);
    uint8_t pal[4][4];
    expand565(c0, pal[0]);
    expand565(c1, pal[1]);
    pal[0][3] = pal[1][3] = pal[2][3] = pal[3][3] = 255;
    if (force4 || c0 > c1) {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)((2u * pal[0][i] + pal[1][i] + 1u) / 3u);
            pal[3][i] = (uint8_t)((pal[0][i] + 2u * pal[1][i] + 1u) / 3u);
        }
    } else {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)(((uint32_t)pal[0][i] + pal[1][i]) / 2u);
            pal[3][i] = 0;
        }
        pal[3][3] = 0;
    }
    uint32_t idx = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
    for (int t = 0; t < 16; t++, idx >>= 2) {
        const uint8_t* p = pal[idx & 3u];
        out[t * 4 + 0] = p[0];
        out[t * 4 + 1] = p[1];
        out[t * 4 + 2] = p[2];
        if (write_alpha) out[t * 4 + 3] = p[3];
    }
}

void rsx_bc_decode_block(int kind, const uint8_t* block, uint8_t out[64])
{
    if (kind == 1) {
        decode_colour(block, 0, out, 1);
    } else if (kind == 2) {
        /* 16 explicit 4-bit alphas, low nibble first */
        for (int t = 0; t < 16; t++) {
            const uint32_t a = (block[t >> 1] >> ((t & 1) * 4)) & 15u;
            out[t * 4 + 3] = (uint8_t)(a * 17u);
        }
        decode_colour(block + 8, 1, out, 0);
    } else {
        /* two end alphas, then 16 3-bit indices (48 bits, little-endian) */
        uint8_t al[8];
        al[0] = block[0];
        al[1] = block[1];
        if (al[0] > al[1]) {
            for (uint32_t i = 2; i < 8; i++)
                al[i] = (uint8_t)(((8u - i) * al[0] + (i - 1u) * al[1]) / 7u);
        } else {
            for (uint32_t i = 2; i < 6; i++)
                al[i] = (uint8_t)(((6u - i) * al[0] + (i - 1u) * al[1]) / 5u);
            al[6] = 0;
            al[7] = 255;
        }
        uint64_t bits = 0;
        for (int i = 0; i < 6; i++) bits |= (uint64_t)block[2 + i] << (8 * i);
        for (int t = 0; t < 16; t++, bits >>= 3)
            out[t * 4 + 3] = al[bits & 7u];
        decode_colour(block + 8, 1, out, 0);
    }
}

/* Whole blocks the fast way (rsx_bc_decode_image): the palette as RGBA words, each row of four texels stored
 * straight into its destination row. The bytes are rsx_bc_decode_block's (test_rsx_bc_decode compares them on
 * random blocks of every kind). A word holds R, G, B, A in byte order on a little-endian CPU only. */
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define BC_FAST 0
#else
#define BC_FAST 1
#endif

#if BC_FAST
static uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    return r | (g << 8) | (b << 16) | (a << 24);
}

static void colour_pal(const uint8_t* b, int force4, uint32_t pal[4])
{
    const uint32_t c0 = le16(b), c1 = le16(b + 2);
    uint8_t p[3], q[3];
    expand565(c0, p);
    expand565(c1, q);
    pal[0] = rgba(p[0], p[1], p[2], 255);
    pal[1] = rgba(q[0], q[1], q[2], 255);
    if (force4 || c0 > c1) {
        pal[2] = rgba((2u * p[0] + q[0] + 1u) / 3u, (2u * p[1] + q[1] + 1u) / 3u, (2u * p[2] + q[2] + 1u) / 3u, 255);
        pal[3] = rgba((p[0] + 2u * q[0] + 1u) / 3u, (p[1] + 2u * q[1] + 1u) / 3u, (p[2] + 2u * q[2] + 1u) / 3u, 255);
    } else {
        pal[2] = rgba(((uint32_t)p[0] + q[0]) / 2u, ((uint32_t)p[1] + q[1]) / 2u, ((uint32_t)p[2] + q[2]) / 2u, 255);
        pal[3] = 0;   /* transparent black */
    }
}

static void block_rows(int kind, const uint8_t* blk, uint8_t* dst, uint32_t pitch)
{
    const uint8_t* cb = kind == 1 ? blk : blk + 8;
    uint32_t pal[4], row[4];
    colour_pal(cb, kind != 1, pal);
    uint32_t idx = (uint32_t)cb[4] | ((uint32_t)cb[5] << 8) | ((uint32_t)cb[6] << 16) | ((uint32_t)cb[7] << 24);
    if (kind == 1) {
        for (uint32_t y = 0; y < 4; y++, dst += pitch) {
            for (uint32_t x = 0; x < 4; x++, idx >>= 2) row[x] = pal[idx & 3u];
            memcpy(dst, row, 16);
        }
        return;
    }
    for (int i = 0; i < 4; i++) pal[i] &= 0x00FFFFFFu;   /* the alpha comes from the block's alpha half */
    if (kind == 2) {
        for (uint32_t y = 0; y < 4; y++, dst += pitch) {
            const uint32_t a = (uint32_t)blk[y * 2] | ((uint32_t)blk[y * 2 + 1] << 8);   /* four 4-bit alphas */
            for (uint32_t x = 0; x < 4; x++, idx >>= 2)
                row[x] = pal[idx & 3u] | ((((a >> (x * 4)) & 15u) * 17u) << 24);
            memcpy(dst, row, 16);
        }
        return;
    }
    uint32_t al[8];
    al[0] = blk[0];
    al[1] = blk[1];
    if (al[0] > al[1]) {
        for (uint32_t i = 2; i < 8; i++) al[i] = ((8u - i) * al[0] + (i - 1u) * al[1]) / 7u;
    } else {
        for (uint32_t i = 2; i < 6; i++) al[i] = ((6u - i) * al[0] + (i - 1u) * al[1]) / 5u;
        al[6] = 0;
        al[7] = 255;
    }
    for (int i = 0; i < 8; i++) al[i] <<= 24;
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)blk[2 + i] << (8 * i);
    for (uint32_t y = 0; y < 4; y++, dst += pitch) {
        for (uint32_t x = 0; x < 4; x++, idx >>= 2, bits >>= 3) row[x] = pal[idx & 3u] | al[bits & 7u];
        memcpy(dst, row, 16);
    }
}
#endif

void rsx_bc_decode_image(int kind, const uint8_t* src, uint32_t src_row_bytes, uint32_t w, uint32_t h,
                         uint8_t* dst, uint32_t dst_pitch)
{
    const uint32_t bsz = kind == 1 ? 8u : 16u;
    const uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    uint8_t px[64];
    for (uint32_t by = 0; by < bh; by++) {
        const uint32_t ny = h - by * 4u < 4u ? h - by * 4u : 4u;   /* rows of this block inside the image */
        uint32_t bx = 0;
#if BC_FAST
        if (ny == 4)
            for (const uint32_t full = w / 4u; bx < full; bx++)
                block_rows(kind, src + (size_t)by * src_row_bytes + (size_t)bx * bsz,
                           dst + (size_t)by * 4u * dst_pitch + (size_t)bx * 16u, dst_pitch);
#endif
        for (; bx < bw; bx++) {
            const uint32_t nx = w - bx * 4u < 4u ? w - bx * 4u : 4u;
            rsx_bc_decode_block(kind, src + (size_t)by * src_row_bytes + (size_t)bx * bsz, px);
            for (uint32_t y = 0; y < ny; y++)
                memcpy(dst + (size_t)(by * 4u + y) * dst_pitch + (size_t)bx * 16u, px + y * 16u, (size_t)nx * 4u);
        }
    }
}

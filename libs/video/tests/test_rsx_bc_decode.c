/* BC1-3 blocks decoded to RGBA8 (rsx_bc_decode.c): known-answer blocks. No renderer or GPU.
 *   cmake --build build --target test_rsx_bc_decode && ctest --test-dir build -R rsx_bc_decode
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "rsx_bc_decode.h"

static void texel(const uint8_t* px, int t, int r, int g, int b, int a)
{
    if (px[t * 4] != r || px[t * 4 + 1] != g || px[t * 4 + 2] != b || px[t * 4 + 3] != a) {
        fprintf(stderr, "texel %d: got %u,%u,%u,%u want %d,%d,%d,%d\n", t, px[t * 4], px[t * 4 + 1],
                px[t * 4 + 2], px[t * 4 + 3], r, g, b, a);
        assert(0);
    }
}

/* Colour half with colour0, colour1 and the same index for every texel. */
static void colour_half(uint8_t* b, unsigned c0, unsigned c1, unsigned idx)
{
    b[0] = (uint8_t)c0; b[1] = (uint8_t)(c0 >> 8);
    b[2] = (uint8_t)c1; b[3] = (uint8_t)(c1 >> 8);
    for (int i = 0; i < 4; i++) b[4 + i] = (uint8_t)(idx * 0x55u);   /* idx in every 2-bit field */
}

int main(void)
{
    uint8_t px[64], blk[16];

    /* BC1: a solid colour (5:6:5 red widens to 255,0,0) */
    memset(blk, 0, sizeof blk);
    colour_half(blk, 0xF800, 0xF800, 0);
    rsx_bc_decode_block(1, blk, px);
    for (int t = 0; t < 16; t++) texel(px, t, 255, 0, 0, 255);

    /* BC1: colour0 > colour1 is four colours: 2/3 and 1/3 steps, rounded */
    colour_half(blk, 0xFFFF, 0x0000, 2);
    rsx_bc_decode_block(1, blk, px);
    texel(px, 0, 170, 170, 170, 255);
    colour_half(blk, 0xFFFF, 0x0000, 3);
    rsx_bc_decode_block(1, blk, px);
    texel(px, 5, 85, 85, 85, 255);

    /* BC1: colour0 <= colour1 is three colours and transparent black */
    colour_half(blk, 0x0000, 0xFFFF, 2);
    rsx_bc_decode_block(1, blk, px);
    texel(px, 0, 127, 127, 127, 255);
    colour_half(blk, 0x0000, 0xFFFF, 3);
    rsx_bc_decode_block(1, blk, px);
    for (int t = 0; t < 16; t++) texel(px, t, 0, 0, 0, 0);

    /* BC1: widening by bit replication (R 1 -> 8, G 1 -> 4, B 31 -> 255) */
    colour_half(blk, (1u << 11) | (1u << 5) | 31u, 0x0000, 0);
    rsx_bc_decode_block(1, blk, px);
    texel(px, 0, 8, 4, 255, 255);

    /* BC2: explicit 4-bit alpha, low nibble first, with the colour always in four-colour mode */
    memset(blk, 0, sizeof blk);
    blk[0] = 0xF0;   /* texel 0: 0, texel 1: 15 */
    blk[1] = 0x8A;   /* texel 2: 10, texel 3: 8 */
    colour_half(blk + 8, 0x0000, 0xFFFF, 2);   /* c0 < c1, but BC2 still blends: (2*0+255+1)/3 = 85 */
    rsx_bc_decode_block(2, blk, px);
    texel(px, 0, 85, 85, 85, 0);
    texel(px, 1, 85, 85, 85, 255);
    texel(px, 2, 85, 85, 85, 170);
    texel(px, 3, 85, 85, 85, 136);

    /* BC3: eight-alpha ramp (alpha0 > alpha1), texel t takes index t & 7 */
    memset(blk, 0, sizeof blk);
    blk[0] = 255; blk[1] = 0;
    {
        unsigned long long bits = 0;
        for (int t = 0; t < 16; t++) bits |= (unsigned long long)(t & 7) << (3 * t);
        for (int i = 0; i < 6; i++) blk[2 + i] = (uint8_t)(bits >> (8 * i));
    }
    colour_half(blk + 8, 0xF800, 0xF800, 0);
    rsx_bc_decode_block(3, blk, px);
    {
        const int want[8] = { 255, 0, 218, 182, 145, 109, 72, 36 };
        for (int t = 0; t < 16; t++) texel(px, t, 255, 0, 0, want[t & 7]);
    }

    /* BC3: six-alpha ramp (alpha0 <= alpha1) ends in 0 and 255 */
    blk[0] = 0; blk[1] = 255;
    rsx_bc_decode_block(3, blk, px);
    {
        const int want[8] = { 0, 255, 51, 102, 153, 204, 0, 255 };
        for (int t = 0; t < 16; t++) texel(px, t, 255, 0, 0, want[t & 7]);
    }

    /* An image: 5x6 (two blocks across, two down), edge blocks clipped, padding untouched */
    {
        uint8_t src[4 * 8], dst[6 * 32];
        memset(src, 0, sizeof src);
        for (int b = 0; b < 4; b++) colour_half(src + b * 8, 0xF800, 0xF800, 0);
        colour_half(src + 8, 0x07E0, 0x07E0, 0);    /* the right-hand blocks are green */
        colour_half(src + 24, 0x07E0, 0x07E0, 0);
        memset(dst, 0xEE, sizeof dst);
        rsx_bc_decode_image(1, src, 16, 5, 6, dst, 32);
        for (int y = 0; y < 6; y++) {
            for (int x = 0; x < 5; x++)
                texel(dst + y * 32 + x * 4, 0, x < 4 ? 255 : 0, x < 4 ? 0 : 255, 0, 255);
            for (int i = 20; i < 32; i++) assert(dst[y * 32 + i] == 0xEE);   /* row padding kept */
        }
    }

    /* Images of random blocks, every kind, edges clipped or not: the same bytes as rsx_bc_decode_block one
     * block at a time (the whole-block fast path against the reference), row padding untouched */
    {
        static uint8_t src[16 * 9 * 16], dst[37 * 160], want[37 * 160];
        uint32_t seed = 12345u;
        const uint32_t sizes[][2] = { { 4, 4 }, { 8, 8 }, { 36, 36 }, { 33, 37 }, { 35, 32 }, { 1, 1 }, { 2, 6 },
                                      { 7, 4 }, { 32, 3 } };
        for (int kind = 1; kind <= 3; kind++)
            for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
                const uint32_t w = sizes[s][0], h = sizes[s][1], bsz = kind == 1 ? 8u : 16u;
                const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, row = bw * bsz + 8, pitch = w * 4 + 12;
                for (size_t i = 0; i < sizeof src; i++) {
                    seed = seed * 1103515245u + 12345u;
                    src[i] = (uint8_t)(seed >> 16);
                }
                if (kind == 3) src[0] = src[1];   /* both alpha ramps, both BC1 colour modes, come up at random */
                memset(dst, 0xEE, sizeof dst);
                memset(want, 0xEE, sizeof want);
                for (uint32_t by = 0; by < bh; by++)
                    for (uint32_t bx = 0; bx < bw; bx++) {
                        rsx_bc_decode_block(kind, src + by * row + bx * bsz, px);
                        for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++)
                            for (uint32_t x = 0; x < 4 && bx * 4 + x < w; x++)
                                memcpy(want + (by * 4 + y) * pitch + (bx * 4 + x) * 4, px + (y * 4 + x) * 4, 4);
                    }
                rsx_bc_decode_image(kind, src, row, w, h, dst, pitch);
                if (memcmp(dst, want, sizeof dst)) {
                    fprintf(stderr, "image kind %d %ux%u: differs from the blocks\n", kind, w, h);
                    assert(0);
                    return 1;
                }
            }
    }

    puts("rsx_bc_decode: ok");
    return 0;
}

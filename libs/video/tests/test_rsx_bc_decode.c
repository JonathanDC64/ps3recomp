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

    puts("rsx_bc_decode: ok");
    return 0;
}

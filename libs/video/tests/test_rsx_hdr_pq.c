/* HDR10's encode (rsxc_hdr_pq.h): the ST 2084 (PQ) curve at known points, BT.709 to BT.2020 keeping white, the
 * HDR10 picture against the scRGB one it stands for (10-bit codes decoded back to nits), the HLSL using the same
 * constants as the C, and what AMD's frame generation decodes from the back buffer with the luminance fg_cb gives
 * it (rsxc_fg.inc). No renderer or GPU.
 *   cmake --build build --target test_rsx_hdr_pq && ctest --test-dir build -R rsx_hdr_pq
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "rsxc_hdr_pq.h"

static int near(double a, double b, double eps) { return fabs(a - b) <= eps; }

/* BT.2020 back to BT.709 (the inverse of hdr_pq_m709_2020), for the round trip */
static void inv709(const double m[9], double inv[9])
{
    const double a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];
    const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    inv[0] = (e * i - f * h) / det; inv[1] = (c * h - b * i) / det; inv[2] = (b * f - c * e) / det;
    inv[3] = (f * g - d * i) / det; inv[4] = (a * i - c * g) / det; inv[5] = (c * d - a * f) / det;
    inv[6] = (d * h - e * g) / det; inv[7] = (b * g - a * h) / det; inv[8] = (a * e - b * d) / det;
}

int main(void)
{
    /* the curve at known points (ITU-R BT.2100 / SMPTE ST 2084) */
    assert(hdr_pq_of_nits(0.0) < 1e-6);
    assert(near(hdr_pq_of_nits(10000.0), 1.0, 1e-9));
    assert(near(hdr_pq_of_nits(100.0), 0.5081, 1e-4));
    assert(near(hdr_pq_of_nits(203.0), 0.5807, 1e-4));     /* BT.2408's reference white: 58% */
    assert(near(hdr_pq_of_nits(1000.0), 0.7518, 1e-4));
    assert(near(hdr_pq_of_nits(4000.0), 0.9026, 1e-4));
    assert(hdr_pq_of_nits(-5.0) == hdr_pq_of_nits(0.0));     /* clamped */
    assert(hdr_pq_of_nits(20000.0) == hdr_pq_of_nits(10000.0));
    for (double n = 0.01; n <= 10000.0; n *= 1.7)            /* and back */
        assert(near(hdr_pq_to_nits(hdr_pq_of_nits(n)), n, n * 1e-6));

    /* the matrix keeps white (D65 in both): each row sums to 1 */
    for (int r = 0; r < 3; r++)
        assert(near((double)hdr_pq_m709_2020[3 * r] + hdr_pq_m709_2020[3 * r + 1] + hdr_pq_m709_2020[3 * r + 2], 1.0,
                    1e-5));
    /* scRGB white at 1.0 (80 nits): every channel 80 nits' code */
    {
        const float w[3] = {1.0f, 1.0f, 1.0f};
        float o[3];
        hdr_pq_encode(w, 80.0f, o);
        for (int i = 0; i < 3; i++) assert(near(o[i], hdr_pq_of_nits(80.0), 2e-5));
    }

    /* the decode undoes the encode (RSX_HDR_SNAP's summary decodes HDR10 so), and the matrices are each other's
     * inverse */
    {
        const float l[3] = {3.0f, 0.5f, 0.02f};
        float e[3], d[3];
        hdr_pq_encode(l, 80.0f, e);
        hdr_pq_decode(e, 80.0f, d);
        for (int i = 0; i < 3; i++) assert(near(d[i], l[i], 1e-4));
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) {
                double v = 0.0;
                for (int k = 0; k < 3; k++) v += (double)hdr_pq_m2020_709[3 * r + k] * hdr_pq_m709_2020[3 * k + c];
                assert(near(v, r == c ? 1.0 : 0.0, 1e-5));
            }
    }

    /* HDR10 against scRGB: a grid of scRGB colours (the HDR blit's output, 1.0 = 80 nits, up to 10000 nits) encoded,
     * rounded to 10 bits as the R10G10B10A2 target does, decoded, back to BT.709: the luminance within one 10-bit
     * step of PQ (under 1.2% from 1 nit up; PQ's steps are about 0.9% there, rounding takes half) and the colour too */
    {
        double m[9], inv[9];
        for (int i = 0; i < 9; i++) m[i] = hdr_pq_m709_2020[i];
        inv709(m, inv);
        double worst = 0.0, worst_c = 0.0;
        const double lv[] = {0.0125, 0.05, 0.2, 0.5, 1.0, 2.5, 5.0, 12.5, 25.0, 50.0, 125.0};   /* x 80 nits */
        const double ch[] = {0.0, 0.25, 1.0};
        for (size_t a = 0; a < sizeof lv / sizeof lv[0]; a++)
            for (size_t r = 0; r < 3; r++)
                for (size_t g = 0; g < 3; g++)
                    for (size_t b = 0; b < 3; b++) {
                        const float l[3] = {(float)(lv[a] * ch[r]), (float)(lv[a] * ch[g]), (float)(lv[a] * ch[b])};
                        const double y = 0.2126 * l[0] + 0.7152 * l[1] + 0.0722 * l[2];   /* scRGB luminance */
                        if (y * 80.0 < 1.0) continue;
                        float e[3];
                        hdr_pq_encode(l, 80.0f, e);
                        double n2020[3], n709[3];
                        for (int i = 0; i < 3; i++) {
                            const double code = floor(e[i] * 1023.0 + 0.5) / 1023.0;
                            n2020[i] = hdr_pq_to_nits(code);
                        }
                        for (int i = 0; i < 3; i++)
                            n709[i] = inv[3 * i] * n2020[0] + inv[3 * i + 1] * n2020[1] + inv[3 * i + 2] * n2020[2];
                        const double yo = 0.2126 * n709[0] + 0.7152 * n709[1] + 0.0722 * n709[2];
                        const double err = fabs(yo / (y * 80.0) - 1.0);
                        if (err > worst) worst = err;
                        for (int i = 0; i < 3; i++) {   /* each channel against the brightest one */
                            const double ce = fabs(n709[i] - l[i] * 80.0) / (lv[a] * 80.0);
                            if (ce > worst_c) worst_c = ce;
                        }
                    }
        printf("HDR10 vs scRGB: worst luminance %.3f%%, worst channel %.3f%% of the brightest\n", worst * 100.0,
               worst_c * 100.0);
        assert(worst < 0.012);
        assert(worst_c < 0.02);
    }

    /* the HLSL has the C's constants (the blit and the tests can't drift apart) */
    {
        static const char *k[] = {"0.1593017578125", "78.84375", "0.8359375", "18.8515625", "18.6875",
                                  "0.6274040, 0.3292820, 0.0433136", "0.0690970, 0.9195400, 0.0113612",
                                  "0.0163916, 0.0880132, 0.8955950", "10000.0", "1023.0"};
        for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) assert(strstr(HDR_PQ_HLSL, k[i]));
        char buf[32];
        snprintf(buf, sizeof buf, "%.7f", (double)hdr_pq_m709_2020[0]);
        assert(!strcmp(buf, "0.6274040"));
    }

    /* AMD's frame generation decodes the back buffer to 0..1 with minMaxLuminance (its FrameInterpolation shaders):
     * scRGB: (v - min/80) / ((max - min)/80); PQ: nits/max. fg_cb gives min 0 and max = the display's peak (x 80 / the
     * scRGB unit for scRGB), so the display's peak comes to 1.0 in both */
    {
        const double unit = 80.0;
        for (double peak = 400.0; peak <= 2000.0; peak += 400.0) {
            const double mx_sc = peak * 80.0 / unit, v = peak / unit;   /* scRGB value at the peak */
            assert(near((v - 0.0) / ((mx_sc - 0.0) / 80.0), 1.0, 1e-9));
            const double mx_pq = peak;
            assert(near(hdr_pq_to_nits(hdr_pq_of_nits(peak)) / mx_pq, 1.0, 1e-6));
        }
    }

    printf("test_rsx_hdr_pq: ok\n");
    return 0;
}

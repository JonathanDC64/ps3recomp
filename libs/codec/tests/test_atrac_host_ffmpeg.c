/*
 * ps3recomp -- a stand-in track's file through FFmpeg's readers (atrac_host.c, ffmpeg_runtime.c)
 *
 * Writes a FLAC file (uncompressed frames, so no encoder is needed) and reads it the way cellAtrac does: at the file's
 * own rate the samples come back exactly, a read back to an earlier sample after the end gives the same samples, the
 * length is the file's once it is all decoded, and at another rate it is resampled to that rate's length. A mono FLAC
 * plays at the same level on both sides (no -3 dB from an upmix). Needs the
 * FFmpeg headers with libavformat and libswresample, and their libraries at run time; without the headers it is
 * skipped (77), and a missing library fails.
 */
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../atrac_host.h"
#include "../ffmpeg_runtime.h"

/* The file layers (ppu_fs.cpp, sys_fs.c): none here. */
const char* ppu_vfs_root = ".";
void ps3_vfs_ps3game_fallback(char* path, size_t cap) { (void)path; (void)cap; }

#ifndef PS3RECOMP_FFMPEG_FORMATS
int main(void)
{
    puts("skipped: the FFmpeg headers have no libavformat and libswresample");
    return 77;
}
#else

static int16_t sample(uint32_t i, int ch) { return (int16_t)(ch ? -(int)(i % 3000) * 10 + 15000 : (int)(i % 2000) * 16 - 16000); }

static uint8_t crc8(const uint8_t* p, size_t n)
{
    uint8_t c = 0;
    while (n--) {
        c ^= *p++;
        for (int b = 0; b < 8; b++) c = (uint8_t)(c & 0x80 ? (c << 1) ^ 0x07 : c << 1);
    }
    return c;
}

static uint16_t crc16(const uint8_t* p, size_t n)
{
    uint16_t c = 0;
    while (n--) {
        c ^= (uint16_t)(*p++ << 8);
        for (int b = 0; b < 8; b++) c = (uint16_t)(c & 0x8000 ? (c << 1) ^ 0x8005 : c << 1);
    }
    return c;
}

/* A 16-bit FLAC (`channels` 1: the left samples, or 2) at 44.1 kHz, `n` samples, in 4096-sample frames of verbatim
 * subframes */
static void write_flac(const char* path, uint32_t n, int channels)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    const uint8_t head[8] = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};   /* the last block: STREAMINFO, 34 bytes */
    fwrite(head, 1, 8, f);
    uint8_t si[34] = {0};
    si[0] = 0x10; si[1] = 0x00; si[2] = 0x10; si[3] = 0x00;          /* block size 4096..4096 */
    const uint64_t rate = 44100, ch1 = (uint64_t)channels - 1, bps1 = 15;
    const uint64_t v = rate << 44 | ch1 << 41 | bps1 << 36 | (uint64_t)n;   /* rate 20, ch-1 3, bps-1 5, total 36 */
    for (int i = 0; i < 8; i++) si[10 + i] = (uint8_t)(v >> (56 - 8 * i));
    fwrite(si, 1, 34, f);
    uint8_t* fr = (uint8_t*)malloc(16 + 4096 * 4 + 4);
    for (uint32_t at = 0, k = 0; at < n; at += 4096, k++) {
        const uint32_t bs = n - at < 4096 ? n - at : 4096;
        size_t o = 0;
        fr[o++] = 0xFF; fr[o++] = 0xF8;
        fr[o++] = 0x79;                 /* block size from the header's end (16 bits), 44.1 kHz */
        fr[o++] = (uint8_t)(channels == 1 ? 0x08 : 0x18);   /* mono, or left and right; 16-bit */
        assert(k < 0x800);
        if (k < 0x80) fr[o++] = (uint8_t)k;
        else { fr[o++] = (uint8_t)(0xC0 | k >> 6); fr[o++] = (uint8_t)(0x80 | (k & 0x3F)); }
        fr[o++] = (uint8_t)((bs - 1) >> 8); fr[o++] = (uint8_t)(bs - 1);
        fr[o] = crc8(fr, o);
        o++;
        for (int c = 0; c < channels; c++) {
            fr[o++] = 0x02;             /* verbatim, no wasted bits */
            for (uint32_t i = 0; i < bs; i++) {
                const uint16_t s = (uint16_t)sample(at + i, c);
                fr[o++] = (uint8_t)(s >> 8); fr[o++] = (uint8_t)s;
            }
        }
        const uint16_t c16 = crc16(fr, o);
        fr[o++] = (uint8_t)(c16 >> 8); fr[o++] = (uint8_t)c16;
        fwrite(fr, 1, o, f);
    }
    free(fr);
    fclose(f);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint32_t N = 50000;
    write_flac("test_atrac_host.flac", N, 2);
    assert(ps3_ffmpeg_formats());   /* the headers have the readers: the libraries must be there too */

    /* At the file's rate: exact */
    AtracHost* h = atrac_host_open("/dev_bdvd/test_atrac_host.flac", 44100);
    assert(h);
    float* l = (float*)malloc(N * sizeof(float) * 2);
    float* r = l + N;
    for (uint32_t at = 0; at < N; at += 2048) {
        const uint32_t n = N - at < 2048 ? N - at : 2048;
        atrac_host_read(h, at, n, l + at, r + at);
    }
    for (uint32_t i = 0; i < N; i++) {
        assert(l[i] == (float)sample(i, 0) / 32768.0f);
        assert(r[i] == (float)sample(i, 1) / 32768.0f);
    }
    float tail[4096], tail_r[4096];
    atrac_host_read(h, N - 100, 4096, tail, tail_r);   /* past the end: silence */
    for (int i = 100; i < 4096; i++) assert(tail[i] == 0.0f && tail_r[i] == 0.0f);
    assert(atrac_host_length(h) == N);
    float again[2048], again_r[2048];
    atrac_host_read(h, 1000, 2048, again, again_r);    /* a loop back */
    assert(!memcmp(again, l + 1000, sizeof again) && !memcmp(again_r, r + 1000, sizeof again_r));
    atrac_host_close(h);
    printf("44.1 kHz: %u samples exactly, silence past the end, the same again after a loop back\n", N);

    /* At 48 kHz: resampled to that rate's length */
    h = atrac_host_open("/dev_bdvd/test_atrac_host.flac", 48000);
    assert(h);
    const uint32_t M = (uint32_t)((uint64_t)N * 48000 / 44100);
    const uint32_t T = (M + 4096 + 2047) / 2048 * 2048;   /* whole reads, past the end */
    float* l2 = (float*)malloc((size_t)T * sizeof(float) * 2);
    float* r2 = l2 + T;
    for (uint32_t at = 0; at < T; at += 2048) atrac_host_read(h, at, 2048, l2 + at, r2 + at);
    const int64_t len = atrac_host_length(h);
    printf("48 kHz: %lld samples (%u expected)\n", (long long)len, M);
    assert(len >= (int64_t)M - 64 && len <= (int64_t)M + 64);
    /* in the middle, sample k * 48000/44100 is the file's sample k, give or take the filter (away from the left
     * channel's steps, every 2000 samples, where the filter rings) */
    double err = 0;
    for (uint32_t k = 5000; k < N - 5000; k += 97) {
        if (k % 2000 < 200 || k % 2000 > 1800) continue;
        const double at = (double)k * 48000 / 44100;
        const uint32_t i = (uint32_t)at;
        const double v = l2[i] + (l2[i + 1] - l2[i]) * (at - i);
        err = fmax(err, fabs(v - (double)sample(k, 0) / 32768.0));
    }
    printf("48 kHz: max |diff| at the file's own samples %.3f\n", err);
    assert(err < 0.05);
    atrac_host_close(h);

    /* A mono file: the same samples on both sides, at the level of the file (not -3 dB), at its rate and resampled */
    write_flac("test_atrac_host_mono.flac", N, 1);
    h = atrac_host_open("/dev_bdvd/test_atrac_host_mono.flac", 44100);
    assert(h);
    for (uint32_t at = 0; at < N; at += 2048) {
        const uint32_t n = N - at < 2048 ? N - at : 2048;
        atrac_host_read(h, at, n, l + at, r + at);
    }
    for (uint32_t i = 0; i < N; i++) assert(l[i] == (float)sample(i, 0) / 32768.0f && r[i] == l[i]);
    assert(atrac_host_length(h) == N);
    atrac_host_close(h);
    h = atrac_host_open("/dev_bdvd/test_atrac_host_mono.flac", 48000);
    assert(h);
    for (uint32_t at = 0; at < T; at += 2048) atrac_host_read(h, at, 2048, l2 + at, r2 + at);
    double err_m = 0;
    for (uint32_t k = 5000; k < N - 5000; k += 97) {
        if (k % 2000 < 200 || k % 2000 > 1800) continue;
        const double at = (double)k * 48000 / 44100;
        const uint32_t i = (uint32_t)at;
        const double v = l2[i] + (l2[i + 1] - l2[i]) * (at - i);
        err_m = fmax(err_m, fabs(v - (double)sample(k, 0) / 32768.0));
        assert(l2[i] == r2[i]);
    }
    printf("mono: the same on both sides at the file's level, 44.1 kHz exact, 48 kHz max |diff| %.3f\n", err_m);
    assert(err_m < 0.05);
    atrac_host_close(h);
    remove("test_atrac_host_mono.flac");

    /* Not a sound file: NULL (silence) */
    FILE* f = fopen("test_atrac_host.txt", "wb");
    fputs("not sound", f);
    fclose(f);
    assert(!atrac_host_open("/dev_bdvd/test_atrac_host.txt", 48000));
    remove("test_atrac_host.txt");
    remove("test_atrac_host.flac");
    free(l);
    free(l2);
    puts("ok");
    return 0;
}
#endif

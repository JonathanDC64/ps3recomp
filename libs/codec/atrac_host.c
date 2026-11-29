/*
 * ps3recomp - a host sound file in place of an ATRAC3plus track (atrac_host.h)
 *
 * The file stays open; each read seeks to the samples it needs and converts them (one decode call asks for at most
 * one 2048-sample frame). A file of another rate than the track's is resampled linearly as it is read.
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS   /* fopen, _wfopen */
#endif
#include "atrac_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

extern const char* ppu_vfs_root;                                /* ppu_fs.cpp: the game's folder */
extern void ps3_vfs_ps3game_fallback(char* path, size_t cap);   /* sys_fs.c: the disc layout, the update, mods */

enum { FMT_S16, FMT_S24, FMT_S32, FMT_F32 };

struct AtracHost {
    FILE* f;
    u32 rate, src_rate;     /* the track's, the file's */
    u32 channels, fmt, bytes_per_frame;
    u64 data_off, frames;   /* the file's samples (one per channel) */
    s64 length;             /* at the track's rate */
    u8* buf;
    size_t buf_cap;
};

static u32 rd32le(const u8* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u16 rd16le(const u8* p) { return (u16)(p[0] | p[1] << 8); }

static FILE* open_utf8(const char* path)
{
#ifdef _WIN32
    wchar_t wide[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)(sizeof wide / sizeof wide[0])) <= 0) return NULL;
    return _wfopen(wide, L"rb");
#else
    return fopen(path, "rb");
#endif
}

int atrac_host_path(const char* guest, char* out, size_t cap)
{
    static const char* const mounts[] = {"/dev_bdvd/", "/app_home/"};
    const char* rel = NULL;
    for (size_t i = 0; i < sizeof mounts / sizeof mounts[0]; i++)
        if (!strncmp(guest, mounts[i], strlen(mounts[i]))) rel = guest + strlen(mounts[i]);
    if (!rel || !*rel || strstr(rel, "..")) return 0;
    snprintf(out, cap, "%s/%s", ppu_vfs_root ? ppu_vfs_root : ".", rel);
    for (char* p = out; *p; p++)
        if (*p == '\\') *p = '/';
    ps3_vfs_ps3game_fallback(out, cap);
    return 1;
}

/* A WAV's format and data: 1 when it is one this reads. */
static int wav_open(AtracHost* h)
{
    u8 head[12];
    if (fread(head, 1, 12, h->f) != 12 || memcmp(head, "RIFF", 4) || memcmp(head + 8, "WAVE", 4)) return 0;
    int have_fmt = 0;
    for (;;) {
        u8 c[8];
        if (fread(c, 1, 8, h->f) != 8) return 0;
        const u32 size = rd32le(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            u8 fm[40] = {0};
            if (size < 16 || fread(fm, 1, size < 40 ? size : 40, h->f) != (size < 40 ? size : 40)) return 0;
            if (size > 40 && fseek(h->f, (long)(size - 40), SEEK_CUR)) return 0;
            u32 tag = rd16le(fm);
            if (tag == 0xFFFE && size >= 40) tag = rd16le(fm + 24);   /* EXTENSIBLE: its subformat's first word */
            h->channels = rd16le(fm + 2);
            h->src_rate = rd32le(fm + 4);
            const u32 bits = rd16le(fm + 14);
            if (tag == 1 && bits == 16) h->fmt = FMT_S16;
            else if (tag == 1 && bits == 24) h->fmt = FMT_S24;
            else if (tag == 1 && bits == 32) h->fmt = FMT_S32;
            else if (tag == 3 && bits == 32) h->fmt = FMT_F32;
            else return 0;
            if (h->channels < 1 || h->channels > 8 || h->src_rate < 8000 || h->src_rate > 384000) return 0;
            h->bytes_per_frame = h->channels * (bits / 8);
            have_fmt = 1;
        } else if (!memcmp(c, "data", 4)) {
            if (!have_fmt) return 0;
            const long at = ftell(h->f);
            if (at < 0) return 0;
            h->data_off = (u64)at;
            h->frames = size / h->bytes_per_frame;
            if (!fseek(h->f, 0, SEEK_END)) {   /* (a data size past the file's end: as much as there is) */
                const long end = ftell(h->f);
                if (end > at && (u64)(end - at) / h->bytes_per_frame < h->frames)
                    h->frames = (u64)(end - at) / h->bytes_per_frame;
            }
            return 1;
        } else if (fseek(h->f, (long)(size + (size & 1)), SEEK_CUR)) {
            return 0;
        }
    }
}

AtracHost* atrac_host_open(const char* guest, u32 rate)
{
    char path[1200];
    if (!rate || !atrac_host_path(guest, path, sizeof path)) {
        fprintf(stderr, "[cellAtrac] stand-in: %s is not a path below the game's folder; silence\n", guest);
        return NULL;
    }
    AtracHost* h = (AtracHost*)calloc(1, sizeof *h);
    if (!h) return NULL;
    h->rate = rate;
    h->f = open_utf8(path);
    if (!h->f) {
        fprintf(stderr, "[cellAtrac] stand-in: no file %s; silence\n", path);
        free(h);
        return NULL;
    }
    if (!wav_open(h)) {
        const char* dot = strrchr(path, '.');
        fprintf(stderr, "[cellAtrac] stand-in: %s %s; silence\n", path,
                dot && (!strcmp(dot, ".flac") || !strcmp(dot, ".ogg") || !strcmp(dot, ".opus"))
                    ? "needs FFmpeg's readers, which this build doesn't load yet (WAV plays)"
                    : "is not a WAV of 16- or 24-bit or float PCM");
        fclose(h->f);
        free(h);
        return NULL;
    }
    h->length = (s64)(h->frames * rate / h->src_rate);
    fprintf(stderr, "[cellAtrac] stand-in: %s, %u Hz %u ch, %.1f s%s\n", path, h->src_rate, h->channels,
            (double)h->frames / h->src_rate, h->src_rate != rate ? ", resampled" : "");
    return h;
}

s64 atrac_host_length(const AtracHost* h)
{
    return h ? h->length : 0;
}

/* The file's samples [from, from + n) as floats, left and right, into l and r (silence outside the file). */
static void read_src(AtracHost* h, s64 from, u32 n, float* l, float* r)
{
    memset(l, 0, n * sizeof *l);
    memset(r, 0, n * sizeof *r);
    s64 lo = from < 0 ? 0 : from, hi = from + (s64)n;
    if (hi > (s64)h->frames) hi = (s64)h->frames;
    if (lo >= hi) return;
    const size_t bytes = (size_t)(hi - lo) * h->bytes_per_frame;
    if (bytes > h->buf_cap) {
        u8* nb = (u8*)realloc(h->buf, bytes);
        if (!nb) return;
        h->buf = nb;
        h->buf_cap = bytes;
    }
#ifdef _WIN32
    if (_fseeki64(h->f, (long long)(h->data_off + (u64)lo * h->bytes_per_frame), SEEK_SET)) return;
#else
    if (fseeko(h->f, (off_t)(h->data_off + (u64)lo * h->bytes_per_frame), SEEK_SET)) return;
#endif
    const size_t got = fread(h->buf, 1, bytes, h->f) / h->bytes_per_frame;
    const u32 bps = h->bytes_per_frame / h->channels;
    for (size_t i = 0; i < got; i++) {
        float v[2];
        for (u32 c = 0; c < 2; c++) {
            const u8* p = h->buf + i * h->bytes_per_frame + (c < h->channels ? c : 0) * bps;
            switch (h->fmt) {
            case FMT_S16: v[c] = (float)(s16)rd16le(p) / 32768.0f; break;
            case FMT_S24: v[c] = (float)((s32)((u32)p[0] << 8 | (u32)p[1] << 16 | (u32)p[2] << 24) >> 8) / 8388608.0f; break;
            case FMT_S32: v[c] = (float)((double)(s32)rd32le(p) / 2147483648.0); break;
            default: { u32 b = rd32le(p); memcpy(&v[c], &b, 4); break; }
            }
        }
        l[(lo - from) + (s64)i] = v[0];
        r[(lo - from) + (s64)i] = v[1];
    }
}

void atrac_host_read(AtracHost* h, s64 first, u32 n, float* l, float* r)
{
    if (!h || !n) return;
    if (h->src_rate == h->rate) {
        read_src(h, first, n, l, r);
        return;
    }
    /* Linear: output sample k is the file at (first + k) * src / rate. */
    const double step = (double)h->src_rate / h->rate, start = (double)first * step;
    const s64 s0 = (s64)start - (start < 0 ? 1 : 0);
    const u32 span = (u32)((double)n * step) + 3;
    float* sl = (float*)malloc(span * sizeof(float) * 2);
    if (!sl) {
        memset(l, 0, n * sizeof *l);
        memset(r, 0, n * sizeof *r);
        return;
    }
    float* sr = sl + span;
    read_src(h, s0, span, sl, sr);
    for (u32 k = 0; k < n; k++) {
        const double at = start + k * step - (double)s0;
        u32 i = (u32)at;
        if (i + 1 >= span) i = span - 2;
        const float t = (float)(at - i);
        l[k] = sl[i] + (sl[i + 1] - sl[i]) * t;
        r[k] = sr[i] + (sr[i + 1] - sr[i]) * t;
    }
    free(sl);
}

void atrac_host_close(AtracHost* h)
{
    if (!h) return;
    if (h->f) fclose(h->f);
    free(h->buf);
    free(h);
}

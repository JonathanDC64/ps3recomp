/*
 * ps3recomp - a host sound file in place of an ATRAC3plus track (atrac_host.h)
 *
 * A WAV stays open; each read seeks to the samples it needs and converts them (one decode call asks for at most
 * one 2048-sample frame). A WAV of another rate than the track's is resampled linearly as it is read.
 *
 * Any other file goes through FFmpeg's readers when the runtime has them (ffmpeg_runtime.h, ps3_ffmpeg_formats):
 * FLAC, Ogg Vorbis, Opus and the rest. It is decoded as the reads come, at the track's rate (libswresample; a mono
 * file stays mono there, with no level change, and is kept as stereo with both sides alike), and what is decoded is
 * kept (16-bit), so a loop back to an earlier sample is a copy. Up to kMaxMinutes of it: past that, silence. A file
 * whose sound changes part way (a chained Ogg: stereo, then mono, or another rate) gets a resampler for each part.
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS   /* fopen, _wfopen */
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* fseeko, ftello and off_t in a strict ISO C build */
#endif
#include "atrac_host.h"
#include "ps3emu/vfs_pack.h"   /* the game folder may be a pack */

#ifdef PS3RECOMP_FFMPEG_RUNTIME
#include "ffmpeg_runtime.h"
#endif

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
#ifdef PS3RECOMP_FFMPEG_FORMATS
    /* Through FFmpeg (fmtc set): decoded so far, stereo at the track's rate (a mono file: both sides alike) */
    const PS3FFmpeg* ff;
    const PS3FFmpegFormats* fx;
    AVFormatContext* fmtc;
    AVCodecContext* dec;
    SwrContext* swr;
    AVPacket* pkt;
    AVFrame* frame;
    AVChannelLayout swr_layout;   /* what the resampler takes: the decoder's frames' layout, format and rate */
    int swr_fmt, swr_rate;
    int swr_mono;   /* the resampler's output is one channel (a mono input), which ff_put copies to both sides */
    int stream, draining, ended;
    s16* pcm;
    size_t pcm_frames, pcm_cap;
#endif
};

#ifdef PS3RECOMP_FFMPEG_FORMATS
enum { kMaxMinutes = 30 };

static void ff_free(AtracHost* h)
{
    if (h->frame) h->ff->av_frame_free(&h->frame);
    if (h->pkt) h->ff->av_packet_free(&h->pkt);
    if (h->swr) h->fx->swr_free(&h->swr);
    h->fx->av_channel_layout_uninit(&h->swr_layout);
    if (h->dec) h->ff->avcodec_free_context(&h->dec);
    if (h->fmtc) h->fx->avformat_close_input(&h->fmtc);
    free(h->pcm);
    h->pcm = NULL;
}

/* A resampler for frames of this layout, format and rate, to 16-bit at the track's rate, in place of the one there
 * was: stereo, or mono for a mono input (libswresample would mix that up to stereo at -3 dB a side). 0 when it can't
 * be set up (then there is none). */
static int ff_resampler(AtracHost* h, const AVChannelLayout* layout, int fmt, int rate)
{
    AVChannelLayout in, out;
    memset(&in, 0, sizeof in);
    memset(&out, 0, sizeof out);
    if (h->swr) h->fx->swr_free(&h->swr);
    h->fx->av_channel_layout_uninit(&h->swr_layout);
    if (layout->order == AV_CHANNEL_ORDER_UNSPEC || h->fx->av_channel_layout_copy(&in, layout) < 0)
        h->fx->av_channel_layout_default(&in, layout->nb_channels);
    h->fx->av_channel_layout_default(&out, layout->nb_channels == 1 ? 1 : 2);
    const int ok = rate > 0 && in.nb_channels > 0 &&
                   h->fx->swr_alloc_set_opts2(&h->swr, &out, AV_SAMPLE_FMT_S16, (int)h->rate, &in,
                                              (enum AVSampleFormat)fmt, rate, 0, NULL) >= 0 &&
                   h->fx->swr_init(h->swr) >= 0;
    h->fx->av_channel_layout_uninit(&in);
    h->fx->av_channel_layout_uninit(&out);
    if (!ok) {
        if (h->swr) h->fx->swr_free(&h->swr);
        return 0;
    }
    if (h->fx->av_channel_layout_copy(&h->swr_layout, layout) < 0) memset(&h->swr_layout, 0, sizeof h->swr_layout);
    h->swr_fmt = fmt;
    h->swr_rate = rate;
    h->swr_mono = layout->nb_channels == 1;
    h->src_rate = (u32)rate;
    h->channels = (u32)layout->nb_channels;
    return 1;
}

/* in_count samples of the decoder's (NULL, 0: what the resampler still holds) onto the end of pcm */
static void ff_put(AtracHost* h, const u8* const* in, int in_count)
{
    for (;;) {
        const size_t room = (size_t)in_count * h->rate / (h->src_rate ? h->src_rate : 1) + 4096;
        if (h->pcm_frames + room > h->pcm_cap) {
            size_t cap = h->pcm_cap ? h->pcm_cap : (size_t)h->rate * 16;
            while (cap < h->pcm_frames + room) cap *= 2;
            s16* np = (s16*)realloc(h->pcm, cap * 2 * sizeof(s16));
            if (!np) {
                h->ended = 1;
                return;
            }
            h->pcm = np;
            h->pcm_cap = cap;
        }
        u8* out[1] = {(u8*)(h->pcm + h->pcm_frames * 2)};
        const int got = h->fx->swr_convert(h->swr, out, (int)room, in, in_count);
        if (got > 0) {
            if (h->swr_mono) {
                /* One channel was written: both sides of each, from the last down (each is read before its place
                 * is written) */
                s16* const m = h->pcm + h->pcm_frames * 2;
                for (int i = got - 1; i >= 0; i--) m[2 * i] = m[2 * i + 1] = m[i];
            }
            h->pcm_frames += (size_t)got;
        }
        if (in || got <= 0) return;   /* (a flush goes on until the resampler is empty) */
    }
}

/* Decodes the next frame onto pcm; 0 once the file is all decoded */
static int ff_step(AtracHost* h)
{
    if (h->ended) return 0;
    if (h->pcm_frames >= (size_t)h->rate * 60 * kMaxMinutes) {
        fprintf(stderr, "[cellAtrac] stand-in: longer than %d minutes; the rest is silence\n", (int)kMaxMinutes);
        h->ended = 1;
        return 0;
    }
    for (;;) {
        int r = h->ff->avcodec_receive_frame(h->dec, h->frame);
        if (r == 0) {
            const AVFrame* f = h->frame;
            /* Sound that changes part way: what the old resampler holds, then a new one for the rest */
            if (f->format != h->swr_fmt || f->sample_rate != h->swr_rate ||
                h->fx->av_channel_layout_compare(&f->ch_layout, &h->swr_layout) != 0) {
                ff_put(h, NULL, 0);
                if (!ff_resampler(h, &f->ch_layout, f->format, f->sample_rate)) {
                    fprintf(stderr, "[cellAtrac] stand-in: the sound changes to %d Hz %d ch, which can't be "
                                    "resampled; the rest is silence\n", f->sample_rate, f->ch_layout.nb_channels);
                    h->ff->av_frame_unref(h->frame);
                    h->ended = 1;
                    return 0;
                }
                if (h->pcm_frames)
                    fprintf(stderr, "[cellAtrac] stand-in: the sound changes to %d Hz %d ch part way\n",
                            f->sample_rate, f->ch_layout.nb_channels);
            }
            ff_put(h, (const u8* const*)f->extended_data, f->nb_samples);
            h->ff->av_frame_unref(h->frame);
            return 1;
        }
        if (r != AVERROR(EAGAIN) || h->draining) {   /* the end, or a decoder that can't go on */
            ff_put(h, NULL, 0);
            h->ended = 1;
            return 0;
        }
        r = h->fx->av_read_frame(h->fmtc, h->pkt);
        if (r < 0) {
            h->ff->avcodec_send_packet(h->dec, NULL);
            h->draining = 1;
            continue;
        }
        if (h->pkt->stream_index == h->stream) h->ff->avcodec_send_packet(h->dec, h->pkt);   /* (a bad packet: skipped) */
        h->fx->av_packet_unref(h->pkt);
    }
}

/* The file through FFmpeg: 1 when it has a sound stream it can decode */
static int ff_open(AtracHost* h, const char* path)
{
    h->ff = ps3_ffmpeg_get();
    h->fx = ps3_ffmpeg_formats();
    if (!h->ff || !h->fx) return 0;
    const AVCodec* codec = NULL;
    const AVStream* st;
    int ok;
    if (ps3_ffmpeg_open_file(h->fx, &h->fmtc, path) < 0) {
        h->fmtc = NULL;
        return 0;
    }
    if (h->fx->avformat_find_stream_info(h->fmtc, NULL) < 0 ||
        (h->stream = h->fx->av_find_best_stream(h->fmtc, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0)) < 0 || !codec ||
        !ps3_ffmpeg_own_decoder(codec))
        goto fail;
    st = h->fmtc->streams[h->stream];
    h->dec = h->ff->avcodec_alloc_context3(codec);
    if (!h->dec || h->fx->avcodec_parameters_to_context(h->dec, st->codecpar) < 0 ||
        h->ff->avcodec_open2(h->dec, codec, NULL) < 0)
        goto fail;
    ok = ff_resampler(h, &h->dec->ch_layout, h->dec->sample_fmt, h->dec->sample_rate);
    h->pkt = h->ff->av_packet_alloc();
    h->frame = h->ff->av_frame_alloc();
    if (!ok || !h->pkt || !h->frame) goto fail;
    /* The length the file says (decoding has the last word: a read past what it gives is silence) */
    if (st->duration > 0 && st->time_base.den)
        h->length = (s64)((double)st->duration * st->time_base.num / st->time_base.den * h->rate);
    else if (h->fmtc->duration > 0)
        h->length = (s64)((double)h->fmtc->duration / AV_TIME_BASE * h->rate);
    fprintf(stderr, "[cellAtrac] stand-in: %s, %s %u Hz %u ch, %.1f s%s (FFmpeg)\n", path, codec->name,
            h->src_rate, h->channels, (double)h->length / h->rate, h->src_rate != h->rate ? ", resampled" : "");
    return 1;
fail:
    ff_free(h);
    return 0;
}

static void ff_read(AtracHost* h, s64 first, u32 n, float* l, float* r)
{
    memset(l, 0, n * sizeof *l);
    memset(r, 0, n * sizeof *r);
    const s64 want = first + (s64)n;
    while ((s64)h->pcm_frames < want && ff_step(h)) {}
    s64 lo = first < 0 ? 0 : first, hi = want < (s64)h->pcm_frames ? want : (s64)h->pcm_frames;
    for (s64 i = lo; i < hi; i++) {
        l[i - first] = (float)h->pcm[i * 2] / 32768.0f;
        r[i - first] = (float)h->pcm[i * 2 + 1] / 32768.0f;
    }
}
#endif

static u32 rd32le(const u8* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u16 rd16le(const u8* p) { return (u16)(p[0] | p[1] << 8); }

static FILE* open_utf8(const char* path)
{
#ifdef _WIN32
    wchar_t wide[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)(sizeof wide / sizeof wide[0])) <= 0) return NULL;
    return _wfopen(wide, L"rb");
#else
    return ps3_vfs_fopen(path, "rb");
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

/* 64-bit file positions (a long is 32 bits on Windows) */
static int seek_to(FILE* f, u64 at)
{
#ifdef _WIN32
    return _fseeki64(f, (long long)at, SEEK_SET);
#else
    return fseeko(f, (off_t)at, SEEK_SET);
#endif
}

static s64 file_size(FILE* f)
{
#ifdef _WIN32
    return _fseeki64(f, 0, SEEK_END) ? -1 : (s64)_ftelli64(f);
#else
    return fseeko(f, 0, SEEK_END) ? -1 : (s64)ftello(f);
#endif
}

/* A WAV's format and data: 1 when it is one this reads. Each chunk is found from the last one's end (its size, and the
 * pad byte after an odd one), and must end inside the file, but for the data, which is read as far as the file goes. */
static int wav_open(AtracHost* h)
{
    u8 head[12];
    if (fread(head, 1, 12, h->f) != 12 || memcmp(head, "RIFF", 4) || memcmp(head + 8, "WAVE", 4)) return 0;
    const s64 end = file_size(h->f);
    if (end < 12) return 0;
    int have_fmt = 0;
    for (u64 at = 12;;) {
        u8 c[8];
        if (at + 8 > (u64)end || seek_to(h->f, at) || fread(c, 1, 8, h->f) != 8) return 0;
        const u32 size = rd32le(c + 4);
        const u64 body = at + 8;
        if (!memcmp(c, "data", 4)) {
            if (!have_fmt) return 0;
            h->data_off = body;
            h->frames = size / h->bytes_per_frame;
            if (((u64)end - body) / h->bytes_per_frame < h->frames) h->frames = ((u64)end - body) / h->bytes_per_frame;
            return 1;
        }
        if (body + size > (u64)end) return 0;
        at = body + size + (size & 1);
        if (!memcmp(c, "fmt ", 4)) {
            u8 fm[40] = {0};
            if (size < 16 || fread(fm, 1, size < 40 ? size : 40, h->f) != (size < 40 ? size : 40)) return 0;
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
        fclose(h->f);
        h->f = NULL;
#ifdef PS3RECOMP_FFMPEG_FORMATS
        if (ff_open(h, path)) return h;
        const int readers = ps3_ffmpeg_formats() != NULL;
#else
        const int readers = 0;
#endif
        fprintf(stderr, "[cellAtrac] stand-in: %s %s; silence\n", path,
                readers ? "is not a sound file FFmpeg reads"
                        : "is not a WAV of 16-, 24- or 32-bit PCM or 32-bit float, and FFmpeg's readers aren't loaded");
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
#ifdef PS3RECOMP_FFMPEG_FORMATS
    if (h && h->fmtc && h->ended) return (s64)h->pcm_frames;
#endif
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
    if (seek_to(h->f, h->data_off + (u64)lo * h->bytes_per_frame)) return;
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
#ifdef PS3RECOMP_FFMPEG_FORMATS
    if (h->fmtc) {
        ff_read(h, first, n, l, r);
        return;
    }
#endif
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
#ifdef PS3RECOMP_FFMPEG_FORMATS
    if (h->fmtc) ff_free(h);
#endif
    free(h->buf);
    free(h);
}

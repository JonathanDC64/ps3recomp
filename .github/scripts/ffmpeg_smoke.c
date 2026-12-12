/*
 * ffmpeg_smoke.c -- the check of an FFmpeg package. Built against the package's headers, together with
 * libs/codec/ffmpeg_runtime.c, and run with the package's libraries where a game build puts them. ps3_ffmpeg_get()
 * must load them (the majors the headers name), and the MPEG-2 decoder and parser that cellSail's movies use must
 * open.
 *
 * On Windows (ffmpeg-archive.yml: clang-cl, the DLLs beside it), then the open formats a port's own sound and movies
 * use: each decoder and parser through the same functions, and libavformat's readers and libswresample from their
 * DLLs (the majors the headers name), opened here by name as a port would. Elsewhere (a port's Mac package, whose
 * FFmpeg has the MPEG-2 decoder only) the MPEG-2 check alone.
 */

#include <stdio.h>

#ifdef _WIN32
#include <windows.h>

#include <libavformat/version_major.h>
#include <libswresample/version_major.h>
#endif

#include "ffmpeg_runtime.h"

static int fail(const char* what)
{
    fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}

#ifdef _WIN32
#define SMOKE_STR2(x) #x
#define SMOKE_STR(x) SMOKE_STR2(x)

/* Each decoder must be there and open; each parser must be there. */
static int open_formats(const PS3FFmpeg* ff)
{
    static const struct { enum AVCodecID id; const char* name; int parser; } kDecoders[] = {
        {AV_CODEC_ID_VP8, "VP8", 1},          {AV_CODEC_ID_VP9, "VP9", 1},
        {AV_CODEC_ID_OPUS, "Opus", 1},        {AV_CODEC_ID_VORBIS, "Vorbis", 1},
        {AV_CODEC_ID_FLAC, "FLAC", 1},        {AV_CODEC_ID_PCM_S16LE, "PCM 16-bit", 0},
        {AV_CODEC_ID_PCM_S24LE, "PCM 24-bit", 0}, {AV_CODEC_ID_PCM_F32LE, "PCM float", 0},
    };
    for (size_t i = 0; i < sizeof kDecoders / sizeof kDecoders[0]; i++) {
        const AVCodec* dec = ff->avcodec_find_decoder(kDecoders[i].id);
        if (!dec) { fprintf(stderr, "FAIL: no %s decoder\n", kDecoders[i].name); return 1; }
        AVCodecContext* ctx = ff->avcodec_alloc_context3(dec);
        if (!ctx) return fail("avcodec_alloc_context3");
        if (kDecoders[i].id == AV_CODEC_ID_OPUS || kDecoders[i].id >= AV_CODEC_ID_PCM_S16LE) {
            /* (the audio decoders open only with a channel count and a rate) */
            ctx->sample_rate = 48000;
            ctx->ch_layout.order = AV_CHANNEL_ORDER_UNSPEC;
            ctx->ch_layout.nb_channels = 2;
        }
        const int opened = kDecoders[i].id == AV_CODEC_ID_VORBIS ? 0 : ff->avcodec_open2(ctx, dec, NULL);
        ff->avcodec_free_context(&ctx);
        /* (Vorbis opens only with its stream's headers: being there is the check) */
        if (opened < 0) { fprintf(stderr, "FAIL: avcodec_open2 on the %s decoder\n", kDecoders[i].name); return 1; }
        if (kDecoders[i].parser) {
            AVCodecParserContext* parser = ff->av_parser_init(kDecoders[i].id);
            if (!parser) { fprintf(stderr, "FAIL: no %s parser\n", kDecoders[i].name); return 1; }
            ff->av_parser_close(parser);
        }
        printf("  %s decoder%s\n", kDecoders[i].name, kDecoders[i].parser ? " and parser" : "");
    }

    HMODULE fmt = LoadLibraryA("avformat-" SMOKE_STR(LIBAVFORMAT_VERSION_MAJOR) ".dll");
    if (!fmt) return fail("avformat-" SMOKE_STR(LIBAVFORMAT_VERSION_MAJOR) ".dll does not load");
    typedef const void* (*find_input_format_fn)(const char*);
    typedef const void* (*find_protocol_fn)(const char*);
    const find_input_format_fn find_input = (find_input_format_fn)(void*)GetProcAddress(fmt, "av_find_input_format");
    if (!find_input) return fail("no av_find_input_format in libavformat");
    static const char* const kReaders[] = {"webm", "matroska", "ogg", "flac", "wav"};
    for (size_t i = 0; i < sizeof kReaders / sizeof kReaders[0]; i++) {
        if (!find_input(kReaders[i])) { fprintf(stderr, "FAIL: no %s reader\n", kReaders[i]); return 1; }
        printf("  %s reader\n", kReaders[i]);
    }
    if (find_input("mov") || find_input("mp4")) return fail("an MP4 reader is in the build");
    const find_protocol_fn find_protocol = (find_protocol_fn)(void*)GetProcAddress(fmt, "avio_find_protocol_name");
    if (!find_protocol) return fail("no avio_find_protocol_name in libavformat");
    if (!find_protocol("file:x.webm")) return fail("no file protocol");
    printf("  file protocol\n");

    HMODULE swr = LoadLibraryA("swresample-" SMOKE_STR(LIBSWRESAMPLE_VERSION_MAJOR) ".dll");
    if (!swr) return fail("swresample-" SMOKE_STR(LIBSWRESAMPLE_VERSION_MAJOR) ".dll does not load");
    typedef void* (*swr_alloc_fn)(void);
    typedef void (*swr_free_fn)(void**);
    const swr_alloc_fn swr_alloc = (swr_alloc_fn)(void*)GetProcAddress(swr, "swr_alloc");
    const swr_free_fn swr_free = (swr_free_fn)(void*)GetProcAddress(swr, "swr_free");
    if (!swr_alloc || !swr_free) return fail("no swr_alloc / swr_free in libswresample");
    void* s = swr_alloc();
    if (!s) return fail("swr_alloc");
    swr_free(&s);
    printf("  resampler\n");
    return 0;
}
#endif /* _WIN32 */

int main(void)
{
    const PS3FFmpeg* ff = ps3_ffmpeg_get();
    if (!ff) return fail("ps3_ffmpeg_get() found no usable FFmpeg beside the test");
    const unsigned c = ff->avcodec_version(), u = ff->avutil_version();
    printf("libavcodec %u.%u.%u, libavutil %u.%u.%u\n", c >> 16, (c >> 8) & 0xFF, c & 0xFF, u >> 16,
           (u >> 8) & 0xFF, u & 0xFF);

    const AVCodec* dec = ff->avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    if (!dec) return fail("no MPEG-2 video decoder");
    AVCodecContext* ctx = ff->avcodec_alloc_context3(dec);
    if (!ctx) return fail("avcodec_alloc_context3");
    if (ff->avcodec_open2(ctx, dec, NULL) < 0) return fail("avcodec_open2 on the MPEG-2 decoder");
    AVCodecParserContext* parser = ff->av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
    if (!parser) return fail("no MPEG video parser");
    AVPacket* pkt = ff->av_packet_alloc();
    AVFrame* frame = ff->av_frame_alloc();
    if (!pkt || !frame) return fail("av_packet_alloc / av_frame_alloc");

    ff->av_frame_free(&frame);
    ff->av_packet_free(&pkt);
    ff->av_parser_close(parser);
    ff->avcodec_free_context(&ctx);
    printf("PASS: the MPEG-2 decoder and parser open\n");

#ifdef _WIN32
    printf("The open formats:\n");
    if (open_formats(ff)) return 1;
    printf("PASS: the open formats' decoders, parsers, readers and resampler\n");
#endif
    return 0;
}

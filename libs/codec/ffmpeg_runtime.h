/*
 * ps3recomp - FFmpeg, loaded at run time
 *
 * The codec modules (cellVdec, and cellSail's movies off Windows; cellAdec,
 * cellDmux later) decode through libavcodec when the host has it. It is never linked: the library is opened
 * with dlopen / LoadLibrary the first time a decoder is created, and only the
 * handful of functions the modules call are resolved into a table. So
 *
 *   - a build without PS3RECOMP_FFMPEG_RUNTIME has no FFmpeg code at all and
 *     every codec module keeps its callback-only behaviour;
 *   - a build with it, run where FFmpeg is absent, behaves the same way;
 *   - FFmpeg stays a separate, user-supplied LGPL library.
 *
 * Only the FFmpeg headers are needed at build time (-DPS3RECOMP_FFMPEG_RUNTIME
 * =ON). The modules read AVFrame/AVPacket fields directly, and FFmpeg only
 * keeps those layouts stable within a major version, so the library opened is
 * the major the headers describe (libavcodec.so.63 / avcodec-63.dll for
 * FFmpeg 9.0) and is rejected if avcodec_version() reports another one.
 * On a Mac it is looked for in an app's Contents/Frameworks, then beside the
 * program, then by dyld's own search for the bare name.
 *
 * Files in open formats (ps3_ffmpeg_formats: libavformat's readers and
 * libswresample) are a second, optional table: built when the headers have
 * libavformat and libswresample, used when their libraries are found beside
 * libavcodec's. Without them the codec modules work as before, and only what
 * reads such files (a stand-in track's file, atrac_host.c) goes without.
 *
 * Run-time switches:
 *   PS3RECOMP_FFMPEG=0             never load FFmpeg (callback-only behaviour)
 *   PS3RECOMP_FFMPEG_AVCODEC=p     open libavcodec from path p instead
 *   PS3RECOMP_FFMPEG_AVUTIL=p      open libavutil from path p instead
 *   PS3RECOMP_FFMPEG_AVFORMAT=p    open libavformat from path p instead
 *   PS3RECOMP_FFMPEG_SWRESAMPLE=p  open libswresample from path p instead
 */

#ifndef PS3RECOMP_FFMPEG_RUNTIME_H
#define PS3RECOMP_FFMPEG_RUNTIME_H

#ifdef PS3RECOMP_FFMPEG_RUNTIME

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>

#if defined(__has_include)
#if __has_include(<libavformat/avformat.h>) && __has_include(<libswresample/swresample.h>)
#define PS3RECOMP_FFMPEG_FORMATS 1
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PS3FFmpeg {
    unsigned (*avcodec_version)(void);
    const AVCodec* (*avcodec_find_decoder)(enum AVCodecID id);
    AVCodecContext* (*avcodec_alloc_context3)(const AVCodec* codec);
    int  (*avcodec_open2)(AVCodecContext* ctx, const AVCodec* codec, AVDictionary** opts);
    void (*avcodec_free_context)(AVCodecContext** ctx);
    int  (*avcodec_send_packet)(AVCodecContext* ctx, const AVPacket* pkt);
    int  (*avcodec_receive_frame)(AVCodecContext* ctx, AVFrame* frame);
    void (*avcodec_flush_buffers)(AVCodecContext* ctx);
    AVPacket* (*av_packet_alloc)(void);
    void (*av_packet_free)(AVPacket** pkt);
    /* Splitting an elementary stream into pictures (sail_movie: PES payloads
     * do not end on picture boundaries). */
    AVCodecParserContext* (*av_parser_init)(int codec_id);
    int  (*av_parser_parse2)(AVCodecParserContext* s, AVCodecContext* ctx, uint8_t** out, int* out_size,
                             const uint8_t* buf, int buf_size, int64_t pts, int64_t dts, int64_t pos);
    void (*av_parser_close)(AVCodecParserContext* s);
    unsigned (*avutil_version)(void);
    AVFrame* (*av_frame_alloc)(void);
    void (*av_frame_free)(AVFrame** frame);
    void (*av_frame_unref)(AVFrame* frame);
    void (*av_log_set_level)(int level);
} PS3FFmpeg;

/* The function table, loading FFmpeg on the first call. NULL when the build
 * option is off, PS3RECOMP_FFMPEG=0, or no usable library was found; the
 * outcome is printed once and then cached. */
const PS3FFmpeg* ps3_ffmpeg_get(void);

#ifdef PS3RECOMP_FFMPEG_FORMATS
/* Reading files in open formats (FLAC, Ogg, Opus, WebM, ...) and changing a
 * sound's rate and channels. With ps3_ffmpeg_get's table, never alone. */
typedef struct PS3FFmpegFormats {
    unsigned (*avformat_version)(void);
    int  (*avformat_open_input)(AVFormatContext** ps, const char* url, const AVInputFormat* fmt,
                                AVDictionary** opts);
    int  (*avformat_find_stream_info)(AVFormatContext* ic, AVDictionary** opts);
    int  (*av_find_best_stream)(AVFormatContext* ic, enum AVMediaType type, int wanted, int related,
                                const AVCodec** decoder, int flags);
    int  (*av_read_frame)(AVFormatContext* s, AVPacket* pkt);
    void (*avformat_close_input)(AVFormatContext** s);
    int  (*avcodec_parameters_to_context)(AVCodecContext* codec, const AVCodecParameters* par);
    void (*av_packet_unref)(AVPacket* pkt);
    void (*av_channel_layout_default)(AVChannelLayout* ch_layout, int nb_channels);
    int  (*av_channel_layout_copy)(AVChannelLayout* dst, const AVChannelLayout* src);
    void (*av_channel_layout_uninit)(AVChannelLayout* ch_layout);
    unsigned (*swresample_version)(void);
    int  (*swr_alloc_set_opts2)(SwrContext** ps, const AVChannelLayout* out_layout, enum AVSampleFormat out_fmt,
                                int out_rate, const AVChannelLayout* in_layout, enum AVSampleFormat in_fmt,
                                int in_rate, int log_offset, void* log_ctx);
    int  (*swr_init)(SwrContext* s);
    int  (*swr_convert)(SwrContext* s, uint8_t* const* out, int out_count, const uint8_t* const* in,
                        int in_count);
    void (*swr_free)(SwrContext** s);
} PS3FFmpegFormats;

/* The readers' table, loading them on the first call (after ps3_ffmpeg_get's
 * libraries). NULL when FFmpeg isn't loaded or the two libraries aren't
 * found; the outcome is printed once and then cached. */
const PS3FFmpegFormats* ps3_ffmpeg_formats(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_FFMPEG_RUNTIME */

#endif /* PS3RECOMP_FFMPEG_RUNTIME_H */

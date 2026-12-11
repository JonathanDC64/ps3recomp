/*
 * ps3recomp - FFmpeg, loaded at run time (see ffmpeg_runtime.h)
 */

#include "ffmpeg_runtime.h"

#ifdef PS3RECOMP_FFMPEG_RUNTIME

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HMODULE ff_lib;
static ff_lib ff_open(const char* p) { return LoadLibraryA(p); }
static void*  ff_sym(ff_lib l, const char* n) { return (void*)(uintptr_t)GetProcAddress(l, n); }
static void   ff_close(ff_lib l) { FreeLibrary(l); }
#else
#include <dlfcn.h>
typedef void* ff_lib;
static ff_lib ff_open(const char* p) { return dlopen(p, RTLD_NOW | RTLD_LOCAL); }
static void*  ff_sym(ff_lib l, const char* n) { return dlsym(l, n); }
static void   ff_close(ff_lib l) { dlclose(l); }
#endif

/* The major the headers describe, which is the only one whose structs we can
 * read: libavcodec.so.63 / avcodec-63.dll / libavcodec.63.dylib. */
#define FF_MAJ_C AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR)
#define FF_MAJ_U AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR)
#if defined(_WIN32)
#define FF_AVCODEC_NAME "avcodec-" FF_MAJ_C ".dll"
#define FF_AVUTIL_NAME  "avutil-" FF_MAJ_U ".dll"
#elif defined(__APPLE__)
#define FF_AVCODEC_NAME "libavcodec." FF_MAJ_C ".dylib"
#define FF_AVUTIL_NAME  "libavutil." FF_MAJ_U ".dylib"
#elif defined(__ANDROID__)
/* Android unpacks only lib*.so from an app's lib/<abi>/ (FFmpeg's android
 * target names them so, without the major); the app's own library folder is
 * in the bare name's search. */
#define FF_AVCODEC_NAME "libavcodec.so"
#define FF_AVUTIL_NAME  "libavutil.so"
#else
#define FF_AVCODEC_NAME "libavcodec.so." FF_MAJ_C
#define FF_AVUTIL_NAME  "libavutil.so." FF_MAJ_U
#endif
#ifdef PS3RECOMP_FFMPEG_FORMATS
#define FF_MAJ_F AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR)
#define FF_MAJ_R AV_STRINGIFY(LIBSWRESAMPLE_VERSION_MAJOR)
#if defined(_WIN32)
#define FF_AVFORMAT_NAME   "avformat-" FF_MAJ_F ".dll"
#define FF_SWRESAMPLE_NAME "swresample-" FF_MAJ_R ".dll"
#elif defined(__APPLE__)
#define FF_AVFORMAT_NAME   "libavformat." FF_MAJ_F ".dylib"
#define FF_SWRESAMPLE_NAME "libswresample." FF_MAJ_R ".dylib"
#elif defined(__ANDROID__)
#define FF_AVFORMAT_NAME   "libavformat.so"
#define FF_SWRESAMPLE_NAME "libswresample.so"
#else
#define FF_AVFORMAT_NAME   "libavformat.so." FF_MAJ_F
#define FF_SWRESAMPLE_NAME "libswresample.so." FF_MAJ_R
#endif
#endif

static PS3FFmpeg s_ff;
static int s_state;   /* 0 not tried, 1 loaded, -1 unavailable */
static ff_lib s_codec_lib, s_util_lib;   /* (kept for the readers' table) */

/* Where the libraries are looked for, in order; "" is the system's own search for the bare name. A Mac app
 * carries them in Contents/Frameworks beside the program's Contents/MacOS, and a Mac program folder beside the
 * program: dyld's search for a bare name (the current folder, /usr/local/lib, /usr/lib) finds neither. */
#if defined(__APPLE__)
static const char* const ff_dirs[] = { "@executable_path/../Frameworks/", "@executable_path/", "" };
#else
static const char* const ff_dirs[] = { "" };
#endif

/* The library named by the environment variable `env` when it is set (that path alone), else `name` in ff_dirs'
 * places. *used is the path tried last, for the message when none opens. */
static ff_lib ff_open_lib(const char* env, const char* name, char* used, size_t cap)
{
    const char* v = getenv(env);
    if (v && *v) {
        snprintf(used, cap, "%s", v);
        return ff_open(used);
    }
    for (size_t i = 0; i < sizeof ff_dirs / sizeof ff_dirs[0]; i++) {
        snprintf(used, cap, "%s%s", ff_dirs[i], name);
        ff_lib l = ff_open(used);
        if (l) return l;
    }
    return NULL;
}

static int ff_load(void)
{
    const char* off = getenv("PS3RECOMP_FFMPEG");
    if (off && strcmp(off, "0") == 0) {
        printf("[ffmpeg] disabled by PS3RECOMP_FFMPEG=0\n");
        return -1;
    }
    char util_path[512], codec_path[512];
    /* avutil first: avcodec depends on it, and on Windows the loader finds an
     * already-loaded avutil by name. */
    ff_lib util = ff_open_lib("PS3RECOMP_FFMPEG_AVUTIL", FF_AVUTIL_NAME, util_path, sizeof util_path);
    ff_lib codec = util ? ff_open_lib("PS3RECOMP_FFMPEG_AVCODEC", FF_AVCODEC_NAME, codec_path, sizeof codec_path)
                        : NULL;
    if (!util || !codec) {
        printf("[ffmpeg] %s not found; decoders stay callback-only\n",
               util ? codec_path : util_path);
        if (util) ff_close(util);
        return -1;
    }

    int missing = 0;
#define FF_RESOLVE(lib, fn) \
    do { *(void**)&s_ff.fn = ff_sym(lib, #fn); \
         if (!s_ff.fn) { printf("[ffmpeg] missing %s\n", #fn); missing = 1; } } while (0)
    FF_RESOLVE(codec, avcodec_version);
    FF_RESOLVE(codec, avcodec_find_decoder);
    FF_RESOLVE(codec, avcodec_alloc_context3);
    FF_RESOLVE(codec, avcodec_open2);
    FF_RESOLVE(codec, avcodec_free_context);
    FF_RESOLVE(codec, avcodec_send_packet);
    FF_RESOLVE(codec, avcodec_receive_frame);
    FF_RESOLVE(codec, avcodec_flush_buffers);
    FF_RESOLVE(codec, av_packet_alloc);
    FF_RESOLVE(codec, av_packet_free);
    FF_RESOLVE(codec, av_parser_init);
    FF_RESOLVE(codec, av_parser_parse2);
    FF_RESOLVE(codec, av_parser_close);
    FF_RESOLVE(util, avutil_version);
    FF_RESOLVE(util, av_frame_alloc);
    FF_RESOLVE(util, av_frame_free);
    FF_RESOLVE(util, av_frame_unref);
    FF_RESOLVE(util, av_log_set_level);
#undef FF_RESOLVE

    if (!missing && ((s_ff.avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR ||
                     (s_ff.avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR)) {
        printf("[ffmpeg] library is avcodec %u / avutil %u, built for %d / %d; "
               "not used\n", s_ff.avcodec_version() >> 16,
               s_ff.avutil_version() >> 16,
               LIBAVCODEC_VERSION_MAJOR, LIBAVUTIL_VERSION_MAJOR);
        missing = 1;
    }
    if (missing) {
        memset(&s_ff, 0, sizeof(s_ff));
        ff_close(codec);
        ff_close(util);
        return -1;
    }
    s_ff.av_log_set_level(AV_LOG_ERROR);
    s_codec_lib = codec;
    s_util_lib = util;
    unsigned v = s_ff.avcodec_version();
    printf("[ffmpeg] libavcodec %u.%u.%u loaded\n", v >> 16, (v >> 8) & 0xFF, v & 0xFF);
    /* The libraries stay loaded for the life of the process. */
    return 1;
}

/* Load once, even when two codec modules open from different threads. */
#ifdef _WIN32
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK ff_once(PINIT_ONCE o, PVOID p, PVOID* c)
{
    (void)o; (void)p; (void)c;
    s_state = ff_load();
    return TRUE;
}
#else
#include <pthread.h>
static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static void ff_once(void) { s_state = ff_load(); }
#endif

const PS3FFmpeg* ps3_ffmpeg_get(void)
{
#ifdef _WIN32
    InitOnceExecuteOnce(&s_once, ff_once, NULL, NULL);
#else
    pthread_once(&s_once, ff_once);
#endif
    return s_state > 0 ? &s_ff : NULL;
}

#ifdef PS3RECOMP_FFMPEG_FORMATS
static PS3FFmpegFormats s_fx;
static int s_fx_state;   /* 0 not tried, 1 loaded, -1 unavailable */

static int fx_load(void)
{
    if (!ps3_ffmpeg_get()) return -1;
    char format_path[512], swr_path[512];
    ff_lib format = ff_open_lib("PS3RECOMP_FFMPEG_AVFORMAT", FF_AVFORMAT_NAME, format_path, sizeof format_path);
    ff_lib swr = format ? ff_open_lib("PS3RECOMP_FFMPEG_SWRESAMPLE", FF_SWRESAMPLE_NAME, swr_path, sizeof swr_path)
                        : NULL;
    if (!format || !swr) {
        printf("[ffmpeg] %s not found; files in open formats aren't read\n", format ? swr_path : format_path);
        if (format) ff_close(format);
        return -1;
    }
    int missing = 0;
#define FX_RESOLVE(lib, fn) \
    do { *(void**)&s_fx.fn = ff_sym(lib, #fn); \
         if (!s_fx.fn) { printf("[ffmpeg] missing %s\n", #fn); missing = 1; } } while (0)
    FX_RESOLVE(format, avformat_version);
    FX_RESOLVE(format, avformat_open_input);
    FX_RESOLVE(format, avformat_find_stream_info);
    FX_RESOLVE(format, av_find_best_stream);
    FX_RESOLVE(format, av_read_frame);
    FX_RESOLVE(format, avformat_close_input);
    FX_RESOLVE(format, av_guess_frame_rate);
    FX_RESOLVE(s_codec_lib, avcodec_parameters_to_context);
    FX_RESOLVE(s_codec_lib, av_packet_unref);
    FX_RESOLVE(s_util_lib, av_channel_layout_default);
    FX_RESOLVE(s_util_lib, av_channel_layout_copy);
    FX_RESOLVE(s_util_lib, av_channel_layout_compare);
    FX_RESOLVE(s_util_lib, av_dict_set);
    FX_RESOLVE(s_util_lib, av_dict_free);
    FX_RESOLVE(s_util_lib, av_channel_layout_uninit);
    FX_RESOLVE(swr, swresample_version);
    FX_RESOLVE(swr, swr_alloc_set_opts2);
    FX_RESOLVE(swr, swr_init);
    FX_RESOLVE(swr, swr_convert);
    FX_RESOLVE(swr, swr_free);
#undef FX_RESOLVE
    if (!missing && ((s_fx.avformat_version() >> 16) != LIBAVFORMAT_VERSION_MAJOR ||
                     (s_fx.swresample_version() >> 16) != LIBSWRESAMPLE_VERSION_MAJOR)) {
        printf("[ffmpeg] library is avformat %u / swresample %u, built for %d / %d; not used\n",
               s_fx.avformat_version() >> 16, s_fx.swresample_version() >> 16,
               LIBAVFORMAT_VERSION_MAJOR, LIBSWRESAMPLE_VERSION_MAJOR);
        missing = 1;
    }
    if (missing) {
        memset(&s_fx, 0, sizeof(s_fx));
        ff_close(swr);
        ff_close(format);
        return -1;
    }
    unsigned v = s_fx.avformat_version();
    printf("[ffmpeg] libavformat %u.%u.%u and libswresample loaded\n", v >> 16, (v >> 8) & 0xFF, v & 0xFF);
    return 1;
}

#ifdef _WIN32
static INIT_ONCE s_fx_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK fx_once(PINIT_ONCE o, PVOID p, PVOID* c)
{
    (void)o; (void)p; (void)c;
    s_fx_state = fx_load();
    return TRUE;
}
#else
static pthread_once_t s_fx_once = PTHREAD_ONCE_INIT;
static void fx_once(void) { s_fx_state = fx_load(); }
#endif

const PS3FFmpegFormats* ps3_ffmpeg_formats(void)
{
#ifdef _WIN32
    InitOnceExecuteOnce(&s_fx_once, fx_once, NULL, NULL);
#else
    pthread_once(&s_fx_once, fx_once);
#endif
    return s_fx_state > 0 ? &s_fx : NULL;
}

int ps3_ffmpeg_own_decoder(const AVCodec* codec)
{
    if (codec && codec == s_ff.avcodec_find_decoder(codec->id)) return 1;
    static int said;   /* (a log line only: a race costs a line) */
    if (!said) {
        said = 1;
        printf("[ffmpeg] libavformat gave a decoder (%s) that isn't the loaded libavcodec's: it loaded a libavcodec "
               "of its own, so files in open formats aren't read\n", codec && codec->name ? codec->name : "none");
    }
    return 0;
}

int ps3_ffmpeg_open_file(const PS3FFmpegFormats* fx, AVFormatContext** fmt, const char* path)
{
    AVDictionary* opts = NULL;
    if (fx->av_dict_set(&opts, "protocol_whitelist", "file", 0) < 0 ||
        fx->av_dict_set(&opts, "format_whitelist", "matroska,webm,ogg,flac,wav", 0) < 0) {
        fx->av_dict_free(&opts);
        return -1;   /* (out of memory) */
    }
    const int r = fx->avformat_open_input(fmt, path, NULL, &opts);
    fx->av_dict_free(&opts);
    return r;
}
#endif /* PS3RECOMP_FFMPEG_FORMATS */

int ps3_ffmpeg_readers(void)
{
#ifdef PS3RECOMP_FFMPEG_FORMATS
    return ps3_ffmpeg_formats() != NULL;
#else
    return 0;
#endif
}

#else

int ps3_ffmpeg_readers(void) { return 0; }

#endif /* PS3RECOMP_FFMPEG_RUNTIME */

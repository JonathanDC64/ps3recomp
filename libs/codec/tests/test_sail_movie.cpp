/*
 * sail_movie (cellSail's movie player) off Windows, end to end: the MPEG-2
 * video through FFmpeg loaded at run time, as cellSail plays a movie.
 *
 * The test makes its own movie. It encodes pictures of known flat colours
 * with libavcodec (two B-frames between references, so the decoder hands
 * pictures out in another order than they arrive) and writes a PAMF file
 * around them: the header, then 2048-byte packs whose video PES payloads are
 * cut at sizes that split pictures, and a stereo LPCM track whose payloads
 * have odd lengths, so samples straddle packets. Then it plays the file
 * through sail_movie and checks
 *   - the stream info read from the header;
 *   - every frame handed out once, in order, with its own colour, in both
 *     the RGBA and the ARGB layout;
 *   - the LPCM samples, across the odd splits;
 *   - the end of the stream.
 * A movie with sound and no picture plays its sound in full: 6 s of it, more
 * than the reader's 4 s ring, taken as fast as the test can.
 *
 *   test_sail_movie play <dir>        play a movie written to <dir>
 *   test_sail_movie nodecoder <dir>   with PS3RECOMP_FFMPEG=0: a movie with
 *                                     video does not open (it ends at once)
 *   test_sail_movie sound <dir>       a movie with only an LPCM track
 *   test_sail_movie file <dir>        a movie in another format in a PAMF's
 *                                     place (sail_movie_open_file): Matroska
 *                                     with MPEG-2 at half the PAMF's size and
 *                                     PCM, written with libavformat; the
 *                                     title sees the PAMF's size, each picture
 *                                     scaled to it, the samples exact
 *   test_sail_movie filefar <dir>     the same, the second half of the pictures
 *                                     stamped a million seconds late: all of
 *                                     them still come, none held for it
 *   test_sail_movie filespike <dir>   the same, one picture stamped a million
 *                                     seconds late: the rest still on time
 *   test_sail_movie filehuge <dir>    the same, the video 20000 pixels wide:
 *                                     the movie does not open
 */
#include "sail_movie.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#ifdef SAIL_TEST_FILES
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#endif
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

const int kW = 64, kH = 48;          /* four by three macroblocks */
const int kFrames = 10;
const int kAudioFrames = 18 * 256;   /* whole 256-frame pulls, as Demon's Souls' mixer asks */
const int kSoundOnlyFrames = 1125 * 256;   /* 6 s at 48 kHz */
const int kLpcmSub = 0x40;

/* Limited-range Y'CbCr: red, green, blue, yellow, cyan, magenta, white, grey. */
const int kYuv[8][3] = { {81, 90, 240}, {145, 54, 34}, {41, 240, 110}, {210, 16, 146},
                         {170, 166, 16}, {106, 202, 222}, {235, 128, 128}, {126, 128, 128} };

int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); } } while (0)

/* BT.709 limited range, in floating point (sail_movie works in integers). */
void expected_rgb(int frame, int rgb[3])
{
    const double y = 1.164383 * (kYuv[frame % 8][0] - 16);
    const double u = kYuv[frame % 8][1] - 128, v = kYuv[frame % 8][2] - 128;
    const double c[3] = { y + 1.792741 * v, y - 0.213249 * u - 0.532909 * v, y + 2.112402 * u };
    for (int i = 0; i < 3; i++) rgb[i] = (int)std::lround(c[i] < 0 ? 0 : c[i] > 255 ? 255 : c[i]);
}

int16_t sample(int k) { return (int16_t)(((k * 37) & 0x7FFF) - 0x4000); }

/* The MPEG-2 encoder for kFrames flat pictures of w x h; nullptr when it won't open */
AVCodecContext* mpeg2_encoder(int w, int h, bool global_header = false)
{
    const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    if (!c) { printf("FAIL: libavcodec has no MPEG-2 encoder\n"); return nullptr; }
    AVCodecContext* ctx = avcodec_alloc_context3(c);
    ctx->width = w;
    ctx->height = h;
    ctx->time_base = AVRational{ 1001, 30000 };
    ctx->framerate = AVRational{ 30000, 1001 };
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->gop_size = 6;
    ctx->max_b_frames = 2;
    ctx->flags |= AV_CODEC_FLAG_QSCALE;
    if (global_header) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    ctx->global_quality = FF_QP2LAMBDA * 2;
    if (avcodec_open2(ctx, c, nullptr) < 0) {
        printf("FAIL: the MPEG-2 encoder did not open\n");
        avcodec_free_context(&ctx);
    }
    return ctx;
}

/* kFrames flat pictures of the encoder's size through it; each packet to put */
template <class Put> void encode_frames(AVCodecContext* ctx, Put put)
{
    AVFrame* f = av_frame_alloc();
    f->format = ctx->pix_fmt;
    f->width = ctx->width;
    f->height = ctx->height;
    av_frame_get_buffer(f, 0);
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&] {
        while (avcodec_receive_packet(ctx, pkt) >= 0) {
            put(pkt);
            av_packet_unref(pkt);
        }
    };
    for (int i = 0; i < kFrames; i++) {
        av_frame_make_writable(f);
        for (int p = 0; p < 3; p++) {
            const int h = p ? ctx->height / 2 : ctx->height, w = p ? ctx->width / 2 : ctx->width;
            for (int r = 0; r < h; r++) memset(f->data[p] + (size_t)r * f->linesize[p], kYuv[i % 8][p], (size_t)w);
        }
        f->pts = i;
        avcodec_send_frame(ctx, f);
        drain();
    }
    avcodec_send_frame(ctx, nullptr);
    drain();
    av_packet_free(&pkt);
    av_frame_free(&f);
}

std::vector<uint8_t> encode()
{
    std::vector<uint8_t> es;
    AVCodecContext* ctx = mpeg2_encoder(kW, kH);
    if (!ctx) return es;
    encode_frames(ctx, [&](const AVPacket* pkt) { es.insert(es.end(), pkt->data, pkt->data + pkt->size); });
    avcodec_free_context(&ctx);
    return es;
}

#ifdef SAIL_TEST_FILES
/* A Matroska file: the pictures at half the PAMF's size (kW/2 x kH/2) and kAudioFrames of the same stereo
 * samples as 16-bit PCM at 48 kHz. With far, the pictures from the second half on are stamped a million seconds late
 * (with spike, only the first of them: the rest are on time again);
 * with wide, the video is raw pictures 20000 pixels wide (the decoder says the size, not the file's header). */
bool write_file_movie(const std::string& path, bool far = false, bool wide = false, bool spike = false)
{
    AVFormatContext* oc = nullptr;
    if (avformat_alloc_output_context2(&oc, nullptr, "matroska", path.c_str()) < 0) {
        printf("FAIL: libavformat has no Matroska writer\n");
        return false;
    }
    AVCodecContext* v = mpeg2_encoder(kW / 2, kH / 2, (oc->oformat->flags & AVFMT_GLOBALHEADER) != 0);
    if (!v) return false;
    AVStream* vs = avformat_new_stream(oc, nullptr);
    avcodec_parameters_from_context(vs->codecpar, v);
    if (wide) {
        vs->codecpar->codec_id = AV_CODEC_ID_RAWVIDEO;
        vs->codecpar->width = 20000;
        vs->codecpar->height = 16;
        vs->codecpar->format = AV_PIX_FMT_YUV420P;
        vs->codecpar->codec_tag = MKTAG('I', '4', '2', '0');
        av_opt_set(oc->priv_data, "allow_raw_vfw", "1", 0);   /* (Matroska stores raw pictures its VFW way) */
    }
    vs->time_base = v->time_base;
    AVStream* as = avformat_new_stream(oc, nullptr);
    as->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    as->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    as->codecpar->sample_rate = 48000;
    av_channel_layout_default(&as->codecpar->ch_layout, 2);
    as->codecpar->format = AV_SAMPLE_FMT_S16;
    as->codecpar->bits_per_coded_sample = 16;
    as->codecpar->block_align = 4;
    as->time_base = AVRational{ 1, 48000 };
    if (avio_open(&oc->pb, path.c_str(), AVIO_FLAG_WRITE) < 0 || avformat_write_header(oc, nullptr) < 0) {
        printf("FAIL: cannot write %s\n", path.c_str());
        return false;
    }
    /* the sound in 1024-frame packets, then the pictures (the reader takes them as they come) */
    AVPacket* pkt = av_packet_alloc();
    for (int at = 0; at < kAudioFrames; at += 1024) {
        const int n = std::min(1024, kAudioFrames - at);
        av_new_packet(pkt, n * 4);
        for (int i = 0; i < n * 2; i++) {
            const uint16_t s = (uint16_t)sample(at * 2 + i);
            pkt->data[i * 2] = (uint8_t)s;
            pkt->data[i * 2 + 1] = (uint8_t)(s >> 8);
        }
        pkt->stream_index = as->index;
        pkt->pts = pkt->dts = av_rescale_q(at, AVRational{ 1, 48000 }, as->time_base);
        pkt->duration = av_rescale_q(n, AVRational{ 1, 48000 }, as->time_base);
        av_interleaved_write_frame(oc, pkt);
    }
    av_packet_free(&pkt);
    int coded = 0;
    if (wide) {   /* two pictures of the wide size, in place of the encoder's */
        pkt = av_packet_alloc();
        for (int i = 0; i < 2; i++) {
            av_new_packet(pkt, 20000 * 16 * 3 / 2);
            memset(pkt->data, 0x80, (size_t)pkt->size);
            pkt->stream_index = vs->index;
            pkt->pts = pkt->dts = i * 33;
            av_interleaved_write_frame(oc, pkt);
        }
        av_packet_free(&pkt);
    } else
    encode_frames(v, [&](AVPacket* p) {
        av_packet_rescale_ts(p, v->time_base, vs->time_base);
        const int n = coded++;
        if (far && n >= kFrames / 2) {
            const int64_t late = av_rescale_q(1000000, AVRational{ 1, 1 }, vs->time_base);
            p->pts += late;
            p->dts += late;
        } else if (spike && n == kFrames / 2) {
            p->pts += av_rescale_q(1000000, AVRational{ 1, 1 }, vs->time_base);   /* (the order stays: dts as it was) */
        }
        p->stream_index = vs->index;
        av_interleaved_write_frame(oc, p);
    });
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    avcodec_free_context(&v);
    return true;
}
#endif

void be16(uint8_t* p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
void be32(uint8_t* p, unsigned v) { be16(p, v >> 16); be16(p + 2, v & 0xFFFF); }

/* A pack holding one PES packet: stream id, then the payload. */
std::vector<uint8_t> pack(uint8_t sid, const uint8_t* payload, size_t n)
{
    std::vector<uint8_t> p(0x800, 0);
    p[0] = 0; p[1] = 0; p[2] = 1; p[3] = 0xBA;
    p[4] = 0x44;                 /* an MPEG-2 pack header; the SCR is not read */
    p[13] = 0xF8;                /* no stuffing */
    uint8_t* e = p.data() + 14;
    e[0] = 0; e[1] = 0; e[2] = 1; e[3] = sid;
    be16(e + 4, (unsigned)(3 + n));
    e[6] = 0x81; e[7] = 0; e[8] = 0;   /* no PTS, no header data */
    memcpy(e + 9, payload, n);
    return p;
}

/* audio_frames of stereo LPCM, with the video track or without one. */
bool write_movie(const std::string& path, bool video = true, int audio_frames = kAudioFrames)
{
    const std::vector<uint8_t> es = video ? encode() : std::vector<uint8_t>();
    if (video && es.empty()) return false;
    std::vector<std::vector<uint8_t>> packs;

    /* Video, cut at sizes that have nothing to do with where pictures end
     * (flat pictures are a few hundred bytes each, so most of them span
     * several packets). */
    static const size_t cuts[] = { 97, 300, 64, 211, 33, 150 };
    size_t at = 0;
    for (int i = 0; at < es.size(); i++) {
        const size_t n = std::min(cuts[i % 6], es.size() - at);
        packs.push_back(pack(0xE0, es.data() + at, n));
        at += n;
    }

    /* LPCM: big-endian 16-bit stereo behind the 4-byte sub-stream header,
     * in payloads of odd and even lengths, a pack after every video pack. */
    std::vector<uint8_t> pcm;
    for (int k = 0; k < audio_frames * 2; k++) {
        const uint16_t s = (uint16_t)sample(k);
        pcm.push_back((uint8_t)(s >> 8));
        pcm.push_back((uint8_t)s);
    }
    static const size_t acuts[] = { 1001, 999, 1500, 1333 };
    std::vector<std::vector<uint8_t>> apacks;
    at = 0;
    for (int i = 0; at < pcm.size(); i++) {
        const size_t n = std::min(acuts[i % 4], pcm.size() - at);
        std::vector<uint8_t> pl = { (uint8_t)kLpcmSub, 0, 0, 0 };
        pl.insert(pl.end(), pcm.begin() + (long)at, pcm.begin() + (long)(at + n));
        apacks.push_back(pack(0xBD, pl.data(), pl.size()));
        at += n;
    }
    std::vector<std::vector<uint8_t>> all;
    for (size_t i = 0; i < std::max(packs.size(), apacks.size()); i++) {
        if (i < packs.size()) all.push_back(packs[i]);
        if (i < apacks.size()) all.push_back(apacks[i]);
    }

    uint8_t h[0x800] = {};
    memcpy(h, "PAMF", 4);
    be32(h + 0x08, 1);                        /* header: one 2048-byte unit */
    be32(h + 0x0C, (unsigned)all.size());     /* data: one unit per pack */
    h[0x87] = video ? 2 : 1;
    if (video) {
        uint8_t* v = h + 0x88;                /* M2V: 29.97 fps, the exact size */
        v[0] = 0x02;
        v[16 + 2] = 4;
        be16(v + 16 + 12, kW);
        be16(v + 16 + 14, kH);
    }
    uint8_t* a = h + 0x88 + (video ? 48 : 0); /* LPCM: 2 ch, 48 kHz, 16-bit */
    a[0] = 0x80;
    a[5] = kLpcmSub;
    a[16 + 2] = 2;
    a[16 + 3] = 1;
    a[16 + 4] = 1 << 6;

    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { printf("FAIL: cannot write %s\n", path.c_str()); return false; }
    fwrite(h, 1, sizeof h, f);
    for (const auto& p : all) fwrite(p.data(), 1, p.size(), f);
    fclose(f);
    printf("movie: %zu bytes of MPEG-2 in %zu packs, %zu LPCM packs\n", es.size(), packs.size(), apacks.size());
    return true;
}

bool near(int a, int b) { return std::abs(a - b) <= 8; }

void play(const std::string& path, int coding, const std::string& file = "")
{
    const char* name = !file.empty() ? "file" : coding == SAIL_MOVIE_RGBA ? "RGBA" : "ARGB";
    SailMovie* m = file.empty() ? sail_movie_open(path.c_str(), coding)
                                : sail_movie_open_file(file.c_str(), path.c_str(), coding);
    CHECK(m, "%s: the movie did not open", name);
    if (!m) return;
    SailMovieInfo info;
    sail_movie_info(m, &info);
    CHECK(info.width == kW && info.height == kH, "size %dx%d", info.width, info.height);
    CHECK(file.empty() ? info.fps_num == 30000 && info.fps_den == 1001   /* (a file's rate: as its reader rounds it) */
                       : std::fabs((double)info.fps_num / info.fps_den - 30000.0 / 1001) < 0.35,   /* Matroska: 1000/33 */
          "rate %d/%d", info.fps_num, info.fps_den);
    CHECK(info.channels == 2 && info.rate == 48000, "audio %d ch at %d", info.channels, info.rate);

    sail_movie_start(m);
    std::vector<uint8_t> px((size_t)kW * kH * 4);
    std::vector<float> pcm(256 * 2);
    int next = 0, audio_k = 0, audio_bad = 0;
    bool veos = false, aeos = false;
    const auto t0 = std::chrono::steady_clock::now();
    while (!(veos && aeos) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
        int no = -1, eos = 0;
        if (sail_movie_video(m, px.data(), kW * 4, &no, &eos)) {
            CHECK(no == next, "%s: frame %d handed out, %d expected", name, no, next);
            int want[3];
            expected_rgb(no, want);
            for (int at : { (kH / 2) * kW + kW / 2, 0, kW * kH - 1 }) {
                const uint8_t* p = px.data() + (size_t)at * 4;
                const int r = coding == SAIL_MOVIE_RGBA ? p[0] : p[1], g = coding == SAIL_MOVIE_RGBA ? p[1] : p[2];
                const int b = coding == SAIL_MOVIE_RGBA ? p[2] : p[3], al = coding == SAIL_MOVIE_RGBA ? p[3] : p[0];
                CHECK(near(r, want[0]) && near(g, want[1]) && near(b, want[2]) && al == 0xFF,
                      "%s: frame %d pixel %d is %d,%d,%d alpha %d, want %d,%d,%d", name, no, at, r, g, b, al,
                      want[0], want[1], want[2]);
            }
            next = no + 1;
        }
        veos = veos || eos;
        int e2 = 0;
        if (sail_movie_audio(m, pcm.data(), 256, 0, &e2) == 256) {
            for (int i = 0; i < 512; i++, audio_k++)
                if (pcm[(size_t)i] != sample(audio_k) / 32768.0f) audio_bad++;
        }
        aeos = aeos || e2;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(veos, "%s: the video never ended", name);
    CHECK(next == kFrames, "%s: %d frames handed out, %d expected", name, next, kFrames);
    CHECK(audio_k == kAudioFrames * 2, "%s: %d samples handed out, %d expected", name, audio_k, kAudioFrames * 2);
    CHECK(audio_bad == 0, "%s: %d samples differ from the source", name, audio_bad);
    sail_movie_close(m);
    printf("%s: %d frames, %d samples\n", name, next, audio_k);
}

/* No picture: nothing paces the reader but the sound taken. Every sample is
 * handed out once, in order, and the end comes after the last. */
void play_sound_only(const std::string& path)
{
    SailMovie* m = sail_movie_open(path.c_str(), SAIL_MOVIE_RGBA);
    CHECK(m, "sound only: the movie did not open");
    if (!m) return;
    SailMovieInfo info;
    sail_movie_info(m, &info);
    CHECK(info.width == 0 && info.height == 0, "sound only: size %dx%d", info.width, info.height);
    CHECK(info.channels == 2 && info.rate == 48000, "sound only: audio %d ch at %d", info.channels, info.rate);
    sail_movie_start(m);
    /* The sound is taken from a moment later on, as a title's mixer does: a
     * reader that ran ahead would have dropped the start by then. */
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::vector<float> pcm(256 * 2);
    int audio_k = 0, audio_bad = 0, first_bad = -1;
    bool aeos = false;
    const auto t0 = std::chrono::steady_clock::now();
    while (!aeos && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
        int e2 = 0;
        if (sail_movie_audio(m, pcm.data(), 256, 0, &e2) == 256) {
            for (int i = 0; i < 512; i++, audio_k++)
                if (pcm[(size_t)i] != sample(audio_k) / 32768.0f && audio_bad++ == 0) first_bad = audio_k;
        } else if (!e2) {
            std::this_thread::yield();
        }
        aeos = aeos || e2;
    }
    int no = -1, veos = 0;
    sail_movie_video(m, nullptr, 0, &no, &veos);
    CHECK(aeos, "sound only: the sound never ended");
    CHECK(veos, "sound only: the stream did not end with its sound");
    CHECK(audio_k == kSoundOnlyFrames * 2, "sound only: %d samples handed out, %d expected", audio_k,
          kSoundOnlyFrames * 2);
    CHECK(audio_bad == 0, "sound only: %d samples differ from the source, the first at %d", audio_bad, first_bad);
    sail_movie_close(m);
    printf("sound only: %d samples\n", audio_k);
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3) { printf("usage: test_sail_movie play|nodecoder|sound <dir>\n"); return 2; }
    const std::string mode = argv[1], path = std::string(argv[2]) + "/sail_movie_test_" + mode + ".pam";
    if (!write_movie(path, mode != "sound", mode == "sound" ? kSoundOnlyFrames : kAudioFrames)) return 1;
    if (mode == "sound") {
        play_sound_only(path);
    } else if (mode == "play") {
        play(path, SAIL_MOVIE_RGBA);
        play(path, SAIL_MOVIE_ARGB);
    } else if (mode == "file") {
#ifdef SAIL_TEST_FILES
        const std::string file = std::string(argv[2]) + "/sail_movie_test_file.mkv";
        if (!write_file_movie(file)) return 1;
        play(path, SAIL_MOVIE_RGBA, file);
        remove(file.c_str());
#else
        printf("skipped: built without libavformat\n");
        remove(path.c_str());
        return 77;
#endif
    } else if (mode == "filefar" || mode == "filehuge" || mode == "filespike") {
#ifdef SAIL_TEST_FILES
        const std::string file = std::string(argv[2]) + "/sail_movie_test_" + mode + ".mkv";
        if (!write_file_movie(file, mode == "filefar", mode == "filehuge", mode == "filespike")) return 1;
        if (mode != "filehuge") {
            play(path, SAIL_MOVIE_RGBA, file);
        } else {
            SailMovie* m = sail_movie_open_file(file.c_str(), path.c_str(), SAIL_MOVIE_RGBA);
            CHECK(!m, "a movie 20000 pixels wide opened");
            sail_movie_close(m);
        }
        remove(file.c_str());
#else
        printf("skipped: built without libavformat\n");
        remove(path.c_str());
        return 77;
#endif
    } else if (mode == "nodecoder") {
        SailMovie* m = sail_movie_open(path.c_str(), SAIL_MOVIE_RGBA);
        CHECK(!m, "a movie with video opened with no decoder");
        sail_movie_close(m);
    } else {
        printf("unknown mode %s\n", mode.c_str());
        return 2;
    }
    remove(path.c_str());
    if (failures) printf("FAILED (%d)\n", failures);
    else printf("PASS\n");
    return failures ? 1 : 0;
}

/*
 * ps3recomp -- cellAtrac's stand-in tracks (cellAtrac.c, atrac_host.c)
 *
 * Drives libs/codec/cellAtrac.c the way a title does (SetData, CreateDecoder, SetLoopNum, Decode until finished)
 * through a fake guest memory, with a stand-in track: an ATRAC3plus header with no audio and an SBst chunk naming a
 * WAV the test writes. Checks:
 *   * with an empty data chunk, the track is whole on memory (nothing to stream), with the stand-in's length;
 *   * one pass gives exactly the WAV's samples, sample for sample, then the end;
 *   * with one loop, the second lap is the first again;
 *   * with a silent data chunk the title streams in, the same samples and loop;
 *   * a WAV at half the track's rate plays resampled, as long as the track;
 *   * a missing file plays silence for the track's length;
 *   * a mono track (one float per sample out) plays a mono WAV as it is, and a stereo WAV mixed down: (L + R) / 2;
 *   * WAVs read straight (atrac_host_open): an odd-sized fmt chunk and its pad byte, and a chunk before the data;
 *     none for a chunk that would end past the file (a size of 2^31 or more once looped forever on Windows, where
 *     a long is 32 bits), 8-bit PCM, or no data chunk.
 * No ATRAC3plus frame is decoded, so the decoder's bridge is stubbed here.
 */
#undef NDEBUG   /* the checks call the API: they must run in a release build too */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

uint8_t* vm_base;
#include "../cellAtrac.c"

/* The guest-memory accessors' hooks into the PPU/SPU runtime; inert here. */
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void spu_lockline_lock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void spu_lockline_unlock_ea(uint32_t ea, uint32_t len) { (void)ea; (void)len; }
void spu_coh_notify_write(uint32_t a) { (void)a; }

/* The file layers (ppu_fs.cpp, sys_fs.c): the game's folder is the test's own. */
const char* ppu_vfs_root;
void ps3_vfs_ps3game_fallback(char* path, size_t cap) { (void)path; (void)cap; }

/* The ATRAC3plus decoder's bridge: never asked to decode here. */
static int s_dec;
void* at3p_open(int channels, int* block_align) { (void)channels; (void)block_align; return &s_dec; }
void at3p_close(void* dec) { (void)dec; }
void at3p_flush(void* dec) { (void)dec; }
int at3p_decode(void* dec, float* l, float* r, int* n, const unsigned char* in, int bytes)
{
    (void)dec; (void)l; (void)r; (void)in; (void)bytes;
    *n = 0;
    assert(!"a stand-in decoded an ATRAC3plus frame");
    return -1;
}

enum { MEM = 16u << 20, H = 0x100, WORK = 0x200, OUT = 0x10000, ARGS = 0x20, FILE_EA = 0x100000 };

static void p32(uint8_t** p, uint32_t v) { for (int i = 0; i < 4; i++) *(*p)++ = (uint8_t)(v >> (8 * i)); }
static void p16(uint8_t** p, uint32_t v) { *(*p)++ = (uint8_t)v; *(*p)++ = (uint8_t)(v >> 8); }
static void tag(uint8_t** p, const char* t) { memcpy(*p, t, 4); *p += 4; }

/* The tracks' channel count (standin writes it; decode_all reads that many floats per sample) */
static uint32_t s_ch = 2;

/* A stand-in track at FILE_EA: s_ch channels, `rate`, fact = samples (offsets 0), a loop over the whole track, SBst,
 * and a data chunk that is empty or (`silent`) as long as the track's frames, all zero bytes. */
static uint32_t standin(uint32_t rate, uint32_t samples, const char* guest, int silent)
{
    uint8_t* const start = vm_base + FILE_EA;
    uint8_t* p = start;
    tag(&p, "RIFF");
    uint8_t* riff_size = p;
    p += 4;
    tag(&p, "WAVE");
    tag(&p, "fmt ");
    p32(&p, 52);
    p16(&p, 0xFFFE); p16(&p, s_ch); p32(&p, rate); p32(&p, rate * 2 * s_ch); p16(&p, 0x230); p16(&p, 0);
    p16(&p, 34); p16(&p, 0); p32(&p, 3);
    memcpy(p, k_at3p_guid, 16); p += 16;
    for (int i = 0; i < 12; i++) *p++ = 0;   /* (the codec's own bytes) */
    tag(&p, "fact");
    p32(&p, 12); p32(&p, samples); p32(&p, 0); p32(&p, 0);
    tag(&p, "smpl");
    p32(&p, 60);
    for (int i = 0; i < 7; i++) p32(&p, 0);
    p32(&p, 1); p32(&p, 0);                              /* one loop */
    p32(&p, 0); p32(&p, 0); p32(&p, 0); p32(&p, samples - 1); p32(&p, 0); p32(&p, 0);
    const uint32_t frames = (samples + AT3P_DELAY + AT3P_SAMPLES - 1) / AT3P_SAMPLES;
    const uint32_t plen = (uint32_t)strlen(guest) + 1, clen = 8 + ((plen + 3) & ~3u);
    tag(&p, "SBst");
    p32(&p, clen); p32(&p, 1); p32(&p, frames);
    memset(p, 0, clen - 8);
    memcpy(p, guest, plen);
    p += clen - 8;
    tag(&p, "data");
    p32(&p, silent ? frames * 0x230 : 0);
    if (silent) {
        memset(p, 0, frames * 0x230);
        p += frames * 0x230;
    }
    const uint32_t bytes = (uint32_t)(p - start);
    uint8_t* q = riff_size;
    p32(&q, bytes - 8);
    return bytes;
}

static void write_wav(const char* path, uint32_t rate, uint32_t samples)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    const uint32_t data = samples * 4, hdr[] = {0x46464952, 36 + data, 0x45564157, 0x20746D66, 16, 0x00020001u,
                                                rate, rate * 4, 4u | (16u << 16), 0x61746164, data};
    fwrite(hdr, 4, 11, f);
    for (uint32_t i = 0; i < samples; i++) {
        const short l = (short)((int)(i % 2000) * 16 - 16000), r = (short)(-(int)(i % 3000) * 10 + 15000);
        fwrite(&l, 2, 1, f);
        fwrite(&r, 2, 1, f);
    }
    fclose(f);
}

/* A 16-bit mono WAV: the stereo WAV's left channel */
static void write_wav_mono(const char* path, uint32_t rate, uint32_t samples)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    const uint32_t data = samples * 2, hdr[] = {0x46464952, 36 + data, 0x45564157, 0x20746D66, 16, 0x00010001u,
                                                rate, rate * 2, 2u | (16u << 16), 0x61746164, data};
    fwrite(hdr, 4, 11, f);
    for (uint32_t i = 0; i < samples; i++) {
        const short l = (short)((int)(i % 2000) * 16 - 16000);
        fwrite(&l, 2, 1, f);
    }
    fclose(f);
}

/* A WAV of 16-bit stereo `samples` at 44.1 kHz from parts: the fmt chunk's size (16, or 17 with a pad byte after),
 * its bits, and a chunk before the data whose size field says `junk` (its body: min(junk, 64) bytes) */
static void write_wav_parts(const char* path, uint32_t fmt_size, uint32_t bits, uint32_t junk, uint32_t samples,
                            int with_data)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    uint8_t b[256], *p = b;
    tag(&p, "RIFF");
    p32(&p, 0);   /* (not read) */
    tag(&p, "WAVE");
    tag(&p, "fmt ");
    p32(&p, fmt_size);
    p16(&p, 1); p16(&p, 2); p32(&p, 44100); p32(&p, 44100 * 2 * bits / 8); p16(&p, 2 * bits / 8); p16(&p, bits);
    for (uint32_t i = 16; i < fmt_size; i++) *p++ = 0xEE;
    if (fmt_size & 1) *p++ = 0;   /* the pad byte */
    tag(&p, "junk");
    p32(&p, junk);
    for (uint32_t i = 0; i < junk && i < 64; i++) *p++ = 0xAB;
    if (junk < 64 && (junk & 1)) *p++ = 0;
    if (with_data) {
        tag(&p, "data");
        p32(&p, samples * 4);
    }
    fwrite(b, 1, (size_t)(p - b), f);
    for (uint32_t i = 0; with_data && i < samples; i++) {
        const short l = (short)(i * 7), r = (short)-(int)(i * 5);
        fwrite(&l, 2, 1, f);
        fwrite(&r, 2, 1, f);
    }
    fclose(f);
}

static u32 rd32(u32 ea) { return vm_read32(ea); }

/* Decodes until finished; interleaved host floats (caller frees). `stream`: the title streams the file in as it
 * goes, as Demon's Souls does. */
static float* decode_all(s32 loops, u32* samples, int stream)
{
    assert(cellAtracSetLoopNum(H, loops) == CELL_OK);
    size_t cap = 1u << 20, n = 0;
    float* pcm = malloc(cap * sizeof(float));
    for (;;) {
        if (stream) {
            assert(cellAtracGetStreamDataInfo(H, ARGS, ARGS + 4, ARGS + 8) == CELL_OK);
            if (rd32(ARGS + 4)) assert(cellAtracAddStreamData(H, rd32(ARGS + 4)) == CELL_OK);
        }
        s32 rc = cellAtracDecode(H, OUT, ARGS, ARGS + 4, ARGS + 8);
        if (rc == (s32)CELL_ATRAC_ERROR_ALLDATA_WAS_DECODED) break;
        assert(rc == CELL_OK);
        if (!stream) assert((s32)rd32(ARGS + 8) == CELL_ATRAC_ALLDATA_IS_ON_MEMORY);
        const u32 got = rd32(ARGS);
        if (n + got * s_ch > cap) pcm = realloc(pcm, (cap *= 2) * sizeof(float));
        for (u32 i = 0; i < got * s_ch; i++) {
            u32 bits = rd32(OUT + i * 4);
            memcpy(&pcm[n + i], &bits, 4);
        }
        n += got * s_ch;
        if (rd32(ARGS + 4)) break;
    }
    *samples = (u32)(n / s_ch);
    return pcm;
}

static void start(u32 bytes)
{
    cellAtracDeleteDecoder(H);
    assert(cellAtracSetDataAndGetMemSize(H, FILE_EA, bytes, bytes, ARGS) == CELL_OK);
    assert(cellAtracCreateDecoder(H, WORK, 0, 0) == CELL_OK);
}

/* The title reads the first `first` bytes into a ring that size (what it streams in after is never decoded) */
static void start_streamed(u32 first)
{
    cellAtracDeleteDecoder(H);
    assert(cellAtracSetDataAndGetMemSize(H, FILE_EA, first, first, ARGS) == CELL_OK);
    assert(cellAtracCreateDecoder(H, WORK, 0, 0) == CELL_OK);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    vm_base = calloc(1, MEM);
    char dir[512];
    const char* tmp = getenv("TEMP");
    if (!tmp) tmp = getenv("TMPDIR");
    snprintf(dir, sizeof dir, "%s", tmp ? tmp : ".");
    ppu_vfs_root = dir;
    char wav[600], half[600];
    snprintf(wav, sizeof wav, "%s/test_atrac_standin.wav", dir);
    snprintf(half, sizeof half, "%s/test_atrac_standin_half.wav", dir);
    const u32 N = 100000;
    write_wav(wav, 44100, N);
    write_wav(half, 22050, N / 2);

    /* One pass: the WAV's samples exactly */
    u32 bytes = standin(44100, N, "/dev_bdvd/test_atrac_standin.wav", 0);
    start(bytes);
    assert(cellAtracGetRemainFrame(H, ARGS) == CELL_OK && (s32)rd32(ARGS) == CELL_ATRAC_ALLDATA_IS_ON_MEMORY);
    assert(cellAtracGetStreamDataInfo(H, ARGS, ARGS + 4, ARGS + 8) == CELL_OK && rd32(ARGS + 4) == 0);
    assert(cellAtracGetSoundInfo(H, ARGS, ARGS + 4, ARGS + 8) == CELL_OK && rd32(ARGS) == N - 1);
    u32 n1;
    float* once = decode_all(0, &n1, 0);
    assert(n1 == N);
    double err = 0;
    for (u32 i = 0; i < N; i++) {
        const float l = (float)((int)(i % 2000) * 16 - 16000) / 32768.0f;
        const float r = (float)(-(int)(i % 3000) * 10 + 15000) / 32768.0f;
        err = fmax(err, fmax(fabs(once[2 * i] - l), fabs(once[2 * i + 1] - r)));
    }
    printf("one pass: %u samples, max |diff| from the WAV %.2e\n", n1, err);
    assert(err < 1e-6);

    /* A loop: the second lap is the first */
    start(bytes);
    u32 n2;
    float* twice = decode_all(1, &n2, 0);
    assert(n2 == 2 * N);
    assert(!memcmp(twice, twice + 2 * N, (size_t)N * 2 * sizeof(float)));
    assert(!memcmp(twice, once, (size_t)N * 2 * sizeof(float)));
    printf("one loop: %u samples, the second lap is the first\n", n2);

    /* Streamed: a silent data chunk the title streams in (in 4 KB reads of a 4 KB ring), the same samples, and the
     * loop the title asks for */
    bytes = standin(44100, N, "/dev_bdvd/test_atrac_standin.wav", 1);
    assert(bytes > 3 * 4096);
    start_streamed(4096);
    assert(cellAtracGetRemainFrame(H, ARGS) == CELL_OK && (s32)rd32(ARGS) >= 0);
    u32 n5;
    float* streamed = decode_all(1, &n5, 1);
    assert(n5 == 2 * N);
    assert(!memcmp(streamed, twice, (size_t)N * 4 * sizeof(float)));
    printf("streamed: %u samples, the same two laps\n", n5);

    /* Half the rate: resampled, the track's length */
    bytes = standin(44100, N, "/dev_bdvd/test_atrac_standin_half.wav", 0);
    start(bytes);
    u32 n3;
    float* up = decode_all(0, &n3, 0);
    assert(n3 == N);
    /* sample 2k of the track is the file's sample k */
    double err3 = 0;
    for (u32 k = 0; k < N / 2 - 1; k += 97)
        err3 = fmax(err3, fabs(up[4 * k] - (float)((int)(k % 2000) * 16 - 16000) / 32768.0f));
    printf("half rate: %u samples, max |diff| at the file's own samples %.2e\n", n3, err3);
    assert(err3 < 1e-6);

    /* No file: silence, the track's length */
    bytes = standin(44100, N, "/dev_bdvd/no_such_file.wav", 0);
    start(bytes);
    u32 n4;
    float* quiet = decode_all(0, &n4, 0);
    assert(n4 == N);
    for (u32 i = 0; i < 2 * N; i++) assert(quiet[i] == 0.0f);
    printf("no file: %u samples of silence\n", n4);

    /* A mono track: a mono WAV plays as it is, a stereo WAV mixed down to (L + R) / 2 */
    char mono[600];
    snprintf(mono, sizeof mono, "%s/test_atrac_standin_mono.wav", dir);
    write_wav_mono(mono, 44100, N);
    s_ch = 1;
    bytes = standin(44100, N, "/dev_bdvd/test_atrac_standin_mono.wav", 0);
    start(bytes);
    u32 n6;
    float* m1 = decode_all(0, &n6, 0);
    assert(n6 == N);
    double err6 = 0;
    for (u32 i = 0; i < N; i++)
        err6 = fmax(err6, fabs(m1[i] - (float)((int)(i % 2000) * 16 - 16000) / 32768.0f));
    printf("mono track, mono WAV: %u samples, max |diff| from the WAV %.2e\n", n6, err6);
    assert(err6 < 1e-6);
    bytes = standin(44100, N, "/dev_bdvd/test_atrac_standin.wav", 0);
    start(bytes);
    u32 n7;
    float* m2 = decode_all(0, &n7, 0);
    assert(n7 == N);
    double err7 = 0;
    for (u32 i = 0; i < N; i++) {
        const float l = (float)((int)(i % 2000) * 16 - 16000) / 32768.0f;
        const float r = (float)(-(int)(i % 3000) * 10 + 15000) / 32768.0f;
        err7 = fmax(err7, fabs(m2[i] - 0.5f * (l + r)));
    }
    printf("mono track, stereo WAV: %u samples, max |diff| from (L + R) / 2 %.2e\n", n7, err7);
    assert(err7 < 1e-6);
    s_ch = 2;
    free(m1);
    free(m2);
    remove(mono);

    /* WAVs read straight: the chunks found from each one's end, the pad byte after an odd one skipped */
    char odd[600];
    snprintf(odd, sizeof odd, "%s/test_atrac_standin_odd.wav", dir);
    write_wav_parts(odd, 17, 16, 5, 1000, 1);
    AtracHost* ah = atrac_host_open("/dev_bdvd/test_atrac_standin_odd.wav", 44100);
    assert(ah && atrac_host_length(ah) == 1000);
    float wl[1000], wr[1000];
    atrac_host_read(ah, 0, 1000, wl, wr);
    for (u32 i = 0; i < 1000; i++) assert(wl[i] == (float)(short)(i * 7) / 32768.0f && wr[i] == (float)(short)-(int)(i * 5) / 32768.0f);
    atrac_host_close(ah);
    write_wav_parts(odd, 16, 16, 0xFFFFFFF8u, 1000, 1);   /* past the file's end: it once seeked back onto itself */
    assert(!atrac_host_open("/dev_bdvd/test_atrac_standin_odd.wav", 44100));
    write_wav_parts(odd, 16, 16, 0x80000000u, 1000, 1);
    assert(!atrac_host_open("/dev_bdvd/test_atrac_standin_odd.wav", 44100));
    write_wav_parts(odd, 16, 8, 4, 1000, 1);   /* 8-bit PCM: not one this reads */
    assert(!atrac_host_open("/dev_bdvd/test_atrac_standin_odd.wav", 44100));
    write_wav_parts(odd, 16, 16, 4, 0, 0);   /* no data chunk */
    assert(!atrac_host_open("/dev_bdvd/test_atrac_standin_odd.wav", 44100));
    remove(odd);
    printf("WAVs: an odd fmt chunk read, a chunk past the end, 8-bit PCM and no data refused\n");

    cellAtracDeleteDecoder(H);
    free(once);
    free(twice);
    free(up);
    free(quiet);
    free(streamed);
    remove(wav);
    remove(half);
    puts("ok");
    return 0;
}

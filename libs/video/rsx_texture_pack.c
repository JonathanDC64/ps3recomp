/*
 * ps3recomp - a texture pack: bigger images, from a folder, in place of the title's textures (rsx_texture_pack.h)
 *
 * The folder is read once for its file names (a table of name -> path); a file itself is read when its texture
 * uploads, into one buffer the renderer copies from before the hook returns (rsx_texture_override.h). Everything
 * here runs on the renderer's thread: rsx_texture_pack_start from its start, the hook from its uploads. The one
 * exception is rsx_texture_pack_toggle (a port's key, from its window's thread): a flag the hook reads, and a count
 * the renderer reads once a frame.
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS   /* getenv, _wfopen */
#endif
#include "rsx_texture_pack.h"
#include "rsx_texture_override.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#define TP_K 0x9E3779B97F4A7C15ull

static uint64_t tp_mix(uint64_t x)
{
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

uint64_t rsx_texture_pack_hash(const void* data, size_t bytes)
{
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = (uint64_t)bytes * TP_K, place = TP_K;
    size_t i = 0;
    for (; i + 8 <= bytes; i += 8, place += TP_K) {
        uint64_t w;
        memcpy(&w, p + i, 8);   /* (little-endian hosts: every host ps3recomp builds for) */
        h += tp_mix(w + place);
    }
    if (i < bytes) {
        uint64_t w = 0;
        memcpy(&w, p + i, bytes - i);
        h += tp_mix(w + place);
    }
    return tp_mix(h ^ (uint64_t)bytes);
}

void rsx_texture_pack_name(char* out, size_t size, uint32_t width, uint32_t height, uint32_t fmt, uint64_t hash)
{
    snprintf(out, size, "%ux%u_%02x_%016llx.dds", width, height, fmt & 0x9Fu, (unsigned long long)hash);
}

/* ---- The table: a texture's key -> its file ---- */

typedef struct {
    uint64_t hash;
    uint32_t width, height, fmt;   /* fmt: the class */
    char* path;                    /* UTF-8, NULL: an empty row */
} TpEntry;

static TpEntry* s_tab;
static size_t s_cap, s_n;   /* s_cap a power of two, at least twice s_n */
static volatile long s_off;      /* rsx_texture_pack_toggle: the pack is open but not used */
static volatile long s_toggles;  /* rsx_texture_pack_epoch */
static FILE* s_log;
static unsigned long long s_asked, s_found, s_bad;

static size_t tp_slot(uint64_t hash, uint32_t w, uint32_t h, uint32_t fmt)
{
    return (size_t)tp_mix(hash ^ ((uint64_t)w << 40) ^ ((uint64_t)h << 16) ^ fmt) & (s_cap - 1);
}

static const TpEntry* tp_find(uint64_t hash, uint32_t w, uint32_t h, uint32_t fmt)
{
    if (!s_n) return NULL;
    for (size_t i = tp_slot(hash, w, h, fmt);; i = (i + 1) & (s_cap - 1)) {
        const TpEntry* e = &s_tab[i];
        if (!e->path) return NULL;
        if (e->hash == hash && e->width == w && e->height == h && e->fmt == fmt) return e;
    }
}

static int tp_add(uint64_t hash, uint32_t w, uint32_t h, uint32_t fmt, const char* path)
{
    if ((s_n + 1) * 2 > s_cap) {
        const size_t nc = s_cap ? s_cap * 2 : 4096;
        TpEntry* nt = (TpEntry*)calloc(nc, sizeof *nt);
        if (!nt) return 0;
        TpEntry* old = s_tab;
        const size_t oc = s_cap;
        s_tab = nt;
        s_cap = nc;
        for (size_t i = 0; i < oc; i++) {
            if (!old[i].path) continue;
            size_t j = tp_slot(old[i].hash, old[i].width, old[i].height, old[i].fmt);
            while (s_tab[j].path) j = (j + 1) & (s_cap - 1);
            s_tab[j] = old[i];
        }
        free(old);
    }
    size_t i = tp_slot(hash, w, h, fmt);
    for (; s_tab[i].path; i = (i + 1) & (s_cap - 1))
        if (s_tab[i].hash == hash && s_tab[i].width == w && s_tab[i].height == h && s_tab[i].fmt == fmt)
            return 1;   /* the same texture twice (two subfolders): the first one found stays */
    const size_t len = strlen(path);
    char* copy = (char*)malloc(len + 1);
    if (!copy) return 0;
    memcpy(copy, path, len + 1);
    s_tab[i].hash = hash;
    s_tab[i].width = w;
    s_tab[i].height = h;
    s_tab[i].fmt = fmt;
    s_tab[i].path = copy;
    s_n++;
    return 1;
}

static void tp_clear(void)
{
    for (size_t i = 0; i < s_cap; i++) free(s_tab[i].path);
    free(s_tab);
    s_tab = NULL;
    s_cap = s_n = 0;
}

/* A pack file's name -> its key; 0 for any other name. Exactly "<dec>x<dec>_<2 hex>_<16 hex>.dds", any case. */
static int tp_parse(const char* name, uint64_t* hash, uint32_t* w, uint32_t* h, uint32_t* fmt)
{
    const char* p = name;
    uint32_t v[2];
    for (int k = 0; k < 2; k++) {
        if (*p < '0' || *p > '9') return 0;
        uint64_t n = 0;
        while (*p >= '0' && *p <= '9') { n = n * 10 + (uint64_t)(*p++ - '0'); if (n > 65536) return 0; }
        v[k] = (uint32_t)n;
        if (*p++ != (k ? '_' : 'x')) return 0;
    }
    uint64_t hx[2] = {0, 0};
    const int digits[2] = {2, 16};
    for (int k = 0; k < 2; k++) {
        for (int d = 0; d < digits[k]; d++, p++) {
            const char c = *p;
            const int x = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                        : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (x < 0) return 0;
            hx[k] = hx[k] << 4 | (uint64_t)x;
        }
        if (k == 0 && *p++ != '_') return 0;
    }
    if (p[0] != '.' || (p[1] | 0x20) != 'd' || (p[2] | 0x20) != 'd' || (p[3] | 0x20) != 's' || p[4]) return 0;
    *w = v[0];
    *h = v[1];
    *fmt = (uint32_t)hx[0] & 0x9Fu;
    *hash = hx[1];
    return 1;
}

static void tp_scan(const char* dir, int depth)
{
    if (depth > 8) return;
    char path[4096];
#ifdef _WIN32
    wchar_t pat[4096];
    snprintf(path, sizeof path, "%s\\*", dir);
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, pat, (int)(sizeof pat / sizeof pat[0])) <= 0) return;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        char name[1024];
        if (WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, (int)sizeof name, NULL, NULL) <= 0) continue;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        snprintf(path, sizeof path, "%s\\%s", dir, name);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) tp_scan(path, depth + 1);
            continue;
        }
        uint64_t hash; uint32_t w, h, fmt;
        if (tp_parse(name, &hash, &w, &h, &fmt)) tp_add(hash, w, h, fmt, path);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
#else
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { tp_scan(path, depth + 1); continue; }   /* (a link to a folder: not followed) */
        if (S_ISLNK(st.st_mode) && stat(path, &st) != 0) continue;           /* (a link to a file: its target) */
        uint64_t hash; uint32_t w, h, fmt;
        if (S_ISREG(st.st_mode) && tp_parse(de->d_name, &hash, &w, &h, &fmt)) tp_add(hash, w, h, fmt, path);
    }
    closedir(d);
#endif
}

/* ---- A file ---- */

static uint8_t* s_buf;   /* the last file read: the renderer copies it before the hook returns */
static size_t s_buf_cap;

static size_t tp_read(const char* path)
{
    FILE* f = NULL;
#ifdef _WIN32
    wchar_t wide[4096];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, (int)(sizeof wide / sizeof wide[0])) > 0)
        f = _wfopen(wide, L"rb");
#else
    f = fopen(path, "rb");
#endif
    if (!f) return 0;
    size_t n = 0;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long e = ftell(f);
        if (e > 128 && e <= 512L * 1024 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
            if ((size_t)e > s_buf_cap) {
                uint8_t* nb = (uint8_t*)realloc(s_buf, (size_t)e);
                if (nb) { s_buf = nb; s_buf_cap = (size_t)e; }
            }
            if ((size_t)e <= s_buf_cap && fread(s_buf, 1, (size_t)e, f) == (size_t)e) n = (size_t)e;
        }
    }
    fclose(f);
    return n;
}

static uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* The DDS in s_buf (n bytes) -> *out; 0 when it isn't DXT1-5 of a usable size. */
static int tp_dds(size_t n, rsx_texture_override_image* out)
{
    const uint8_t* b = s_buf;
    if (n < 128 || memcmp(b, "DDS ", 4) || rd32(b + 4) != 124) return 0;
    const uint32_t flags = rd32(b + 8), h = rd32(b + 12), w = rd32(b + 16);
    uint32_t levels = (flags & 0x20000u) ? rd32(b + 28) : 1u;   /* DDSD_MIPMAPCOUNT */
    const uint32_t fourcc = rd32(b + 84);
    size_t at = 128;
    uint32_t format, block;
    if (!(rd32(b + 80) & 4u)) return 0;   /* DDPF_FOURCC */
    if (fourcc == 0x31545844u) { format = RSX_TEXTURE_OVERRIDE_BC1; block = 8; }         /* DXT1 */
    else if (fourcc == 0x33545844u) { format = RSX_TEXTURE_OVERRIDE_BC2; block = 16; }   /* DXT3 */
    else if (fourcc == 0x35545844u) { format = RSX_TEXTURE_OVERRIDE_BC3; block = 16; }   /* DXT5 */
    else if (fourcc == 0x30315844u && n >= 148) {                                        /* DX10 */
        const uint32_t dxgi = rd32(b + 128), dim = rd32(b + 132), arr = rd32(b + 140);
        if (dim != 3 || arr > 1) return 0;   /* a single 2D texture */
        if (dxgi == 71 || dxgi == 72) { format = RSX_TEXTURE_OVERRIDE_BC1; block = 8; }
        else if (dxgi == 74 || dxgi == 75) { format = RSX_TEXTURE_OVERRIDE_BC2; block = 16; }
        else if (dxgi == 77 || dxgi == 78) { format = RSX_TEXTURE_OVERRIDE_BC3; block = 16; }
        else return 0;
        at = 148;
    } else
        return 0;
    if (!w || !h || (w & 3u) || (h & 3u) || w > 16384 || h > 16384) return 0;
    if (!levels) levels = 1;
    /* As many whole levels as the file holds, down to 1x1 */
    uint32_t got = 0;
    size_t need = at;
    for (uint32_t l = 0, lw = w, lh = h; l < levels && l < 16; l++) {
        need += (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * block;
        if (need > n) break;
        got++;
        if (lw == 1 && lh == 1) break;
        if (lw > 1) lw >>= 1;
        if (lh > 1) lh >>= 1;
    }
    if (!got) return 0;
    out->rgba = b + at;
    out->width = w;
    out->height = h;
    out->levels = got;
    out->format = format;
    return 1;
}

/* ---- The hook ---- */

static int tp_ask(void* user, const uint8_t* guest, uint32_t bytes, uint32_t width, uint32_t height, uint32_t fmt,
                  rsx_texture_override_image* out)
{
    (void)user;
    const uint32_t cls = fmt & 0x9Fu;
    if (cls < 0x86u || cls > 0x88u || !bytes || s_off) return 0;   /* DXT1, DXT3, DXT5 only; switched off */
    const uint64_t hash = rsx_texture_pack_hash(guest, bytes);
    const TpEntry* e = tp_find(hash, width, height, cls);
    s_asked++;
    int ok = 0;
    if (e) {
        const size_t n = tp_read(e->path);
        ok = n && tp_dds(n, out);
        if (ok) s_found++;
        else if (s_bad++ < 8) fprintf(stderr, "[texpack] can't use %s (not DXT1-5, or a size that isn't a multiple of 4)\n", e->path);
    }
    if (s_log) {
        char name[64];
        rsx_texture_pack_name(name, sizeof name, width, height, cls, hash);
        fprintf(s_log, "%s %d\n", name, e ? 1 : 0);
        if (!(s_asked & 63)) fflush(s_log);
    }
    if (!(s_asked & 1023))
        fprintf(stderr, "[texpack] %llu textures asked, %llu from the pack\n", s_asked, s_found);
    return ok;
}

int rsx_texture_pack_open(const char* folder)
{
    rsx_texture_override_any(NULL, NULL);
    tp_clear();
    s_off = 0;
    if (!folder || !*folder) return 0;
    tp_scan(folder, 0);
    fprintf(stderr, "[texpack] %s: %zu textures\n", folder, s_n);
    const char* log = getenv("RSX_TEXTURE_PACK_LOG");
    if (log && *log && !s_log) {
#ifdef _WIN32
        wchar_t wide[4096];
        if (MultiByteToWideChar(CP_UTF8, 0, log, -1, wide, (int)(sizeof wide / sizeof wide[0])) > 0)
            s_log = _wfopen(wide, L"w");
#else
        s_log = fopen(log, "w");
#endif
    }
    if (s_n || s_log) rsx_texture_override_any(tp_ask, NULL);   /* (an empty pack with a log: to list a run's textures) */
    return (int)s_n;
}

int rsx_texture_pack_toggle(void)
{
    if (!s_n) return -1;
    const long off = !s_off;
    s_off = off;
#if defined(_MSC_VER)
    _InterlockedIncrement(&s_toggles);
#else
    __atomic_add_fetch(&s_toggles, 1, __ATOMIC_SEQ_CST);
#endif
    fprintf(stderr, "[texpack] %s\n", off ? "off: the game's own textures" : "on");
    return off ? 0 : 1;
}

uint32_t rsx_texture_pack_epoch(void)
{
    return (uint32_t)s_toggles;
}

void rsx_texture_pack_start(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char* folder = getenv("RSX_TEXTURE_PACK");
    if (folder && *folder) rsx_texture_pack_open(folder);
}

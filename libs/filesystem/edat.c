/* edat.c -- which file the filesystem layer opens in place of an NPD (EDAT/SDAT) file. See edat.h.
 *
 * The decryptor and its keys are in edat_decrypt.c, which a build with PS3RECOMP_NO_DECRYPT leaves out.
 */

#include "edat.h"
#include "ps3emu/vfs_pack.h"   /* the game folder may be a pack */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static SRWLOCK s_twin_lock = SRWLOCK_INIT;
#define TWIN_LOCK()   AcquireSRWLockExclusive(&s_twin_lock)
#define TWIN_UNLOCK() ReleaseSRWLockExclusive(&s_twin_lock)
#else
#include <dirent.h>
#include <pthread.h>
static pthread_mutex_t s_twin_lock = PTHREAD_MUTEX_INITIALIZER;
#define TWIN_LOCK()   pthread_mutex_lock(&s_twin_lock)
#define TWIN_UNLOCK() pthread_mutex_unlock(&s_twin_lock)
#endif

static uint64_t hdr_be64(const uint8_t* p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

int edat_is_npd(const char* host_path)
{
    FILE* f = ps3_vfs_fopen(host_path, "rb");
    if (!f) return 0;
    uint8_t m[4] = {0};
    size_t n = fread(m, 1, 4, f);
    fclose(f);
    return n == 4 && m[0] == 'N' && m[1] == 'P' && m[2] == 'D' && m[3] == 0;
}

#ifndef PS3RECOMP_NO_DECRYPT
static void make_dir(const char* path)
{
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0777);
#endif
}

/* The folder and each folder above it that is missing. */
static void make_dirs(const char* dir)
{
    char path[1024];
    if ((size_t)snprintf(path, sizeof path, "%s", dir) >= sizeof path) return;
    for (char* p = path + 1; *p; ++p) {
        if ((*p != '/' && *p != '\\') || p[-1] == ':') continue;   /* (not the root of C:\) */
        const char c = *p;
        *p = 0;
        make_dir(path);
        *p = c;
    }
    make_dir(path);
}

#endif

/* The plaintext's size, as the NPD file's header gives it. 0 if it cannot be read. */
static int edat_plain_size(const char* host_path, uint64_t* size)
{
    FILE* f = ps3_vfs_fopen(host_path, "rb");
    if (!f) return 0;
    uint8_t hdr[0x90];
    const size_t n = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    if (n != sizeof hdr) return 0;
    *size = hdr_be64(hdr + 0x88);
    return 1;
}

int edat_mod_plain_copy(const char* locked_path, char* buf, size_t cap)
{
    if (!locked_path || !buf || !cap) return 0;
    const size_t n = strlen(locked_path);
    if (n <= 5 || n - 5 >= cap) return 0;
    char ext[6];
    for (size_t i = 0; i < 5; ++i) ext[i] = (char)tolower((unsigned char)locked_path[n - 5 + i]);
    ext[5] = 0;
    if (strcmp(ext, ".sdat") != 0 && strcmp(ext, ".edat") != 0) return 0;
    uint64_t size;
    if (!edat_is_npd(locked_path) || !edat_plain_size(locked_path, &size)) return 0;
    memcpy(buf, locked_path, n - 5);
    buf[n - 5] = 0;
    struct stat st;
    if (stat(buf, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG || (uint64_t)st.st_size != size || edat_is_npd(buf)) {
        buf[0] = 0;
        return 0;
    }
    return 1;
}

/* Whether the regular file b has a's bytes, a being size long. */
static int same_bytes(const char* a, const char* b, uint64_t size)
{
    struct stat st;
    if (ps3_vfs_stat(b, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG || (uint64_t)st.st_size != size) return 0;
    enum { CHUNK = 65536 };
    uint8_t* buf = (uint8_t*)malloc(2 * CHUNK);   /* (not on the stack: any guest thread may open a file) */
    FILE* fa = buf ? ps3_vfs_fopen(a, "rb") : NULL;
    FILE* fb = fa ? ps3_vfs_fopen(b, "rb") : NULL;
    int same = fa && fb;
    while (same) {
        const size_t n = fread(buf, 1, CHUNK, fa);
        if (fread(buf + CHUNK, 1, CHUNK, fb) != n || memcmp(buf, buf + CHUNK, n) != 0) same = 0;
        if (n < CHUNK) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    free(buf);
    return same;
}

/* dir/name into buf when that file has mod_path's bytes. */
static int twin_in(const char* mod_path, uint64_t size, const char* dir, const char* name, char* buf, size_t cap)
{
    char p[1024];
    const int n = snprintf(p, sizeof p, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof p || (size_t)n >= cap || !same_bytes(mod_path, p, size)) return 0;
    memcpy(buf, p, (size_t)n + 1);
    return 1;
}

static int mod_game_twin_search(const char* mod_path, const char* game_path, uint64_t size, char* buf, size_t cap)
{
    if (strlen(game_path) < cap && same_bytes(mod_path, game_path, size)) {   /* (its own place first) */
        memcpy(buf, game_path, strlen(game_path) + 1);
        return 1;
    }
    const char* slash = strrchr(game_path, '/');
    const char* back = strrchr(game_path, '\\');
    if (back > slash) slash = back;
    char dir[1024];
    const size_t n = slash ? (size_t)(slash - game_path) : 0;
    if (!n || n >= sizeof dir) return 0;
    memcpy(dir, game_path, n);
    dir[n] = 0;
    int found = 0;
#ifdef _WIN32
    char pattern[1100];
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        const uint64_t fsize = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fsize == size)
            found = twin_in(mod_path, size, dir, fd.cFileName, buf, cap);
    } while (!found && FindNextFileA(h, &fd));
    FindClose(h);
#else
    if (ps3_vfs_pack_owns(dir)) {   /* the game's folder in the game pack */
        ps3_vfs_dir* pd = ps3_vfs_opendir(dir);
        const char* nm;
        if (!pd) return 0;
        while (!found && (nm = ps3_vfs_readdir(pd, NULL)) != NULL)
            if (nm[0] != '.') found = twin_in(mod_path, size, dir, nm, buf, cap);
        ps3_vfs_closedir(pd);
        return found;
    }
    DIR* d = opendir(dir);
    if (!d) return 0;
    for (struct dirent* e; !found && (e = readdir(d)) != NULL;)
        if (e->d_name[0] != '.') found = twin_in(mod_path, size, dir, e->d_name, buf, cap);
    closedir(d);
#endif
    return found;
}

/* When the file was last written, in the finest step the system gives (0 when it cannot say). */
static uint64_t file_mtime(const char* path, const struct stat* st)
{
#ifdef _WIN32
    (void)st;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) return 0;
    return ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
#elif defined(__APPLE__)
    (void)path;
    return (uint64_t)st->st_mtimespec.tv_sec * 1000000000u + (uint64_t)st->st_mtimespec.tv_nsec;
#else
    (void)path;
    return (uint64_t)st->st_mtim.tv_sec * 1000000000u + (uint64_t)st->st_mtim.tv_nsec;
#endif
}

/* The last answers of edat_mod_game_twin. A mod's locked file is opened and looked at over and over, and each answer
 * reads the whole file; so an answer is kept for as long as the mod file keeps its size and time, and the game file
 * asked about is the same. */
enum { TWIN_CACHE_N = 16, TWIN_PATH = 1024 };
static struct {
    int      used, found;
    uint64_t size, mtime;
    char     mod[TWIN_PATH], game[TWIN_PATH], twin[TWIN_PATH];
} s_twin_cache[TWIN_CACHE_N];
static unsigned s_twin_next;

int edat_mod_game_twin(const char* mod_path, const char* game_path, char* buf, size_t cap)
{
    if (!mod_path || !game_path || !buf || !cap) return 0;
    struct stat st;
    if (stat(mod_path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFREG) return 0;
    const uint64_t size = (uint64_t)st.st_size, mtime = file_mtime(mod_path, &st);
    const int keep = mtime && strlen(mod_path) < TWIN_PATH && strlen(game_path) < TWIN_PATH;   /* (else every time) */
    if (keep) {
        TWIN_LOCK();
        for (int i = 0; i < TWIN_CACHE_N; ++i) {
            if (!s_twin_cache[i].used || s_twin_cache[i].size != size || s_twin_cache[i].mtime != mtime ||
                strcmp(s_twin_cache[i].mod, mod_path) != 0 || strcmp(s_twin_cache[i].game, game_path) != 0)
                continue;
            int answer = s_twin_cache[i].found;
            const size_t n = strlen(s_twin_cache[i].twin);
            if (answer && n < cap) memcpy(buf, s_twin_cache[i].twin, n + 1);
            else if (answer) break;                       /* (no room for the name: look again) */
            TWIN_UNLOCK();
            return answer;
        }
        TWIN_UNLOCK();
    }
    if (!edat_is_npd(mod_path)) return 0;
    const int found = mod_game_twin_search(mod_path, game_path, size, buf, cap);
    if (keep && (!found || strlen(buf) < TWIN_PATH)) {
        TWIN_LOCK();
        const unsigned slot = s_twin_next++ % TWIN_CACHE_N;
        s_twin_cache[slot].used = 1;
        s_twin_cache[slot].found = found;
        s_twin_cache[slot].size = size;
        s_twin_cache[slot].mtime = mtime;
        snprintf(s_twin_cache[slot].mod, TWIN_PATH, "%s", mod_path);
        snprintf(s_twin_cache[slot].game, TWIN_PATH, "%s", game_path);
        snprintf(s_twin_cache[slot].twin, TWIN_PATH, "%s", found ? buf : "");
        TWIN_UNLOCK();
    }
    return found;
}

/* What follows `root` in host_path, or NULL when host_path is not below it. */
static const char* below_root(const char* host_path, const char* root)
{
    if (!root || !root[0]) return NULL;
    size_t n = strlen(root);
    while (n && (root[n - 1] == '/' || root[n - 1] == '\\')) --n;
    for (size_t i = 0; i < n; ++i) {                   /* (either separator; on Windows, either case) */
        int a = (unsigned char)host_path[i], b = (unsigned char)root[i];
        if (!a) return NULL;
        if (a == '\\') a = '/';
        if (b == '\\') b = '/';
#ifdef _WIN32
        a = tolower(a);
        b = tolower(b);
#endif
        if (a != b) return NULL;
    }
    if (host_path[n] != '/' && host_path[n] != '\\') return NULL;
    return host_path + n + 1;
}

/* The player's own decrypted copy of host_path, with PS3_EDAT_PLAIN=<folder>: the file at host_path's path below
 * PS3_VFS_ROOT in that folder, or, for a file of the game's update (PS3_VFS_UPDATE), below that folder's PS3_GAME,
 * named as RPCS3's Decrypt PS3 Binaries names its output ("<name>.unedat"), and only as long as the header says the
 * plaintext is (a copy of another size is not this file's). Then nothing is decrypted and nothing is written. Its
 * path goes into buf; 0 when there is none. */
static int edat_plain_copy(const char* host_path, char* buf, size_t cap)
{
    const char* plain = getenv("PS3_EDAT_PLAIN");
    if (!plain || !plain[0]) return 0;
    const char* rel = below_root(host_path, getenv("PS3_VFS_ROOT"));
    const char* game = "";
    if (!rel) {
        rel = below_root(host_path, getenv("PS3_VFS_UPDATE"));
        game = "PS3_GAME/";
    }
    if (!rel) return 0;
    const int len = snprintf(buf, cap, "%s/%s%s.unedat", plain, game, rel);
    if (len < 0 || (size_t)len >= cap) return 0;
    struct stat st;
    uint64_t size;
    return stat(buf, &st) == 0 && edat_plain_size(host_path, &size) && (uint64_t)st.st_size == size;
}

#ifndef PS3RECOMP_NO_DECRYPT
/* The decrypted copy's path for host_path. Beside it as "<name>.dec"; or, with PS3_EDAT_CACHE=<folder> (`dir`), in
 * that folder, so a game folder that must stay as it is (or cannot be written) is only read. There a copy is named
 * after its source's file name and a hash of the source's whole path (FNV-1a), so two sources of one name never share
 * a copy. snprintf's result. */
static int edat_cache_path(const char* host_path, const char* dir, char* buf, size_t cap)
{
    if (!dir) return snprintf(buf, cap, "%s.dec", host_path);
    uint64_t h = 1469598103934665603ull;
    const char* base = host_path;
    for (const char* p = host_path; *p; ++p) {
        h = (h ^ (unsigned char)*p) * 1099511628211ull;
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    return snprintf(buf, cap, "%s/%s.%016llx.dec", dir, base, (unsigned long long)h);
}
#endif

const char* edat_resolve(const char* host_path, char* buf, size_t cap)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* e = getenv("PS3_EDAT");
        enabled = (e && e[0] == '0') ? 0 : 1;
    }
    if (!enabled || !host_path || !edat_is_npd(host_path)) return host_path;
    if (edat_plain_copy(host_path, buf, cap)) return buf;

#ifdef PS3RECOMP_NO_DECRYPT
    fprintf(stderr, "[edat] %s is encrypted and PS3_EDAT_PLAIN has no decrypted copy of it; this build cannot decrypt\n",
            host_path);
    return host_path;
#else

    /* PS3_EDAT_CACHE=<folder>: the decrypted copies go there, not beside their sources (the game folder is only read). */
    const char* dir = getenv("PS3_EDAT_CACHE");
    if (dir && !dir[0]) dir = NULL;
    if (!dir && ps3_vfs_pack_owns(host_path)) {   /* a copy beside it would go below the game pack, which is only read */
        static int said;
        if (!said) {
            said = 1;
            fprintf(stderr, "[edat] %s is encrypted, in the game pack; without PS3_EDAT_PLAIN or PS3_EDAT_CACHE it is not decrypted\n", host_path);
        }
        return host_path;
    }
    const int n = edat_cache_path(host_path, dir, buf, cap);
    if (n < 0 || (size_t)n >= cap) return host_path;

    struct stat ss, ds;
    if (ps3_vfs_stat(host_path, &ss) == 0 && stat(buf, &ds) == 0 && ds.st_mtime >= ss.st_mtime)
        return buf;                                    /* cache still valid */
    if (dir) make_dirs(dir);                           /* (the first time it is needed) */

    if (edat_decrypt_file(host_path, buf) != 0) return host_path;
    return buf;
#endif
}

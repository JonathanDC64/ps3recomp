/* vfs_any_case.c -- a mod's file whatever the case of its folder and file names (ps3_vfs_find_any_case,
 * include/ps3emu/vfs_path.h). Mods are made on Windows, where "Menu/Foo.TPF" and "menu/foo.tpf" are one file; on
 * Linux and macOS (a case-sensitive volume) they are two, and the game names a file in one case.
 *
 * Each folder's listing is read once and kept, sorted, until the folder's modification time changes (and is read at
 * each use while the folder is that new), so a lookup is a stat of each folder on the way and a search in each
 * listing, not a directory read. Bounded: past a cap on the
 * folders or the names kept, the whole cache is dropped and read again as needed.
 */
#include "ps3emu/vfs_path.h"

#ifdef _WIN32

/* Windows file names are not case-sensitive: the exact path is all there is. */
int ps3_vfs_find_any_case(const char* path, size_t root_len, char* out, size_t cap)
{
    (void)path; (void)root_len; (void)out; (void)cap;
    return 0;
}

#else

#include <dirent.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define ANYCASE_MAX_DIRS  1024     /* folders kept */
#define ANYCASE_MAX_NAMES 262144   /* names kept, over all folders */

typedef struct {
    char*    path;      /* the folder, as found on disk */
    uint32_t hash;
    int64_t  mtime_s;   /* its modification time when listed */
    int64_t  mtime_ns;
    int      recent;    /* changed within the last seconds when listed: its time may not move on a next change */
    char**   names;     /* sorted by anycase_cmp */
    size_t   count;
} anycase_dir;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static anycase_dir*    s_dirs;
static size_t          s_dir_count, s_dir_cap, s_name_total;

static unsigned char anycase_lower(unsigned char c) { return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + 32) : c; }

/* ASCII case-insensitive order, ties (names that differ only in case) in byte order: one total order, so a search
 * for a name finds its exact match among the names it equals when folded, or else the first of them. */
static int anycase_cmp(const char* a, const char* b)
{
    for (const char *x = a, *y = b; ; x++, y++) {
        const unsigned char cx = anycase_lower((unsigned char)*x), cy = anycase_lower((unsigned char)*y);
        if (cx != cy) return cx < cy ? -1 : 1;
        if (!cx) break;
    }
    return strcmp(a, b);
}

static int anycase_qsort_cmp(const void* a, const void* b) { return anycase_cmp(*(char* const*)a, *(char* const*)b); }

static int anycase_fold_cmp(const char* a, const char* b)
{
    for (;; a++, b++) {
        const unsigned char ca = anycase_lower((unsigned char)*a), cb = anycase_lower((unsigned char)*b);
        if (ca != cb) return ca < cb ? -1 : 1;
        if (!ca) return 0;
    }
}

static uint32_t anycase_hash(const char* s)
{
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

static void anycase_free_dir(anycase_dir* d)
{
    for (size_t i = 0; i < d->count; i++) free(d->names[i]);
    free(d->names);
    free(d->path);
}

static void anycase_drop_all(void)
{
    for (size_t i = 0; i < s_dir_count; i++) anycase_free_dir(&s_dirs[i]);
    s_dir_count = 0;
    s_name_total = 0;
}

static void anycase_mtime(const struct stat* st, int64_t* s, int64_t* ns)
{
#ifdef __APPLE__
    *s = (int64_t)st->st_mtimespec.tv_sec;
    *ns = (int64_t)st->st_mtimespec.tv_nsec;
#else
    *s = (int64_t)st->st_mtim.tv_sec;
    *ns = (int64_t)st->st_mtim.tv_nsec;
#endif
}

/* A folder changed in the last few seconds may change again without its time moving (the file system's clock ticks
 * in milliseconds, or in 2 s on a FAT volume): its listing is read again at each use until it has been still that
 * long. A time in the future (a clock that disagrees, a copy that kept its times) is not recent: a change moves the
 * time to now, which the stat at each use sees, and the listing isn't read again at every use forever. */
static int anycase_recent(int64_t sec)
{
    const int64_t age = (int64_t)time(NULL) - sec;
    return age >= 0 && age < 3;
}

/* Reads folder `path` into d (names sorted); 0 when it can't be read. */
static int anycase_read(const char* path, anycase_dir* d)
{
    DIR* dir = opendir(path);
    if (!dir) return 0;
    size_t cap = 64;
    char** names = (char**)malloc(cap * sizeof *names);
    size_t count = 0;
    int ok = names != NULL;
    struct dirent* e;
    while (ok && (e = readdir(dir)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (count == cap) {
            char** grown = (char**)realloc(names, cap * 2 * sizeof *names);
            if (!grown) { ok = 0; break; }
            names = grown;
            cap *= 2;
        }
        const size_t len = strlen(e->d_name) + 1;
        names[count] = (char*)malloc(len);
        if (!names[count]) { ok = 0; break; }
        memcpy(names[count], e->d_name, len);
        count++;
    }
    closedir(dir);
    if (!ok) {
        for (size_t i = 0; i < count; i++) free(names[i]);
        free(names);
        return 0;
    }
    if (count > 1) qsort(names, count, sizeof *names, anycase_qsort_cmp);
    d->names = names;
    d->count = count;
    return 1;
}

/* The kept listing of folder `path` (read again when its modification time changed), or NULL when it can't be read.
 * Called with s_lock held; the pointer is good until the lock is released. */
static const anycase_dir* anycase_listing(const char* path)
{
    struct stat st;
    if (stat(path, &st) != 0 || (st.st_mode & S_IFMT) != S_IFDIR) return NULL;
    int64_t sec, ns;
    anycase_mtime(&st, &sec, &ns);
    const uint32_t h = anycase_hash(path);
    for (size_t i = 0; i < s_dir_count; i++) {
        anycase_dir* d = &s_dirs[i];
        if (d->hash != h || strcmp(d->path, path)) continue;
        if (d->mtime_s == sec && d->mtime_ns == ns && !d->recent) return d;
        /* Changed (or changed a moment before it was read): read it again, in place */
        anycase_dir fresh = *d;
        fresh.names = NULL;
        fresh.count = 0;
        fresh.path = NULL;
        if (!anycase_read(path, &fresh)) return NULL;
        s_name_total = s_name_total - d->count + fresh.count;
        for (size_t k = 0; k < d->count; k++) free(d->names[k]);
        free(d->names);
        d->names = fresh.names;
        d->count = fresh.count;
        d->mtime_s = sec;
        d->mtime_ns = ns;
        d->recent = anycase_recent(sec);
        return d;
    }
    anycase_dir fresh;
    memset(&fresh, 0, sizeof fresh);
    if (!anycase_read(path, &fresh)) return NULL;
    if (s_dir_count >= ANYCASE_MAX_DIRS || s_name_total + fresh.count > ANYCASE_MAX_NAMES) anycase_drop_all();
    if (s_dir_count == s_dir_cap) {
        const size_t cap = s_dir_cap ? s_dir_cap * 2 : 64;
        anycase_dir* grown = (anycase_dir*)realloc(s_dirs, cap * sizeof *grown);
        if (!grown) {
            for (size_t k = 0; k < fresh.count; k++) free(fresh.names[k]);
            free(fresh.names);
            return NULL;
        }
        s_dirs = grown;
        s_dir_cap = cap;
    }
    const size_t len = strlen(path) + 1;
    fresh.path = (char*)malloc(len);
    if (!fresh.path) {
        for (size_t k = 0; k < fresh.count; k++) free(fresh.names[k]);
        free(fresh.names);
        return NULL;
    }
    memcpy(fresh.path, path, len);
    fresh.hash = h;
    fresh.mtime_s = sec;
    fresh.mtime_ns = ns;
    fresh.recent = anycase_recent(sec);
    s_dirs[s_dir_count] = fresh;
    s_name_total += fresh.count;
    return &s_dirs[s_dir_count++];
}

/* The name in d that is `name` exactly, else the first that is `name` in another case; NULL when none. */
static const char* anycase_find(const anycase_dir* d, const char* name)
{
    size_t lo = 0, hi = d->count;   /* first name not below `name` when folded */
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (anycase_fold_cmp(d->names[mid], name) < 0) lo = mid + 1; else hi = mid;
    }
    const char* first = NULL;
    for (size_t i = lo; i < d->count && anycase_fold_cmp(d->names[i], name) == 0; i++) {
        if (!strcmp(d->names[i], name)) return d->names[i];
        if (!first) first = d->names[i];
    }
    return first;
}

int ps3_vfs_find_any_case(const char* path, size_t root_len, char* out, size_t cap)
{
    if (!path || !out || !cap || !root_len || root_len >= cap || strlen(path) < root_len || path[root_len] != '/')
        return 0;
    char cur[1024];
    if (root_len >= sizeof cur) return 0;
    memcpy(cur, path, root_len);
    cur[root_len] = 0;
    size_t len = root_len;
    int ok = 0;
    pthread_mutex_lock(&s_lock);
    const char* p = path + root_len;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) { ok = len > root_len; break; }   /* (nothing below the root: not a file) */
        const char* end = strchr(p, '/');
        const size_t n = end ? (size_t)(end - p) : strlen(p);
        char comp[256];
        if (n >= sizeof comp) break;
        memcpy(comp, p, n);
        comp[n] = 0;
        const anycase_dir* d = anycase_listing(cur);
        if (!d) break;
        const char* name = anycase_find(d, comp);
        if (!name) break;
        const size_t nl = strlen(name);
        if (len + 1 + nl >= sizeof cur) break;
        cur[len++] = '/';
        memcpy(cur + len, name, nl + 1);
        len += nl;
        p += n;
    }
    pthread_mutex_unlock(&s_lock);
    if (!ok) return 0;
    struct stat st;
    if (stat(cur, &st) != 0 || (st.st_mode & S_IFMT) == S_IFDIR) return 0;
    if (len >= cap) return 0;
    memcpy(out, cur, len + 1);
    return 1;
}

#endif

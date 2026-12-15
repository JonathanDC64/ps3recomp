/* vfs_pack.c -- the game pack read in place (include/ps3emu/vfs_pack.h).
 *
 * Format, version 1. Files game-1.pack ... game-N.pack in one folder; PS3_VFS_ROOT names part 1, part k has the same
 * name with its number. Every part starts with a 64-byte header, little-endian:
 *    0  "SBPACK01"        8  u32 version (1)     12  u32 part number (1-based)   16  u32 part count
 *   20  u32 entries (part 1 only)   24  u64 index offset (part 1)   32  u64 index size (part 1)
 *   40  24-byte stamp, the same in every part
 * The index (in part 1) is records sorted by the ASCII-lowercased name: u8 kind (0 file, 1 folder), u8 part, u16 name
 * length, u32 zero, u64 offset, u64 size, s64 mtime, then the name ('/' separators, relative to the game folder,
 * original case). Folders are listed. A file lies whole in one part.
 *
 * Each part is opened once and kept open; a read is a pread at the file's offset, so streams share the descriptors
 * and read on any thread.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include "ps3emu/vfs_pack.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

/* No pack on Windows: the calls are the plain ones. */
int ps3_vfs_pack_active(void) { return 0; }
int ps3_vfs_pack_owns(const char* path) { (void)path; return 0; }
FILE* ps3_vfs_fopen(const char* path, const char* mode) { return fopen(path, mode); }
int ps3_vfs_stat(const char* path, struct stat* st) { return stat(path, st); }
int ps3_vfs_fstat(FILE* f, struct stat* st) { return fstat(fileno(f), st); }
ps3_vfs_dir* ps3_vfs_opendir(const char* path) { (void)path; return NULL; }
const char* ps3_vfs_readdir(ps3_vfs_dir* d, int* is_dir) { (void)d; (void)is_dir; return NULL; }
void ps3_vfs_closedir(ps3_vfs_dir* d) { (void)d; }

void* ps3_vfs_read_all(const char* path, size_t* size)
{
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    unsigned char* buf = (unsigned char*)malloc(cap);
    while (buf) {
        size_t got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (n < cap) break;
        unsigned char* nb = (unsigned char*)realloc(buf, cap * 2);
        if (!nb) { free(buf); buf = NULL; break; }
        buf = nb; cap *= 2;
    }
    fclose(f);
    if (buf && size) *size = n;
    return buf;
}

#else

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>

#define PACK_MAGIC       "SBPACK01"
#define PACK_HEADER_SIZE 64
#define PACK_REC_SIZE    32
#define PACK_MAX_PARTS   255
#define PACK_PATH_MAX    4096

typedef struct {
    const char* name;      /* in the names arena, NUL-terminated */
    uint64_t    offset, size;
    int64_t     mtime;
    uint16_t    name_len;
    uint8_t     kind;      /* 0 file, 1 folder */
    uint8_t     part;      /* 1-based */
} pack_entry;

typedef struct pack_cookie {
    int                 fd;
    uint64_t            base, size, pos;
    const pack_entry*   e;
    FILE*               fp;
    struct pack_cookie* next;
} pack_cookie;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;   /* mounting, and the stream registry */
static int         s_state;            /* 0 not tried, 1 mounted, 2 refused (atomic) */
static char*       s_path;             /* part 1's path, as PS3_VFS_ROOT has it */
static size_t      s_path_len;
static int         s_fd[PACK_MAX_PARTS + 1];
static int         s_parts;
static pack_entry* s_ent;
static size_t      s_count, s_files;
static char*       s_names;
static pack_cookie* s_streams;

static uint32_t rd32(const unsigned char* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const unsigned char* p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static unsigned char lower(unsigned char c) { return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + 32) : c; }

/* Byte order of the ASCII-lowercased names (a is NUL-terminated, b has n bytes). */
static int name_cmp(const char* a, const char* b, size_t n)
{
    size_t i = 0;
    for (; i < n; i++) {
        const unsigned char ca = lower((unsigned char)a[i]), cb = lower((unsigned char)b[i]);
        if (!ca) return -1;
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return a[i] ? 1 : 0;
}

static int pread_all(int fd, void* buf, size_t n, uint64_t off)
{
    unsigned char* p = (unsigned char*)buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        p += r; n -= (size_t)r; off += (uint64_t)r;
    }
    return 0;
}

static void pack_unmount(void)
{
    for (int i = 1; i <= PACK_MAX_PARTS; i++) if (s_fd[i] > 0) { close(s_fd[i]); s_fd[i] = 0; }
    free(s_ent); free(s_names); free(s_path);
    s_ent = NULL; s_names = NULL; s_path = NULL;
    s_count = s_files = 0; s_path_len = 0; s_parts = 0;
}

static int pack_fail(const char* why)
{
    fprintf(stderr, "[vfs] pack refused: %s\n", why);
    pack_unmount();
    return 0;
}

/* Refused because part k ends before the last of its files: a copy that is not complete. */
static int pack_short(const char* root, size_t len, int k)
{
    const char* base = strrchr(root, '/');
    char name[64];
    base = base ? base + 1 : root;
    snprintf(name, sizeof name, "%s", base);
    if (k > 1 && len > 7 && memcmp(root + len - 7, "-1.pack", 7) == 0) {
        size_t n = strlen(name);
        if (n > 7) snprintf(name + n - 7, sizeof name - (n - 7), "-%d.pack", k);
    }
    fprintf(stderr, "[vfs] pack: %s is shorter than its files (copy not complete?)\n", name);
    pack_unmount();
    return 0;
}

/* Opens part k (its header checked against the stamp, once known); fills *size with the file's size. */
static int open_part(const char* path, int k, int count, unsigned char* stamp, int have_stamp, uint64_t* size,
                     unsigned char* hdr_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    unsigned char h[PACK_HEADER_SIZE];
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || pread_all(fd, h, sizeof h, 0) != 0) { close(fd); return -2; }
    if (memcmp(h, PACK_MAGIC, 8) != 0 || rd32(h + 8) != 1 || (int)rd32(h + 12) != k) { close(fd); return -2; }
    if (count && (int)rd32(h + 16) != count) { close(fd); return -2; }
    if (have_stamp && memcmp(h + 40, stamp, 24) != 0) { close(fd); return -2; }
    if (!have_stamp) memcpy(stamp, h + 40, 24);
    if (hdr_out) memcpy(hdr_out, h, sizeof h);
    *size = (uint64_t)st.st_size;
    s_fd[k] = fd;
    return 0;
}

static int pack_mount(const char* given)
{
    unsigned char hdr[PACK_HEADER_SIZE], stamp[24];
    uint64_t sizes[PACK_MAX_PARTS + 1];
    char rbuf[PACK_PATH_MAX];
    const char* root = rbuf;
    size_t len = strlen(given);
    struct stat st;

    if (len >= sizeof rbuf) return 0;
    memcpy(rbuf, given, len + 1);
    while (len > 1 && rbuf[len - 1] == '/') rbuf[--len] = 0;   /* (no trailing '/') */

    if (stat(root, &st) != 0 || !S_ISREG(st.st_mode)) return 0;            /* a folder: the plain game folder */
    {
        int fd = open(root, O_RDONLY | O_CLOEXEC);
        unsigned char m[8];
        if (fd < 0) return 0;
        int ok = pread_all(fd, m, 8, 0) == 0 && memcmp(m, PACK_MAGIC, 8) == 0;
        close(fd);
        if (!ok) return 0;                                                  /* a file that is not a pack */
    }
    s_path = (char*)malloc(len + 1);
    if (!s_path) return pack_fail("out of memory");
    memcpy(s_path, root, len + 1);
    s_path_len = len;

    int r = open_part(root, 1, 0, stamp, 0, &sizes[1], hdr);
    if (r != 0) return pack_fail("part 1 is not readable or its header is bad");
    const int parts = (int)rd32(hdr + 16);
    if (parts < 1 || parts > PACK_MAX_PARTS) return pack_fail("bad part count");
    s_parts = parts;
    if (parts > 1) {
        static const char suf[] = "-1.pack";
        if (len < sizeof suf - 1 || memcmp(root + len - (sizeof suf - 1), suf, sizeof suf - 1) != 0)
            return pack_fail("part 1 is not named like game-1.pack");
        char* p = (char*)malloc(len + 8);
        if (!p) return pack_fail("out of memory");
        for (int k = 2; k <= parts; k++) {
            memcpy(p, root, len - 6);
            snprintf(p + len - 6, 14, "%d.pack", k);
            r = open_part(p, k, parts, stamp, 1, &sizes[k], NULL);
            if (r != 0) { free(p); return pack_fail(r == -1 ? "a part is missing" : "a part does not match part 1"); }
        }
        free(p);
    }

    const uint32_t count = rd32(hdr + 20);
    const uint64_t ioff = rd64(hdr + 24), isize = rd64(hdr + 32);
    if (ioff < PACK_HEADER_SIZE || isize > sizes[1] || ioff > sizes[1] - isize || (uint64_t)count * PACK_REC_SIZE > isize)
        return pack_fail("bad index");
    unsigned char* idx = (unsigned char*)malloc(isize ? (size_t)isize : 1);
    s_names = (char*)malloc((size_t)isize + count + 1);
    s_ent = (pack_entry*)calloc(count ? count : 1, sizeof(pack_entry));
    if (!idx || !s_names || !s_ent) { free(idx); return pack_fail("out of memory"); }
    if (pread_all(s_fd[1], idx, (size_t)isize, ioff) != 0) { free(idx); return pack_fail("index is not readable"); }

    size_t pos = 0, np = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (isize - pos < PACK_REC_SIZE) { free(idx); return pack_fail("index is cut short"); }
        const unsigned char* q = idx + pos;
        pack_entry* e = &s_ent[i];
        e->kind = q[0]; e->part = q[1]; e->name_len = (uint16_t)(q[2] | q[3] << 8);
        e->offset = rd64(q + 8); e->size = rd64(q + 16); e->mtime = (int64_t)rd64(q + 24);
        pos += PACK_REC_SIZE;
        if (e->name_len == 0 || isize - pos < e->name_len || e->kind > 1) { free(idx); return pack_fail("bad index record"); }
        if (e->kind == 0) {
            if (e->part < 1 || e->part > parts || e->offset > sizes[e->part] || e->size > sizes[e->part] - e->offset) {
                const int k = e->part;
                free(idx); return pack_short(root, len, k < 1 || k > parts ? 1 : k);
            }
            s_files++;
        }
        memcpy(s_names + np, idx + pos, e->name_len);
        s_names[np + e->name_len] = 0;
        e->name = s_names + np;
        np += (size_t)e->name_len + 1;
        pos += e->name_len;
        if (i && name_cmp(s_ent[i - 1].name, e->name, e->name_len) > 0) { free(idx); return pack_fail("index is not sorted"); }
    }
    free(idx);
    s_count = count;
    fprintf(stderr, "[vfs] pack: %d parts, %zu files\n", parts, s_files);
    return 1;
}

int ps3_vfs_pack_active(void)
{
    int s = __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
    if (s) return s == 1;
    pthread_mutex_lock(&s_lock);
    s = s_state;
    if (!s) {
        const char* root = getenv("PS3_VFS_ROOT");
        if (!root || !*root) { pthread_mutex_unlock(&s_lock); return 0; }   /* (not set yet: ask again later) */
        s = pack_mount(root) ? 1 : 2;
        __atomic_store_n(&s_state, s, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&s_lock);
    return s == 1;
}

/* Unmounts, so the next call reads PS3_VFS_ROOT again (the test uses it; open streams must be closed first). */
void ps3_vfs_pack_reset(void);
void ps3_vfs_pack_reset(void)
{
    pthread_mutex_lock(&s_lock);
    pack_unmount();
    __atomic_store_n(&s_state, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lock);
}

int ps3_vfs_pack_owns(const char* path)
{
    if (!path || !ps3_vfs_pack_active()) return 0;
    return strncmp(path, s_path, s_path_len) == 0 && (path[s_path_len] == '/' || path[s_path_len] == 0);
}

/* ---- Lookup ------------------------------------------------------------- */

/* The name below the pack, cleaned: no empty or "." parts, ".." taking its predecessor. 0 when it climbs out. */
static int rel_name(const char* path, char* out, size_t cap)
{
    const char* p = path + s_path_len;
    size_t o = 0;
    while (*p) {
        while (*p == '/') p++;
        const char* b = p;
        while (*p && *p != '/') p++;
        size_t n = (size_t)(p - b);
        if (n == 0 || (n == 1 && *b == '.')) continue;
        if (n == 2 && b[0] == '.' && b[1] == '.') {
            if (!o) return 0;
            while (o && out[o - 1] != '/') o--;
            if (o) o--;
            continue;
        }
        if (o + n + 2 > cap) return 0;
        if (o) out[o++] = '/';
        memcpy(out + o, b, n);
        o += n;
    }
    out[o] = 0;
    return 1;
}

/* First entry whose name is >= key[0..n) (lowercased compare). */
static size_t lower_bound(const char* key, size_t n)
{
    size_t lo = 0, hi = s_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (name_cmp(s_ent[mid].name, key, n) < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static int has_prefix(const char* name, const char* key, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (lower((unsigned char)name[i]) != lower((unsigned char)key[i])) return 0;
    return 1;
}

/* The entry for an owned path: NULL with *root set when it is the pack itself (the root folder), else NULL and
 * errno ENOENT. */
static const pack_entry* lookup(const char* path, int* root)
{
    char rel[PACK_PATH_MAX];
    *root = 0;
    if (!rel_name(path, rel, sizeof rel)) { errno = ENOENT; return NULL; }
    size_t n = strlen(rel);
    if (!n) { *root = 1; return NULL; }
    size_t i = lower_bound(rel, n);
    if (i < s_count && s_ent[i].name_len == n && name_cmp(s_ent[i].name, rel, n) == 0) return &s_ent[i];
    errno = ENOENT;
    return NULL;
}

static void fill_stat(const pack_entry* e, int root, struct stat* st)
{
    memset(st, 0, sizeof *st);
    st->st_nlink = 1;
    if (root || (e && e->kind == 1)) {
        st->st_mode = S_IFDIR | 0555;
        if (e) st->st_mtime = (time_t)e->mtime;
    } else {
        st->st_mode = S_IFREG | 0444;
        st->st_size = (off_t)e->size;
        st->st_mtime = (time_t)e->mtime;
    }
}

int ps3_vfs_stat(const char* path, struct stat* st)
{
    if (!ps3_vfs_pack_owns(path)) return stat(path, st);
    int root;
    const pack_entry* e = lookup(path, &root);
    if (!e && !root) return -1;
    fill_stat(e, root, st);
    return 0;
}

/* ---- Streams ------------------------------------------------------------ */

static ssize_t read_cb_impl(pack_cookie* c, char* buf, size_t n)
{
    if (c->pos >= c->size) return 0;
    if (n > c->size - c->pos) n = (size_t)(c->size - c->pos);
    for (;;) {
        ssize_t r = pread(c->fd, buf, n, (off_t)(c->base + c->pos));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        c->pos += (uint64_t)r;
        return r;
    }
}

static int64_t seek_cb_impl(pack_cookie* c, int64_t off, int whence)
{
    int64_t base;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = (int64_t)c->pos;
    else if (whence == SEEK_END) base = (int64_t)c->size;
    else { errno = EINVAL; return -1; }
    if ((off > 0 && base > INT64_MAX - off) || (off < 0 && base < INT64_MIN - off)) { errno = EINVAL; return -1; }
    int64_t np = base + off;
    if (np < 0) { errno = EINVAL; return -1; }   /* (past the end is fine, as in a plain file: reads there give EOF) */
    c->pos = (uint64_t)np;
    return np;
}

static int close_cb_impl(pack_cookie* c)
{
    pthread_mutex_lock(&s_lock);
    for (pack_cookie** pp = &s_streams; *pp; pp = &(*pp)->next)
        if (*pp == c) { *pp = c->next; break; }
    pthread_mutex_unlock(&s_lock);
    free(c);
    return 0;
}

#if defined(__ANDROID__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
static int cb_read(void* c, char* b, int n) { return (int)read_cb_impl((pack_cookie*)c, b, n < 0 ? 0 : (size_t)n); }
static fpos_t cb_seek(void* c, fpos_t off, int w) { return (fpos_t)seek_cb_impl((pack_cookie*)c, (int64_t)off, w); }
static int cb_close(void* c) { return close_cb_impl((pack_cookie*)c); }
static FILE* open_cookie(pack_cookie* c) { return funopen(c, cb_read, NULL, cb_seek, cb_close); }
#else
static ssize_t cb_read(void* c, char* b, size_t n) { return read_cb_impl((pack_cookie*)c, b, n); }
static int cb_seek(void* c, off64_t* off, int w)
{
    int64_t r = seek_cb_impl((pack_cookie*)c, (int64_t)*off, w);
    if (r < 0) return -1;
    *off = (off64_t)r;
    return 0;
}
static int cb_close(void* c) { return close_cb_impl((pack_cookie*)c); }
static FILE* open_cookie(pack_cookie* c)
{
    cookie_io_functions_t fn;
    memset(&fn, 0, sizeof fn);
    fn.read = cb_read; fn.seek = cb_seek; fn.close = cb_close;
    return fopencookie(c, "r", fn);
}
#endif

FILE* ps3_vfs_fopen(const char* path, const char* mode)
{
    if (!ps3_vfs_pack_owns(path)) return fopen(path, mode);
    if (!mode || mode[0] != 'r' || strchr(mode, '+')) { errno = EROFS; return NULL; }
    int root;
    const pack_entry* e = lookup(path, &root);
    if (root || (e && e->kind == 1)) { errno = EISDIR; return NULL; }
    if (!e) return NULL;
    pack_cookie* c = (pack_cookie*)calloc(1, sizeof *c);
    if (!c) { errno = ENOMEM; return NULL; }
    c->fd = s_fd[e->part]; c->base = e->offset; c->size = e->size; c->e = e;
    FILE* f = open_cookie(c);
    if (!f) { free(c); return NULL; }
    setvbuf(f, NULL, _IOFBF, 64 * 1024);
    pthread_mutex_lock(&s_lock);
    c->fp = f;
    c->next = s_streams;
    s_streams = c;
    pthread_mutex_unlock(&s_lock);
    return f;
}

int ps3_vfs_fstat(FILE* f, struct stat* st)
{
    if (__atomic_load_n(&s_state, __ATOMIC_ACQUIRE) == 1) {
        pack_cookie* c;
        pthread_mutex_lock(&s_lock);
        for (c = s_streams; c && c->fp != f; c = c->next) {}
        if (c) fill_stat(c->e, 0, st);
        pthread_mutex_unlock(&s_lock);
        if (c) return 0;
    }
    return fstat(fileno(f), st);
}

void* ps3_vfs_read_all(const char* path, size_t* size)
{
    FILE* f = ps3_vfs_fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    struct stat st;
    if (ps3_vfs_fstat(f, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) cap = (size_t)st.st_size + 1;
    unsigned char* buf = (unsigned char*)malloc(cap);
    while (buf) {
        size_t got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (n < cap) break;
        unsigned char* nb = (unsigned char*)realloc(buf, cap * 2);
        if (!nb) { free(buf); buf = NULL; break; }
        buf = nb; cap *= 2;
    }
    if (buf && ferror(f)) { free(buf); buf = NULL; }
    fclose(f);
    if (buf && size) *size = n;
    return buf;
}

/* ---- Folders ------------------------------------------------------------ */

struct ps3_vfs_dir {
    DIR*    real;            /* not a pack folder */
    char*   path;            /* the real folder, for the stat of an entry whose type the system does not say */
    size_t  next, end;       /* pack: the entries to look at */
    size_t  plen;            /* pack: length of "<folder>/" in the names (0 for the root) */
};

ps3_vfs_dir* ps3_vfs_opendir(const char* path)
{
    ps3_vfs_dir* d = (ps3_vfs_dir*)calloc(1, sizeof *d);
    if (!d) { errno = ENOMEM; return NULL; }
    if (!ps3_vfs_pack_owns(path)) {
        d->real = opendir(path);
        d->path = strdup(path);
        if (!d->real || !d->path) { int e = errno; if (d->real) closedir(d->real); free(d->path); free(d); errno = e; return NULL; }
        return d;
    }
    int root;
    const pack_entry* e = lookup(path, &root);
    if (!e && !root) { free(d); return NULL; }
    if (e && e->kind != 1) { free(d); errno = ENOTDIR; return NULL; }
    if (root) { d->next = 0; d->end = s_count; d->plen = 0; }
    else {
        char key[PACK_PATH_MAX];
        size_t n = (size_t)e->name_len;
        memcpy(key, e->name, n);
        key[n++] = '/';
        d->plen = n;
        d->next = lower_bound(key, n);
        d->end = d->next;
        /* the names that start with "<folder>/" are the run from here */
        while (d->end < s_count && s_ent[d->end].name_len > n && has_prefix(s_ent[d->end].name, key, n)) d->end++;
    }
    return d;
}

const char* ps3_vfs_readdir(ps3_vfs_dir* d, int* is_dir)
{
    if (!d) return NULL;
    if (d->real) {
        struct dirent* de;
        while ((de = readdir(d->real)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            int dir = 0;
#ifdef DT_UNKNOWN
            if (de->d_type != DT_UNKNOWN) dir = de->d_type == DT_DIR;
            else
#endif
            {
                char full[PACK_PATH_MAX];
                struct stat st;
                snprintf(full, sizeof full, "%s/%s", d->path, de->d_name);
                dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
            }
            if (is_dir) *is_dir = dir;
            return de->d_name;
        }
        return NULL;
    }
    while (d->next < d->end) {
        const pack_entry* e = &s_ent[d->next++];
        const char* rest = e->name + d->plen;
        if (strchr(rest, '/')) continue;           /* deeper down */
        if (is_dir) *is_dir = e->kind == 1;
        return rest;
    }
    return NULL;
}

void ps3_vfs_closedir(ps3_vfs_dir* d)
{
    if (!d) return;
    if (d->real) closedir(d->real);
    free(d->path);
    free(d);
}

#endif

/*
 * test_vfs_pack - the game pack read in place (libs/filesystem/vfs_pack.c, include/ps3emu/vfs_pack.h). A small pack of
 * two parts is written in ./test_vfs_pack.tmp by a tiny writer that follows the format (nested and empty folders,
 * names in mixed case, a 0-byte file, a file on a 4096 boundary), then: mount, a name in any case, fread / fseek /
 * ftell / EOF, fstat, stat of files, folders and the root, a missing name, a write mode, a folder's children, a part
 * with another stamp or a missing part (not mounted), and a path outside the pack (the plain call). The folder is
 * removed when every check passes. Windows has no pack: the test only checks the calls pass through.
 *
 *   cc -std=gnu17 -Wall -Wextra -I include -o test_vfs_pack libs/filesystem/tests/test_vfs_pack.c
 *   clang-cl /nologo /D_CRT_SECURE_NO_WARNINGS /I include /Fe:test_vfs_pack.exe libs/filesystem/tests/test_vfs_pack.c
 */
#include "../vfs_pack.c"

#include <stdio.h>

static int g_fail = 0;

#define CHECK(cond)                                                            \
    do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
                        g_fail++; } } while (0)

#ifdef _WIN32

int main(void)
{
    FILE* f = fopen("test_vfs_pack.tmp", "wb");
    char buf[8] = { 0 };
    struct stat st;
    if (!f) { printf("FAIL: cannot write the test file\n"); return 1; }
    fputs("hello", f);
    fclose(f);
    CHECK(!ps3_vfs_pack_active());
    CHECK(!ps3_vfs_pack_owns("test_vfs_pack.tmp"));
    f = ps3_vfs_fopen("test_vfs_pack.tmp", "rb");
    CHECK(f && fread(buf, 1, 8, f) == 5 && !memcmp(buf, "hello", 5));
    if (f) { CHECK(ps3_vfs_fstat(f, &st) == 0 && st.st_size == 5); fclose(f); }
    CHECK(ps3_vfs_stat("test_vfs_pack.tmp", &st) == 0 && st.st_size == 5);
    CHECK(ps3_vfs_stat("test_vfs_pack.missing", &st) != 0);
    {
        size_t n = 0;
        void* all = ps3_vfs_read_all("test_vfs_pack.tmp", &n);
        CHECK(all && n == 5);
        free(all);
    }
    remove("test_vfs_pack.tmp");
    if (g_fail) { printf("test_vfs_pack: %d check(s) failed\n", g_fail); return 1; }
    printf("test_vfs_pack: passed on Windows (no pack there: the calls pass through)\n");
    return 0;
}

#else

#include <sys/stat.h>
#include <unistd.h>

#define TMP "test_vfs_pack.tmp"

typedef struct { const char* name; int kind; int part; const char* data; size_t len; } item;

static void put32(unsigned char* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static void put64(unsigned char* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i)); }

static int item_cmp(const void* a, const void* b)
{
    const char* x = ((const item*)a)->name;
    const char* y = ((const item*)b)->name;
    for (;; x++, y++) {
        unsigned char cx = lower((unsigned char)*x), cy = lower((unsigned char)*y);
        if (cx != cy) return cx < cy ? -1 : 1;
        if (!cx) return 0;
    }
}

static size_t align4k(size_t v) { return (v + 4095) & ~(size_t)4095; }

/* Writes TMP/game-1.pack and TMP/game-2.pack. `stamp2` is the second part's stamp byte, `with_part2` 0 leaves it out. */
static void write_pack(item* it, int n, int stamp2, int with_part2)
{
    qsort(it, (size_t)n, sizeof *it, item_cmp);
    unsigned char* part[3] = { NULL, NULL, NULL };
    size_t cur[3] = { 0, 4096, 4096 };
    size_t cap = 1 << 20;
    uint64_t off[64];
    part[1] = (unsigned char*)calloc(1, cap);
    part[2] = (unsigned char*)calloc(1, cap);
    for (int i = 0; i < n; i++) {
        if (it[i].kind) continue;
        int p = it[i].part;
        off[i] = cur[p];
        memcpy(part[p] + cur[p], it[i].data, it[i].len);
        cur[p] = align4k(cur[p] + it[i].len);
        if (!it[i].len) cur[p] = align4k(cur[p] + 1);   /* (an empty file still gets its own spot) */
    }
    size_t ip = cur[1], pos = ip;
    unsigned files = 0;
    for (int i = 0; i < n; i++) {
        unsigned char* r = part[1] + pos;
        size_t nl = strlen(it[i].name);
        r[0] = (unsigned char)it[i].kind;
        r[1] = (unsigned char)(it[i].kind ? 1 : it[i].part);
        r[2] = (unsigned char)(nl & 255); r[3] = (unsigned char)(nl >> 8);
        put64(r + 8, it[i].kind ? 0 : off[i]);
        put64(r + 16, it[i].kind ? 0 : it[i].len);
        put64(r + 24, 1700000000 + (uint64_t)i);
        memcpy(r + 32, it[i].name, nl);
        pos += 32 + nl;
        files += it[i].kind == 0;
    }
    (void)files;
    for (int k = 1; k <= 2; k++) {
        unsigned char* h = part[k];
        memcpy(h, "SBPACK01", 8);
        put32(h + 8, 1); put32(h + 12, (uint32_t)k); put32(h + 16, 2);
        if (k == 1) { put32(h + 20, (uint32_t)n); put64(h + 24, ip); put64(h + 32, pos - ip); }
        memset(h + 40, k == 2 ? stamp2 : 0x5A, 24);
    }
    mkdir(TMP, 0755);
    FILE* f = fopen(TMP "/game-1.pack", "wb");
    fwrite(part[1], 1, pos, f);
    fclose(f);
    remove(TMP "/game-2.pack");
    if (with_part2) {
        f = fopen(TMP "/game-2.pack", "wb");
        fwrite(part[2], 1, cur[2], f);
        fclose(f);
    }
    free(part[1]); free(part[2]);
}

static char g_big[4096];
static char g_movie[5000];

static void make_items(item* it, int* n)
{
    static const item base[] = {
        { "PS3_GAME", 1, 1, NULL, 0 },
        { "PS3_GAME/USRDIR", 1, 1, NULL, 0 },
        { "PS3_GAME/USRDIR/Movie", 1, 1, NULL, 0 },
        { "PS3_GAME/USRDIR/Empty", 1, 1, NULL, 0 },
        { "PS3_GAME/USRDIR/Movie/Intro.pam", 0, 2, g_movie, sizeof g_movie },
        { "PS3_GAME/USRDIR/EBOOT.BIN", 0, 1, "0123456789", 10 },
        { "PS3_GAME/USRDIR/Big.bin", 0, 1, g_big, sizeof g_big },
        { "PS3_GAME/PARAM.SFO", 0, 1, "", 0 },
        { "PS3_GAME/ICON0.PNG", 0, 1, "png", 3 },
    };
    *n = (int)(sizeof base / sizeof base[0]);
    memcpy(it, base, sizeof base);
}

static void use_pack(const char* path)
{
    ps3_vfs_pack_reset();
    setenv("PS3_VFS_ROOT", path, 1);
}

static int listing_has(const char* dir, const char* const* want, int nwant, const int* want_dir)
{
    ps3_vfs_dir* d = ps3_vfs_opendir(dir);
    int seen = 0, bad = 0, isd;
    const char* nm;
    if (!d) return 0;
    while ((nm = ps3_vfs_readdir(d, &isd)) != NULL) {
        int hit = 0;
        for (int i = 0; i < nwant; i++)
            if (!strcmp(nm, want[i])) { hit = 1; seen++; if (isd != want_dir[i]) bad = 1; }
        if (!hit) bad = 1;
    }
    ps3_vfs_closedir(d);
    return seen == nwant && !bad;
}

static unsigned char* slurp(const char* path, size_t* n)
{
    FILE* f = fopen(path, "rb");
    unsigned char* b;
    long sz;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
    b = (unsigned char*)malloc((size_t)sz + 1);
    *n = fread(b, 1, (size_t)sz, f);
    fclose(f);
    return b;
}

/* A valid pack with one thing broken in part 1: it must not mount. */
static void check_broken(int mode)
{
    item it[16];
    int n;
    size_t sz = 0;
    make_items(it, &n);
    write_pack(it, n, 0x5A, 1);
    unsigned char* b = slurp(TMP "/game-1.pack", &sz);
    const uint64_t ioff = rd64(b + 24), isize = rd64(b + 32);
    unsigned char* rec0 = b + ioff;
    unsigned char* filerec = rec0;
    for (uint32_t i = 0; i < rd32(b + 20) && filerec[0] != 0; i++) filerec += 32 + (filerec[2] | filerec[3] << 8);
    switch (mode) {
    case 0: sz = 30; break;                                   /* a cut header */
    case 1: sz = (size_t)(ioff + isize / 2); break;           /* a cut index */
    case 2: rec0[2] = 0xFF; rec0[3] = 0xFF; break;            /* a name longer than the index */
    case 3: rec0[2] = 0; rec0[3] = 0; break;                  /* an empty name */
    case 4: rec0[0] = 2; break;                               /* kind 2 */
    case 5: rec0[32] = 'z'; break;                            /* not sorted */
    case 6: put64(filerec + 16, (uint64_t)1 << 40); break;    /* a file beyond its part */
    case 7: put32(b + 20, 1000000); break;                    /* more entries than the index holds */
    case 8: put32(b + 16, 0); break;                          /* no parts */
    case 9: put32(b + 16, 256); break;                        /* too many parts */
    }
    FILE* f = fopen(TMP "/game-1.pack", "wb");
    fwrite(b, 1, sz, f);
    fclose(f);
    free(b);
    use_pack(TMP "/game-1.pack");
    if (ps3_vfs_pack_active() != 0) { printf("FAIL: broken pack %d mounted\n", mode); g_fail++; }
    CHECK(!ps3_vfs_pack_owns(TMP "/game-1.pack/PS3_GAME"));
}

static volatile int g_go;
static int g_first[8];
static int g_read_bad;

static void* first_call_thread(void* arg)
{
    while (!g_go) {}
    g_first[(intptr_t)arg] = ps3_vfs_pack_active();
    return NULL;
}

static void* read_thread(void* arg)
{
    const int which = (int)(intptr_t)arg;
    const char* path = which ? TMP "/game-1.pack/PS3_GAME/USRDIR/Movie/Intro.pam" : TMP "/game-1.pack/PS3_GAME/USRDIR/Big.bin";
    const char* want = which ? g_movie : g_big;
    const size_t len = which ? sizeof g_movie : sizeof g_big;
    char buf[8192];
    for (int i = 0; i < 300; i++) {
        FILE* f = ps3_vfs_fopen(path, "rb");
        if (!f || fread(buf, 1, len, f) != len || memcmp(buf, want, len) != 0) g_read_bad++;
        if (f && (fseek(f, 7, SEEK_SET) != 0 || fgetc(f) != (unsigned char)want[7])) g_read_bad++;
        if (f) fclose(f);
    }
    return NULL;
}

int main(void)
{
    item it[16];
    int n;
    char buf[8192];
    struct stat st;
    for (size_t i = 0; i < sizeof g_big; i++) g_big[i] = (char)('a' + i % 26);
    for (size_t i = 0; i < sizeof g_movie; i++) g_movie[i] = (char)('A' + i % 23);

    make_items(it, &n);
    write_pack(it, n, 0x5A, 1);
    use_pack(TMP "/game-1.pack");
    CHECK(ps3_vfs_pack_active() == 1);
    CHECK(ps3_vfs_pack_owns(TMP "/game-1.pack"));
    CHECK(ps3_vfs_pack_owns(TMP "/game-1.pack/PS3_GAME/x"));
    CHECK(!ps3_vfs_pack_owns(TMP "/game-1.packs"));
    CHECK(!ps3_vfs_pack_owns(TMP "/game-2.pack"));
    CHECK(!ps3_vfs_pack_owns(TMP));

    /* a name in any case, odd separators */
    FILE* f = ps3_vfs_fopen(TMP "/game-1.pack/ps3_game/usrdir/eboot.bin", "rb");
    CHECK(f != NULL);
    if (f) {
        CHECK(fread(buf, 1, 4, f) == 4 && !memcmp(buf, "0123", 4));
        CHECK(ftell(f) == 4);
        CHECK(fseek(f, -2, SEEK_END) == 0 && ftell(f) == 8);
        CHECK(fread(buf, 1, 8, f) == 2 && !memcmp(buf, "89", 2));
        CHECK(feof(f));
        CHECK(fseek(f, 3, SEEK_SET) == 0 && fgetc(f) == '3');
        CHECK(fseek(f, 1, SEEK_CUR) == 0 && fgetc(f) == '5');
        CHECK(fseek(f, 10 + 100, SEEK_SET) == 0 && ftell(f) == 110);   /* past the end */
        CHECK(fread(buf, 1, 4, f) == 0 && feof(f));
        clearerr(f);
        CHECK(fseek(f, 0, SEEK_END) == 0 && fseek(f, 100, SEEK_CUR) == 0 && ftell(f) == 110);
        CHECK(fseek(f, -1, SEEK_SET) != 0);
        CHECK(ps3_vfs_fstat(f, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 10);
        fclose(f);
    }
    f = ps3_vfs_fopen(TMP "/game-1.pack//PS3_GAME/./USRDIR/Movie/../Movie/INTRO.PAM", "rb");
    CHECK(f != NULL);
    if (f) {   /* in part 2, read across the stream's buffer */
        CHECK(fread(buf, 1, sizeof g_movie, f) == sizeof g_movie && !memcmp(buf, g_movie, sizeof g_movie));
        CHECK(fgetc(f) == EOF);
        CHECK(fseek(f, 4090, SEEK_SET) == 0 && fread(buf, 1, 20, f) == 20 && !memcmp(buf, g_movie + 4090, 20));
        fclose(f);
    }
    f = ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/USRDIR/Big.bin", "rb");
    CHECK(f != NULL);
    if (f) {   /* the file starts on a 4096 boundary and ends on the next one */
        CHECK(fread(buf, 1, 5000, f) == sizeof g_big && !memcmp(buf, g_big, sizeof g_big));
        CHECK(fgetc(f) == EOF);
        fclose(f);
    }
    f = ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/PARAM.SFO", "rb");
    CHECK(f != NULL);
    if (f) { CHECK(fgetc(f) == EOF); CHECK(ps3_vfs_fstat(f, &st) == 0 && st.st_size == 0); fclose(f); }

    /* stat */
    CHECK(ps3_vfs_stat(TMP "/game-1.pack/PS3_GAME/ICON0.png", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 3 &&
          (st.st_mode & 0222) == 0 && st.st_nlink == 1 && st.st_mtime >= 1700000000);
    CHECK(ps3_vfs_stat(TMP "/game-1.pack/ps3_game/usrdir/", &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(ps3_vfs_stat(TMP "/game-1.pack/PS3_GAME/USRDIR/Empty", &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(ps3_vfs_stat(TMP "/game-1.pack", &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(ps3_vfs_stat(TMP "/game-1.pack/", &st) == 0 && S_ISDIR(st.st_mode));

    /* missing, folder, write mode */
    errno = 0;
    CHECK(ps3_vfs_stat(TMP "/game-1.pack/PS3_GAME/nope", &st) != 0 && errno == ENOENT);
    errno = 0;
    CHECK(ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/nope", "rb") == NULL && errno == ENOENT);
    errno = 0;
    CHECK(ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/USRDIR", "rb") == NULL && errno == EISDIR);
    errno = 0;
    CHECK(ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/PARAM.SFO", "wb") == NULL && errno == EROFS);
    errno = 0;
    CHECK(ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/PARAM.SFO", "r+") == NULL && errno == EROFS);
    CHECK(ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/../../x", "rb") == NULL);

    /* folders */
    {
        const char* root_want[] = { "PS3_GAME" };
        const int root_dir[] = { 1 };
        const char* game_want[] = { "USRDIR", "PARAM.SFO", "ICON0.PNG" };
        const int game_dir[] = { 1, 0, 0 };
        const char* usr_want[] = { "Movie", "Empty", "EBOOT.BIN", "Big.bin" };
        const int usr_dir[] = { 1, 1, 0, 0 };
        CHECK(listing_has(TMP "/game-1.pack", root_want, 1, root_dir));
        CHECK(listing_has(TMP "/game-1.pack/ps3_game", game_want, 3, game_dir));
        CHECK(listing_has(TMP "/game-1.pack/PS3_GAME/USRDIR", usr_want, 4, usr_dir));
        CHECK(listing_has(TMP "/game-1.pack/PS3_GAME/USRDIR/Empty", NULL, 0, NULL));
        CHECK(ps3_vfs_opendir(TMP "/game-1.pack/PS3_GAME/ICON0.PNG") == NULL);
        CHECK(ps3_vfs_opendir(TMP "/game-1.pack/PS3_GAME/none") == NULL);
    }

    /* the whole file */
    {
        size_t sz = 0;
        void* all = ps3_vfs_read_all(TMP "/game-1.pack/PS3_GAME/USRDIR/Movie/Intro.pam", &sz);
        CHECK(all && sz == sizeof g_movie && !memcmp(all, g_movie, sz));
        free(all);
        all = ps3_vfs_read_all(TMP "/game-1.pack/PS3_GAME/PARAM.SFO", &sz);
        CHECK(all && sz == 0);
        free(all);
        CHECK(ps3_vfs_read_all(TMP "/game-1.pack/PS3_GAME/nope", &sz) == NULL);
    }

    /* paths outside the pack pass through */
    {
        FILE* w = fopen(TMP "/plain.txt", "wb");
        if (w) { fputs("plain", w); fclose(w); }
        mkdir(TMP "/plaindir", 0755);
        CHECK(!ps3_vfs_pack_owns(TMP "/plain.txt"));
        f = ps3_vfs_fopen(TMP "/plain.txt", "rb");
        CHECK(f && fread(buf, 1, 8, f) == 5 && !memcmp(buf, "plain", 5));
        if (f) { CHECK(ps3_vfs_fstat(f, &st) == 0 && st.st_size == 5); fclose(f); }
        CHECK(ps3_vfs_stat(TMP "/plain.txt", &st) == 0 && st.st_size == 5);
        CHECK(ps3_vfs_stat(TMP "/plain.nope", &st) != 0 && errno == ENOENT);
        const char* want[] = { "plain.txt", "plaindir", "game-1.pack", "game-2.pack" };
        const int wd[] = { 0, 1, 0, 0 };
        CHECK(listing_has(TMP, want, 4, wd));
    }

    /* a folder as the root, and no root: no pack */
    use_pack(TMP);
    CHECK(ps3_vfs_pack_active() == 0 && !ps3_vfs_pack_owns(TMP "/plain.txt"));
    f = ps3_vfs_fopen(TMP "/plain.txt", "rb");
    CHECK(f != NULL);
    if (f) fclose(f);
    ps3_vfs_pack_reset();
    unsetenv("PS3_VFS_ROOT");
    CHECK(ps3_vfs_pack_active() == 0);
    use_pack(TMP "/plain.txt");   /* a file that is not a pack */
    CHECK(ps3_vfs_pack_active() == 0);

    /* a part with another stamp, a missing part */
    make_items(it, &n);
    write_pack(it, n, 0x33, 1);
    use_pack(TMP "/game-1.pack");
    CHECK(ps3_vfs_pack_active() == 0);
    CHECK(!ps3_vfs_pack_owns(TMP "/game-1.pack/PS3_GAME"));
    make_items(it, &n);
    write_pack(it, n, 0x5A, 0);
    use_pack(TMP "/game-1.pack");
    CHECK(ps3_vfs_pack_active() == 0);
    /* a part cut short (a copy that is not complete) */
    make_items(it, &n);
    write_pack(it, n, 0x5A, 1);
    CHECK(truncate(TMP "/game-2.pack", 4096 + 100) == 0);
    use_pack(TMP "/game-1.pack");
    CHECK(ps3_vfs_pack_active() == 0);
    make_items(it, &n);
    write_pack(it, n, 0x5A, 1);
    use_pack(TMP "/game-1.pack");
    CHECK(ps3_vfs_pack_active() == 1);

    /* malformed packs: no crash, not mounted */
    for (int m = 0; m < 10; m++) check_broken(m);

    /* names around '/' in the sort: a, a-b, a.txt, a/b */
    {
        item s[4] = { { "a/b", 0, 1, "zzz", 3 }, { "a.txt", 0, 1, "x", 1 }, { "a", 1, 1, NULL, 0 }, { "a-b", 0, 1, "yy", 2 } };
        const char* root_want[] = { "a", "a.txt", "a-b" };
        const int root_dir[] = { 1, 0, 0 };
        const char* a_want[] = { "b" };
        const int a_dir[] = { 0 };
        write_pack(s, 4, 0x5A, 1);
        use_pack(TMP "/game-1.pack");
        CHECK(ps3_vfs_pack_active() == 1);
        CHECK(listing_has(TMP "/game-1.pack", root_want, 3, root_dir));
        CHECK(listing_has(TMP "/game-1.pack/A", a_want, 1, a_dir));
        f = ps3_vfs_fopen(TMP "/game-1.pack/a-b", "rb");
        CHECK(f && fread(buf, 1, 8, f) == 2 && !memcmp(buf, "yy", 2));
        if (f) fclose(f);
        f = ps3_vfs_fopen(TMP "/game-1.pack/a/B", "rb");
        CHECK(f && fread(buf, 1, 8, f) == 3 && !memcmp(buf, "zzz", 3));
        if (f) fclose(f);
        f = ps3_vfs_fopen(TMP "/game-1.pack/a.TXT", "rb");
        CHECK(f && fread(buf, 1, 8, f) == 1 && buf[0] == 'x');
        if (f) fclose(f);
        CHECK(ps3_vfs_stat(TMP "/game-1.pack/a", &st) == 0 && S_ISDIR(st.st_mode));
    }

    /* a closed pack stream leaves no registry entry: a plain FILE* (maybe at the same address) is fstat'ed plainly */
    make_items(it, &n);
    write_pack(it, n, 0x5A, 1);
    use_pack(TMP "/game-1.pack");
    CHECK(ps3_vfs_pack_active() == 1);
    f = ps3_vfs_fopen(TMP "/game-1.pack/PS3_GAME/ICON0.PNG", "rb");
    CHECK(f != NULL);
    if (f) fclose(f);
    CHECK(s_streams == NULL);
    {
        FILE* w = fopen(TMP "/plain.txt", "wb");
        if (w) { fputs("plain", w); fclose(w); }
        f = fopen(TMP "/plain.txt", "rb");
        CHECK(f && ps3_vfs_fstat(f, &st) == 0 && st.st_size == 5);
        if (f) fclose(f);
    }

    /* two threads reading two streams of the pack at once */
    {
        pthread_t th[2];
        for (intptr_t i = 0; i < 2; i++) pthread_create(&th[i], NULL, read_thread, (void*)i);
        for (int i = 0; i < 2; i++) pthread_join(th[i], NULL);
        CHECK(g_read_bad == 0);
        CHECK(s_streams == NULL);
    }

    /* concurrent first calls mount once, all see it */
    {
        pthread_t th[8];
        ps3_vfs_pack_reset();
        g_go = 0;
        for (intptr_t i = 0; i < 8; i++) { g_first[i] = -1; pthread_create(&th[i], NULL, first_call_thread, (void*)i); }
        g_go = 1;
        for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
        for (int i = 0; i < 8; i++) CHECK(g_first[i] == 1);
    }

    /* PS3_VFS_ROOT not set at the first call: not latched as refused */
    ps3_vfs_pack_reset();
    unsetenv("PS3_VFS_ROOT");
    CHECK(ps3_vfs_pack_active() == 0);
    setenv("PS3_VFS_ROOT", TMP "/game-1.pack/", 1);   /* (a trailing '/' is dropped) */
    CHECK(ps3_vfs_pack_active() == 1);
    CHECK(ps3_vfs_pack_owns(TMP "/game-1.pack/PS3_GAME"));

    ps3_vfs_pack_reset();
    if (g_fail) { printf("test_vfs_pack: %d check(s) failed (files kept in " TMP ")\n", g_fail); return 1; }
    remove(TMP "/game-1.pack"); remove(TMP "/game-2.pack"); remove(TMP "/plain.txt"); rmdir(TMP "/plaindir");
    rmdir(TMP);
    printf("test_vfs_pack: all checks passed\n");
    return 0;
}

#endif

/*
 * test_vfs_any_case - a mod's file whatever the case of its folder and file names (ps3_vfs_find_any_case,
 * libs/filesystem/vfs_any_case.c): the exact name first, else the same name in any case; the mod folder as given;
 * a folder is not a file; a file added or removed after a lookup is seen (the listing is kept until the folder's
 * modification time changes). The made-up mod is built in ./test_vfs_any_case.tmp, removed when every check passes.
 * Windows has nothing to find (its names are not case-sensitive): the test only says so.
 *
 *   cc -std=gnu17 -Wall -Wextra -I include -o test_vfs_any_case libs/filesystem/tests/test_vfs_any_case.c
 *   clang-cl /nologo /D_CRT_SECURE_NO_WARNINGS /I include /Fe:test_vfs_any_case.exe libs/filesystem/tests/test_vfs_any_case.c
 */
#include "../vfs_any_case.c"

#include <stdio.h>

#ifdef _WIN32

int main(void)
{
    char out[64];
    if (ps3_vfs_find_any_case("Mod/a", 3, out, sizeof out)) { printf("FAIL: found something on Windows\n"); return 1; }
    printf("test_vfs_any_case: skipped on Windows (names are not case-sensitive there)\n");
    return 0;
}

#else

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fail = 0;

#define CHECK(cond)                                                            \
    do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
                        g_fail++; } } while (0)

#define TMP "test_vfs_any_case.tmp"
#define MOD TMP "/Mod"

static void make_dir(const char* p) { mkdir(p, 0755); }

static void make_file(const char* p)
{
    FILE* f = fopen(p, "wb");
    if (f) { fputs("x", f); fclose(f); }
}

/* A folder's modification time set outright, so a change is seen whatever the clock's grain */
static void set_mtime(const char* p, long sec)
{
    struct timespec ts[2];
    ts[0].tv_sec = sec; ts[0].tv_nsec = 0;
    ts[1] = ts[0];
    utimensat(AT_FDCWD, p, ts, 0);
}

/* 1 when `path` (the mod's folder is its first root_len characters) is found, as `want` */
static int finds(const char* path, size_t root_len, const char* want)
{
    char out[512];
    memset(out, 'z', sizeof out);
    const int r = ps3_vfs_find_any_case(path, root_len, out, sizeof out);
    if (r && strcmp(out, want)) { printf("  %s -> %s, want %s\n", path, out, want); return 0; }
    if (!r) printf("  %s -> not found, want %s\n", path, want);
    return r;
}

static int misses(const char* path, size_t root_len)
{
    char out[512];
    const int r = ps3_vfs_find_any_case(path, root_len, out, sizeof out);
    if (r) printf("  %s -> %s, want not found\n", path, out);
    return !r;
}

static void cleanup(void)
{
    static const char* const files[] = {
        MOD "/Menu/Foo.TPF", MOD "/Menu/New.TPF", MOD "/movie/Intro.WEBM", MOD "/movie/Late.WEBM", MOD "/amb/x.dat", MOD "/amb/X.DAT", NULL};
    static const char* const dirs[] = {
        MOD "/Menu/Sub", MOD "/Menu", MOD "/movie", MOD "/amb", MOD, TMP, NULL};
    for (int i = 0; files[i]; i++) unlink(files[i]);
    for (int i = 0; dirs[i]; i++) rmdir(dirs[i]);
}

int main(void)
{
    cleanup();
    make_dir(TMP); make_dir(MOD);
    make_dir(MOD "/Menu"); make_dir(MOD "/Menu/Sub"); make_dir(MOD "/movie"); make_dir(MOD "/amb");
    make_file(MOD "/Menu/Foo.TPF");
    make_file(MOD "/movie/Intro.WEBM");
    make_file(MOD "/amb/x.dat");
    /* A volume that is not case-sensitive (a Mac's default) holds one file for both spellings */
    make_file(MOD "/amb/X.DAT");
    struct stat st;
    const int sensitive = stat(MOD "/AMB/X.dat", &st) != 0;
    const size_t root = strlen(MOD);

    /* The exact path */
    CHECK(finds(MOD "/Menu/Foo.TPF", root, MOD "/Menu/Foo.TPF"));
    /* Wrong case in the folders and the file: the spelling on disk */
    CHECK(finds(MOD "/menu/foo.tpf", root, MOD "/Menu/Foo.TPF"));
    CHECK(finds(MOD "/MENU/FOO.TPF", root, MOD "/Menu/Foo.TPF"));
    CHECK(finds(MOD "/MOVIE/INTRO.webm", root, MOD "/movie/Intro.WEBM"));
    CHECK(finds(MOD "/movie/intro.webm", root, MOD "/movie/Intro.WEBM"));
    /* A doubled or trailing '/' */
    CHECK(finds(MOD "//menu//foo.tpf", root, MOD "/Menu/Foo.TPF"));
    /* Not there: a file, a folder on the way, a name that is only a prefix of one */
    CHECK(misses(MOD "/menu/nope.tpf", root));
    CHECK(misses(MOD "/nodir/foo.tpf", root));
    CHECK(misses(MOD "/menu/foo.tp", root));
    CHECK(misses(MOD "/menu/foo.tpfx", root));
    CHECK(misses(MOD "/menu/foo.tpf/more", root));   /* (a file on the way) */
    CHECK(misses(MOD "/..", root));
    CHECK(misses(MOD "/menu/../menu/foo.tpf", root));
    /* A folder is not a file, and nothing below the mod folder is not one either */
    CHECK(misses(MOD "/menu/sub", root));
    CHECK(misses(MOD "/MENU", root));
    CHECK(misses(MOD "/", root));
    /* The mod folder as given, never folded; and a root that doesn't end at a '/' */
    if (sensitive) CHECK(misses(TMP "/mod/menu/foo.tpf", strlen(TMP "/mod")));
    CHECK(misses(MOD "/menu/foo.tpf", root - 1));
    CHECK(misses(MOD "/menu/foo.tpf", 0));
    /* An output that is too small */
    {
        char tiny[8];
        CHECK(!ps3_vfs_find_any_case(MOD "/menu/foo.tpf", root, tiny, sizeof tiny));
    }
    /* Two names that differ only in case: the exact one, else the first in byte order, every time */
    if (sensitive) {
        CHECK(finds(MOD "/amb/x.dat", root, MOD "/amb/x.dat"));
        CHECK(finds(MOD "/amb/X.DAT", root, MOD "/amb/X.DAT"));
        for (int i = 0; i < 3; i++) {
            CHECK(finds(MOD "/amb/X.dat", root, MOD "/amb/X.DAT"));
            CHECK(finds(MOD "/AMB/x.Dat", root, MOD "/amb/X.DAT"));
        }
    }

    /* A folder that changed a moment ago may change again without its time moving (the file system's clock is
     * coarse): a file added with the time put back is found all the same */
    {
        const long now = (long)time(NULL);
        set_mtime(MOD "/movie", now);
        CHECK(misses(MOD "/movie/late.webm", root));
        make_file(MOD "/movie/Late.WEBM");
        set_mtime(MOD "/movie", now);
        CHECK(finds(MOD "/MOVIE/LATE.WEBM", root, MOD "/movie/Late.WEBM"));
        CHECK(finds(MOD "/movie/intro.webm", root, MOD "/movie/Intro.WEBM"));
    }

    /* The kept listing follows the folder: a file added after a lookup is found, one removed is not */
    set_mtime(MOD "/Menu", 1000000000);
    CHECK(misses(MOD "/menu/new.tpf", root));
    CHECK(finds(MOD "/menu/foo.tpf", root, MOD "/Menu/Foo.TPF"));
    make_file(MOD "/Menu/New.TPF");
    set_mtime(MOD "/Menu", 1000000100);
    CHECK(finds(MOD "/menu/new.tpf", root, MOD "/Menu/New.TPF"));
    unlink(MOD "/Menu/New.TPF");
    set_mtime(MOD "/Menu", 1000000200);
    CHECK(misses(MOD "/menu/new.tpf", root));
    CHECK(finds(MOD "/menu/foo.tpf", root, MOD "/Menu/Foo.TPF"));

    /* A folder whose time is in the future (a clock that disagrees, a copy that kept its times) is not "changed a
     * moment ago", so its listing isn't read again at every use; a change moves its time and is seen */
    {
        const long now = (long)time(NULL);
        set_mtime(MOD "/Menu", now + 3600);
        CHECK(finds(MOD "/menu/foo.tpf", root, MOD "/Menu/Foo.TPF"));
        int recent = -1;
        for (size_t i = 0; i < s_dir_count; i++)
            if (!strcmp(s_dirs[i].path, MOD "/Menu")) recent = s_dirs[i].recent;
        CHECK(recent == 0);
        make_file(MOD "/Menu/Late.TPF");
        set_mtime(MOD "/Menu", now);
        CHECK(finds(MOD "/menu/late.tpf", root, MOD "/Menu/Late.TPF"));
        unlink(MOD "/Menu/Late.TPF");
    }

    /* More folders and names than the cache keeps: still right, the cache drops and reads again */
    {
        char dir[256], file[300], want[256], ask[256];
        const int n = ANYCASE_MAX_DIRS + 8;
        int ok = 1;
        for (int i = 0; i < n && ok; i++) {
            snprintf(dir, sizeof dir, TMP "/many%d", i);
            make_dir(dir);
            snprintf(file, sizeof file, "%s/F.bin", dir);
            make_file(file);
        }
        for (int i = 0; i < n && ok; i++) {
            snprintf(want, sizeof want, TMP "/many%d/F.bin", i);
            snprintf(ask, sizeof ask, TMP "/MANY%d/f.BIN", i);
            if (!finds(ask, strlen(TMP), want)) ok = 0;
        }
        CHECK(ok);
        CHECK(s_dir_count <= ANYCASE_MAX_DIRS);
        for (int i = 0; i < n; i++) {
            snprintf(file, sizeof file, TMP "/many%d/F.bin", i);
            unlink(file);
            snprintf(dir, sizeof dir, TMP "/many%d", i);
            rmdir(dir);
        }
    }

    if (g_fail) { printf("test_vfs_any_case: %d FAILED\n", g_fail); return 1; }
    cleanup();
    printf("test_vfs_any_case: ok%s\n", sensitive ? "" : " (case-insensitive volume: the checks that need two spellings were skipped)");
    return 0;
}

#endif

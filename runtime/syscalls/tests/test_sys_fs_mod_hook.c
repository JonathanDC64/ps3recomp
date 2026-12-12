/* The mods overlay's hook (sys_fs.h, ps3_vfs_set_mod_hook): told of each of the game's files while mods are on,
 * with the file's name as a mod folder would hold it (below USRDIR), the serving mod folder's place in PS3_VFS_MODS
 * (-1: the game's own) and the host path; not told of a file beside USRDIR, nor of anything while no hook is set. Links the whole runtime, with host_stubs.c, as
 * test_event_queue_life. Also: a mod's locked (NPD) file that is the game's own, byte for byte, is left to the next
 * mod or the game, and one that is another of the game's files in that folder is served as that file
 * (edat_mod_game_twin). */
#include "../sys_fs.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
static void set_env(const char* k, const char* v) { _putenv_s(k, v); }
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
static void set_env(const char* k, const char* v) { setenv(k, v, 1); }
#endif

void ps3_vfs_ps3game_fallback(char* path, size_t cap);   /* sys_fs.c */
#include <stdint.h>
uint8_t* vm_base = NULL;   /* (the runtime's guest memory: none here, as test_event_queue_life) */

static int s_calls, s_index;
static char s_rel[512], s_host[1024];

static void hook(const char* rel, int mod_index, const char* host_path)
{
    s_calls++;
    s_index = mod_index;
    snprintf(s_rel, sizeof s_rel, "%s", rel);
    snprintf(s_host, sizeof s_host, "%s", host_path);
}

static void write_file(const char* path)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    fputs("x", f);
    fclose(f);
}

/* A locked file: an NPD header, then `tail` */
static void write_npd(const char* path, const char* tail)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    fputs("NPD", f);
    fputc(0, f);
    fputs(tail, f);
    fclose(f);
}

/* The host path the overlay gives the game's file rel. */
static void resolve(const char* game, const char* rel, char* out, size_t cap)
{
    snprintf(out, cap, "%s/%s", game, rel);
    ps3_vfs_ps3game_fallback(out, cap);
}

int main(int argc, char** argv)
{
    char root[512], game[600], modA[600], modB[600], d[700], path[1024], list[1300];
    snprintf(root, sizeof root, "%s", argc > 1 ? argv[1] : "test_sys_fs_mod_hook.dir");
    MKDIR(root);
    snprintf(game, sizeof game, "%s/game", root);
    snprintf(modA, sizeof modA, "%s/a", root);
    snprintf(modB, sizeof modB, "%s/b", root);
    MKDIR(game); MKDIR(modA); MKDIR(modB);
    /* The game's folder as a flattened tree (USRDIR/...); a mod folder holds what USRDIR holds */
    snprintf(d, sizeof d, "%s/USRDIR", game); MKDIR(d);
    snprintf(d, sizeof d, "%s/USRDIR/map", game); MKDIR(d);
    snprintf(d, sizeof d, "%s/map", modB); MKDIR(d);
    snprintf(d, sizeof d, "%s/USRDIR/map/m.msb", game); write_file(d);
    snprintf(d, sizeof d, "%s/map/m.msb", modB); write_file(d);
    snprintf(d, sizeof d, "%s/USRDIR/other.bin", game); write_file(d);

    set_env("PS3_VFS_ROOT", game);
    snprintf(list, sizeof list, "%s|%s", modA, modB);
    set_env("PS3_VFS_MODS", list);

    /* No hook set: the overlay works as before, and nobody is told */
    resolve(game, "USRDIR/map/m.msb", path, sizeof path);
    assert(strstr(path, "/b/map/m.msb") != NULL);
    assert(s_calls == 0);

    ps3_vfs_set_mod_hook(hook);
    /* A file the second mod folder has: told once, index 1, its name as the mod folder holds it */
    resolve(game, "USRDIR/map/m.msb", path, sizeof path);
    assert(s_calls == 1);
    assert(s_index == 1);
    assert(strcmp(s_rel, "map/m.msb") == 0);
    assert(strcmp(s_host, path) == 0);
    /* A file no mod has: told as the game's own, index -1, the path unchanged */
    resolve(game, "USRDIR/other.bin", path, sizeof path);
    assert(s_calls == 2);
    assert(s_index == -1);
    assert(strcmp(s_rel, "other.bin") == 0);
    assert(strcmp(s_host, path) == 0);
    /* A file beside USRDIR (not the game's data): not told */
    resolve(game, "PARAM.SFO", path, sizeof path);
    assert(s_calls == 2);
    /* A locked file both mods carry as the game has it: the game's own (-1), the path unchanged */
    snprintf(d, sizeof d, "%s/USRDIR/chr", game); MKDIR(d);
    snprintf(d, sizeof d, "%s/chr", modA); MKDIR(d);
    snprintf(d, sizeof d, "%s/chr", modB); MKDIR(d);
    snprintf(d, sizeof d, "%s/USRDIR/chr/c.sdat", game); write_npd(d, "game");
    snprintf(d, sizeof d, "%s/chr/c.sdat", modA); write_npd(d, "game");
    snprintf(d, sizeof d, "%s/chr/c.sdat", modB); write_npd(d, "game");
    resolve(game, "USRDIR/chr/c.sdat", path, sizeof path);
    assert(s_calls == 3);
    assert(s_index == -1);
    assert(strcmp(s_rel, "chr/c.sdat") == 0);
    assert(strstr(path, "/game/USRDIR/chr/c.sdat") != NULL);
    /* The second mod's is its own (another byte): the second mod's, index 1, past the first's copy of the game's */
    snprintf(d, sizeof d, "%s/chr/c.sdat", modB); write_npd(d, "gamf");
    resolve(game, "USRDIR/chr/c.sdat", path, sizeof path);
    assert(s_calls == 4);
    assert(s_index == 1);
    assert(strstr(path, "/b/chr/c.sdat") != NULL);
    /* A new name for a copy of the game's file (a new level's): the game's file, as the second mod's */
    snprintf(d, sizeof d, "%s/chr/new.sdat", modB); write_npd(d, "game");
    resolve(game, "USRDIR/chr/new.sdat", path, sizeof path);
    assert(s_calls == 5);
    assert(s_index == 1);
    assert(strcmp(s_rel, "chr/new.sdat") == 0);
    assert(strstr(path, "/game/USRDIR/chr/c.sdat") != NULL);
#ifndef _WIN32
    /* A mod made on Windows names its folders and files in another case than the game does: the file as the mod
     * folder holds it (vfs_any_case.c), told to the hook as the disk spells it. (A volume that is not
     * case-sensitive finds it by the game's own spelling.) */
    snprintf(d, sizeof d, "%s/Texture", modB); MKDIR(d);
    snprintf(d, sizeof d, "%s/Texture/Big.TPF", modB); write_file(d);
    snprintf(d, sizeof d, "%s/texture", modB);
    {
        struct stat sb;
        const int sensitive = stat(d, &sb) != 0;
        resolve(game, "USRDIR/texture/big.tpf", path, sizeof path);
        assert(s_calls == 6);
        assert(s_index == 1);
        if (sensitive) {
            assert(strcmp(s_rel, "Texture/Big.TPF") == 0);
            assert(strstr(path, "/b/Texture/Big.TPF") != NULL);
        }
        assert(strcmp(s_host, path) == 0);
        /* One that is in no case: the game's own */
        resolve(game, "USRDIR/texture/small.tpf", path, sizeof path);
        assert(s_calls == 7);
        assert(s_index == -1);
    }
#endif
    /* The hook taken away: not told */
    const int told = s_calls;
    ps3_vfs_set_mod_hook(NULL);
    resolve(game, "USRDIR/map/m.msb", path, sizeof path);
    assert(s_calls == told);
    printf("test_sys_fs_mod_hook: ok (rel \"%s\")\n", s_rel);
    return 0;
}

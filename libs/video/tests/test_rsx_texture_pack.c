/*
 * ps3recomp - a texture pack (rsx_texture_pack.c) through the override's table (rsx_texture_override.c)
 *
 * The hash against fixed values (a port that writes a pack, such as one for its mods' textures, must compute the
 * same), the file names, and a pack folder with one DDS: found by its texture's bytes, read as BC1 with its levels;
 * anything else kept.
 */
#define _CRT_SECURE_NO_WARNINGS   /* (getenv, fopen) */
#include "rsx_texture_override.h"
#include "rsx_texture_pack.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
#define MKDIR(p) mkdir((p), 0700)
#endif

static void put32(unsigned char* p, unsigned v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

/* A watched shape's own hook: an image for the bytes it knows (first byte 0x5A), the guest's for the others. */
static unsigned char s_mine[4 * 4 * 4];
static int s_own_calls;
static int own(void* user, const uint8_t* guest, uint32_t bytes, uint32_t w, uint32_t h, uint32_t fmt,
               rsx_texture_override_image* out)
{
    (void)user; (void)bytes; (void)w; (void)h; (void)fmt;
    s_own_calls++;
    if (guest[0] != 0x5A) return 0;
    out->rgba = s_mine;
    out->width = out->height = 4;
    return 1;
}

int main(void)
{
    /* The hash: fixed values, which a port's own copy of it must give too */
    assert(rsx_texture_pack_hash("abcdefghij", 10) == 0x5863c88a89a6cc27ull);
    { unsigned char b[17];
      for (int i = 0; i < 17; i++) b[i] = (unsigned char)i;
      assert(rsx_texture_pack_hash(b, 8) == 0x7dbe1314660d4435ull);
      assert(rsx_texture_pack_hash(b, 17) == 0x078b04d295ee8cf4ull); }
    unsigned char guest[32];
    for (int i = 0; i < 32; i++) guest[i] = (unsigned char)((i * 37 + 11) & 255);
    const unsigned long long gh = rsx_texture_pack_hash(guest, sizeof guest);
    assert(gh == 0xa69c3397d324c1e0ull);
    char name[64];
    rsx_texture_pack_name(name, sizeof name, 8, 8, 0xA6, gh);   /* (the linear bit is not the class) */
    assert(!strcmp(name, "8x8_86_a69c3397d324c1e0.dds"));

    /* A pack: one 16x16 BC1 image with 2 levels, for the 8x8 DXT1 texture `guest` (its level 0: 4 blocks) */
    char dir[512], sub[600], path[700];
    const char* tmp = getenv("TEMP");
    if (!tmp) tmp = getenv("TMPDIR");
    if (!tmp) tmp = "/tmp";
    snprintf(dir, sizeof dir, "%s/test_rsx_texture_pack_%u", tmp, (unsigned)rand());
    MKDIR(dir);
    snprintf(sub, sizeof sub, "%s/area", dir);
    MKDIR(sub);
    snprintf(path, sizeof path, "%s/%s", sub, name);
    unsigned char dds[128 + 16 * 8 + 4 * 8];
    memset(dds, 0, sizeof dds);
    memcpy(dds, "DDS ", 4);
    put32(dds + 4, 124);
    put32(dds + 8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000);
    put32(dds + 12, 16);
    put32(dds + 16, 16);
    put32(dds + 28, 2);
    put32(dds + 76, 32);
    put32(dds + 80, 4);
    memcpy(dds + 84, "DXT1", 4);
    for (size_t i = 128; i < sizeof dds; i++) dds[i] = (unsigned char)i;
    FILE* f = fopen(path, "wb");
    assert(f);
    assert(fwrite(dds, 1, sizeof dds, f) == sizeof dds);
    fclose(f);
    snprintf(path, sizeof path, "%s/not_a_pack_name.dds", dir);   /* ignored */
    f = fopen(path, "wb");
    assert(f);
    fclose(f);

    assert(rsx_texture_pack_open(dir) == 1);
    rsx_texture_override_image im;
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == 2);   /* (the pack's hook) */
    assert(im.format == RSX_TEXTURE_OVERRIDE_BC1);
    assert(im.width == 16 && im.height == 16 && im.levels == 2);
    assert(((const unsigned char*)im.rgba)[0] == 128);
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0xA6, &im) == 2);   /* linear bit set */
    /* Kept: other bytes, another size, a format that is not DXT */
    guest[3] ^= 1;
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == 0);
    guest[3] ^= 1;
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 4, 0x86, &im) == 0);
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x85, &im) == 0);
    /* The pack's hook doesn't make a shape watched. A watched shape asks its own hook first: its image for the
     * bytes it knows, and the pack's for a texture of that shape it doesn't know (the pack's file is still drawn
     * when the port watches its shape for another texture). */
    assert(!rsx_texture_override_watched(8, 8, 0x86));
    assert(rsx_texture_override_watch(8, 8, 0x86, own, NULL));
    assert(rsx_texture_override_watched(8, 8, 0x86));
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == 2);
    assert(s_own_calls == 1 && im.format == RSX_TEXTURE_OVERRIDE_BC1 && im.width == 16);
    {
        unsigned char known[sizeof guest];
        memcpy(known, guest, sizeof known);
        known[0] = 0x5A;
        assert(rsx_texture_override_ask(known, sizeof known, 8, 8, 0x86, &im) == 1);   /* its own image wins */
        assert(s_own_calls == 2 && im.rgba == s_mine);
    }
    guest[3] ^= 1;   /* neither knows it: the guest's */
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == 0);
    guest[3] ^= 1;
    assert(rsx_texture_override_watch(8, 8, 0x86, NULL, NULL));
    puts("PASS: a watched shape's hook first, then the pack's");
    /* Switched off and on again: the game's own texture, then the pack's; each switch moves the epoch */
    const uint32_t e0 = rsx_texture_pack_epoch();
    assert(rsx_texture_pack_toggle() == 0);
    assert(rsx_texture_pack_epoch() == e0 + 1);
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == 0);
    assert(rsx_texture_pack_toggle() == 1);
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == 2);
    /* Closed: nothing is asked */
    assert(rsx_texture_pack_open(NULL) == 0);
    assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &im) == -1);
    assert(rsx_texture_pack_toggle() == -1);   /* no pack: nothing to switch */

#ifndef _WIN32
    /* A pack file that is a link to a file is read; a link to a folder is not followed (and a link to nothing is
     * skipped). */
    {
        char real[700], lnk[700], lnk_dir[700], lnk_none[700], links[600];
        snprintf(real, sizeof real, "%s/%s", sub, name);
        snprintf(links, sizeof links, "%s/links", dir);
        MKDIR(links);
        snprintf(lnk, sizeof lnk, "%s/%s", links, name);
        snprintf(lnk_dir, sizeof lnk_dir, "%s/folder", links);
        snprintf(lnk_none, sizeof lnk_none, "%s/gone.dds", links);
        assert(symlink(real, lnk) == 0);
        assert(symlink(sub, lnk_dir) == 0);
        assert(symlink("no_such_file", lnk_none) == 0);
        assert(rsx_texture_pack_open(links) == 1);   /* the file's link only (the folder has the file too) */
        rsx_texture_override_image li;
        assert(rsx_texture_override_ask(guest, sizeof guest, 8, 8, 0x86, &li) == 2);
        assert(li.width == 16 && li.height == 16 && li.levels == 2 && ((const unsigned char*)li.rgba)[0] == 128);
        assert(rsx_texture_pack_open(NULL) == 0);
        remove(lnk);
        remove(lnk_dir);
        remove(lnk_none);
        rmdir(links);
    }
    puts("PASS: a pack file that is a link");
#endif

    remove(path);
    snprintf(path, sizeof path, "%s/%s", sub, name);
    remove(path);
#ifdef _WIN32
    _rmdir(sub);
    _rmdir(dir);
#else
    rmdir(sub);
    rmdir(dir);
#endif
    puts("test_rsx_texture_pack: ok");
    return 0;
}

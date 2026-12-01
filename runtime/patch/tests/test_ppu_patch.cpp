/*
 * ps3recomp -- patch files (runtime/patch/ppu_patch.cpp)
 *
 * A small ELF: a code segment at 0x10000 (its first 0x800 bytes an executable section, the rest read-only data) and
 * a data segment at 0x20000 (0x100 bytes from the file, 0x200 in memory). A second one has an SPU program in the
 * read-only data. Patch files for them check: the key, each write type and RPCS3's names for them, the all-or-nothing
 * rule, code, SPU and out-of-program writes left out, loads of anchors with an offset (and in each other), configurable
 * values, the title ID before the key, the "Games" and "Group" rules, numbers and escapes as yaml-cpp reads them,
 * values over several lines, the title's guard, two files in order, and text that isn't a patch file. A file that
 * nests too deep or comes to too many nodes through its aliases is refused, and so is a program whose segment's
 * address and size wrap around.
 *
 *   test_ppu_patch            the checks
 *   test_ppu_patch <out.elf>  writes the ELF (to check the key against another implementation)
 */
#undef NDEBUG
#include "ps3emu/ppu_patch.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

namespace {

void put16(std::vector<uint8_t>& b, size_t at, uint16_t v) { b[at] = (uint8_t)(v >> 8); b[at + 1] = (uint8_t)v; }
void put32(std::vector<uint8_t>& b, size_t at, uint32_t v)
{
    for (int i = 0; i < 4; i++) b[at + (size_t)i] = (uint8_t)(v >> (24 - 8 * i));
}
void put64(std::vector<uint8_t>& b, size_t at, uint64_t v)
{
    put32(b, at, (uint32_t)(v >> 32));
    put32(b, at + 4, (uint32_t)v);
}

/* with_spu: an SPU program's ELF image (0x100 bytes, by its program header) at 0x10C00, in the read-only data */
std::vector<uint8_t> make_elf(bool with_spu)
{
    const size_t ph = 64, sh = 64 + 2 * 56, code = 0x200, data = code + 0x1000;
    std::vector<uint8_t> e(data + 0x100, 0);
    memcpy(e.data(), "\x7F" "ELF", 4);
    e[4] = 2; e[5] = 2; e[6] = 1;
    put16(e, 16, 2);           /* executable */
    put16(e, 18, 21);          /* PowerPC64 */
    put64(e, 24, 0x10000);
    put64(e, 32, ph);
    put64(e, 40, sh);
    put16(e, 54, 56);
    put16(e, 56, 2);
    put16(e, 58, 64);
    put16(e, 60, 2);
    /* the code segment, R X */
    put32(e, ph, 1); put32(e, ph + 4, 5);
    put64(e, ph + 8, code); put64(e, ph + 16, 0x10000); put64(e, ph + 24, 0x10000);
    put64(e, ph + 32, 0x1000); put64(e, ph + 40, 0x1000);
    /* the data segment, R W, half of it BSS */
    put32(e, ph + 56, 1); put32(e, ph + 60, 6);
    put64(e, ph + 64, data); put64(e, ph + 72, 0x20000); put64(e, ph + 80, 0x20000);
    put64(e, ph + 88, 0x100); put64(e, ph + 96, 0x200);
    /* section 1: .text, 0x800 bytes at 0x10000, SHF_ALLOC | SHF_EXECINSTR (section 0 is the null one) */
    put32(e, sh + 64 + 4, 1);
    put64(e, sh + 64 + 8, 6);
    put64(e, sh + 64 + 16, 0x10000);
    put64(e, sh + 64 + 24, code);
    put64(e, sh + 64 + 32, 0x800);
    for (size_t i = 0; i < 0x1000; i += 4) put32(e, code + i, 0x60000000);   /* nop */
    for (size_t i = 0; i < 0x100; i++) e[data + i] = (uint8_t)i;
    if (with_spu) {
        const size_t s = code + 0xC00;
        memset(&e[s], 0, 0x100);
        memcpy(&e[s], "\x7F" "ELF", 4);
        e[s + 4] = 1; e[s + 5] = 2; e[s + 6] = 1;   /* 32-bit, big-endian */
        put16(e, s + 16, 2);
        put16(e, s + 18, 23);                       /* EM_SPU */
        put32(e, s + 28, 52);                       /* one program header, right after the ELF header */
        put16(e, s + 42, 32);
        put16(e, s + 44, 1);
        put32(e, s + 52, 1);                        /* PT_LOAD: 0x80 bytes at 0x80 */
        put32(e, s + 52 + 4, 0x80);
        put32(e, s + 52 + 16, 0x80);
        put32(e, s + 52 + 20, 0x80);
    }
    return e;
}

std::vector<uint8_t> s_elf, s_spu_elf;
std::vector<uint8_t> s_mem;
std::string s_key;

/* Fresh guest memory with the ELF's segments in it */
void load(const std::vector<uint8_t>& elf)
{
    s_mem.assign(0x30000, 0xEE);
    memcpy(&s_mem[0x10000], &elf[0x200], 0x1000);
    memcpy(&s_mem[0x20000], &elf[0x1200], 0x100);
    memset(&s_mem[0x20100], 0, 0x100);
}

int run(const std::string& text, const std::vector<uint8_t>& elf = s_elf)
{
    load(elf);
    return ppu_patch_apply_text(text.data(), text.size(), "test.yml", elf.data(), elf.size(), s_mem.data());
}

/* The text with the program's key in place of KEY, and the test game's "Games" (ABCD12345 01.00) in place of G */
std::string with_key(std::string t, const std::string& key = s_key)
{
    for (size_t at; (at = t.find("KEY")) != std::string::npos;) t.replace(at, 3, key);
    for (size_t at; (at = t.find("    G\n")) != std::string::npos;)
        t.replace(at, 6, "    Games:\n      \"Test\":\n        ABCD12345: [ 01.00 ]\n");
    return t;
}

uint32_t rd32(uint32_t a) { return (uint32_t)s_mem[a] << 24 | (uint32_t)s_mem[a + 1] << 16 | (uint32_t)s_mem[a + 2] << 8 | s_mem[a + 3]; }

int guard(uint32_t addr, uint32_t size, char* why, size_t cap)
{
    if (addr < 0x20044 && addr + size > 0x20040) {
        snprintf(why, cap, "the title changes 0x00020040 itself");
        return 1;
    }
    return 0;
}

void write_file(const char* path, const std::string& text)
{
    FILE* f = fopen(path, "wb");
    assert(f);
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
}

void set_env(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

}  // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    s_elf = make_elf(false);
    s_spu_elf = make_elf(true);
    if (argc > 1) {
        FILE* f = fopen(argv[1], "wb");
        assert(f);
        fwrite(s_elf.data(), 1, s_elf.size(), f);
        fclose(f);
        return 0;
    }
    char key[45];
    assert(ppu_patch_elf_key(s_elf.data(), s_elf.size(), key));
    s_key = key;
    printf("key %s\n", key);
    /* (the same bytes through Python's hashlib, RPCS3's order: PPUModule.cpp ppu_load_exec) */
    assert(s_key == "PPU-20c67ffdf499d866f95b7e9a77035b941361fe47");
    assert(!ppu_patch_elf_key((const uint8_t*)"not an elf at all, not an elf at all, not an elf at all, not an elf!", 68, key));
    ppu_patch_set_title("ABCD12345", "01.00");

    /* Each write type, comments, quoted names, a title's 'Games' block */
    int n = run(with_key(
        "Version: 1.2   # the format\n"
        "\n"
        "KEY:\n"
        "  \"Data, every type\":   # a comment\n"
        "    Games:\n"
        "      \"A Game's Name # not a comment\":\n"
        "        ABCD12345: [ 01.00 ]\n"
        "    Author: someone\n"
        "    Notes: |\n"
        "      More text: - [ not, an, entry ]\n"
        "    Patch Version: 1.0\n"
        "    Patch:\n"
        "      - [ be32, 0x20010, 0x11223344 ]\n"
        "      - [ bd32, 0x20014, 0xAABBCCDD ]\n"
        "      - [ le16, 0x20018, 0x1234 ]\n"
        "      - [ be16, 0x2001A, -1 ]\n"
        "      - [ byte, 0x2001C, 0x7F ]\n"
        "      - [ bef32, 0x20020, 1.5 ]\n"
        "      - [ be64, 0x20028, 0x0102030405060708 ]\n"
        "      - [ lef64, 0x20030, 2.0 ]\n"
        "      - [ utf8, 0x20038, \"Hi\" ]\n"
        "      - [ cutf8, 0x2003A, 'Yo' ]\n"
        "      - [ be32, 0x20180, 7 ]   # in the BSS\n"
        "      - [ be32, 0x10900, 0x3F800000 ]   # read-only data in the code segment\n"));
    assert(n == 1);
    assert(rd32(0x20010) == 0x11223344 && rd32(0x20014) == 0xAABBCCDD);
    assert(s_mem[0x20018] == 0x34 && s_mem[0x20019] == 0x12);
    assert(s_mem[0x2001A] == 0xFF && s_mem[0x2001B] == 0xFF && s_mem[0x2001C] == 0x7F);
    assert(rd32(0x20020) == 0x3FC00000);
    assert(rd32(0x20028) == 0x01020304 && rd32(0x2002C) == 0x05060708);
    assert(s_mem[0x20037] == 0x40 && s_mem[0x20030] == 0);   /* 2.0 little-endian: 00 .. 00 40 */
    assert(!memcmp(&s_mem[0x20038], "HiYo\0", 5));
    assert(rd32(0x20180) == 7 && rd32(0x10900) == 0x3F800000);
    printf("every write type: ok\n");

    /* All or nothing: a code write leaves the patch out, data writes in it too. The types that add code, RPCS3's
     * debugger breakpoint, its C++ names for types (which it doesn't read), and entries it refuses are left out. */
    n = run(with_key(
        "Version: 1.2\n"
        "KEY:\n"
        "  Code:\n    G\n    Patch:\n      - [ be32, 0x20010, 1 ]\n      - [ be32, 0x10100, 0x4E800020 ]\n"
        "  Outside:\n    G\n    Patch:\n      - [ be32, 0x2FFF0, 1 ]\n"
        "  Across the end:\n    G\n    Patch:\n      - [ be32, 0x201FE, 1 ]\n"
        "  Adds code:\n    G\n    Patch:\n      - [ alloc, 0x01000000, 0x100 ]\n"
        "  Adds code too:\n    G\n    Patch:\n      - [ calloc, 0x20010, 0x100 ]\n"
        "  Jumps:\n    G\n    Patch:\n      - [ jumpl, 0x20010, 0x10000 ]\n"
        "  Jumps to a function:\n    G\n    Patch:\n      - [ jumpf, 0x20010, \"cellGame:x\" ]\n"
        "  A breakpoint:\n    G\n    Patch:\n      - [ bpex, 0x10100, 0 ]\n      - [ be32, 0x20010, 1 ]\n"
        "  A C++ name:\n    G\n    Patch:\n      - [ c_utf8, 0x20010, Yo ]\n"
        "  Another:\n    G\n    Patch:\n      - [ jump_link, 0x20010, 0x10000 ]\n"
        "  A number for a type:\n    G\n    Patch:\n      - [ 14, 0x20010, 1 ]\n"
        "  A decimal address:\n    G\n    Patch:\n      - [ be32, 131088, 1 ]\n"
        "  No value:\n    G\n    Patch:\n      - [ utf8, 0x20010 ]\n"
        "  A null value:\n    G\n    Patch:\n      - [ cutf8, 0x20010, ~ ]\n"
        "  Moves a file:\n    G\n    Patch:\n      - [ move_file, /dev_hdd0/a, /dev_hdd0/b ]\n"
        "  Not a number:\n    G\n    Patch:\n      - [ be16, 0x20010, 0x10000 ]\n"
        "  Fine:\n    G\n    Patch:\n      - [ be32, 0x20040, 5 ]\n"));
    assert(n == 1);
    assert(rd32(0x20010) == 0x10111213 && rd32(0x10100) == 0x60000000 && rd32(0x20040) == 5);
    printf("code, outside, across the end, the types that add code, bpex, C++ names, number types, decimal addresses, "
           "missing values, move_file and too big: left out; the rest applied\n");

    /* SPU programs in the read-only data are code too; the bytes after one are data */
    {
        char spu_key[45];
        assert(ppu_patch_elf_key(s_spu_elf.data(), s_spu_elf.size(), spu_key));
        n = run(with_key("Version: 1.2\nKEY:\n"
                         "  SPU:\n    G\n    Patch:\n      - [ be32, 0x10CFC, 1 ]\n"
                         "  SPU header:\n    G\n    Patch:\n      - [ byte, 0x10BFF, 1 ]\n      - [ be16, 0x10BFF, 1 ]\n"
                         "  After it:\n    G\n    Patch:\n      - [ be32, 0x10D00, 0x3F800000 ]\n",
                         spu_key),
                s_spu_elf);
        assert(n == 1 && rd32(0x10CFC) == 0 && s_mem[0x10BFF] == 0 && rd32(0x10D00) == 0x3F800000);
    }
    printf("an SPU program in the read-only data: left out\n");

    /* Anchors and loads with an offset (a load in a load: its own offset only, as RPCS3); a negative offset; values;
     * the title ID before the key, and another title's */
    n = run(with_key(
        "Version: 1.2\n"
        "Anchors:\n"
        "  two: &two\n"
        "    - [ be32, 0x20100, 1 ]\n"
        "    - [ be32, 0x20104, 2 ]\n"
        "  nest: &nest\n"
        "    - [ load, *two, 0x30 ]\n"
        "  note: &note\n"
        "    \"A note on a line of its own,\n"
        "    and on the next\"\n"
        "PPU-0000000000000000000000000000000000000000:\n"
        "  Not this one:\n    G\n    Patch:\n      - [ be32, 0x20000, 9 ]\n"
        "WXYZ00000-KEY:\n"
        "  Another title's:\n    G\n    Patch:\n      - [ be32, 0x20004, 9 ]\n"
        "ABCD12345-KEY:\n"
        "  Loads:\n"
        "    G\n"
        "    Notes: *note\n"
        "    Patch:\n"
        "      - [ load, *two ]\n"
        "      - [ load, *two, 0x10 ]\n"
        "      - [ load, *nest, 0x40 ]\n"
        "  Negative:\n    G\n    Patch:\n      - [ load, *two, -0x10 ]\n"
        "  A name for an offset:\n    G\n    Patch:\n      - [ load, *two, A ]\n"
        "  Configurable:\n"
        "    G\n"
        "    Configurable Values:\n"
        "      A:\n"
        "        Type: long_range\n"
        "        Value: 7\n"
        "        Min: 0\n"
        "        Max: 10\n"
        "    Patch:\n"
        "      - [ be32, 0x20120, A ]\n"
        "      - [\n"
        "          be32, 0x20124,\n"
        "          8 ]\n"));
    assert(n == 2);
    assert(rd32(0x20000) == 0x00010203 && rd32(0x20004) == 0x04050607);
    assert(rd32(0x20100) == 1 && rd32(0x20104) == 2 && rd32(0x20110) == 1 && rd32(0x20114) == 2);
    assert(rd32(0x20130) == 1 && rd32(0x20134) == 2 && rd32(0x20170) == 0 && rd32(0x200F0) == 0xF0F1F2F3);
    assert(rd32(0x20120) == 7 && rd32(0x20124) == 8);
    printf("loads (in loads too), configurable values, the title ID before the key: ok; negative offsets, another "
           "title's: left out\n");

    /* Games and Group, as RPCS3 picks: only this title and version, or All; a patch for this game over one for All
     * (applied after it, and first in its group); else a group's first */
    const std::string picks = with_key(
        "Version: 1.2\n"
        "KEY:\n"
        "  Res A:\n    G\n    Group: Res\n    Patch:\n      - [ be32, 0x20060, 1 ]\n"
        "  Res B:\n    G\n    Group: Res\n    Patch:\n      - [ be32, 0x20060, 2 ]\n"
        "  Bright, every version:\n    Games:\n      \"Test\":\n        ABCD12345: [ All ]\n"
        "    Group: Bright\n    Patch:\n      - [ be32, 0x20064, 1 ]\n"
        "  Bright, this version:\n    G\n    Group: Bright\n    Patch:\n      - [ be32, 0x20064, 2 ]\n"
        "  This game:\n    G\n    Patch:\n      - [ be32, 0x20068, 6 ]\n"
        "  Every game:\n    Games:\n      All:\n        All: [ All ]\n    Patch:\n      - [ be32, 0x20068, 5 ]\n"
        "  Another version:\n    Games:\n      \"Test\":\n        ABCD12345: [ 01.01 ]\n"
        "    Patch:\n      - [ be32, 0x2006C, 1 ]\n"
        "  Another game:\n    Games:\n      \"Other\":\n        WXYZ00000: [ 01.00 ]\n"
        "    Patch:\n      - [ be32, 0x2006C, 2 ]\n"
        "  No games:\n    Patch:\n      - [ be32, 0x2006C, 3 ]\n"
        "  All under a title:\n    Games:\n      \"Test\":\n        All: [ All ]\n"
        "    Patch:\n      - [ be32, 0x2006C, 4 ]\n");
    n = run(picks);
    assert(n == 4);
    assert(rd32(0x20060) == 1 && rd32(0x20064) == 2 && rd32(0x20068) == 6 && rd32(0x2006C) == 0x6C6D6E6F);
    ppu_patch_set_title("", "");
    n = run(picks);
    assert(n == 1 && rd32(0x20068) == 5 && rd32(0x20060) == 0x60616263);
    ppu_patch_set_title("ABCD12345", "01.00");
    printf("Games and Group: ok\n");

    /* Text, numbers and escapes as yaml-cpp reads them; values over several lines */
    n = run(with_key(
        "Version: 1.2\n"
        "KEY:\n"
        "  Text:\n"
        "    G\n"
        "    Notes: a long\n"
        "      note on two lines\n"
        "    Author: \"a name\n"
        "      # on two lines\"\n"
        "    Patch Version: for a \"big screen   # (a quote inside a plain value is text)\n"
        "    Configurable Values:\n"
        "      Hi:\n"
        "        Type: long_range\n"
        "        Value: 1\n"
        "        Min: 0\n"
        "        Max: 2\n"
        "    Patch:\n"
        "      - [ utf8, 0x20070, \"\\u00e9\\x41\\U0001F600\" ]\n"
        "      - [ utf8, 0x20078, Don't ]   # a comment\n"
        "      - [ utf8, 0x20080, Hi ]\n"
        "      - [ be32, 0x20084, 010 ]\n"
        "      - [ be32, 0x20088, Hi ]\n"
        "      - [ utf8, 0x2008C, 'it''s' ]\n"
        "      - [ bef32, 0x20090, .inf ]\n"
        "      - [ utf8, 0x20094, \"\\xE9\" ]\n"
        "  Octal 8:\n    G\n    Patch:\n      - [ be32, 0x200A0, 08 ]\n"
        "  A hex float:\n    G\n    Patch:\n      - [ bef32, 0x200A0, 0x3F800000 ]\n"
        "  Too big a float:\n    G\n    Patch:\n      - [ bef32, 0x200A0, 1e39 ]\n"
        "  Not YAML's inf:\n    G\n    Patch:\n      - [ bef32, 0x200A0, inf ]\n"));
    assert(n == 1);
    assert(!memcmp(&s_mem[0x20070], "\xC3\xA9" "A" "\xF0\x9F\x98\x80", 7) && s_mem[0x20077] == 0x77);
    assert(!memcmp(&s_mem[0x20078], "Don't", 5) && !memcmp(&s_mem[0x20080], "Hi", 2));
    assert(rd32(0x20084) == 8 && rd32(0x20088) == 1 && !memcmp(&s_mem[0x2008C], "it's", 4));
    assert(rd32(0x20090) == 0x7F800000 && s_mem[0x20094] == 0xC3 && s_mem[0x20095] == 0xA9);
    assert(rd32(0x200A0) == 0xA0A1A2A3);
    assert(run(with_key("Version: 1.2\nKEY:\n  X:\n    G\n    Patch:\n      - [ utf8, 0x20070, \"\\q\" ]\n")) == -1);
    assert(run(with_key("Version: 1.2\nKEY:\n  X:\n    G\n    Patch:\n      - [ utf8, 0x20070, \"\\u00\" ]\n")) == -1);
    printf("escapes, octal, floats, an apostrophe in a word, values over two lines: ok\n");

    /* The title's guard */
    ppu_patch_set_guard(guard);
    n = run(with_key("Version: 1.2\nKEY:\n  Guarded:\n    G\n    Patch:\n      - [ bef32, 0x20042, 1.0 ]\n"
                     "  Free:\n    G\n    Patch:\n      - [ be32, 0x20050, 3 ]\n"));
    assert(n == 1 && rd32(0x20040) == 0x40414243 && rd32(0x20050) == 3);
    ppu_patch_set_guard(NULL);
    printf("the guard: ok\n");

    /* Two files (PS3_PATCHES), the later one last: its writes stay, and it has a group's patch */
    write_file("test_ppu_patch_a.yml", with_key("Version: 1.2\nKEY:\n"
                                                "  Low:\n    G\n    Group: Res\n    Patch:\n      - [ be32, 0x200B0, 1 ]\n"
                                                "  Low only:\n    G\n    Patch:\n      - [ be32, 0x200B4, 1 ]\n"
                                                "      - [ be32, 0x200B8, 1 ]\n"));
    write_file("test_ppu_patch_b.yml", with_key("Version: 1.2\nKEY:\n"
                                                "  High:\n    G\n    Group: Res\n    Patch:\n      - [ be32, 0x200BC, 2 ]\n"
                                                "  High too:\n    G\n    Patch:\n      - [ be32, 0x200B8, 2 ]\n"));
    set_env("PS3_PATCHES", "test_ppu_patch_a.yml|test_ppu_patch_missing.yml|test_ppu_patch_b.yml");
    load(s_elf);
    n = ppu_patch_load(s_elf.data(), s_elf.size(), s_mem.data());
    set_env("PS3_PATCHES", "");
    remove("test_ppu_patch_a.yml");
    remove("test_ppu_patch_b.yml");
    assert(n == 3 && s_key == ppu_patch_key());
    assert(rd32(0x200B0) == 0xB0B1B2B3 && rd32(0x200B4) == 1 && rd32(0x200B8) == 2 && rd32(0x200BC) == 2);
    load(s_elf);
    assert(ppu_patch_load(s_elf.data(), s_elf.size(), s_mem.data()) == 0);
    printf("two files: ok\n");

    /* Nothing for this program; not a patch file */
    assert(run("Version: 1.2\nPPU-1111111111111111111111111111111111111111:\n  X:\n    Patch:\n      - [ be32, 0x20000, 1 ]\n") == 0);
    assert(run("Version: 1.2\nKEY:\n  X:\n    Patch:\n      - [ be32, 0x20000, 1\n") == -1);
    assert(run("Version: 1.2\n  bad indent: 1\nback: 2\n") == -1);
    assert(run("- just\n- a list\n") == -1);
    assert(run(with_key("Version: 1.2\nKEY:\n  X:\n    Patch:\n      - [ load, *nothing ]\n")) == -1);
    printf("nothing for the program, and text that isn't a patch file: ok\n");

    /* Nesting: a file within the limit is read, one past it (of lists in a line, or of maps on lines) is not */
    {
        const std::string tail = "    Patch:\n      - [ be32, 0x20010, 5 ]\n";
        const std::string head = "Version: 1.2\nKEY:\n  X:\n    G\n";
        auto flow = [&](int levels) {
            return with_key(head + "    Notes: " + std::string((size_t)levels, '[') + std::string((size_t)levels, ']') +
                            "\n" + tail);
        };
        auto block = [&](int levels) {
            std::string t = head + "    Notes:\n";
            for (int i = 0; i < levels; i++) t += std::string((size_t)(6 + i), ' ') + "a:\n";
            t += std::string((size_t)(6 + levels), ' ') + "z: 1\n";
            return with_key(t + tail);
        };
        assert(run(flow(20)) == 1);
        assert(run(flow(100)) == -1);
        assert(run(flow(100000)) == -1);
        assert(run(block(20)) == 1);
        assert(run(block(100)) == -1);
        /* an alias counts for the levels under it: anchors that each hold the one before, 70 levels in all */
        std::string t = head + "    Notes:\n      n0: &n0 [ x ]\n";
        for (int i = 1; i < 70; i++)
            t += "      n" + std::to_string(i) + ": &n" + std::to_string(i) + " [ *n" + std::to_string(i - 1) + " ]\n";
        assert(run(with_key(t + tail)) == -1);
    }
    printf("nesting too deep: ok\n");

    /* Aliases: each is one node, but what a reader meets is what it names, each time. Ten of ten of ... is refused
     * past a million nodes, and fine below. */
    {
        auto bomb = [&](int levels) {
            std::string t = "Version: 1.2\nKEY:\n  X:\n    G\n    Notes:\n      a0: &a0 [ x, x, x, x, x, x, x, x, x, x ]\n";
            for (int i = 1; i < levels; i++) {
                const std::string p = "*a" + std::to_string(i - 1);
                t += "      a" + std::to_string(i) + ": &a" + std::to_string(i) + " [ ";
                for (int k = 0; k < 10; k++) t += p + (k < 9 ? ", " : " ]\n");
            }
            return with_key(t + "    Patch:\n      - [ be32, 0x20010, 5 ]\n");
        };
        assert(run(bomb(4)) == 1);    /* about 12 thousand nodes */
        assert(run(bomb(5)) == 1);    /* about 123 thousand */
        assert(run(bomb(6)) == -1);   /* over a million */
        assert(run(bomb(60)) == -1);  /* (and no time spent counting them one by one) */
    }
    printf("aliases that expand to too many nodes: ok\n");

    /* A segment whose address and size wrap around in 64 bits (0x20000 + 0xFFFFFFFFFFFFFFFF = 0x1FFFF) is no program */
    {
        std::vector<uint8_t> wrap = s_elf;
        put64(wrap, 64 + 56 + 40, 0xFFFFFFFFFFFFFFFFull);   /* the data segment's memory size */
        assert(!ppu_patch_elf_key(wrap.data(), wrap.size(), key));
        assert(run("Version: 1.2\n", wrap) == -1);
        wrap = s_elf;
        put64(wrap, 64 + 56 + 16, 0xFFFFFFFFFFFF0000ull);   /* its address, with a size that wraps back to 0x10000 */
        put64(wrap, 64 + 56 + 40, 0x20000);
        assert(!ppu_patch_elf_key(wrap.data(), wrap.size(), key));
        wrap = s_elf;
        put64(wrap, 32, 0xFFFFFFFFFFFFFFF0ull);             /* program headers at an offset that wraps */
        assert(!ppu_patch_elf_key(wrap.data(), wrap.size(), key));
    }
    printf("a segment that wraps around: ok\n");

    /* Code patches the game's module was built with (PS3_PATCHES_BUILT): applied to memory, code and data; another
     * code patch, or the same patch from another file, is still left out; an alloc is still refused */
    const std::string code = with_key("Version: 1.2\nKEY:\n"
                                      "  Built:\n    G\n    Patch:\n      - [ be32, 0x10100, 0x4E800020 ]\n"
                                      "      - [ be32, 0x20010, 7 ]\n"
                                      "  Not built:\n    G\n    Patch:\n      - [ be32, 0x10104, 0x4E800020 ]\n");
    write_file("test_ppu_patch_c.yml", code);
    write_file("test_ppu_patch_built.txt", "test_ppu_patch_c.yml\tBuilt\r\nother.yml\tNot built\n");
    set_env("PS3_PATCHES", "test_ppu_patch_c.yml");
    set_env("PS3_PATCHES_BUILT", "test_ppu_patch_built.txt");
    load(s_elf);
    n = ppu_patch_load(s_elf.data(), s_elf.size(), s_mem.data());
    assert(n == 1 && rd32(0x10100) == 0x4E800020 && rd32(0x20010) == 7 && rd32(0x10104) == 0x60000000);
    set_env("PS3_PATCHES_BUILT", "test_ppu_patch_none.txt");   /* a list that can't be read: none built */
    load(s_elf);
    assert(ppu_patch_load(s_elf.data(), s_elf.size(), s_mem.data()) == 0 && rd32(0x10100) == 0x60000000);
    set_env("PS3_PATCHES_BUILT", "");
    set_env("PS3_PATCHES", "");
    remove("test_ppu_patch_c.yml");
    remove("test_ppu_patch_built.txt");
    ppu_patch_set_built("test.yml\tAdds code\n");
    assert(run(with_key("Version: 1.2\nKEY:\n  Adds code:\n    G\n    Patch:\n      - [ alloc, 0x01000000, 0x100 ]\n")) == 0);
    ppu_patch_set_built(nullptr);
    printf("code patches the module was built with: ok\n");
    puts("ok");
    return 0;
}

/*
 * ps3recomp -- patch files (runtime/patch/ppu_patch.cpp)
 *
 * A small ELF: a code segment at 0x10000 (its first 0x800 bytes an executable section, the rest read-only data) and
 * a data segment at 0x20000 (0x100 bytes from the file, 0x200 in memory). Patch files for it check: the key, each
 * write type, the all-or-nothing rule, code and out-of-program writes left out, loads of anchors with an offset,
 * configurable values, a title ID before the key, the title's guard, and text that isn't a patch file.
 *
 *   test_ppu_patch            the checks
 *   test_ppu_patch <out.elf>  writes the ELF (to check the key against another implementation)
 */
#undef NDEBUG
#include "ps3emu/ppu_patch.h"

#include <assert.h>
#include <stdio.h>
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

std::vector<uint8_t> make_elf()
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
    return e;
}

std::vector<uint8_t> s_elf;
std::vector<uint8_t> s_mem;
std::string s_key;

/* Fresh guest memory with the ELF's segments in it */
void load()
{
    s_mem.assign(0x30000, 0xEE);
    memcpy(&s_mem[0x10000], &s_elf[0x200], 0x1000);
    memcpy(&s_mem[0x20000], &s_elf[0x1200], 0x100);
    memset(&s_mem[0x20100], 0, 0x100);
}

int run(const std::string& text)
{
    load();
    return ppu_patch_apply_text(text.data(), text.size(), "test.yml", s_elf.data(), s_elf.size(), s_mem.data());
}

/* The text with the program's key in place of KEY */
std::string with_key(std::string t)
{
    for (size_t at; (at = t.find("KEY")) != std::string::npos;) t.replace(at, 3, s_key);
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

}  // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    s_elf = make_elf();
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
        "      - [ c_utf8, 0x2003A, 'Yo' ]\n"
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

    /* All or nothing: a code write leaves the patch out, data writes in it too */
    n = run(with_key(
        "Version: 1.2\n"
        "KEY:\n"
        "  Code:\n"
        "    Patch:\n"
        "      - [ be32, 0x20010, 1 ]\n"
        "      - [ be32, 0x10100, 0x4E800020 ]\n"
        "  Outside:\n"
        "    Patch:\n"
        "      - [ be32, 0x2FFF0, 1 ]\n"
        "  Across the end:\n"
        "    Patch:\n"
        "      - [ be32, 0x201FE, 1 ]\n"
        "  Adds code:\n"
        "    Patch:\n"
        "      - [ alloc, 0x01000000, 0x100 ]\n"
        "  Moves a file:\n"
        "    Patch:\n"
        "      - [ move_file, /dev_hdd0/a, /dev_hdd0/b ]\n"
        "  Not a number:\n"
        "    Patch:\n"
        "      - [ be16, 0x20010, 0x10000 ]\n"
        "  Fine:\n"
        "    Patch:\n"
        "      - [ be32, 0x20040, 5 ]\n"));
    assert(n == 1);
    assert(rd32(0x20010) == 0x10111213 && rd32(0x10100) == 0x60000000 && rd32(0x20040) == 5);
    printf("code, outside, across the end, alloc, move_file and too big: left out; the rest applied\n");

    /* Anchors and loads with an offset; configurable values; a title ID before the key; a block for another key */
    n = run(with_key(
        "Version: 1.2\n"
        "Anchors:\n"
        "  two: &two\n"
        "    - [ be32, 0x20100, 1 ]\n"
        "    - [ be32, 0x20104, 2 ]\n"
        "  note: &note\n"
        "    \"A note on a line of its own,\n"
        "    and on the next\"\n"
        "PPU-0000000000000000000000000000000000000000:\n"
        "  Not this one:\n"
        "    Patch:\n"
        "      - [ be32, 0x20000, 9 ]\n"
        "ABCD12345-KEY:\n"
        "  Loads:\n"
        "    Notes: *note\n"
        "    Patch:\n"
        "      - [ load, *two ]\n"
        "      - [ load, *two, 0x10 ]\n"
        "  Configurable:\n"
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
    assert(rd32(0x20000) == 0x00010203);
    assert(rd32(0x20100) == 1 && rd32(0x20104) == 2 && rd32(0x20110) == 1 && rd32(0x20114) == 2);
    assert(rd32(0x20120) == 7 && rd32(0x20124) == 8);
    printf("loads, configurable values, a title ID before the key: ok\n");

    /* The title's guard */
    ppu_patch_set_guard(guard);
    n = run(with_key("Version: 1.2\nKEY:\n  Guarded:\n    Patch:\n      - [ bef32, 0x20042, 1.0 ]\n"
                     "  Free:\n    Patch:\n      - [ be32, 0x20050, 3 ]\n"));
    assert(n == 1 && rd32(0x20040) == 0x40414243 && rd32(0x20050) == 3);
    ppu_patch_set_guard(NULL);
    printf("the guard: ok\n");

    /* Nothing for this program; not a patch file */
    assert(run("Version: 1.2\nPPU-1111111111111111111111111111111111111111:\n  X:\n    Patch:\n      - [ be32, 0x20000, 1 ]\n") == 0);
    assert(run("Version: 1.2\nKEY:\n  X:\n    Patch:\n      - [ be32, 0x20000, 1\n") == -1);
    assert(run("Version: 1.2\n  bad indent: 1\nback: 2\n") == -1);
    assert(run("- just\n- a list\n") == -1);
    assert(run(with_key("Version: 1.2\nKEY:\n  X:\n    Patch:\n      - [ load, *nothing ]\n")) == -1);
    printf("nothing for the program, and text that isn't a patch file: ok\n");
    puts("ok");
    return 0;
}

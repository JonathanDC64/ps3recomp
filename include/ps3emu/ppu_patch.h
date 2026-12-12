/*
 * ps3recomp -- patch files for the running program (RPCS3's patch.yml format, version 1.2)
 *
 * PS3_PATCHES=<file>|<file>... names the files. When the program has loaded, before any of its code runs, the
 * patches in them for the running game are picked as RPCS3 picks them:
 *
 * - its key: "PPU-" and the SHA-1 RPCS3 computes over the program headers and the loaded segments, or
 *   "<title ID>-PPU-..." with the running title's ID (ppu_patch_set_title);
 * - its "Games": the running title ID and version, or "All";
 * - one patch per "Group": the later file's, else in a file the one for this game rather than "All", else the first.
 *
 * Each picked patch is applied if every write in it changes data:
 *
 * - a write into the program's code (an executable section, or an SPU program the program carries) is not applied:
 *   the code was lifted from the original bytes, so a code change needs the program lifted again (unless the game's
 *   module was lifted with that patch: PS3_PATCHES_BUILT, ppu_patch_set_built);
 * - neither are writes outside the program's loaded segments, the patch types that need code, a debugger or the
 *   file system (alloc, calloc, jump, jumpl, jumpf, bpex, move_file, hide_file), and writes the title's guard
 *   refuses (ppu_patch_set_guard).
 *
 * The files are applied in their order, so where two write the same bytes the later file's stays. A patch is applied
 * whole or not at all. Each one gets a "[patch]" log line saying which, and why not. Without PS3_PATCHES nothing is
 * read and nothing changes. docs/PATCHES.md has the details.
 */
#ifndef PS3EMU_PPU_PATCH_H
#define PS3EMU_PPU_PATCH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A title's say on one write of `size` bytes at guest address `addr`: 0 lets it be. Otherwise it writes why not
 * into `why` (one short sentence, `cap` bytes with the NUL), and the patch holding the write is not applied. */
typedef int (*ppu_patch_guard_fn)(uint32_t addr, uint32_t size, char* why, size_t cap);

/* Set before the program loads; NULL (the default) lets every data write be. */
void ppu_patch_set_guard(ppu_patch_guard_fn fn);

/* The running game's title ID ("BLUS30443") and version ("01.00"), from its PARAM.SFO (TITLE_ID, APP_VER), for the
 * patches' "Games" and the "<title ID>-PPU-..." key. Set before the program loads. Unset or "": only patches for
 * "All" games apply. */
void ppu_patch_set_title(const char* title_id, const char* app_version);

/* The running program's key, "PPU-" and 40 hex digits; "" until a program loaded with PS3_PATCHES set. */
const char* ppu_patch_key(void);

/* The key of an ELF image (`elf`, `size` bytes) into `key` (45 bytes). 0 when it isn't a 64-bit big-endian ELF. */
int ppu_patch_elf_key(const uint8_t* elf, size_t size, char key[45]);

/* Called by the loader once the ELF's segments are in guest memory (`mem` + a guest address): the files PS3_PATCHES
 * names, applied. Returns the number of patches applied (0 without PS3_PATCHES). */
int ppu_patch_load(const uint8_t* elf, size_t size, uint8_t* mem);

/* The code patches the game's module was lifted and built with, one "<file>\t<patch name>" a line (<file> as it is
 * in PS3_PATCHES). Such a patch's writes into the code are applied to memory too, not refused: the module's lifted
 * code already has them. ppu_patch_load reads the list from the file PS3_PATCHES_BUILT names. */
void ppu_patch_set_built(const char* lines);

/* The same for one file's text, named `name` in the log: the number of patches applied, -1 when the text can't be
 * read as a patch file or the ELF isn't one. */
int ppu_patch_apply_text(const char* text, size_t len, const char* name, const uint8_t* elf, size_t size,
                         uint8_t* mem);

#ifdef __cplusplus
}
#endif

#endif /* PS3EMU_PPU_PATCH_H */

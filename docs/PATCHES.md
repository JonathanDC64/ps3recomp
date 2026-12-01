# Patch files

The runtime can apply RPCS3's patch files (`patch.yml`, format version 1.2) to the running program. Only patches
that change the program's data are applied. Code can't be patched at run time, because the code was lifted from the
original bytes.

The code is `runtime/patch/ppu_patch.cpp`, with the API in `include/ps3emu/ppu_patch.h`. The test is
`runtime/patch/tests/test_ppu_patch.cpp` (`ctest -R ppu_patch`).

## Turning it on

`PS3_PATCHES=<file>|<file>...` names the files. Without it, nothing is read and nothing changes.

`ppu_load_elf` calls `ppu_patch_load` once the program's segments are in guest memory, before any guest code runs.
Before that, the boot harness (`runtime/ppu/tests/boot_main.cpp`) reads the game's `PARAM.SFO` and hands its title ID
and version (`TITLE_ID`, `APP_VER`) to `ppu_patch_set_title`. A host with its own `main` calls it too.

## Which patches apply

The runtime picks patches the way RPCS3 does (`Utilities/bin_patch.cpp`, `patch_engine::apply`). In RPCS3 the player
also turns each patch on; here every patch in the files is on.

**The key.** A file's patches sit under the key of the program they're for. It is `PPU-` and the SHA-1 that RPCS3
computes over the program: each program header's type and flags, then, for each LOAD segment with memory, its
address, memory size and bytes. `<title ID>-PPU-...` keys are read too, with the running game's title ID only.
Patches under other keys are left alone, and the log lists those keys. `ppu_patch_key()` returns the running
program's key.

**Games.** A patch applies only to the games its `Games` names: the running title ID with its version (`01.00`) or
`All` versions, or the title `All` with the title ID `All`. A patch without `Games` never applies, as in RPCS3.
Without a title ID (`ppu_patch_set_title` not called), only patches for `All` games apply.

**Groups.** Patches with the same `Group` are alternatives, and only one of them applies. Across files, the later
file's patch wins. In one file, a patch for this title ID and version wins over one for `All` versions, and that over
one for `All` games, as in RPCS3. Between equals, the first in the file wins. The log names the patch that won.

**Order.** The files are applied in `PS3_PATCHES`'s order, so where two write the same bytes, the later file's
writes stay. In a file: the patches under the program's key, then those under the title's key; in each, the patches
for `All` games first and those for this game last, as RPCS3 orders them.

**A patch is applied whole or not at all.** It is left out, with a `[patch] ... not applied:` log line, when any
of these is true:
- **It writes into an executable section.** That is code, and changing it needs the program lifted again.
- **It writes into an SPU program the program carries.** These are 32-bit ELF images for the SPUs (`e_machine` 23)
  in the loaded segments, usually in the read-only data. They were lifted too, and the SPU runtime finds each one's
  lift by its bytes.
- **It writes outside the program's loaded segments.**
- **It uses a type that adds code, sets a debugger breakpoint or moves files:** `alloc`, `calloc`, `jump`, `jumpl`,
  `jumpf`, `bpex`, `move_file` or `hide_file`.
- **It uses a type name RPCS3 doesn't read,** such as its C++ names `c_utf8` or `code_alloc` (RPCS3 writes `cutf8`
  and `calloc`), or a number.
- **The title's guard refuses one of its writes.** A title can install one with `ppu_patch_set_guard`, for example
  to protect data its own code also changes.
- **An entry can't be read,** such as a value too big for its type, a missing value, an address without `0x`, a
  negative `load` offset, or a missing anchor.

**Supported types** (RPCS3's names):
- `byte`, `be16`, `be32`, `bd32`, `be64` and `bd64`;
- `le16`, `le32` and `le64`;
- `bef32`, `bef64`, `lef32` and `lef64`;
- `utf8` and `cutf8` (with a 0 byte after the text);
- `load`, which reads an anchor's entries, with an optional address offset. A `load` in a loaded anchor uses its own
  offset only, as in RPCS3.

**Numbers,** as RPCS3 reads them:
- Addresses: hex, starting with `0x`.
- Integers: hex (`0x...`), octal with a leading `0` (`010` is 8), or decimal. A negative value is stored as the
  signed type of the same size.
- Floats: decimal (`1.5`, `-2`, `1e-3`) or YAML's `.inf`, `-.inf` and `.nan`; not hex.
- A number can be the name of one of the patch's "Configurable Values". It then stands for that value's `Value`.
  In `utf8` and `cutf8` text, a name is text.

## Code patches in a module built with them

A title can build its game module again from a copy of the program with some code patches written into it (the
Demon's Souls port's setup does, for its mods). The runtime must then not refuse those patches, and their bytes
should be in guest memory too, so that the memory matches the code that runs.

`PS3_PATCHES_BUILT=<file>` names a list of those patches: one line each, the patch file's path as it is in
`PS3_PATCHES`, a tab, and the patch's name. A listed patch's writes into code are applied like its data writes, and
its log line ends in "its code built into the game's module". Everything else is checked as before: a code patch
that isn't listed (or is listed under another file) is still left out, and so is a patch that uses `alloc` or the
other types that add code. A list that can't be read lists nothing. `ppu_patch_set_built` sets the list directly.

## The reader

The reader handles the part of YAML these files use:
- block maps and sequences, by indentation;
- flow sequences, which may run over several lines;
- quoted and plain scalars, also over several lines, with YAML's escapes in double quotes (`é` and `\xE9` are
  written as UTF-8, as yaml-cpp writes them);
- comments;
- block scalars (`|`, `>`), read as text;
- anchors and aliases.

RPCS3's community `patch.yml` (3.2 MB) reads in full.

A file whose `Version` isn't 1.2 is read as 1.2, with a log line saying so. `Patch Version` and the Configurable
Values' types and ranges are not checked. A configurable value is always its `Value`: there is no player choice.

# Patch files

The runtime can apply RPCS3's patch files (`patch.yml`, format version 1.2) to the running program. Only patches
that change the program's data are applied. Code can't be patched at run time, because the code was lifted from the
original bytes.

The code is `runtime/patch/ppu_patch.cpp`, with the API in `include/ps3emu/ppu_patch.h`. The test is
`runtime/patch/tests/test_ppu_patch.cpp` (`ctest -R ppu_patch`).

## Turning it on

`PS3_PATCHES=<file>|<file>...` names the files. Without it, nothing is read and nothing changes.

`ppu_load_elf` calls `ppu_patch_load` once the program's segments are in guest memory, before any guest code runs.

## Which patches apply

**The key.** A file's patches sit under the key of the program they're for. It is `PPU-` and the SHA-1 that RPCS3
computes over the program: each program header's type and flags, then, for each LOAD segment with memory, its
address, memory size and bytes. `<title ID>-PPU-...` keys are read too. Patches under other keys are left alone, and
the log lists those keys. `ppu_patch_key()` returns the running program's key.

**A patch is applied whole or not at all.** It is left out, with a `[patch] ... not applied:` log line, when any
of these is true:
- **It writes into an executable section.** That is code, and changing it needs the program lifted again.
- **It writes outside the program's loaded segments.**
- **It uses a type that adds code or moves files:** `alloc`, `code_alloc`, `jump`, `jump_link`, `jump_func`,
  `bp_exec`, `move_file` or `hide_file`.
- **The title's guard refuses one of its writes.** A title can install one with `ppu_patch_set_guard`, for example
  to protect data its own code also changes.
- **An entry can't be read,** such as a value too big for its type, or a missing anchor.

**Supported types:**
- `byte`, `be16`, `be32`, `bd32`, `be64` and `bd64`;
- `le16`, `le32` and `le64`;
- `bef32`, `bef64`, `lef32` and `lef64`;
- `utf8` and `c_utf8`;
- `load`, which reads an anchor's entries, with an optional address offset.

**Values:**
- Hex (`0x...`) or decimal. A negative value is stored as the signed type of the same size.
- A value can be the name of one of the patch's "Configurable Values". It then stands for that value's `Value`.

## The reader

The reader handles the part of YAML these files use:
- block maps and sequences, by indentation;
- flow sequences, which may run over several lines;
- quoted and plain scalars;
- comments;
- block scalars (`|`, `>`), read as text;
- anchors and aliases.

RPCS3's community `patch.yml` (1.2 MB) reads in full.

Fields RPCS3 uses to pick patches (`Games`, `Group`, versions) are read but not checked. The key alone ties a patch
to the program.

/*
 * ps3recomp - a texture pack: bigger images, from a folder, in place of the title's textures
 *
 * A pack is a folder (and its subfolders) of DDS files, one per texture of the title it replaces. Each file is
 * named after the title's texture: its width, height and format class (fmt & 0x9F), and a hash of its level 0 as
 * the title stored it (rsx_texture_pack_hash):
 *
 *     <width>x<height>_<class, 2 hex digits>_<hash, 16 hex digits>.dds        e.g. 512x512_86_0123456789abcdef.dds
 *
 * When a texture of one of those names uploads, the renderer draws the file's image instead
 * (rsx_texture_override.h): DXT1, DXT3 or DXT5 (a DDS's DXT1/DXT3/DXT5 FourCC, or a DX10 header with BC1-3), of
 * any size that is a multiple of 4, with its own levels. Only the title's DXT textures (classes 0x86-0x88) are
 * looked up; the rest stay the title's.
 *
 * The image lives only in the host GPU's memory, so a pack doesn't grow the title's memory at all: the title loads
 * and uploads its own textures as before. A file is read when its texture uploads, on the renderer's thread.
 *
 * Knobs:
 *   RSX_TEXTURE_PACK=<folder>     the pack (UTF-8 path), opened once when the renderer starts
 *   RSX_TEXTURE_PACK_LOG=<file>   one line for every DXT texture asked: "<name> 1" when the pack has it, else
 *                                 "<name> 0", so a pack's maker can see which textures a run used
 */
#ifndef PS3RECOMP_RSX_TEXTURE_PACK_H
#define PS3RECOMP_RSX_TEXTURE_PACK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Open RSX_TEXTURE_PACK, if set, and ask it about every texture (rsx_texture_override_any). Once; again does
 * nothing. For the renderer's start. */
void rsx_texture_pack_start(void);

/* Open a pack folder in place of the last one: the count of its textures (0 for none, or no such folder). NULL
 * closes it. Textures already uploaded keep what they have until they upload again. */
int rsx_texture_pack_open(const char* folder);

/* Turn the open pack off, or on again (a port's key, to compare): 1 it is on now, 0 off, -1 no pack is open.
 * Every texture uploaded so far asks again at its next bind (rsx_texture_pack_epoch). Any thread. */
int rsx_texture_pack_toggle(void);

/* For the renderer: the count of toggles, 0 at the start. When it moves, every texture asks again. */
uint32_t rsx_texture_pack_epoch(void);

/* The hash in a pack file's name, of a texture's level 0 bytes:
 *   K = 0x9E3779B97F4A7C15, mix = splitmix64's finalizer (x ^= x >> 30; x *= 0xBF58476D1CE4E5B9;
 *   x ^= x >> 27; x *= 0x94D049BB133111EB; x ^= x >> 31), all mod 2^64;
 *   the bytes as little-endian 64-bit words w[0..n), the last one padded with zeros;
 *   h = bytes * K + sum over i of mix(w[i] + (i + 1) * K);  the hash is mix(h ^ bytes).
 * Each word is mixed with its place, so the sum is cheap here and in a pack maker's tools (it vectorises). */
uint64_t rsx_texture_pack_hash(const void* data, size_t bytes);

/* A texture's file name in a pack (the format above), into out (at least 64 bytes). */
void rsx_texture_pack_name(char* out, size_t size, uint32_t width, uint32_t height, uint32_t fmt, uint64_t hash);

#ifdef __cplusplus
}
#endif

#endif

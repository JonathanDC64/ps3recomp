/* edat.h -- transparent NPDRM (EDAT/SDAT) decryption for the filesystem layer.
 *
 * PSN content ships its payload as an EDAT: an NPD header followed by AES-encrypted
 * blocks. On hardware the guest does NOT decrypt these itself -- it calls
 * sceNpDrmIsAvailable(klicensee, path), which primes the kernel, and every later
 * cellFsOpen/read of that path returns PLAINTEXT. A runtime that opens the file
 * literally hands the guest ciphertext, and the guest reads a garbage header.
 *
 * ps1_netemu hits exactly this: it opens USRDIR/ISO.BIN.EDAT, finds nonsense, and
 * exits with `ExitPS1(): code=3` / `CoreBoot() failed`.
 *
 * So the FS layer resolves it instead: on open, a file beginning "NPD\0" is decrypted
 * once into a cache file and the cache is opened in its place. Every read/seek/stat
 * path above then works unchanged, which is why this is a path substitution rather
 * than a read hook.
 *
 * Scope: uncompressed EDATs with AES-CMAC block hashes -- the common case, and what
 * PSOne Classics use. Compressed blocks and the SHA1-HMAC hash modes are detected and
 * refused by name rather than silently mis-decrypted.
 *
 * Keys are the published NPDRM constants (the same ones RPCS3, scetool and every EDAT
 * tool carry); a license-type-3 "free" EDAT needs no per-console RAP. A type-1/2 EDAT
 * is bound to a RAP we do not have, and is refused with that stated.
 */
#ifndef PS3RECOMP_EDAT_H
#define PS3RECOMP_EDAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* True if the file at host_path starts with the NPD magic. Cheap: one 4-byte read. */
int edat_is_npd(const char* host_path);

/* A mod's plain copy of its locked file: for locked_path, an NPD file named "<name>.sdat" or "<name>.edat", the file
 * "<name>" beside it when that is a regular file, not NPD, and exactly the plaintext size the locked file's header
 * gives (the rule edat_resolve applies to the player's own decrypted copies). Mods often ship both, as the game's
 * disc does. Its path goes into buf and 1 comes back; else 0. Nothing is decrypted. */
int edat_mod_plain_copy(const char* locked_path, char* buf, size_t cap);

/* A mod's locked file that is one of the game's own, byte for byte: for mod_path, an NPD file, and game_path, the
 * game's file the guest asked for (which may not exist), game_path itself when it has the same size and bytes, else a
 * file in game_path's folder that does. Mods often carry a few of the game's locked files unchanged, at their place or
 * under a new name (a copy of a level's file for a new level); the game's file then serves it, through the player's
 * decrypted copy, as its plaintext is the same. Its path goes into buf and 1 comes back; else 0. Nothing is decrypted.
 * Lists that one folder, so only for a locked file with no plain copy beside it (edat_mod_plain_copy). */
int edat_mod_game_twin(const char* mod_path, const char* game_path, char* buf, size_t cap);

/* Decrypt in_path -> out_path. 0 on success, negative on failure (reason logged).
 * Not in a build with PS3RECOMP_NO_DECRYPT, nor is edat_selftest. */
int edat_decrypt_file(const char* in_path, const char* out_path);

/* The path the FS layer should actually open for `host_path`.
 *
 * Returns host_path unchanged when it is not an EDAT, or when decryption fails (the
 * caller then opens the original and the guest reports its own error -- better than
 * an open() failure it cannot attribute). Otherwise returns a path written into
 * `buf`:
 *   - with PS3_EDAT_PLAIN=<folder>, the player's own decrypted copy when that folder
 *     has one: at the file's path below PS3_VFS_ROOT (a file of the game's update, in
 *     PS3_VFS_UPDATE: below the folder's PS3_GAME), named "<name>.unedat" (RPCS3's
 *     Decrypt PS3 Binaries' name), of the size the header gives. Nothing is
 *     decrypted or written then.
 *   - else a cache of the runtime's own decryption: beside the source as
 *     "<name>.dec", or, with PS3_EDAT_CACHE=<folder>, in that folder as
 *     "<name>.<hash of the source's path>.dec" (the game folder is then only read).
 *     It is reused while it is newer than the source.
 * A build with PS3RECOMP_NO_DECRYPT has no decryptor and no keys: only the decrypted
 * copy counts, and without one host_path comes back (the reason logged).
 * Set PS3_EDAT=0 to disable the whole path. */
const char* edat_resolve(const char* host_path, char* buf, size_t cap);

/* Self-check of the AES-128 and AES-CMAC primitives against the FIPS-197 and
 * RFC 4493 vectors. Returns 0 if both match. Run once on first use: silently
 * wrong crypto here produces plausible-looking garbage, which is the single most
 * expensive failure mode this file can have. */
int edat_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_EDAT_H */

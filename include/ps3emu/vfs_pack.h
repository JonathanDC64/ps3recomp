#pragma once
/* The game pack: the game folder as a few big stored files (game-1.pack ... game-N.pack), read in place.
 * PS3_VFS_ROOT names part 1 (a file, not a folder); every host path below it ("<pack>/PS3_GAME/USRDIR/x") is a name
 * in the pack's index, looked up whatever its case. Read only. Without a pack (PS3_VFS_ROOT is a folder, or not set)
 * every call here is the plain C library call. On Windows there is no pack: the calls pass through.
 * Implementation: libs/filesystem/vfs_pack.c. */
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mounts the pack once, on first use (thread safe). 1 when PS3_VFS_ROOT is a valid pack, 0 otherwise. */
int ps3_vfs_pack_active(void);
/* 1 when `path` is the pack's path or below it. Cheap. 0 when no pack is mounted. */
int ps3_vfs_pack_owns(const char* path);

/* fopen / stat / fstat that also take a pack path. A pack file is read only (a write mode: NULL, EROFS). */
FILE* ps3_vfs_fopen(const char* path, const char* mode);
int   ps3_vfs_stat(const char* path, struct stat* st);
int   ps3_vfs_fstat(FILE* f, struct stat* st);

/* A folder's children (no "." and ".."), names in their own case; *is_dir tells a folder from a file. */
typedef struct ps3_vfs_dir ps3_vfs_dir;
ps3_vfs_dir* ps3_vfs_opendir(const char* path);
const char*  ps3_vfs_readdir(ps3_vfs_dir* d, int* is_dir);
void         ps3_vfs_closedir(ps3_vfs_dir* d);

/* The whole file in malloc'd memory (free() it), its size in *size; NULL on failure. */
void* ps3_vfs_read_all(const char* path, size_t* size);

#ifdef __cplusplus
}
#endif

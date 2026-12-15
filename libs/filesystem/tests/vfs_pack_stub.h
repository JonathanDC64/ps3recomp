/* The game pack's calls (include/ps3emu/vfs_pack.h) with no pack: the plain C library calls. For a test that
 * includes a source which calls them and is built on its own, without libs/filesystem/vfs_pack.c. */
#pragma once
#include "ps3emu/vfs_pack.h"
#include <stdio.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#define PS3_STUB_FILENO(f) _fileno(f)
#else
#define PS3_STUB_FILENO(f) fileno(f)
#endif

int ps3_vfs_pack_active(void) { return 0; }
int ps3_vfs_pack_owns(const char* path) { (void)path; return 0; }
FILE* ps3_vfs_fopen(const char* path, const char* mode) { return fopen(path, mode); }
int ps3_vfs_stat(const char* path, struct stat* st) { return stat(path, st); }
int ps3_vfs_fstat(FILE* f, struct stat* st) { return fstat(PS3_STUB_FILENO(f), st); }
ps3_vfs_dir* ps3_vfs_opendir(const char* path) { (void)path; return NULL; }
const char* ps3_vfs_readdir(ps3_vfs_dir* d, int* is_dir) { (void)d; (void)is_dir; return NULL; }
void ps3_vfs_closedir(ps3_vfs_dir* d) { (void)d; }
void* ps3_vfs_read_all(const char* path, size_t* size) { (void)path; (void)size; return NULL; }

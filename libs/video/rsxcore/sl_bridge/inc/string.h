/*
 * string.h: a stand-in so the Streamline headers parse with no C++ library (MIT).
 * This source is ours. The bridge is built with no standard include folders
 * (build_sl_bridge.cmake); the headers name these and use them only in inline
 * helpers the bridge never calls, so declarations are all that is needed.
 */
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
int memcmp(const void*, const void*, size_t);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
size_t strlen(const char*);
#ifdef __cplusplus
}
#endif

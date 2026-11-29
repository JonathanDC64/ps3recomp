/*
 * ps3recomp - the sys_memory window's place in the guest space (vm.h: vm_sysmem_size, vm_sysmem_base)
 */
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS   /* getenv */
#endif
#include "vm.h"

#include <stdio.h>
#include <stdlib.h>

#define VM_SYSMEM_MB_DEFAULT 256u
#define VM_SYSMEM_MB_MAX     511u   /* from 0x30100000: right above a PRX lifted at 0x30000000 */

static volatile uint32_t s_sysmem_size;   /* 0 until the first call */

uint32_t vm_sysmem_size(void)
{
    uint32_t size = s_sysmem_size;
    if (size) return size;
    uint32_t mb = VM_SYSMEM_MB_DEFAULT;
    const char* e = getenv("PS3_SYSMEM_MB");
    if (e && *e) {
        char* end = NULL;
        const unsigned long v = strtoul(e, &end, 10);
        if (end != e && !*end && v >= VM_SYSMEM_MB_DEFAULT && v <= VM_SYSMEM_MB_MAX)
            mb = (uint32_t)v;
        else
            fprintf(stderr, "[vm] PS3_SYSMEM_MB=%s is not a size from %u to %u (MB): %u\n", e,
                    VM_SYSMEM_MB_DEFAULT, VM_SYSMEM_MB_MAX, VM_SYSMEM_MB_DEFAULT);
    }
    size = mb << 20;
    if (mb != VM_SYSMEM_MB_DEFAULT)
        fprintf(stderr, "[vm] sys_memory window: %u MB at 0x%08X (PS3_SYSMEM_MB)\n", mb, VM_SYSMEM_END - size);
    /* (The first call is the main thread's, before any other thread: a later one only reads.) */
    s_sysmem_size = size;
    return size;
}

uint32_t vm_sysmem_base(void)
{
    return VM_SYSMEM_END - vm_sysmem_size();
}

#define VM_SYSMEM_HIGH_MB_MAX ((VM_SYSMEM_HIGH_END - VM_SYSMEM_HIGH_BASE) >> 20)   /* 608 */

static volatile uint32_t s_high_size;   /* 0 until the first call */
static volatile int s_high_read;

uint32_t vm_sysmem_high_size(void)
{
    if (s_high_read) return s_high_size;
    uint32_t mb = 0;
    const char* e = getenv("PS3_SYSMEM_HIGH_MB");
    if (e && *e) {
        char* end = NULL;
        const unsigned long v = strtoul(e, &end, 10);
        if (end != e && !*end && v >= 1 && v <= VM_SYSMEM_HIGH_MB_MAX)
            mb = (uint32_t)v;
        else
            fprintf(stderr, "[vm] PS3_SYSMEM_HIGH_MB=%s is not a size from 1 to %u (MB): no second range\n", e,
                    (unsigned)VM_SYSMEM_HIGH_MB_MAX);
    }
    if (mb)
        fprintf(stderr, "[vm] sys_memory window, second range: %u MB at 0x%08X (PS3_SYSMEM_HIGH_MB)\n", mb,
                VM_SYSMEM_HIGH_BASE);
    /* (The first call is the main thread's, before any other thread: a later one only reads.) */
    s_high_size = mb << 20;
    s_high_read = 1;
    return s_high_size;
}

int vm_in_sysmem(uint32_t addr)
{
    if (addr >= vm_sysmem_base() && addr < VM_SYSMEM_END) return 1;
    return addr >= VM_SYSMEM_HIGH_BASE && addr - VM_SYSMEM_HIGH_BASE < vm_sysmem_high_size();
}

uint32_t vm_sysmem_take(uint32_t* low, uint32_t* high, uint32_t size, uint32_t align)
{
    if (!size || !align || (align & (align - 1))) return 0;
    /* (64-bit sums: a size near 4 GB must not wrap past the end) */
    if (!*low) *low = vm_sysmem_base();
    uint64_t at = ((uint64_t)*low + align - 1) & ~(uint64_t)(align - 1);
    if (at + size <= VM_SYSMEM_END) {
        *low = (uint32_t)(at + size);
        return (uint32_t)at;
    }
    const uint32_t hsize = vm_sysmem_high_size();
    if (!hsize) return 0;
    if (!*high) *high = VM_SYSMEM_HIGH_BASE;
    at = ((uint64_t)*high + align - 1) & ~(uint64_t)(align - 1);
    if (at + size <= (uint64_t)VM_SYSMEM_HIGH_BASE + hsize) {
        *high = (uint32_t)(at + size);
        return (uint32_t)at;
    }
    return 0;
}

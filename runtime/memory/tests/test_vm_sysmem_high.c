/*
 * ps3recomp - the sys_memory window's second range and vm_sysmem_take (runtime/memory/vm_sysmem.c)
 *
 * test_vm_sysmem_high <expected MB> [PS3_SYSMEM_HIGH_MB's value]: the knob is read once, so each value is its own run
 * (CMake's add_test lines). The first range is the default 256 MB (0x40000000-0x50000000) in every run.
 */
#define _CRT_SECURE_NO_WARNINGS   /* putenv */
#include "vm.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv)
{
    assert(argc == 2 || argc == 3);
    const unsigned want = (unsigned)strtoul(argv[1], NULL, 10);
    static char env[64];
    if (argc == 3) {
        snprintf(env, sizeof env, "PS3_SYSMEM_HIGH_MB=%s", argv[2]);
#ifdef _WIN32
        _putenv(env);
#else
        putenv(env);
#endif
    }
    const uint32_t high = vm_sysmem_high_size();
    assert(high == (uint32_t)want << 20);
    assert(vm_sysmem_high_size() == high);   /* (read once) */
    assert(VM_SYSMEM_HIGH_BASE + high <= VM_SYSMEM_HIGH_END);
    assert(VM_SYSMEM_HIGH_END <= 0x80000000u);   /* never across the signed boundary */
    assert(vm_sysmem_base() == 0x40000000u);

    /* vm_in_sysmem: the first range always, the second only when on */
    assert(vm_in_sysmem(0x40000000u) && vm_in_sysmem(0x4FFFFFFFu));
    assert(!vm_in_sysmem(0x3FFFFFFFu) && !vm_in_sysmem(0x50000000u));
    assert(!vm_in_sysmem(VM_SYSMEM_HIGH_BASE - 1));
    assert(vm_in_sysmem(VM_SYSMEM_HIGH_BASE) == (high != 0));
    if (high) {
        assert(vm_in_sysmem(VM_SYSMEM_HIGH_BASE + high - 1));
        assert(!vm_in_sysmem(VM_SYSMEM_HIGH_BASE + high));
    }

    /* vm_sysmem_take: the first range while a block fits there */
    uint32_t low = 0, hi = 0;
    assert(vm_sysmem_take(&low, &hi, 0x100000u, 0x100000u) == 0x40000000u);
    assert(vm_sysmem_take(&low, &hi, 0x10000u, 0x10000u) == 0x40100000u);
    assert(vm_sysmem_take(&low, &hi, 0x100000u, 0x100000u) == 0x40200000u);   /* aligned up */
    /* The answers the bump allocator always gave: no size is the next aligned address, and nothing is taken */
    assert(vm_sysmem_take(&low, &hi, 0, 0x10000u) == 0x40300000u && low == 0x40300000u);
    assert(vm_sysmem_take(&low, &hi, 0, 0x100000u) == 0x40300000u && low == 0x40300000u);
    {   /* an alignment that is not a power of two is rounded to as VM_ALIGN_UP does (on copies: the rest goes on) */
        uint32_t l2 = 0x40310000u, h2 = hi;
        assert(vm_sysmem_take(&l2, &h2, 0x10000u, 0x30000u) == 0x40310000u && l2 == 0x40320000u);
        assert(vm_sysmem_take(&l2, &h2, 0x10000u, 0) == 0);   /* no alignment: none (every caller passes one) */
    }
    /* A block bigger than what the first range has left: the second range, or none */
    const uint32_t big = 0x0FD00000u + 0x10000u;   /* 253 MB + 64 KB: more than the 253 MB left */
    const uint32_t at = vm_sysmem_take(&low, &hi, big, 0x100000u);
    if (high >= big) {
        assert(at == VM_SYSMEM_HIGH_BASE);
        /* the first range still takes what fits there */
        assert(vm_sysmem_take(&low, &hi, 0x100000u, 0x100000u) == 0x40300000u);
        /* the second range continues after its first block */
        assert(vm_sysmem_take(&low, &hi, 0x10000u, 0x10000u) == 0x40400000u);
    } else {
        assert(at == 0);
        /* without a second range, one that doesn't fit still moves the bump to the aligned address, as it did */
        uint32_t l3 = 0x40310000u, h3 = 0;
        assert(vm_sysmem_take(&l3, &h3, big, 0x100000u) == 0 && l3 == (high ? 0x40310000u : 0x40400000u));
    }
    /* Fill the first range to its end: then blocks go high, then none */
    const uint32_t left = VM_SYSMEM_END - low;
    assert(vm_sysmem_take(&low, &hi, left, 0x10000u) != 0);
    assert(low == VM_SYSMEM_END);
    const uint32_t next = vm_sysmem_take(&low, &hi, 0x10000u, 0x10000u);
    if (high) {
        assert(next >= VM_SYSMEM_HIGH_BASE && next + 0x10000u <= VM_SYSMEM_HIGH_BASE + high);
        assert(vm_sysmem_take(&low, &hi, high, 0x10000u) == 0);   /* no longer fits whole */
    } else {
        assert(next == 0);
    }
    /* A size near 4 GB doesn't wrap */
    assert(vm_sysmem_take(&low, &hi, 0xFFFF0000u, 0x10000u) == 0);

    printf("test_vm_sysmem_high: %s -> %u MB at 0x%08X ok\n", argc == 3 ? argv[2] : "(none)", want,
           VM_SYSMEM_HIGH_BASE);
    return 0;
}

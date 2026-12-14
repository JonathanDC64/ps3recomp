/*
 * ps3recomp - the title's loading screen, as the port sees it (rsx_load_hint.h)
 */
#include "rsx_load_hint.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

static volatile long s_count;

void rsx_load_hint_screen(void)
{
#if defined(_MSC_VER)
    _InterlockedIncrement(&s_count);
#else
    __atomic_add_fetch(&s_count, 1, __ATOMIC_RELAXED);
#endif
}

uint32_t rsx_load_hint_count(void)
{
#if defined(_MSC_VER)
    return (uint32_t)s_count;
#else
    return (uint32_t)__atomic_load_n(&s_count, __ATOMIC_RELAXED);
#endif
}

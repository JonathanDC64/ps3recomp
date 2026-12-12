/* shims.c: what a C runtime would give bridge_sl.cpp, written freestanding (MIT).
   Built with /GS- /X /Zl /GR- and linked /NODEFAULTLIB against the kernel32 import lib only. */
#include <stddef.h>

typedef void (__cdecl *vfn)(void);

int _fltused = 1;                       /* the compiler marks "float code present" with this */

/* the compiler calls these for struct copies and clears; rep movsb/stosb, so it cannot turn them back into a call to themselves */
void *__cdecl memcpy(void *d, const void *s, size_t n)
{
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) :: "memory");
    return r;
}
void *__cdecl memset(void *d, int c, size_t n)
{
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
void *__cdecl memmove(void *d, const void *s, size_t n)
{
    unsigned char *dd = (unsigned char *)d;
    const unsigned char *ss = (const unsigned char *)s;
    if (dd <= ss || dd >= ss + n) return memcpy(d, s, n);
    dd += n; ss += n;
    __asm__ volatile("std\n\trep movsb\n\tcld" : "+D"(dd), "+S"(ss), "+c"(n) :: "memory");   /* the last byte first */
    return d;
}
int __cdecl memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; ++i)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

/* C++ static initialisers: the .CRT$XCU entries sit between these markers */
#pragma section(".CRT$XCA", read)
#pragma section(".CRT$XCZ", read)
__declspec(allocate(".CRT$XCA")) vfn __xc_a[] = { 0 };
__declspec(allocate(".CRT$XCZ")) vfn __xc_z[] = { 0 };

/* DllMain (/entry:bridge_main) */
int __stdcall bridge_main(void *inst, unsigned long reason, void *reserved)
{
    (void)inst; (void)reserved;
    if (reason == 1)                                 /* DLL_PROCESS_ATTACH */
        for (vfn *f = __xc_a + 1; f < __xc_z; ++f) if (*f) (*f)();
    return 1;
}

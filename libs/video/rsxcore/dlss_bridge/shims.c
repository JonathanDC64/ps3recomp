/* shims.c: what the MSVC static runtime would give nvsdk_ngx_d.lib, written freestanding (MIT).
   Built with /GS- /X /Zl and linked /NODEFAULTLIB against .def-made import libs only. */
#include <stddef.h>
#include <stdint.h>

typedef void (__cdecl *vfn)(void);
typedef struct { void *p; } SRWLOCK, CONDVAR;                 /* SRWLOCK_INIT / CONDITION_VARIABLE_INIT are all-zero */
#define K32 __declspec(dllimport) __stdcall
void K32 AcquireSRWLockExclusive(SRWLOCK *);
void K32 ReleaseSRWLockExclusive(SRWLOCK *);
int  K32 SleepConditionVariableSRW(CONDVAR *, SRWLOCK *, unsigned long ms, unsigned long flags);
void K32 WakeAllConditionVariable(CONDVAR *);
__declspec(dllimport) void *__cdecl malloc(size_t); __declspec(dllimport) void __cdecl free(void *);
__declspec(dllimport) void __cdecl bad_alloc_thrower(void) __asm__("?_Xbad_alloc@std@@YAXXZ");   /* msvcp140, the one the lib imports too */

int _fltused = 1;                       /* the compiler marks "float code present" with this */

/* operator new / delete: heap of ucrtbase; new never returns NULL */
void *__cdecl op_new(size_t n) __asm__("??2@YAPEAX_K@Z");
void  __cdecl op_delete(void *p) __asm__("??3@YAXPEAX@Z");
void *__cdecl op_new(size_t n) { void *p = malloc(n ? n : 1); if (!p) bad_alloc_thrower(); return p; }
void  __cdecl op_delete(void *p) { free(p); }

/* atexit: own table (the static CRT's is not here), run in reverse on FreeLibrary */
static vfn   g_ae[256];
static int   g_ae_n;
static SRWLOCK g_ae_lock;
int __cdecl atexit(vfn f)
{
    int ok = 0;
    AcquireSRWLockExclusive(&g_ae_lock);
    if (g_ae_n < 256) { g_ae[g_ae_n++] = f; ok = 1; }
    ReleaseSRWLockExclusive(&g_ae_lock);
    return ok ? 0 : -1;
}
static void run_atexit(void)
{
    for (;;) {
        vfn f = 0;
        AcquireSRWLockExclusive(&g_ae_lock);
        if (g_ae_n > 0) f = g_ae[--g_ae_n];
        ReleaseSRWLockExclusive(&g_ae_lock);
        if (!f) break;
        f();
    }
}

/* thread-safe function-local statics, the MS ABI: guard 0 = not built, -1 = being built, else the epoch it finished in */
enum { EPOCH_START = (int)0x80000000 };
__declspec(thread) int _Init_thread_epoch = EPOCH_START;
static int     g_epoch = EPOCH_START;
static SRWLOCK g_init_lock;
static CONDVAR g_init_cv;
void __cdecl _Init_thread_header(int *once)
{
    AcquireSRWLockExclusive(&g_init_lock);
    if (*once == 0) {
        *once = -1;
    } else {
        while (*once == -1) {
            SleepConditionVariableSRW(&g_init_cv, &g_init_lock, 100, 0);
            if (*once == 0) { *once = -1; ReleaseSRWLockExclusive(&g_init_lock); return; }   /* builder gave up: we build */
        }
        _Init_thread_epoch = g_epoch;
    }
    ReleaseSRWLockExclusive(&g_init_lock);
}
void __cdecl _Init_thread_footer(int *once)
{
    AcquireSRWLockExclusive(&g_init_lock);
    ++g_epoch; *once = g_epoch; _Init_thread_epoch = g_epoch;
    ReleaseSRWLockExclusive(&g_init_lock);
    WakeAllConditionVariable(&g_init_cv);
}
void __cdecl _Init_thread_abort(int *once)            /* the constructor threw: let another thread try */
{
    AcquireSRWLockExclusive(&g_init_lock);
    *once = 0;
    ReleaseSRWLockExclusive(&g_init_lock);
    WakeAllConditionVariable(&g_init_cv);
}

/* /GS: cookie seeded in bridge_main before any code that checks it runs; mismatch -> fast fail */
uintptr_t __security_cookie = 0x00002B992DDFA232ull;
void __cdecl __security_check_cookie(uintptr_t c)
{
    if (c != __security_cookie) __asm__ volatile("int $0x29" :: "c"(2) : "memory");   /* FAST_FAIL_STACK_COOKIE_CHECK_FAILURE */
}
static void seed_cookie(void)
{
    uintptr_t v = (uintptr_t)__builtin_ia32_rdtsc() ^ (uintptr_t)&v ^ (uintptr_t)&g_ae ^ __security_cookie;
    v = (v ^ (v >> 29)) * 0xBF58476D1CE4E5B9ull;
    v &= 0x0000FFFFFFFFFFFFull;                     /* top 16 bits zero, as MS does */
    if (v == 0 || v == 0x00002B992DDFA232ull) v = 0x00002B992DDFA233ull;
    __security_cookie = v;
}
/* exception-handler stubs for functions with a GS cookie; we check the cookie at the epilogue only */
int __cdecl __GSHandlerCheck(void *rec, void *frame, void *ctx, void *dc) { (void)rec; (void)frame; (void)ctx; (void)dc; return 1; /* ExceptionContinueSearch */ }
int __cdecl __CxxFrameHandler3(void *, void *, void *, void *);   /* vcruntime140 (import) */
int __cdecl __GSHandlerCheck_EH(void *rec, void *frame, void *ctx, void *dc)
{
    return __CxxFrameHandler3(rec, frame, ctx, dc);  /* handler data begins with the FuncInfo RVA, as the C++ handler wants */
}
static void __cdecl noop_icall_check(void *p) { (void)p; }        /* CFG check: not enabled, nothing to check */
void (__cdecl *__guard_check_icall_fptr)(void *) = noop_icall_check;

/* C++ static initialisers: the lib's 5 .CRT$XCU entries sit between these markers */
#pragma section(".CRT$XCA", read)
#pragma section(".CRT$XCZ", read)
#pragma section(".CRT$XLA", read)
#pragma section(".CRT$XLZ", read)
__declspec(allocate(".CRT$XCA")) vfn __xc_a[] = { 0 };
__declspec(allocate(".CRT$XCZ")) vfn __xc_z[] = { 0 };

/* implicit TLS (__declspec(thread) in the lib): directory as MS's tlssup does */
typedef void (__stdcall *tlscb)(void *, unsigned long, void *);
#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
#pragma section(".rdata$T", read)
__declspec(allocate(".tls")) char _tls_start = 0;
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;
__declspec(allocate(".CRT$XLA")) tlscb __xl_a = 0;
__declspec(allocate(".CRT$XLZ")) tlscb __xl_z = 0;
unsigned long _tls_index = 0;
typedef struct { unsigned long long start, end, index, callbacks; unsigned long zero, chars; } TLSDIR;
__declspec(allocate(".rdata$T")) const TLSDIR _tls_used = {
    (unsigned long long)&_tls_start, (unsigned long long)&_tls_end, (unsigned long long)&_tls_index,
    (unsigned long long)(&__xl_a + 1), 0, 0 };

/* DllMain (/entry:bridge_main) */
int __stdcall bridge_main(void *inst, unsigned long reason, void *reserved)
{
    (void)inst;
    if (reason == 1) {                               /* DLL_PROCESS_ATTACH */
        seed_cookie();
        for (vfn *f = __xc_a + 1; f < __xc_z; ++f) if (*f) (*f)();
    } else if (reason == 0 && !reserved) {           /* DLL_PROCESS_DETACH by FreeLibrary; at process exit the OS frees all */
        run_atexit();
    }
    return 1;
}

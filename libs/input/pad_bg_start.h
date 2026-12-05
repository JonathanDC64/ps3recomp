/* A slow start run once, on a thread of its own, that nobody waits for (Windows; cellPad.c's SDL3 backend).
 *
 * SDL_InitSubSystem(SDL_INIT_GAMEPAD) can take tens of seconds on some PCs (a remapping tool's virtual pad), and it
 * holds SDL's joystick lock all the while. cellPadInit and the menus' cellPad_host_pads only ask whether it is
 * ready; until it is, there are no SDL pads (the Sony pads over HID and the keyboard still work).
 *
 * The thread stays for the life of the process once the start is done, reading its own window messages: SDL makes
 * windows on the thread that starts it (its HID layer's device-change window), and Windows only delivers their
 * messages to that thread, and destroys them when it ends. tests/test_pad_bg_start.c
 * runs it with a stand-in start the test holds. */
#ifndef PS3RECOMP_PAD_BG_START_H
#define PS3RECOMP_PAD_BG_START_H

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

enum { PAD_BG_IDLE = 0, PAD_BG_STARTING = 1, PAD_BG_READY = 2, PAD_BG_FAILED = 3 };

typedef struct PadBgStart {
    INIT_ONCE once;
    volatile LONG state;               /* PAD_BG_* */
    int (*fn)(void* arg);              /* the start: nonzero when it worked */
    void* arg;
} PadBgStart;

#define PAD_BG_START_INIT(fn, arg) { INIT_ONCE_STATIC_INIT, PAD_BG_IDLE, (fn), (arg) }

static DWORD WINAPI pad_bg_start_thread(void* p)
{
    PadBgStart* s = (PadBgStart*)p;
    const int ok = s->fn(s->arg);
    InterlockedExchange(&s->state, ok ? PAD_BG_READY : PAD_BG_FAILED);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static BOOL CALLBACK pad_bg_start_once(PINIT_ONCE once, void* p, void** ctx)
{
    (void)once; (void)ctx;
    PadBgStart* s = (PadBgStart*)p;
    InterlockedExchange(&s->state, PAD_BG_STARTING);
    HANDLE t = CreateThread(NULL, 0, pad_bg_start_thread, s, 0, NULL);
    if (t) {
        CloseHandle(t);
    } else {   /* (no thread: start here and wait, as before) */
        InterlockedExchange(&s->state, s->fn(s->arg) ? PAD_BG_READY : PAD_BG_FAILED);
    }
    return TRUE;
}

/* Starts it the first time; never waits. */
static void pad_bg_start(PadBgStart* s)
{
    InitOnceExecuteOnce(&s->once, pad_bg_start_once, s, NULL);
}

/* PAD_BG_*; PAD_BG_READY once the start worked (a full barrier, so what the start wrote is seen after it). */
static LONG pad_bg_state(PadBgStart* s)
{
    return InterlockedCompareExchange(&s->state, 0, 0);
}

#endif /* PS3RECOMP_PAD_BG_START_H */

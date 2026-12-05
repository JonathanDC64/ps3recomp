/* pad_bg_start.h: SDL's gamepad start on a thread of its own (cellPad.c, Windows). A stand-in start that takes
 * 400 ms, as SDL_InitSubSystem(SDL_INIT_GAMEPAD) can take ~40 s on some PCs: nobody waits for it, it runs once,
 * and its thread stays to read the window messages of what it made (SDL's HID device-change window). */
#include <assert.h>
#include <stdio.h>
#include "pad_bg_start.h"

#define SLOW_MS 400

static volatile LONG s_runs;
static volatile LONG s_msgs;
static DWORD s_fn_thread;
static HWND s_wnd;

static LRESULT CALLBACK test_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_APP + 1) {
        InterlockedIncrement(&s_msgs);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int slow_start(void* arg)
{
    (void)arg;
    InterlockedIncrement(&s_runs);
    s_fn_thread = GetCurrentThreadId();
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = test_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"pad_bg_start_test";
    RegisterClassExW(&wc);
    s_wnd = CreateWindowExW(0, wc.lpszClassName, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    Sleep(SLOW_MS);
    return 1;
}

static int failed_start(void* arg)
{
    (void)arg;
    return 0;
}

static DWORD WINAPI racer(void* p)
{
    pad_bg_start((PadBgStart*)p);
    return 0;
}

/* Waits up to ms for the state; returns it. */
static LONG wait_state(PadBgStart* s, LONG want, DWORD ms)
{
    const ULONGLONG end = GetTickCount64() + ms;
    LONG st;
    while ((st = pad_bg_state(s)) != want && GetTickCount64() < end) Sleep(5);
    return st;
}

int main(void)
{
    static PadBgStart s = PAD_BG_START_INIT(slow_start, NULL);
    assert(pad_bg_state(&s) == PAD_BG_IDLE);

    /* Never waits: the callers (cellPadInit, the menus) go on at once. Two more threads ask at the same time. */
    const ULONGLONG t0 = GetTickCount64();
    pad_bg_start(&s);
    HANDLE r[2];
    for (int i = 0; i < 2; i++) r[i] = CreateThread(NULL, 0, racer, &s, 0, NULL);
    WaitForMultipleObjects(2, r, TRUE, INFINITE);
    for (int i = 0; i < 2; i++) CloseHandle(r[i]);
    pad_bg_start(&s);
    const ULONGLONG waited = GetTickCount64() - t0;
    printf("start returned after %llu ms\n", waited);
    assert(waited < SLOW_MS / 2);
    assert(pad_bg_state(&s) == PAD_BG_STARTING);

    /* Then it is ready, once, and on a thread of its own. */
    assert(wait_state(&s, PAD_BG_READY, 10000) == PAD_BG_READY);
    printf("ready after %llu ms\n", GetTickCount64() - t0);
    assert(GetTickCount64() - t0 >= SLOW_MS - 20);
    assert(s_runs == 1);
    assert(s_fn_thread != 0 && s_fn_thread != GetCurrentThreadId());
    pad_bg_start(&s);
    Sleep(50);
    assert(s_runs == 1);

    /* Its thread stays and reads the messages of the window it made. */
    assert(s_wnd && IsWindow(s_wnd));
    assert(GetWindowThreadProcessId(s_wnd, NULL) == s_fn_thread);
    PostMessageW(s_wnd, WM_APP + 1, 0, 0);
    PostMessageW(s_wnd, WM_APP + 1, 0, 0);
    const ULONGLONG end = GetTickCount64() + 5000;
    while (s_msgs < 2 && GetTickCount64() < end) Sleep(5);
    assert(s_msgs == 2);

    /* A start that fails is never ready. */
    static PadBgStart f = PAD_BG_START_INIT(failed_start, NULL);
    pad_bg_start(&f);
    assert(wait_state(&f, PAD_BG_FAILED, 10000) == PAD_BG_FAILED);
    pad_bg_start(&f);
    assert(pad_bg_state(&f) == PAD_BG_FAILED);

    printf("pad_bg_start: all passed\n");
    return 0;
}

/* pad_bg_start.h: SDL's gamepad start on a thread of its own (cellPad.c, Windows). The stand-in start doesn't end
 * until the test lets it, as SDL_InitSubSystem(SDL_INIT_GAMEPAD) can take ~40 s on some PCs: nobody waits for it,
 * it runs once, and its thread stays to read the window messages of what it made (SDL's HID device-change window).
 * No wall-clock budgets: the start is held by an event, so a loaded machine can't flip a result. */
#include <assert.h>
#include <stdio.h>
#include "pad_bg_start.h"

static HANDLE s_gate;   /* the stand-in start ends when this is set */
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

static int held_start(void* arg)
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
    WaitForSingleObject(s_gate, INFINITE);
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
    s_gate = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(s_gate);
    static PadBgStart s = PAD_BG_START_INIT(held_start, NULL);
    assert(pad_bg_state(&s) == PAD_BG_IDLE);

    /* Never waits: the callers (cellPadInit, the menus) go on while the start is still held. Two more threads ask
     * at the same time. */
    pad_bg_start(&s);
    HANDLE r[2];
    for (int i = 0; i < 2; i++) r[i] = CreateThread(NULL, 0, racer, &s, 0, NULL);
    assert(WaitForMultipleObjects(2, r, TRUE, 60000) == WAIT_OBJECT_0);
    for (int i = 0; i < 2; i++) CloseHandle(r[i]);
    pad_bg_start(&s);
    assert(pad_bg_state(&s) == PAD_BG_STARTING);
    printf("start returned with the start still running\n");

    /* Then it is ready, once, and on a thread of its own. */
    SetEvent(s_gate);
    assert(wait_state(&s, PAD_BG_READY, 60000) == PAD_BG_READY);
    assert(s_runs == 1);
    assert(s_fn_thread != 0 && s_fn_thread != GetCurrentThreadId());
    pad_bg_start(&s);
    assert(pad_bg_state(&s) == PAD_BG_READY);
    assert(s_runs == 1);

    /* Its thread stays and reads the messages of the window it made. */
    assert(s_wnd && IsWindow(s_wnd));
    assert(GetWindowThreadProcessId(s_wnd, NULL) == s_fn_thread);
    PostMessageW(s_wnd, WM_APP + 1, 0, 0);
    PostMessageW(s_wnd, WM_APP + 1, 0, 0);
    const ULONGLONG end = GetTickCount64() + 60000;
    while (s_msgs < 2 && GetTickCount64() < end) Sleep(5);
    assert(s_msgs == 2);

    /* A start that fails is never ready. */
    static PadBgStart f = PAD_BG_START_INIT(failed_start, NULL);
    pad_bg_start(&f);
    assert(wait_state(&f, PAD_BG_FAILED, 60000) == PAD_BG_FAILED);
    pad_bg_start(&f);
    assert(pad_bg_state(&f) == PAD_BG_FAILED);

    printf("pad_bg_start: all passed\n");
    return 0;
}

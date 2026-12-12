# Platform Abstraction Layer

How ps3recomp handles cross-platform compatibility between Windows and POSIX (Linux/macOS) systems.

---

## Table of Contents

1. [Design Philosophy](#design-philosophy)
2. [Threading](#threading)
3. [Synchronization Primitives](#synchronization-primitives)
4. [Networking](#networking)
5. [Timers and Clocks](#timers-and-clocks)
6. [Memory Management](#memory-management)
7. [Audio](#audio)
8. [Input](#input)
9. [Cryptographic RNG](#cryptographic-rng)
10. [Filesystem Differences](#filesystem-differences)
11. [Fiber / Coroutine Support](#fiber--coroutine-support)

---

## Design Philosophy

ps3recomp uses **inline platform switches** (`#ifdef _WIN32`) rather than a separate abstraction layer. This keeps the code direct and avoids unnecessary indirection.

The pattern is:

```c
int32_t some_operation(void)
{
#ifdef _WIN32
    // Windows implementation using Win32 API
    HANDLE h = CreateSomething(...);
    if (!h) return CELL_ENOMEM;
#else
    // POSIX implementation using pthreads/mmap/etc.
    int rc = posix_function(...);
    if (rc != 0) return CELL_ENOMEM;
#endif
    return CELL_OK;
}
```

This approach is used consistently across all runtime and HLE module code.

---

## Threading

### Thread Creation

| PS3 API | Windows | POSIX |
|---------|---------|-------|
| `sys_ppu_thread_create` | `CreateThread()` | `pthread_create()` |
| `sys_ppu_thread_exit` | `ExitThread()` | `pthread_exit()` |
| `sys_ppu_thread_join` | `WaitForSingleObject()` | `pthread_join()` |
| `sys_ppu_thread_detach` | `CloseHandle()` | `pthread_detach()` |
| `sys_ppu_thread_yield` | `SwitchToThread()` | `sched_yield()` |
| `sys_ppu_thread_rename` | `SetThreadDescription()` | `pthread_setname_np()` |

### Thread Local Storage

Thread-local `ppu_context` pointers are stored using:
- Windows: `__declspec(thread)` or `TlsAlloc()` / `TlsGetValue()`
- POSIX: `__thread` or `pthread_key_create()` / `pthread_getspecific()`

### Thread Priority

PS3 priorities run from 0 (most urgent) to 3071. A title's main thread and most
of its workers sit at the SDK's default, 1001. The threads it ranks ahead of
that are the ones that must not wait, its audio and I/O pollers, so those get
one step up on the host (`ppu_host_raised` in `runtime/syscalls/sys_ppu_thread.c`);
every other guest thread keeps the host's normal priority.

| Guest priority | Windows | Linux | macOS |
|---|---|---|---|
| below 1000 | `THREAD_PRIORITY_ABOVE_NORMAL` | nice -5: `setpriority`, or RealtimeKit through SDL when the process may not lower its own nice | the shim's above-normal mapping (QoS user-interactive) |
| 1000 and up | normal | nice 0 | default |

`PPU_RAISE_BELOW=<prio>` moves the line (256 was the line before; 0 turns it
off). Raising the thread is best effort: a refusal leaves it at normal priority
and is logged once. The cellAudio mixer itself runs higher still: MMCSS "Pro
Audio" on Windows, `SDL_SetThreadPriority(TIME_CRITICAL)` elsewhere (on Linux a
nice level from RealtimeKit, not a real-time class).

---

## Synchronization Primitives

### Mutexes

| Feature | Windows | POSIX |
|---------|---------|-------|
| **Type** | `CRITICAL_SECTION` | `pthread_mutex_t` |
| **Init** | `InitializeCriticalSection()` | `pthread_mutex_init()` |
| **Lock** | `EnterCriticalSection()` | `pthread_mutex_lock()` |
| **Try Lock** | `TryEnterCriticalSection()` | `pthread_mutex_trylock()` |
| **Unlock** | `LeaveCriticalSection()` | `pthread_mutex_unlock()` |
| **Destroy** | `DeleteCriticalSection()` | `pthread_mutex_destroy()` |
| **Recursive** | Always recursive by default | Set `PTHREAD_MUTEX_RECURSIVE` attr |

**Why `CRITICAL_SECTION` over `CreateMutex`?**
- `CRITICAL_SECTION` is much faster (user-space fast path, no kernel transition)
- Sufficient for intra-process synchronization (which is all we need)
- No named-object overhead

### Condition Variables

| Feature | Windows | POSIX |
|---------|---------|-------|
| **Type** | `CONDITION_VARIABLE` | `pthread_cond_t` |
| **Init** | `InitializeConditionVariable()` | `pthread_cond_init()` |
| **Wait** | `SleepConditionVariableCS()` | `pthread_cond_wait()` |
| **Timed Wait** | `SleepConditionVariableCS(timeout)` | `pthread_cond_timedwait()` |
| **Signal** | `WakeConditionVariable()` | `pthread_cond_signal()` |
| **Broadcast** | `WakeAllConditionVariable()` | `pthread_cond_broadcast()` |
| **Destroy** | No-op (statically allocated) | `pthread_cond_destroy()` |

### Semaphores

| Feature | Windows | POSIX |
|---------|---------|-------|
| **Type** | `HANDLE` (Win32 Semaphore) | `sem_t` |
| **Create** | `CreateSemaphoreW(NULL, init, max, NULL)` | `sem_init(&sem, 0, init)` |
| **Wait** | `WaitForSingleObject(h, INFINITE)` | `sem_wait(&sem)` |
| **Try Wait** | `WaitForSingleObject(h, 0)` | `sem_trywait(&sem)` |
| **Timed Wait** | `WaitForSingleObject(h, ms)` | `sem_timedwait(&sem, &ts)` |
| **Post** | `ReleaseSemaphore(h, count, NULL)` | `sem_post(&sem)` × count |
| **Destroy** | `CloseHandle(h)` | `sem_destroy(&sem)` |

### Read-Write Locks

| Feature | Windows | POSIX |
|---------|---------|-------|
| **Type** | `SRWLOCK` | `pthread_rwlock_t` |
| **Init** | `InitializeSRWLock()` | `pthread_rwlock_init()` |
| **Read Lock** | `AcquireSRWLockShared()` | `pthread_rwlock_rdlock()` |
| **Write Lock** | `AcquireSRWLockExclusive()` | `pthread_rwlock_wrlock()` |
| **Try Read** | `TryAcquireSRWLockShared()` | `pthread_rwlock_tryrdlock()` |
| **Try Write** | `TryAcquireSRWLockExclusive()` | `pthread_rwlock_trywrlock()` |
| **Read Unlock** | `ReleaseSRWLockShared()` | `pthread_rwlock_unlock()` |
| **Write Unlock** | `ReleaseSRWLockExclusive()` | `pthread_rwlock_unlock()` |

---

## Networking

### Socket API

| Operation | Windows (Winsock2) | POSIX |
|-----------|-------------------|-------|
| **Initialize** | `WSAStartup(MAKEWORD(2,2), &wsa)` | No-op |
| **Shutdown** | `WSACleanup()` | No-op |
| **Socket** | `socket()` | `socket()` |
| **Close** | `closesocket(fd)` | `close(fd)` |
| **Error** | `WSAGetLastError()` | `errno` |
| **Non-blocking** | `ioctlsocket(fd, FIONBIO, &mode)` | `fcntl(fd, F_SETFL, O_NONBLOCK)` |
| **Poll** | `WSAPoll()` | `poll()` |

### Offline by default, host sockets with `PS3_NET_ONLINE`

Without `PS3_NET_ONLINE`, every libnet import is answered by the offline model in
`runtime/ppu/ppu_sysprx.cpp`: receives and polls would-block, sends vanish, DNS
fails. With it set, `ps3_net_host_register()` (`libs/network/sysNet.c`) registers
real host-socket handlers under libnet's export NIDs (`socket`, `sendto`,
`socketpoll`, `socketselect`, `_sys_net_errno_loc`, ...) ahead of the offline
ones; the first registration of a NID wins.

`libs/network/tests/test_sys_net.c` drives every handler through its NID over
loopback, and runs in CI on all three platforms.

### Error Code Translation

A failing call returns `0x80010200 | errno` (0x80010223 for `EWOULDBLOCK`) and
leaves the plain BSD errno (35) in the cell `_sys_net_errno_loc` returns.
Titles compare the return value itself: Simpsons Arcade's connect wrapper waits
for 0x80010224 (`EINPROGRESS`) and treated a plain -1 as a failure it never
retried. Winsock's
`WSAE*` codes are the BSD value plus 10000, so Windows translates by
subtraction; Linux errno numbers differ and go through a table.

### DNS Resolution

Both platforms use `getaddrinfo()` for DNS resolution (Winsock2 and POSIX both support it). The main difference is initialization — Winsock2 requires `WSAStartup()` before any network calls.

### Socket Address Handling

Pointer arguments are guest addresses. `sockaddr_in` needs no byte swap: its
port and address are already in network order in guest memory, so the bytes
copy straight into the host struct. Everything else the guest reads back -
pollfd events, fd_set words, option values, `socklen_t` - is big-endian and
goes through `vm_read*`/`vm_write*`.

---

## Timers and Clocks

### The monotonic clock (`runtime/platform/plat.h`)

| Operation | Windows | POSIX |
|-----------|---------|-------|
| **`plat_clock_now()`** | `QueryPerformanceCounter` | `clock_gettime(CLOCK_MONOTONIC)`, in nanoseconds |
| **`plat_clock_freq()`** | `QueryPerformanceFrequency`, read once per file | Fixed: 1,000,000,000 |
| **`plat_ticks_scale(d, freq, per_sec)`** | Ticks to another unit: whole seconds and the rest apart, so it does not overflow | same |

The guest clocks are written once on it (`runtime/syscalls/sys_timer.c`): the
timebase (`mftb`, 79.8 MHz) and the system time (`sys_time_get_system_time`,
microseconds, also what `cellGcmGetLastFlipTime` reports). Each counts from its
own first reading on every platform, so a title sees small values, as it would
seconds after a console boots.

### Wall Clock Time

| Operation | Windows | POSIX |
|-----------|---------|-------|
| **Current time** | `GetSystemTimeAsFileTime()` → convert | `clock_gettime(CLOCK_REALTIME, &ts)` |
| **Local time** | `GetLocalTime(&st)` | `localtime_r(&time, &tm)` |
| **Timezone** | `GetTimeZoneInformation(&tz)` | `tm.tm_gmtoff` |

### Sleep

The guest's `sys_timer_usleep` is one policy on every platform, on `plat.h`:

| Request | What it does |
|---------|--------------|
| Under 1 ms, right after a failed `cellSyncMutexTryLock` | Sleeps until the lock's line is written, or 1 ms (`SYNC_POLL_PARK`: WaitOnAddress on Windows, a futex on Linux; 0 by default on Android, and not on the Mac) |
| 1 ms or more | `plat_sleep_us`: a plain waitable timer made for the sleep on Windows (it wakes on the system tick), `nanosleep` elsewhere |
| Up to `USLEEP_YIELD_US` (10 us) | Spins in place to the deadline (`plat_relax`, the CPU's pause) |
| Under 1 ms, one-off | `plat_sleep_precise`: sleeps on the thread's timer (`plat_timer`: Windows' high-resolution waitable timer, `nanosleep` elsewhere) for all but the last `USLEEP_SPIN_TAIL_US` (500 us), then spins to the deadline with `plat_yield` |
| Under 1 ms, the 64th back-to-back one and on | Sleeps on the thread's timer alone: an idle poll |

A precise sleep never ends before its deadline; `tests/plat_threads`
(`test_plat_time`) and `tests/lv2_time` print requested against measured.
`sys_timer_sleep` (seconds) is `Sleep` on Windows and `sleep` elsewhere.

-----------|---------|-------|
| **Microsecond sleep** | `Sleep(usec / 1000)` (ms granularity) | `usleep(usec)` |
| **Second sleep** | `Sleep(sec * 1000)` | `sleep(sec)` |

Note: Windows `Sleep()` has millisecond granularity. For sub-millisecond sleeps, a busy-wait or `timeBeginPeriod(1)` may be needed for accuracy.

---

## Memory Management

### Virtual Memory

| Operation | Windows | POSIX |
|-----------|---------|-------|
| **Reserve** | `VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS)` | `mmap(NULL, size, PROT_NONE, MAP_PRIVATE\|MAP_ANONYMOUS\|MAP_NORESERVE, -1, 0)` |
| **Commit** | `VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE)` | `mprotect(addr, size, PROT_READ\|PROT_WRITE)` |
| **Protect** | `VirtualProtect(addr, size, prot, &old)` | `mprotect(addr, size, prot)` |
| **Release** | `VirtualFree(base, 0, MEM_RELEASE)` | `munmap(base, size)` |

### Protection Flags

| Desired Access | Windows | POSIX |
|---------------|---------|-------|
| No access | `PAGE_NOACCESS` | `PROT_NONE` |
| Read only | `PAGE_READONLY` | `PROT_READ` |
| Read/Write | `PAGE_READWRITE` | `PROT_READ \| PROT_WRITE` |
| Execute/Read | `PAGE_EXECUTE_READ` | `PROT_EXEC \| PROT_READ` |
| All | `PAGE_EXECUTE_READWRITE` | `PROT_READ \| PROT_WRITE \| PROT_EXEC` |

---

## Audio

### Backends

| Platform | Primary Backend | Fallback |
|----------|----------------|----------|
| Windows | WASAPI | SDL3 |
| Linux | SDL3 | PulseAudio (potential future) |
| macOS | SDL3 | CoreAudio (potential future) |

### WASAPI (Windows)

```c
// Exclusive mode for low latency
IAudioClient* client;
IMMDevice* device;
// CoCreateInstance → IMMDeviceEnumerator → GetDefaultAudioEndpoint
// client->Initialize(AUDCLK_SHARED, 0, bufferDuration, 0, &fmt, NULL)
// client->GetService(IID_IAudioRenderClient, &renderClient)
// renderClient->GetBuffer(frames, &data)
// ... write PCM samples ...
// renderClient->ReleaseBuffer(frames, 0)
```

### SDL2 (Cross-platform)

```c
SDL_AudioSpec spec = {
    .freq = 48000,
    .format = AUDIO_F32SYS,
    .channels = 2,
    .samples = 256,
    .callback = audio_callback,
    .userdata = &audio_state
};
SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &spec, &obtained, 0);
SDL_PauseAudioDevice(dev, 0);  // Start playback
```

---

## Input

### Gamepad Backends

| Platform | Primary Backend | Notes |
|----------|----------------|-------|
| Windows | XInput | Native Xbox controller support; DS3 via DS3 drivers |
| Linux/macOS | SDL2 GameController | Supports DualShock 3/4, Xbox, Switch Pro, etc. |

### XInput (Windows)

```c
XINPUT_STATE state;
if (XInputGetState(port, &state) == ERROR_SUCCESS) {
    // Map to PS3 pad data
    pad_data->button[0] |= (state.Gamepad.wButtons & XINPUT_GAMEPAD_A)
                           ? CELL_PAD_CTRL_CROSS : 0;
    pad_data->button[4] = (state.Gamepad.sThumbLX + 32768) >> 8;  // Left X
    // ...
}
```

### SDL2 GameController

```c
SDL_GameController* gc = SDL_GameControllerOpen(index);
if (gc) {
    int16_t lx = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX);
    bool cross = SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_A);
    // Map to PS3 pad data
}
```

---

## Cryptographic RNG

| Platform | API | Notes |
|----------|-----|-------|
| Windows | `BCryptGenRandom(NULL, buf, len, BCRYPT_USE_SYSTEM_PREFERRED_RNG)` | Requires `bcrypt.lib` |
| POSIX | `read(open("/dev/urandom", O_RDONLY), buf, len)` | Always available on Linux/macOS |

Used by cellSsl for certificate-related operations and random number generation.

---

## Filesystem Differences

### Path Separators

PS3 uses `/` (forward slash). Windows uses `\` (backslash) but the Win32 API accepts both. ps3recomp uses `/` internally and lets the OS handle it.

### File Attributes

PS3's `cellFsStat` returns big-endian metadata. The host-to-PS3 conversion:

```c
// Host stat → PS3 CellFsStat
ps3_stat->st_mode   = host_to_be32(host_stat.st_mode);
ps3_stat->st_size   = host_to_be64(host_stat.st_size);
ps3_stat->st_atime  = host_to_be64(host_stat.st_atime);
ps3_stat->st_mtime  = host_to_be64(host_stat.st_mtime);
ps3_stat->st_ctime  = host_to_be64(host_stat.st_ctime);
```

### File Open Flags

| PS3 Flag | Value | Windows | POSIX |
|----------|-------|---------|-------|
| `CELL_FS_O_RDONLY` | 0 | `GENERIC_READ` | `O_RDONLY` |
| `CELL_FS_O_WRONLY` | 1 | `GENERIC_WRITE` | `O_WRONLY` |
| `CELL_FS_O_RDWR` | 2 | `GENERIC_READ \| GENERIC_WRITE` | `O_RDWR` |
| `CELL_FS_O_CREAT` | 0x100 | `CREATE_ALWAYS` | `O_CREAT` |
| `CELL_FS_O_TRUNC` | 0x200 | `TRUNCATE_EXISTING` | `O_TRUNC` |
| `CELL_FS_O_APPEND` | 0x400 | `FILE_APPEND_DATA` | `O_APPEND` |

---

## Fiber / Coroutine Support

### Windows Fibers

```c
// Convert current thread to a fiber
ConvertThreadToFiber(NULL);

// Create a new fiber
LPVOID fiber = CreateFiber(stack_size, fiber_proc, param);

// Switch to fiber
SwitchToFiber(fiber);

// Delete fiber
DeleteFiber(fiber);
```

### POSIX ucontext

```c
ucontext_t ctx;
getcontext(&ctx);
ctx.uc_stack.ss_sp = stack_memory;
ctx.uc_stack.ss_size = stack_size;
ctx.uc_link = &return_context;
makecontext(&ctx, fiber_proc, 1, param);

// Switch to fiber
swapcontext(&current, &ctx);
```

**Note:** `ucontext` is deprecated on macOS but still works. For production macOS builds, consider using `setjmp`/`longjmp` with manual stack management, or platform-specific alternatives.

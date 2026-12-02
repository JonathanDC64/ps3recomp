/*
 * ps3recomp - cellAudio HLE implementation
 *
 * Real audio mixing and output. A background mixing thread reads audio data
 * from each active port's buffer in guest memory, mixes them, and outputs
 * to the host audio device.
 *
 * Backend selection:
 *   - Windows default: WASAPI (via mmdeviceapi)
 *   - Everywhere else / if PS3RECOMP_AUDIO_USE_SDL defined: SDL3 audio
 *
 * Define PS3RECOMP_AUDIO_USE_SDL to force the SDL3 backend on Windows (it needs SDL3 linked).
 */

#include "../../runtime/memory/vm.h"   /* vm_commit */
#include "ps3emu/ps3_knob.h"
#include "cellAudio.h"
#include "audio_limit.h"      /* the peak limiter on the finished mix */
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base, vm_read64, vm_write32 */
#include "../../runtime/ppu/ppu_context.h"  /* cellAudioSetPortLevel's context handler */
#include "../../include/ps3emu/nid.h"       /* ps3_compute_nid */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#if defined(__linux__)
#include <sys/prctl.h>   /* PR_SET_NAME: declared without _GNU_SOURCE */
#endif

/* Event-queue push/lookup (runtime/syscalls/sys_event.c). Forward-declared
 * rather than including sys_event.h to avoid pulling PPU context/syscall
 * table types into the HLE audio module. */
extern int      sys_event_queue_push_by_id(uint32_t queue_id,
                                            uint64_t source, uint64_t data1,
                                            uint64_t data2,  uint64_t data3);
extern uint32_t sys_event_find_queue_by_key(uint64_t key);
extern uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size);
extern int      ppu_thread_named(const char* name);   /* runtime/syscalls/sys_ppu_thread.c */

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#if defined(PS3RECOMP_AUDIO_USE_SDL)
  #define AUDIO_BACKEND_SDL     1
  #define AUDIO_BACKEND_WASAPI  0
#elif defined(_WIN32)
  #define AUDIO_BACKEND_SDL     0
  #define AUDIO_BACKEND_WASAPI  1
#else
  #define AUDIO_BACKEND_SDL     1
  #define AUDIO_BACKEND_WASAPI  0
#endif

#if AUDIO_BACKEND_WASAPI
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <mmdeviceapi.h>
  #include <audioclient.h>
  #include <avrt.h>
  #pragma comment(lib, "avrt.lib")
  #ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
  #define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM      0x80000000
  #endif
  #ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
  #define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
  #endif
  #include <process.h>
  #include <wchar.h>   /* wcscmp: device ids */

  /* Define WASAPI COM GUIDs (avoids needing uuid.lib linkage for these) */
  #ifdef __cplusplus
    #define GUID_SECT
  #else
    #define GUID_SECT
  #endif
  #ifndef DEFINE_AUDIO_GUID
    #ifdef INITGUID
      #define DEFINE_AUDIO_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
              const GUID name = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
    #else
      #define DEFINE_AUDIO_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
              const GUID name = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
    #endif
  #endif
  DEFINE_AUDIO_GUID(ps3r_CLSID_MMDeviceEnumerator, 0xBCDE0395,0xE52F,0x467C,0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E);
  DEFINE_AUDIO_GUID(ps3r_IID_IMMDeviceEnumerator,  0xA95664D2,0x9614,0x4F35,0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6);
  DEFINE_AUDIO_GUID(ps3r_IID_IAudioClient,         0x1CB9AD4C,0xDBFA,0x4c32,0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2);
  DEFINE_AUDIO_GUID(ps3r_IID_IAudioRenderClient,   0xF294ACFC,0x3146,0x4483,0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2);
  DEFINE_AUDIO_GUID(ps3r_IID_IUnknown,             0x00000000,0x0000,0x0000,0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46);
  DEFINE_AUDIO_GUID(ps3r_IID_IMMNotificationClient, 0x7991EEC9,0x7E89,0x4D85,0x83,0x90,0x6C,0x70,0x3C,0xEC,0x60,0xC0);
  static const PROPERTYKEY ps3r_PKEY_AudioEndpoint_FormFactor =
      { { 0x1DA5D803,0xD492,0x4EDD,{0x8C,0x23,0xE0,0xC0,0xFF,0xEE,0x7F,0x0E} }, 0 };

  /* Map to the names used in the code */
  #define IID_IMMDeviceEnumerator  ps3r_IID_IMMDeviceEnumerator
  #define CLSID_MMDeviceEnumerator ps3r_CLSID_MMDeviceEnumerator
  #define IID_IAudioClient         ps3r_IID_IAudioClient
  #define IID_IAudioRenderClient   ps3r_IID_IAudioRenderClient
#endif

#if AUDIO_BACKEND_SDL
  #include <SDL3/SDL.h>   /* (SDL3, the pinned static build: cmake/sdl3_dep.cmake) */
#endif

/* Portable threading */
#ifdef _WIN32
  #include <windows.h>
  typedef HANDLE thread_t;
  typedef CRITICAL_SECTION mutex_t;
  #define mutex_init(m)    InitializeCriticalSection(m)
  #define mutex_destroy(m) DeleteCriticalSection(m)
  #define mutex_lock(m)    EnterCriticalSection(m)
  #define mutex_unlock(m)  LeaveCriticalSection(m)
#else
  #include <pthread.h>
  #include <unistd.h>
  #include <time.h>
  typedef pthread_t thread_t;
  typedef pthread_mutex_t mutex_t;
  #define mutex_init(m)    pthread_mutex_init(m, NULL)
  #define mutex_destroy(m) pthread_mutex_destroy(m)
  #define mutex_lock(m)    pthread_mutex_lock(m)
  #define mutex_unlock(m)  pthread_mutex_unlock(m)
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

/* Per-port audio buffer allocated on the host side.
 * In a full emulator these would be in guest VM memory; here we allocate
 * host buffers and expose their addresses through portAddr/readIndexAddr. */
#define AUDIO_PORT_BUF_MAX  (CELL_AUDIO_BLOCK_32 * CELL_AUDIO_BLOCK_SAMPLES * CELL_AUDIO_PORT_8CH)

typedef struct {
    int                  in_use;
    int                  running;
    CellAudioPortParam   param;
    float*               buffer;        /* host audio buffer (float samples) */
    u32                  buf_size;       /* buffer size in bytes */
    u64                  read_index;     /* current read position (block index) */
    u64                  write_index;    /* where the game is writing */
    /* For address reporting to guest */
    u64                  port_addr;      /* guest-visible buffer address */
    u64                  read_idx_addr;  /* guest-visible read index address */
    float                level_now;      /* the level the mixer last applied; param.level is
                                          * where it goes (cellAudioSetPortLevel) */
} AudioPortSlot;

static int            s_audio_initialized = 0;
static AudioPortSlot  s_ports[CELL_AUDIO_PORT_MAX];

/* Event queue notification */
typedef struct {
    int  in_use;
    u64  key;
} AudioNotifySlot;
static AudioNotifySlot s_notify_queues[CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES];

/* Timestamp anchor for cellAudioGetPortTimestamp (microseconds, set at init) */
static u64            s_audio_start_us = 0;

/* Mixing thread */
static unsigned long long g_audio_dropped;   /* frames the device had no room for */
static unsigned long long g_audio_gaps, g_audio_gap_blocks;   /* AUDIO_GAPS totals */
/* AUDIO_RATE: the mixer's own pacing events. A gain or a late wake mixes two
 * blocks back to back, and the title, which writes one block per notify,
 * cannot fill the second in no time. */
static unsigned long long g_mix_gain, g_mix_slip, g_mix_b2b;
static volatile int  s_mix_thread_running = 0;
static thread_t      s_mix_thread;
#ifndef _WIN32
/* Is s_mix_thread a thread that exists and has not been joined? The Win32
 * branch asks that of the HANDLE itself, which it nulls after closing;
 * pthread_t has no such value, so carry the flag. */
static int           s_mix_thread_live = 0;
#endif
static mutex_t       s_audio_mutex;

/* AUDIO_WAKE=1 (diagnostic): how soon the title writes each block we publish.
 * The mixer stamps each slot it publishes and the time; a watcher thread looks
 * at the slots still pending every 0.25 ms and notes when each one's samples
 * turn non-zero. A slot still clear 1.9 block-times on (just before the mixer
 * reads it, at a lag of one block) was never written in time: silence, or a
 * slot the title skipped because it woke after the next publish (AUDIO_GAPS
 * tells which). Every 5 s, per port: slots written, the median, 99th percentile
 * and worst time to write, how many took longer than a block-time (a gap with
 * AUDIO_LAG_BLOCKS=0), and how many were never written. */
#define WAKE_RING 8
static int               s_wake_on = -1;
static volatile u32      s_wake_seq[CELL_AUDIO_PORT_MAX];
static volatile u32      s_wake_blk[CELL_AUDIO_PORT_MAX][WAKE_RING];
static volatile long long s_wake_ns[CELL_AUDIO_PORT_MAX][WAKE_RING];
static thread_t          s_wake_thread;
static int               s_wake_live;
static long long mix_clock_ns(void);

/* Output mix buffer (stereo, one block worth) */
static float s_mix_buffer[CELL_AUDIO_BLOCK_SAMPLES * 2];

/* ---------------------------------------------------------------------------
 * Host audio output backend
 * -----------------------------------------------------------------------*/

#if AUDIO_BACKEND_SDL

/* The mix goes into an SDL audio stream bound to the default output device;
 * SDL's device thread takes it from there (converting it, should the device
 * run at another rate). The stream is the queue: what was put and not yet
 * taken, counted in the frames put in. */
static SDL_AudioStream* s_sdl_stream = NULL;
/* Frames SDL takes from the queue at a time (its device buffer): the queue
 * must hold that much each time, or the device plays silence. */
static u32 s_sdl_chunk = CELL_AUDIO_BLOCK_SAMPLES;

static u32 sdl_queued_frames(void)
{
    const int b = s_sdl_stream ? SDL_GetAudioStreamQueued(s_sdl_stream) : 0;
    return b > 0 ? (u32)b / (2 * sizeof(float)) : 0;
}

static int audio_backend_init(void)
{
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            printf("[cellAudio] SDL audio init failed: %s\n", SDL_GetError());
            return -1;
        }
    }

    /* The device's buffer. SDL hands it to PulseAudio as the stream's whole
     * target latency (tlength), and to PipeWire as the node's latency, so one
     * block (256 frames, 5.3 ms) left the server 5.3 ms to cover any late
     * write: crackle on a busy desktop (a Demon's Souls player on CachyOS,
     * PipeWire, at 240 fps).
     * 1024 frames, 21.3 ms, is SDL's usual size for games; with the queue
     * below the sound leaves about 50 ms after it is mixed (it was 15-20).
     * Beside four busy threads on two CPUs (the standalone test below), the
     * server went without data 12% of the time at 256 frames and 1-3% at
     * 1024. AUDIO_SDL_FRAMES=<n> sets it (256 is the size before); SDL reads
     * it as a hint when the device opens. */
    { static int frames = -1;
      PS3_KNOB(frames, ps3_env_int("AUDIO_SDL_FRAMES", 1024));
      char v[16];
      snprintf(v, sizeof v, "%d", frames < CELL_AUDIO_BLOCK_SAMPLES ? CELL_AUDIO_BLOCK_SAMPLES
                                  : frames > 8192 ? 8192 : frames);
      SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, v); }

    const SDL_AudioSpec want = { SDL_AUDIO_F32, 2, CELL_AUDIO_SAMPLE_RATE };
    s_sdl_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, NULL, NULL);
    if (!s_sdl_stream) {
        printf("[cellAudio] SDL_OpenAudioDeviceStream failed: %s\n", SDL_GetError());
        return -1;
    }

    SDL_AudioSpec have = want;
    int have_frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(s_sdl_stream), &have, &have_frames)) have_frames = 0;
    s_sdl_chunk = have_frames > CELL_AUDIO_BLOCK_SAMPLES ? (u32)have_frames : CELL_AUDIO_BLOCK_SAMPLES;
    /* (stderr, unbuffered: a report made mid-session must show the driver;
     * stdout reaches des.log only when its buffer fills) */
    fprintf(stderr, "[cellAudio] SDL audio: %s, %d Hz, %d channels, %d frames at a time\n",
           SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?", have.freq, have.channels,
           have_frames);

    SDL_ResumeAudioStreamDevice(s_sdl_stream); /* Start playback */
    return 0;
}

static void audio_backend_shutdown(void)
{
    if (s_sdl_stream) {
        SDL_DestroyAudioStream(s_sdl_stream);
        s_sdl_stream = NULL;
    }
}

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
    if (!s_sdl_stream) return;
    /* AUDIO_MUTE=1 (live): queue silence at the same rate, as the WASAPI
     * backend does, so the audio clock and the game's pacing are unchanged. */
    static int mute = -1;
    PS3_KNOB(mute, getenv("AUDIO_MUTE") && getenv("AUDIO_MUTE")[0] != '0' ? 1 : 0);
    if (mute) {
        static const float silence[256 * 2];
        for (u32 left = num_samples; left; ) {
            const u32 n = left < 256 ? left : 256;
            SDL_PutAudioStreamData(s_sdl_stream, silence, (int)(n * 2 * sizeof(float)));
            left -= n;
        }
        return;
    }
    SDL_PutAudioStreamData(s_sdl_stream, stereo_samples, (int)(num_samples * 2 * sizeof(float)));
}

/* SDL queues without bound: keep up to two of the device's takes and two
 * blocks more (2560 frames, 53 ms, with the 1024-frame buffer; 1024 frames
 * with 256, as before). A server may take twice within a few ms: WSLg's
 * PulseAudio did so every few seconds, and one take's worth plus three
 * blocks then ran dry. */
static int audio_backend_room(void)
{
    if (!s_sdl_stream) return -1;
    return sdl_queued_frames() <
           2 * s_sdl_chunk + CELL_AUDIO_BLOCK_SAMPLES * 2 ? CELL_AUDIO_BLOCK_SAMPLES : 0;
}

/* The device is about to run dry. SDL takes s_sdl_chunk frames at a time, so
 * the queue climbs a block a mix and drops a chunk at each take: its level
 * right after a take is the margin. The lowest level over two takes under
 * half a take (at least a block) is starving, decided once per two takes.
 * The level at one moment (under a chunk, as this read before) calls nearly
 * every take starving once a chunk is larger than a block. With 1024 frames,
 * in a standalone test against WSLg's PulseAudio on two CPUs, 30 s each: a
 * one-block margin ran the queue dry 14 times idle; half a take, never, idle
 * or beside four busy threads. */
static int audio_backend_starving(void)
{
    if (!s_sdl_stream) return 0;
    static u32 low = 0xFFFFFFFFu, seen;
    const u32 q = sdl_queued_frames();
    if (q < low) low = q;
    if (++seen < 2 * s_sdl_chunk / CELL_AUDIO_BLOCK_SAMPLES) return 0;
    const u32 margin = s_sdl_chunk / 2 > CELL_AUDIO_BLOCK_SAMPLES ? s_sdl_chunk / 2 : CELL_AUDIO_BLOCK_SAMPLES;
    const int starving = low < margin;
    low = 0xFFFFFFFFu; seen = 0;
    return starving;
}

static u32 audio_backend_queued_samples(void)
{
    return sdl_queued_frames();
}

/* SDL's device opened with no name is the system's default, and SDL or the
 * sound server moves it to a new default. */
static void audio_backend_follow(void) {}

#endif /* AUDIO_BACKEND_SDL */

#if AUDIO_BACKEND_WASAPI

static IAudioClient*        s_wasapi_client = NULL;
static IAudioRenderClient*  s_wasapi_render = NULL;
static HANDLE               s_wasapi_event  = NULL;
static UINT32               s_wasapi_buf_frames = 0;

/* Following Windows' default output device. The stream opens on the device
 * that is the default at the time and stays there: when another device
 * becomes the default (headphones or a headset plugged in or connected, a
 * choice in Windows' sound settings), the game kept playing to the old one
 * and the player heard nothing until a restart (Demon's Souls, issue #296).
 * Windows now tells s_wasapi_notify, on a thread of its own, and the mixing
 * thread reopens the stream on the new default (audio_backend_follow). A
 * device that goes away (unplugged, disabled, its driver restarted) fails the
 * stream's calls instead; the mixer then tries the default device about once
 * a second and paces on its clock meanwhile. Once the mixing thread runs,
 * only it touches the stream. */
static IMMDeviceEnumerator* s_wasapi_enum = NULL;
static WCHAR                s_wasapi_id[128];     /* the open device's id */
static volatile LONG        s_wasapi_changed = 0; /* set by s_wasapi_notify */
static int                  s_wasapi_retry = 0;   /* blocks until the next try to open; 0: playing */
static int                  s_wasapi_said = 0;    /* this outage is in the log */
#define WASAPI_RETRY_BLOCKS 188                   /* about a second: 187.5 blocks */

static HRESULT STDMETHODCALLTYPE wasapi_notify_query(IMMNotificationClient* self, REFIID riid, void** out)
{
    if (IsEqualIID(riid, &ps3r_IID_IUnknown) || IsEqualIID(riid, &ps3r_IID_IMMNotificationClient)) {
        *out = self;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

/* One static object: nothing to count. */
static ULONG STDMETHODCALLTYPE wasapi_notify_ref(IMMNotificationClient* self) { (void)self; return 1; }

static HRESULT STDMETHODCALLTYPE wasapi_notify_state(IMMNotificationClient* self, LPCWSTR id, DWORD state)
{
    (void)self; (void)id; (void)state;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE wasapi_notify_device(IMMNotificationClient* self, LPCWSTR id)
{
    (void)self; (void)id;
    return S_OK;
}

/* Windows' rule: no waiting and no COM calls here, so only a flag. */
static HRESULT STDMETHODCALLTYPE wasapi_notify_default(IMMNotificationClient* self, EDataFlow flow, ERole role,
                                                       LPCWSTR id)
{
    (void)self; (void)id;
    if (flow == eRender && role == eConsole) InterlockedExchange(&s_wasapi_changed, 1);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE wasapi_notify_property(IMMNotificationClient* self, LPCWSTR id, const PROPERTYKEY key)
{
    (void)self; (void)id; (void)key;
    return S_OK;
}

static IMMNotificationClientVtbl s_wasapi_notify_vtbl = {
    .QueryInterface         = wasapi_notify_query,
    .AddRef                 = wasapi_notify_ref,
    .Release                = wasapi_notify_ref,
    .OnDeviceStateChanged   = wasapi_notify_state,
    .OnDeviceAdded          = wasapi_notify_device,
    .OnDeviceRemoved        = wasapi_notify_device,
    .OnDefaultDeviceChanged = wasapi_notify_default,
    .OnPropertyValueChanged = wasapi_notify_property,
};
static IMMNotificationClient s_wasapi_notify = { &s_wasapi_notify_vtbl };

/* The device's id into out[128] ("" if Windows won't say). */
static void wasapi_device_id(IMMDevice* device, WCHAR* out)
{
    LPWSTR id = NULL;
    size_t i = 0;
    if (SUCCEEDED(device->lpVtbl->GetId(device, &id)) && id) {
        for (; id[i] && i < 127; i++) out[i] = id[i];
        CoTaskMemFree(id);
    }
    out[i] = 0;
}

/* What kind of device it is, for the log. Not its name, which can carry the
 * player's ("<name>'s headphones"). */
static const char* wasapi_device_kind(IMMDevice* device)
{
    static const char* const kinds[] = {
        "network device", "speakers", "line out", "headphones", "microphone", "headset", "handset",
        "digital passthrough", "S/PDIF", "display audio (HDMI or DisplayPort)", "unknown kind"};
    const char* kind = "unknown kind";
    IPropertyStore* props = NULL;
    if (SUCCEEDED(device->lpVtbl->OpenPropertyStore(device, STGM_READ, &props))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->lpVtbl->GetValue(props, &ps3r_PKEY_AudioEndpoint_FormFactor, &v)) &&
            v.vt == VT_UI4 && v.ulVal < sizeof(kinds) / sizeof(kinds[0]))
            kind = kinds[v.ulVal];
        PropVariantClear(&v);
        props->lpVtbl->Release(props);
    }
    return kind;
}

static void wasapi_close(void)
{
    if (s_wasapi_client) {
        s_wasapi_client->lpVtbl->Stop(s_wasapi_client);
    }
    if (s_wasapi_render) {
        s_wasapi_render->lpVtbl->Release(s_wasapi_render);
        s_wasapi_render = NULL;
    }
    if (s_wasapi_client) {
        s_wasapi_client->lpVtbl->Release(s_wasapi_client);
        s_wasapi_client = NULL;
    }
    if (s_wasapi_event) {
        CloseHandle(s_wasapi_event);
        s_wasapi_event = NULL;
    }
}

/* Opens the stream on the default output device. On failure, *step names
 * the call that failed. */
static HRESULT wasapi_open(const char** step)
{
    IMMDevice* device = NULL;
    HRESULT hr = s_wasapi_enum->lpVtbl->GetDefaultAudioEndpoint(s_wasapi_enum, eRender,
                                                                 eConsole, &device);
    if (FAILED(hr)) {   /* E_NOTFOUND: no output device at all */
        *step = "getting the default device";
        return hr;
    }
    wasapi_device_id(device, s_wasapi_id);
    const char* kind = wasapi_device_kind(device);

    hr = device->lpVtbl->Activate(device, &IID_IAudioClient, CLSCTX_ALL,
                                   NULL, (void**)&s_wasapi_client);
    device->lpVtbl->Release(device);
    if (FAILED(hr)) {
        s_wasapi_client = NULL;
        *step = "activating the audio client";
        return hr;
    }

    WAVEFORMATEX wfx;
    wfx.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = CELL_AUDIO_SAMPLE_RATE;
    wfx.wBitsPerSample  = 32;
    wfx.nBlockAlign     = wfx.nChannels * (wfx.wBitsPerSample / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize          = 0;

    /* Event-driven mode with an AUDIO_BUF_MS buffer (default 40 ms). The
     * mixer keeps it about one block ahead of the device, so this is only
     * the ceiling on how far it may run ahead -- headroom for a scheduling
     * hiccup -- not added latency. */
    long buf_ms = 40;
    { const char* e = getenv("AUDIO_BUF_MS"); if (e && atol(e) > 0) buf_ms = atol(e); }
    REFERENCE_TIME buf_duration = (REFERENCE_TIME)buf_ms * 10000; /* 100 ns units */
    s_wasapi_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* AUTOCONVERTPCM | SRC_DEFAULT_QUALITY: the shared-mode mixer converts
     * and resamples, so an endpoint whose mix format is not 48 kHz stereo
     * float (a 44.1 kHz or 7.1 device) plays instead of failing Initialize
     * with AUDCLNT_E_UNSUPPORTED_FORMAT (0x88890008). From soyjxck's fork. */
    const DWORD convert = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = s_wasapi_client->lpVtbl->Initialize(
        s_wasapi_client,
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK | convert,
        buf_duration, 0, &wfx, NULL);

    if (FAILED(hr)) {
        /* Fallback: try without event callback */
        hr = s_wasapi_client->lpVtbl->Initialize(
            s_wasapi_client,
            AUDCLNT_SHAREMODE_SHARED,
            convert, buf_duration, 0, &wfx, NULL);
        if (FAILED(hr)) {
            wasapi_close();
            *step = "WASAPI Initialize";
            return hr;
        }
        CloseHandle(s_wasapi_event);
        s_wasapi_event = NULL;
    } else {
        s_wasapi_client->lpVtbl->SetEventHandle(s_wasapi_client, s_wasapi_event);
    }

    s_wasapi_client->lpVtbl->GetBufferSize(s_wasapi_client, &s_wasapi_buf_frames);

    hr = s_wasapi_client->lpVtbl->GetService(
        s_wasapi_client, &IID_IAudioRenderClient, (void**)&s_wasapi_render);
    if (FAILED(hr)) {
        s_wasapi_render = NULL;
        wasapi_close();
        *step = "getting the render client";
        return hr;
    }

    s_wasapi_client->lpVtbl->Start(s_wasapi_client);
    printf("[cellAudio] output: the default device, %s\n", kind);
    return S_OK;
}

/* A call on the stream failed: its device went away
 * (AUDCLNT_E_DEVICE_INVALIDATED) or Windows' audio service restarted. The
 * mixer tries the default device on its next block. */
static void wasapi_lost(HRESULT hr)
{
    printf("[cellAudio] the output device stopped (0x%08lX); trying the default device\n", (unsigned long)hr);
    wasapi_close();
    s_wasapi_retry = 1;
}

static int audio_backend_init(void)
{
    HRESULT hr;

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != S_FALSE && hr != RPC_E_CHANGED_MODE) {
        printf("[cellAudio] CoInitializeEx failed: 0x%08lX\n", hr);
        return -1;
    }

    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &IID_IMMDeviceEnumerator, (void**)&s_wasapi_enum);
    if (FAILED(hr)) {
        printf("[cellAudio] Failed to create device enumerator: 0x%08lX\n", hr);
        s_wasapi_enum = NULL;
        return -1;
    }
    hr = s_wasapi_enum->lpVtbl->RegisterEndpointNotificationCallback(s_wasapi_enum, &s_wasapi_notify);
    if (FAILED(hr))
        printf("[cellAudio] Windows won't say when the default output device changes: 0x%08lX\n", hr);

    const char* step = "";
    hr = wasapi_open(&step);
    if (FAILED(hr)) {
        printf("[cellAudio] No output device (%s failed: 0x%08lX); trying again every second\n", step, hr);
        s_wasapi_said = 1;
        s_wasapi_retry = WASAPI_RETRY_BLOCKS;
        return -1;
    }
    return 0;
}

static void audio_backend_shutdown(void)
{
    wasapi_close();
    if (s_wasapi_enum) {
        s_wasapi_enum->lpVtbl->UnregisterEndpointNotificationCallback(s_wasapi_enum, &s_wasapi_notify);
        s_wasapi_enum->lpVtbl->Release(s_wasapi_enum);
        s_wasapi_enum = NULL;
    }
}

/* On the mixing thread, before each block: move to a new default device, and
 * try the default device again while there is no stream. */
static void audio_backend_follow(void)
{
    if (!s_wasapi_enum) return;
    if (InterlockedExchange(&s_wasapi_changed, 0)) {
        WCHAR now[128] = {0};
        IMMDevice* device = NULL;
        if (SUCCEEDED(s_wasapi_enum->lpVtbl->GetDefaultAudioEndpoint(s_wasapi_enum, eRender, eConsole, &device))) {
            wasapi_device_id(device, now);
            device->lpVtbl->Release(device);
        }
        /* (Windows also says so when the default stays the same.) */
        if (!s_wasapi_client || wcscmp(now, s_wasapi_id) != 0) {
            printf("[cellAudio] the default output device changed; moving there\n");
            wasapi_close();
            s_wasapi_retry = 1;
        }
    }
    if (!s_wasapi_retry || --s_wasapi_retry) return;
    const char* step = "";
    const HRESULT hr = wasapi_open(&step);
    if (SUCCEEDED(hr)) {
        s_wasapi_said = 0;
        return;
    }
    if (!s_wasapi_said)
        printf("[cellAudio] No output device (%s failed: 0x%08lX); trying again every second\n", step, (unsigned long)hr);
    s_wasapi_said = 1;
    s_wasapi_retry = WASAPI_RETRY_BLOCKS;
}

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
    if (!s_wasapi_render) return;

    UINT32 padding = 0;
    HRESULT hr = s_wasapi_client->lpVtbl->GetCurrentPadding(s_wasapi_client, &padding);
    if (FAILED(hr)) {
        wasapi_lost(hr);
        return;
    }

    UINT32 available = s_wasapi_buf_frames - padding;
    if (num_samples > available) {
        g_audio_dropped += num_samples - available;
        num_samples = available;
    }
    if (num_samples == 0) return;

    BYTE* buf = NULL;
    hr = s_wasapi_render->lpVtbl->GetBuffer(s_wasapi_render, num_samples, &buf);
    if (SUCCEEDED(hr) && buf) {
        /* AUDIO_MUTE=1 (live): submit silence. The device is fed at the same
         * rate, so the audio clock and the game's pacing are unchanged
         * (PS3_NO_AUDIO, by contrast, takes the title's no-audio path). */
        static int mute = -1;
        PS3_KNOB(mute, getenv("AUDIO_MUTE") && getenv("AUDIO_MUTE")[0] != '0' ? 1 : 0);
        if (mute) memset(buf, 0, num_samples * 2 * sizeof(float));
        else      memcpy(buf, stereo_samples, num_samples * 2 * sizeof(float));
        s_wasapi_render->lpVtbl->ReleaseBuffer(s_wasapi_render, num_samples, 0);
    } else if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
        wasapi_lost(hr);
    }
}

/* Frames the device can take right now; -1 with no stream open. */
static int audio_backend_room(void)
{
    if (!s_wasapi_client) return -1;
    UINT32 padding = 0;
    const HRESULT hr = s_wasapi_client->lpVtbl->GetCurrentPadding(s_wasapi_client, &padding);
    if (FAILED(hr)) {
        wasapi_lost(hr);   /* the mixer paces on its clock until a stream opens */
        return -1;
    }
    return (int)(s_wasapi_buf_frames - padding);
}

/* The device is about to run dry: under one block queued. */
static int audio_backend_starving(void)
{
    const int room = audio_backend_room();
    return room >= 0 && (UINT32)room > s_wasapi_buf_frames - CELL_AUDIO_BLOCK_SAMPLES;
}


#endif /* AUDIO_BACKEND_WASAPI */

/* ---------------------------------------------------------------------------
 * Mixing
 * -----------------------------------------------------------------------*/

/* Guest PCM is BIG-ENDIAN float32; the port buffer is a raw vm_base view, so
 * every sample must be byte-swapped before use. Reading it as a host float
 * turned the whole mix into denormal noise -- silence after clipping (LBP
 * had a verified end-to-end pipeline with no audible output). */
static inline float ld_be_f32(const float* p)
{
    u32 v;
    memcpy(&v, p, 4);
    v = (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

/* The finished stereo mix into [-1, 1]: a peak limiter with 1 ms of
 * look-ahead (audio_limit.h). AUDIO_LIMITER=0 (live): the hard clip at +-1
 * instead, with no delay. */
static void audio_limit(float* mix)
{
    static int on = 1;
    PS3_KNOB(on, ps3_env_int("AUDIO_LIMITER", 1));
    audio_limit_block(mix, CELL_AUDIO_BLOCK_SAMPLES, on);
}
_Static_assert(CELL_AUDIO_BLOCK_SAMPLES <= AUDIO_LIMIT_MAX_FRAMES, "a block fits the limiter");

/* Mix one block from all active ports into s_mix_buffer (stereo float) */
static void audio_mix_one_block(void)
{
    memset(s_mix_buffer, 0, sizeof(s_mix_buffer));
    static int s_dmx = 1;
    PS3_KNOB(s_dmx, ps3_env_int("AUDIO_DOWNMIX", 1));
    const int dm_type_a = s_dmx != 0;

    mutex_lock(&s_audio_mutex);

    for (int p = 0; p < CELL_AUDIO_PORT_MAX; p++) {
        AudioPortSlot* port = &s_ports[p];
        /* Diagnostic: a port that HOLDS PCM but was never started is inaudible
         * by design -- flag it once so "no PortStart" vs "no data" is decidable
         * from the log (LBP's Bink movie audio port sat exactly there). */
        if (port->in_use && !port->running && port->buffer) {
            static u8 warned[CELL_AUDIO_PORT_MAX];
            if (!warned[p]) {
                u32 probe = (u32)(port->param.nBlock * CELL_AUDIO_BLOCK_SAMPLES *
                                  port->param.nChannel);
                int nz = 0;
                for (u32 s = 0; s < probe; s += 64) if (port->buffer[s] != 0.0f) { nz = 1; break; }
                if (nz) {
                    warned[p] = 1;
                    fprintf(stderr, "[cellAudio] port %d HAS DATA but never started"
                            " -- game withheld PortStart\n", p);
                }
            }
        }
        if (!port->in_use || !port->running || !port->buffer)
            continue;

        u32 nch    = (u32)port->param.nChannel;
        u32 nblock = (u32)port->param.nBlock;
        /* The port's level (cellAudioPortOpen, cellAudioSetPortLevel), 0 to 1. A
         * change moves across this block, one step a sample, so it does not
         * click. */
        float level_to = port->param.level;
        if (!(level_to >= 0.0f)) level_to = 0.0f;
        if (level_to > 1.0f) level_to = 1.0f;
        const float level_from = port->level_now;
        port->level_now = level_to;

        /* AUDIO_WRITEPOS=1: where the game writes relative to the index we
         * publish. Each mix, the blocks that went from cleared to written
         * since the last mix are counted by (block - published) mod nblock;
         * the histogram is printed every 1000 writes. */
        { static int wp = -1; PS3_KNOB(wp, getenv("AUDIO_WRITEPOS") ? 1 : 0);
          if (wp) {
              static u8 was[CELL_AUDIO_PORT_MAX][32]; static u32 hist[CELL_AUDIO_PORT_MAX][32], total[CELL_AUDIO_PORT_MAX];
              const u32 pub = (u32)(port->read_index % nblock);
              for (u32 b = 0; b < nblock && b < 32; b++) {
                  const float* bp = port->buffer + b * CELL_AUDIO_BLOCK_SAMPLES * nch;
                  int nz = 0;
                  for (u32 s2 = 0; s2 < CELL_AUDIO_BLOCK_SAMPLES * nch; s2 += 16) if (bp[s2] != 0.0f) { nz = 1; break; }
                  if (nz && !was[p][b]) { hist[p][(b + nblock - pub) % nblock]++; total[p]++; }
                  was[p][b] = (u8)nz;
              }
              if (total[p] && (total[p] % 1000) == 0) {
                  fprintf(stderr, "[audio-writepos] port %d (%u blocks): writes land at published+", p, nblock);
                  for (u32 k = 0; k < nblock && k < 32; k++) if (hist[p][k]) fprintf(stderr, " %u:%u", k, hist[p][k]);
                  fprintf(stderr, "  (of %u)%c", total[p], 10);
              }
          } }

        /* Read one block at the current read_index -- or AUDIO_LAG_BLOCKS
         * (default 1) behind it. The title writes at the index we publish,
         * so with a lag of L the block mixed now was due L block-times ago:
         * a producer up to L * 5.33 ms late is still heard, for L * 5.33 ms
         * more latency. Demon's Souls with steady pacing and no lag still
         * left ~1 block in 1000 unwritten in time. */
        static int lag = -1;
        PS3_KNOB(lag, getenv("AUDIO_LAG_BLOCKS") ? atoi(getenv("AUDIO_LAG_BLOCKS")) : 1);
        const u32 lag_b = (lag <= 0 || nblock < 3) ? 0u : ((u32)lag < nblock - 1u ? (u32)lag : nblock - 2u);
        u32 block_idx = (u32)((port->read_index + nblock - lag_b) % nblock);
        u32 block_offset = block_idx * CELL_AUDIO_BLOCK_SAMPLES * nch;
        float* src = port->buffer + block_offset;

        /* AUDIO_GAPS=1: a block still cleared when it is read, with sound
         * within 40 blocks (213 ms) before and after it, is one the game did
         * not write in time -- heard as a gap. Totals go on the AUDIO_RATE
         * line; the first 50 runs are logged with the ring state. */
        { static int s_gaps = -1; PS3_KNOB(s_gaps, getenv("AUDIO_GAPS") ? 1 : 0);
          if (s_gaps) {
              static u32 run[CELL_AUDIO_PORT_MAX]; static u8 heard[CELL_AUDIO_PORT_MAX];
              static unsigned logged;
              const u32 n = CELL_AUDIO_BLOCK_SAMPLES * nch;
              const u32* w = (const u32*)src;
              u32 k = 0;
              while (k < n && !w[k]) k++;
              if (k == n) run[p]++;
              else {
                  if (run[p] && run[p] <= 40 && heard[p]) {
                      g_audio_gaps++; g_audio_gap_blocks += run[p];
                      if (logged < 50 && ++logged) {
                          char map[36]; u32 b;
                          for (b = 0; b < nblock && b < 32; b++) {
                              const float* bp = port->buffer + b * n;
                              int nz = 0;
                              for (u32 s2 = 0; s2 < n; s2 += 16) if (bp[s2] != 0.0f) { nz = 1; break; }
                              map[b] = b == block_idx ? 'R' : (nz ? '#' : '.');
                          }
                          map[b] = 0;
                          fprintf(stderr, "[audio-gap] port %d: %u block(s) not written in time; ring [%s]%c",
                                  p, run[p], map, 10);
                      }
                  }
                  run[p] = 0; heard[p] = 1;
              }
          } }

        /* AUDIO_PEAK diag: which blocks of this port's WHOLE ring hold data,
         * vs which block the read cursor is on -- distinguishes "writer never
         * writes" from "writer and reader cycle out of phase". */
        { static int s_pk = -1; PS3_KNOB(s_pk, getenv("AUDIO_PEAK") ? 1 : 0);
          if (s_pk) { static _Thread_local unsigned _c;
            if ((++_c % 400) == 0) {
                char map[36]; u32 b;
                for (b = 0; b < nblock && b < 32; b++) {
                    const float* bp = port->buffer + b * CELL_AUDIO_BLOCK_SAMPLES * nch;
                    int nz = 0;
                    for (u32 s2 = 0; s2 < CELL_AUDIO_BLOCK_SAMPLES * nch; s2 += 16)
                        if (bp[s2] != 0.0f) { nz = 1; break; }
                    map[b] = nz ? '#' : '.';
                }
                map[b] = 0;
                fprintf(stderr, "[audio-ring] port %d ridx=%llu blk=%u ring=[%s]\n",
                        p, (unsigned long long)port->read_index, block_idx, map);
            } } }

        for (u32 s = 0; s < CELL_AUDIO_BLOCK_SAMPLES; s++) {
            const float level = level_from == level_to ? level_to
                : level_from + (level_to - level_from) * (float)(s + 1) / (float)CELL_AUDIO_BLOCK_SAMPLES;
            float left, right;
            if (nch >= 2) {
                left  = ld_be_f32(&src[s * nch + 0]) * level;
                right = ld_be_f32(&src[s * nch + 1]) * level;
            } else {
                /* Mono: duplicate to both channels */
                left = right = ld_be_f32(&src[s]) * level;
            }

            /* If 7.1, mix center and other channels into stereo. The host
             * plays stereo, so as a PS3 does for a stereo output: the system's
             * TYPE_A downmix, as RPCS3 has it (cellAudio.cpp's mix): the fronts
             * at -3 dB, the centre and both surround pairs at half, no LFE. At
             * most 2.2x full scale a side, against 3x with the mix below, the
             * one before it. (A title asking for 5.1 or 7.1 still gets this:
             * there are no more speakers. AUDIO_DOWNMIX=0, live: the mix
             * below.) */
            if (nch == 8 && dm_type_a) {
                const float center = ld_be_f32(&src[s * 8 + 2]) * level * 0.5f;
                left  = left  * 0.707f + center + (ld_be_f32(&src[s * 8 + 4]) + ld_be_f32(&src[s * 8 + 6])) * level * 0.5f;
                right = right * 0.707f + center + (ld_be_f32(&src[s * 8 + 5]) + ld_be_f32(&src[s * 8 + 7])) * level * 0.5f;
            } else if (nch == 8) {
                float center = ld_be_f32(&src[s * 8 + 2]) * level * 0.707f;
                float lfe    = ld_be_f32(&src[s * 8 + 3]) * level * 0.5f;
                float rl     = ld_be_f32(&src[s * 8 + 4]) * level * 0.5f;
                float rr     = ld_be_f32(&src[s * 8 + 5]) * level * 0.5f;
                float sl     = ld_be_f32(&src[s * 8 + 6]) * level * 0.3f;
                float sr     = ld_be_f32(&src[s * 8 + 7]) * level * 0.3f;
                left  += center + lfe + rl + sl;
                right += center + lfe + rr + sr;
            }

            s_mix_buffer[s * 2 + 0] += left;
            s_mix_buffer[s * 2 + 1] += right;
        }

        /* Firmware clears a ring-buffer block after consuming it. Besides
         * preventing stale PCM from replaying when a producer stalls, the
         * cleared block is an observable consumption signal for producers. */
        memset(src, 0, CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float));

        /* Keep the monotonic counter for tags/timestamps, but publish the
         * ring slot to the guest. SurMixer multiplies this value by the block
         * size directly; an unbounded counter walks beyond the audio buffer. */
        port->read_index++;
        if (port->read_idx_addr)
            vm_write64((u32)port->read_idx_addr, port->read_index % nblock);
        if (s_wake_on > 0) {
            const u32 i = s_wake_seq[p] % WAKE_RING;
            s_wake_blk[p][i] = (u32)(port->read_index % nblock);
            s_wake_ns[p][i] = mix_clock_ns();
            s_wake_seq[p]++;
        }
    }

    mutex_unlock(&s_audio_mutex);

    audio_limit(s_mix_buffer);
}

/* ---------------------------------------------------------------------------
 * Mixing thread
 * -----------------------------------------------------------------------*/

static void audio_notify_event_queues(void)
{
    /* Push the audio-period event (data1 = CELL_AUDIO_EVENT_MIX = 0) to each
     * registered notify queue, so the game's audio loop (blocked on
     * sys_event_queue_receive) wakes once per block and writes the next one.
     * Resolve the queue by its ipc_key (set via cellAudioSetNotifyEventQueue). */
    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (!s_notify_queues[i].in_use) continue;
        uint32_t qid = sys_event_find_queue_by_key(s_notify_queues[i].key);
        if (qid)
            sys_event_queue_push_by_id(qid, s_notify_queues[i].key,
                                       0 /*CELL_AUDIO_EVENT_MIX*/, 0, 0);
    }
}

/* The mixer's clock and its wait, the facts that differ by platform.
 * mix_clock_ns reads a monotonic clock in nanoseconds. mix_wait_until waits
 * until it reads `due`, near enough, with no spin: sub-millisecond lateness
 * does not matter (the title has a whole block to write the next one), and
 * the loop reads the clock again. */
#ifdef _WIN32
static HANDLE s_mix_timer;   /* the mixing thread's high-resolution timer; NULL: Sleep */

static long long mix_clock_ns(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (c.QuadPart / f.QuadPart) * 1000000000LL + (c.QuadPart % f.QuadPart) * 1000000000LL / f.QuadPart;
}

static void mix_wait_until(long long due)
{
    const long long wait_us = (due - mix_clock_ns()) / 1000;
    if (s_mix_timer && wait_us > 0) {
        LARGE_INTEGER rel; rel.QuadPart = -wait_us * 10;
        SetWaitableTimer(s_mix_timer, &rel, 0, NULL, NULL, FALSE);
        WaitForSingleObject(s_mix_timer, 10);
    } else {
        Sleep(wait_us >= 1000 ? 1 : 0);
    }
}
#else
static long long mix_clock_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void mix_wait_until(long long due)
{
    const long long wait = due - mix_clock_ns();
    if (wait <= 0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(wait / 1000000000LL);
    ts.tv_nsec = (long)(wait % 1000000000LL);
    nanosleep(&ts, NULL);   /* (a relative wait: macOS has no clock_nanosleep) */
}
#endif

/* One block every 5.33 ms by the clock, as the hardware consumes them, on
 * every platform. Pacing on device room alone mixed in PAIRS: WASAPI drains
 * its buffer a 10 ms period at a time, so room for two blocks opened at once
 * and two were mixed back to back. The title writes one block per notify, at
 * the index we publish, so the second read of each pair found that block
 * still cleared: 46.6% of Demon's Souls' blocks played as silence, a constant
 * buzz over all of its sound (AUDIO_GAPS=1 / AUDIO_WRITEPOS=1). The device
 * buffer is now only a check on clock drift: no room means our clock runs
 * ahead of the DAC's, so the schedule slips a block; nearly empty means it
 * runs behind, so it gains one. With no device the clock alone paces the mix.
 * (soyjxck's fork found and fixed the same thing, be94e5a5.)
 * Off Windows the loop was its own until 10-22: a block, then a 5 ms sleep (2
 * ms with under four blocks queued). That mixed about 196 blocks a second for
 * the device's 187.5, and SDL's queue has no bound, so the sound fell further
 * behind the picture every minute (Demon's Souls on Linux: 20-30 s after a few
 * minutes). */
static void audio_mix_loop(void)
{
    const long long period = (long long)CELL_AUDIO_BLOCK_SAMPLES * 1000000000LL / CELL_AUDIO_SAMPLE_RATE;
    long long t0 = mix_clock_ns();
    unsigned long long blocks = 0;
    int gain_left = 0;   /* quarters of a block still to gain */
    while (s_mix_thread_running) {
        const long long now = mix_clock_ns();
        const long long due = t0 + (long long)blocks * period;
        if (now < due) {
            mix_wait_until(due);
            continue;
        }
        /* More than 50 ms behind (a debugger stop, the device going away):
         * drop the backlog instead of mixing it in a burst. */
        if (now - due > 50000000LL) t0 = now - (long long)blocks * period;
        audio_backend_follow();
        const int room = audio_backend_room();
        if (room >= 0 && room < CELL_AUDIO_BLOCK_SAMPLES) { t0 += period; g_mix_slip++; continue; }   /* DAC slower: slip */
        /* DAC faster: gain a block, a quarter at a time over the next four
         * mixes. A whole block at once mixed two back to back, and the title,
         * which writes one block per notify, had no time for the second: it
         * played as silence. Now each of the four comes 4 ms after the last. */
        if (!gain_left && blocks > 8 && audio_backend_starving()) { gain_left = 4; g_mix_gain++; }
        if (gain_left) { t0 -= period / 4; gain_left--; }
        blocks++;
        { static long long last_mix; const long long m = mix_clock_ns();
          if (last_mix && m - last_mix < period / 2) g_mix_b2b++;
          last_mix = m; }
        /* Mix and submit one block */
        audio_mix_one_block();
        /* AUDIO_PEAK=1: report the mixed block's peak amplitude periodically so
         * "is any port producing sound" is answerable (LBP Bink movie audio). */
        { static int _ap = -1; PS3_KNOB(_ap, getenv("AUDIO_PEAK") ? 1 : 0);
          if (_ap) { static unsigned _n = 0; float pk = 0.0f;
            for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) {
                float a = s_mix_buffer[i]; if (a < 0) a = -a; if (a > pk) pk = a; }
            if ((++_n % 200) == 0 || (pk > 0.001f && _n < 40))
                fprintf(stderr, "[audio-peak] block#%u peak=%.4f\n", _n, pk); } }
        /* AUDIO_WAV=<file>: append the final mix as raw f32le stereo 48 kHz
         * (ffmpeg -f f32le -ar 48000 -ac 2 -i <file>). */
        { static FILE* _wf = (FILE*)-1;
          if (_wf == (FILE*)-1) { const char* e = getenv("AUDIO_WAV"); _wf = e ? fopen(e, "wb") : NULL; }
          if (_wf) fwrite(s_mix_buffer, sizeof(float), CELL_AUDIO_BLOCK_SAMPLES * 2, _wf); }
        audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
        /* AUDIO_RATE=1: blocks mixed vs real time, frames dropped, and the
         * device's buffer (WASAPI) or what is queued for it (SDL). */
        { static int on = -1; PS3_KNOB(on, getenv("AUDIO_RATE") ? 1 : 0);
          if (on) { static long long t0ms; static unsigned n, z; static unsigned long long d0;
            const long long ms = mix_clock_ns() / 1000000; if (!t0ms) t0ms = ms; n++;
            { int nz = 0; for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) if (s_mix_buffer[i] != 0.0f) { nz = 1; break; }
              if (!nz) z++; }
            if (ms - t0ms >= 5000) {
                static unsigned long long g0, gb0;
                if (g_audio_gaps != g0)
                    fprintf(stderr, "[audio-rate] gaps %llu (%llu blocks, %.1f%% of the window)%c",
                            g_audio_gaps - g0, g_audio_gap_blocks - gb0,
                            n ? 100.0 * (g_audio_gap_blocks - gb0) / n : 0.0, 10);
                g0 = g_audio_gaps; gb0 = g_audio_gap_blocks;
                { static unsigned long long ga0, sl0, bb0;
                  if (g_mix_gain != ga0 || g_mix_slip != sl0 || g_mix_b2b != bb0)
                      fprintf(stderr, "[audio-rate] mixer: gained %llu, slipped %llu, mixed back to back %llu%c",
                              g_mix_gain - ga0, g_mix_slip - sl0, g_mix_b2b - bb0, 10);
                  ga0 = g_mix_gain; sl0 = g_mix_slip; bb0 = g_mix_b2b; }
                fprintf(stderr, "[audio-rate] %.1f blocks/s (real time 187.5), silent %.1f%%, dropped %.0f frames/s, %s %u%c",
                        n * 1000.0 / (ms - t0ms), n ? 100.0 * z / n : 0.0, (g_audio_dropped - d0) * 1000.0 / (ms - t0ms),
#if AUDIO_BACKEND_WASAPI
                        "device buf", (unsigned)s_wasapi_buf_frames, 10);
#else
                        "queued", (unsigned)audio_backend_queued_samples(), 10);
#endif
                n = z = 0; d0 = g_audio_dropped; t0ms = ms; } } }

        /* Notify event queues */
        audio_notify_event_queues();
    }
}

#ifdef _WIN32
static unsigned __stdcall audio_mix_thread_func(void* arg)
{
    (void)arg;
    /* MMCSS "Pro Audio" puts the mixer in the scheduler class Windows keeps
     * for audio engines, ahead of the game's own threads, so a busy frame
     * cannot hold it off and run the device dry. AUDIO_MMCSS=0 turns it off;
     * if avrt refuses, the thread is TIME_CRITICAL instead. */
    { const char* e = getenv("AUDIO_MMCSS");
      DWORD task_index = 0;
      HANDLE mm = (e && e[0] == '0') ? NULL : AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
      if (mm) AvSetMmThreadPriority(mm, AVRT_PRIORITY_HIGH);
      else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
      printf("[cellAudio] Mixing thread started (%s)\n", mm ? "MMCSS Pro Audio" : "TIME_CRITICAL"); }
    s_mix_timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
#if AUDIO_BACKEND_WASAPI
    /* The mixer reopens the stream itself (audio_backend_follow): COM calls,
     * in the process's multithreaded apartment like the first open. */
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
#endif
    audio_mix_loop();
    if (s_mix_timer) { CloseHandle(s_mix_timer); s_mix_timer = NULL; }
    printf("[cellAudio] Mixing thread stopped\n");
    return 0;
}
#else
static void* audio_mix_thread_func(void* arg)
{
    (void)arg;
#if defined(__linux__)
    /* Named for the CPU table of a problem report on Linux (ps3_diag_report)
     * and for a system monitor. */
    prctl(PR_SET_NAME, "cellAudio mix", 0, 0, 0);
#elif defined(__APPLE__)
    pthread_setname_np("cellAudio mix");
#endif
#if AUDIO_BACKEND_SDL
    /* Off Windows there is no MMCSS. At the default priority the mixer wakes
     * late when every core is busy (a fight on a 4-core handheld), and each
     * late block is mixed with no time left for the title to write the next
     * one: a gap. On Linux SDL asks for nice -20 and, without the privilege
     * for that, asks RealtimeKit over D-Bus (the service PipeWire and
     * PulseAudio use) for the best nice level it grants, -15 by default; the
     * thread stays in the ordinary class, not a real-time one. (macOS: SDL's
     * round-robin class, as Apple asks of audio threads.) If neither works it
     * runs as before. */
    const int raised = SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_TIME_CRITICAL);
    fprintf(stderr, "[cellAudio] Mixing thread started (%s%s)\n", raised ? "raised priority" : "normal priority: ",
           raised ? "" : SDL_GetError());
#else
    printf("[cellAudio] Mixing thread started\n");
#endif
    audio_mix_loop();
    printf("[cellAudio] Mixing thread stopped\n");
    return NULL;
}
#endif

/* The AUDIO_WAKE watcher (see s_wake_on). */
static void audio_wake_watch(void)
{
    enum { BINS = 120 };   /* 0.1 ms each */
    const long long period = (long long)CELL_AUDIO_BLOCK_SAMPLES * 1000000000LL / CELL_AUDIO_SAMPLE_RATE;
    static u32 next[CELL_AUDIO_PORT_MAX];                       /* the next published slot to take on */
    static u32 pblk[CELL_AUDIO_PORT_MAX][WAKE_RING];            /* pending slots */
    static long long pns[CELL_AUDIO_PORT_MAX][WAKE_RING];
    static u8 plive[CELL_AUDIO_PORT_MAX][WAKE_RING];
    static u32 hist[CELL_AUDIO_PORT_MAX][BINS];
    static u32 n[CELL_AUDIO_PORT_MAX], late[CELL_AUDIO_PORT_MAX], never[CELL_AUDIO_PORT_MAX], lost[CELL_AUDIO_PORT_MAX];
    static long long worst[CELL_AUDIO_PORT_MAX];
#ifdef _WIN32
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
#endif
    long long t_report = mix_clock_ns();
    while (s_mix_thread_running) {
        for (int p = 0; p < CELL_AUDIO_PORT_MAX; p++) {
            const AudioPortSlot* port = &s_ports[p];
            if (!port->in_use || !port->running || !port->buffer) continue;
            const u32 seq = s_wake_seq[p];
            if (seq - next[p] > WAKE_RING / 2) { lost[p] += seq - next[p] - WAKE_RING / 2; next[p] = seq - WAKE_RING / 2; }
            for (; next[p] != seq; next[p]++) {   /* take on the newly published slots */
                const u32 i = next[p] % WAKE_RING;
                pblk[p][i] = s_wake_blk[p][i]; pns[p][i] = s_wake_ns[p][i]; plive[p][i] = 1;
            }
            const long long now = mix_clock_ns();
            const u32 words = CELL_AUDIO_BLOCK_SAMPLES * (u32)port->param.nChannel;
            for (u32 i = 0; i < WAKE_RING; i++) {
                if (!plive[p][i]) continue;
                const u32* w = (const u32*)(port->buffer + pblk[p][i] * words);
                int nz = 0;
                for (u32 s = 0; s < words; s += 8) if (w[s]) { nz = 1; break; }
                const long long lat = now - pns[p][i];
                if (nz) {
                    long long b = lat / 100000; if (b >= BINS) b = BINS - 1;
                    hist[p][b]++; n[p]++;
                    if (lat > period) late[p]++;
                    if (lat > worst[p]) worst[p] = lat;
                    plive[p][i] = 0;
                } else if (lat > period * 19 / 10) {
                    never[p]++; plive[p][i] = 0;
                }
            }
        }
        const long long now = mix_clock_ns();
        if (now - t_report >= 5000000000LL) {
            for (int p = 0; p < CELL_AUDIO_PORT_MAX; p++) {
                if (!n[p] && !never[p]) continue;
                int p50 = -1, p99 = -1; u32 acc = 0;
                for (int b = 0; b < BINS; b++) {
                    acc += hist[p][b];
                    if (p50 < 0 && acc * 2 >= n[p]) p50 = b;
                    if (p99 < 0 && acc * 100 >= n[p] * 99) p99 = b;
                }
                fprintf(stderr, "[audio-wake] port %d: %u written, median %.1f ms, 99%% %.1f ms, worst %.1f ms;"
                        " after a block-time %u, never %u%s%c",
                        p, n[p], p50 < 0 ? 0.0 : (p50 + 1) * 0.1, p99 < 0 ? 0.0 : (p99 + 1) * 0.1,
                        worst[p] / 1e6, late[p], never[p], lost[p] ? " (watcher fell behind)" : "", 10);
                memset(hist[p], 0, sizeof(hist[p]));
                n[p] = late[p] = never[p] = lost[p] = 0; worst[p] = 0;
            }
            t_report = now;
        }
#ifdef _WIN32
        if (timer) {
            LARGE_INTEGER rel; rel.QuadPart = -2500;   /* 0.25 ms */
            SetWaitableTimer(timer, &rel, 0, NULL, NULL, FALSE);
            WaitForSingleObject(timer, 5);
        } else {
            Sleep(0);
        }
#else
        { struct timespec ts = { 0, 250000 }; nanosleep(&ts, NULL); }
#endif
    }
#ifdef _WIN32
    if (timer) CloseHandle(timer);
#endif
}

#ifdef _WIN32
static unsigned __stdcall audio_wake_thread_func(void* arg)
{
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);   /* so its own wake is not the delay */
    audio_wake_watch();
    return 0;
}
#else
static void* audio_wake_thread_func(void* arg)
{
    (void)arg;
    audio_wake_watch();
    return NULL;
}
#endif

static int audio_start_mix_thread(void)
{
    s_mix_thread_running = 1;
    PS3_KNOB(s_wake_on, getenv("AUDIO_WAKE") ? 1 : 0);
    if (s_wake_on > 0) {
#ifdef _WIN32
        s_wake_thread = (HANDLE)_beginthreadex(NULL, 0, audio_wake_thread_func, NULL, 0, NULL);
        s_wake_live = s_wake_thread != NULL;
#else
        s_wake_live = pthread_create(&s_wake_thread, NULL, audio_wake_thread_func, NULL) == 0;
#endif
    }

#ifdef _WIN32
    s_mix_thread = (HANDLE)_beginthreadex(NULL, 0, audio_mix_thread_func,
                                           NULL, 0, NULL);
    if (!s_mix_thread) {
        s_mix_thread_running = 0;
        return -1;
    }
#else
    if (pthread_create(&s_mix_thread, NULL, audio_mix_thread_func, NULL) != 0) {
        s_mix_thread_running = 0;
        return -1;
    }
    s_mix_thread_live = 1;
#endif
    return 0;
}

static void audio_stop_mix_thread(void)
{
    s_mix_thread_running = 0;
    if (s_wake_live) {
#ifdef _WIN32
        WaitForSingleObject(s_wake_thread, 2000);
        CloseHandle(s_wake_thread);
#else
        pthread_join(s_wake_thread, NULL);
#endif
        s_wake_live = 0;
    }
#ifdef _WIN32
    if (s_mix_thread) {
        WaitForSingleObject(s_mix_thread, 2000);
        CloseHandle(s_mix_thread);
        s_mix_thread = NULL;
    }
#else
    /* Same guard. Init leaves s_audio_initialized set even when the mixing
     * thread failed to start ("continuing silently" -- a title without audio
     * still runs), so Quit reaches here with s_mix_thread never assigned.
     * pthread_t has no null value to test, and joining an unset one, or
     * joining the same one twice, is undefined rather than an error the way
     * WaitForSingleObject on a null HANDLE is. */
    if (s_mix_thread_live) {
        pthread_join(s_mix_thread, NULL);
        s_mix_thread_live = 0;
    }
#endif
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellAudioInit(void)
{
    /* PS3_NO_AUDIO=1: report that the audio library is unavailable. Middleware
     * that drives its mixer through SPU jobs will otherwise block the whole boot
     * waiting on work we cannot yet complete; failing here lets a title take its
     * silent path and keep going. Diagnostic first, workaround second. */
    if (getenv("PS3_NO_AUDIO")) {
        printf("[cellAudio] PS3_NO_AUDIO -- reporting audio unavailable\n");
        return (s32)CELL_AUDIO_ERROR_NOT_INIT;
    }
    printf("[cellAudio] Init()\n");

    if (s_audio_initialized)
        return CELL_AUDIO_ERROR_ALREADY_INIT;

    memset(s_ports, 0, sizeof(s_ports));
    memset(s_notify_queues, 0, sizeof(s_notify_queues));
    mutex_init(&s_audio_mutex);

    if (audio_backend_init() < 0) {
        printf("[cellAudio] WARNING: Audio backend init failed, continuing silently\n");
        /* Don't fail -- games should still run without audio */
    }


#ifdef _WIN32
    { LARGE_INTEGER f, c;
      QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
      s_audio_start_us = (u64)(c.QuadPart / f.QuadPart) * 1000000ULL +
          (u64)(c.QuadPart % f.QuadPart) * 1000000ULL / (u64)f.QuadPart; }
#else
    { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
      s_audio_start_us = (u64)ts.tv_sec * 1000000ULL + (u64)ts.tv_nsec / 1000ULL; }
#endif
    if (audio_start_mix_thread() < 0) {
        printf("[cellAudio] WARNING: Could not start mixing thread\n");
    }

    s_audio_initialized = 1;
    return CELL_OK;
}

s32 cellAudioQuit(void)
{
    printf("[cellAudio] Quit()\n");

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    audio_stop_mix_thread();
    audio_backend_shutdown();

    /* Port buffers live in the guest vm_base arena (bump-allocated, not host
     * malloc) -- just drop the references; never free() them. */
    for (int i = 0; i < CELL_AUDIO_PORT_MAX; i++) {
        s_ports[i].buffer = NULL;
        s_ports[i].in_use = 0;
        s_ports[i].running = 0;
    }

    mutex_destroy(&s_audio_mutex);
    s_audio_initialized = 0;
    return CELL_OK;
}

s32 cellAudioPortOpen(const CellAudioPortParam* param, u32* portNum)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    /* param / portNum are GUEST addresses; translate, and read the BE u64 param
     * fields via vm_read64 (a raw param->nChannel faults / is host-endian). */
    uint32_t param_ea   = (uint32_t)(uintptr_t)param;
    uint32_t portNum_ea = (uint32_t)(uintptr_t)portNum;
    if (!param_ea || !portNum_ea)
        return CELL_AUDIO_ERROR_PARAM;

    u64 nch  = vm_read64(param_ea + 0);   /* nChannel */
    u64 nblk = vm_read64(param_ea + 8);   /* nBlock   */
    u64 attr = vm_read64(param_ea + 16);  /* attr     */
    float level = 1.0f;                   /* level, used with CELL_AUDIO_PORTATTR_INITLEVEL */
    if (attr & CELL_AUDIO_PORTATTR_INITLEVEL) {
        u32 w = vm_read32(param_ea + 24);
        memcpy(&level, &w, sizeof level);
    }
    printf("[cellAudio] PortOpen(nChannel=%llu, nBlock=%llu, level %.2f)\n",
           (unsigned long long)nch, (unsigned long long)nblk, (double)level);

    if (nch != CELL_AUDIO_PORT_2CH && nch != CELL_AUDIO_PORT_8CH)
        return CELL_AUDIO_ERROR_PARAM;
    if (nblk != CELL_AUDIO_BLOCK_8 && nblk != CELL_AUDIO_BLOCK_16 && nblk != CELL_AUDIO_BLOCK_32)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);

    /* Find a free port slot */
    s32 found = -1;
    for (u32 i = 0; i < CELL_AUDIO_PORT_MAX; i++) {
        if (!s_ports[i].in_use) {
            found = (s32)i;
            break;
        }
    }

    if (found < 0) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PORT_FULL;
    }

    AudioPortSlot* port = &s_ports[found];
    port->in_use  = 1;
    port->running = 0;
    /* Store the decoded (host-endian) param values, not the raw BE guest bytes. */
    memset(&port->param, 0, sizeof(port->param));
    port->param.nChannel = nch;
    port->param.nBlock   = nblk;
    port->param.attr     = attr;
    port->param.level    = level;
    port->level_now      = level;
    port->read_index  = 0;
    port->write_index = 0;

    /* Allocate the audio buffer in GUEST memory so portAddr/readIndexAddr are
     * real guest addresses (the game's mixer -- FMOD here -- writes PCM there
     * and validates them as 1 MB-aligned guest pointers; a host pointer trips
     * its "invalid parameter" check). Bump from a free main-memory window; the
     * host-side `buffer` is just the vm_base view of the same bytes. */
    u32 buf_samples = (u32)(nblk * CELL_AUDIO_BLOCK_SAMPLES * nch);
    port->buf_size = buf_samples * (u32)sizeof(float);

    /* Keep audio outside sys_memory (0x40000000..0x50000000), the HLE heap
     * (0x50000000..0x58000000), and sys_vm (0x60000000..0x70000000).
     * Reserve two 1-MB pages per port so reopening reuses its own storage. */
    u32 guest_buf = 0x58000000u + (u32)found * 0x200000u;
    u32 guest_ridx = guest_buf + 0x100000u;
    if (vm_commit(guest_buf, 0x200000u) != CELL_OK) {
        port->in_use = 0;
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_AUDIOSYSTEM;
    }

    port->buffer = (float*)(vm_base + guest_buf);     /* host view of guest buffer */
    memset(port->buffer, 0, port->buf_size);
    vm_write64(guest_ridx, 0);                        /* read index counter (u64, see below) */

    port->port_addr     = guest_buf;
    port->read_idx_addr = guest_ridx;

    vm_write32(portNum_ea, (u32)found);   /* guest out-param */

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

s32 cellAudioPortClose(u32 portNum)
{
    printf("[cellAudio] PortClose(port=%u)\n", portNum);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    mutex_lock(&s_audio_mutex);

    if (!s_ports[portNum].in_use) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    }

    /* buffer points INTO the guest vm_base arena (reserved per port in PortOpen),
     * not a host malloc -- do NOT free() it (that corrupts the host heap).
     * The guest window is reclaimed wholesale when vm_base is released. */
    s_ports[portNum].buffer = NULL;

    s_ports[portNum].in_use  = 0;
    s_ports[portNum].running = 0;

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

s32 cellAudioPortStart(u32 portNum)
{
    printf("[cellAudio] PortStart(port=%u)\n", portNum);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    if (s_ports[portNum].running)
        return CELL_AUDIO_ERROR_PORT_ALREADY_RUN;

    mutex_lock(&s_audio_mutex);
    s_ports[portNum].running = 1;
    mutex_unlock(&s_audio_mutex);

    return CELL_OK;
}

s32 cellAudioPortStop(u32 portNum)
{
    printf("[cellAudio] PortStop(port=%u)\n", portNum);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    if (!s_ports[portNum].running)
        return CELL_AUDIO_ERROR_PORT_NOT_RUN;

    mutex_lock(&s_audio_mutex);
    s_ports[portNum].running = 0;
    mutex_unlock(&s_audio_mutex);

    return CELL_OK;
}

s32 cellAudioGetPortBlockTag(u32 portNum, u64 blockNo, u64* tag)
{
    uint32_t tag_ea = (uint32_t)(uintptr_t)tag;
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PARAM;
    if (!s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    if (!tag_ea)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);
    AudioPortSlot* port = &s_ports[portNum];
    u64 nblk = port->param.nBlock ? port->param.nBlock : 1;
    if (blockNo >= nblk) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PARAM;
    }
    u64 t = port->read_index + blockNo - (port->read_index % nblk);
    if (blockNo < port->read_index % nblk) t += nblk;
    mutex_unlock(&s_audio_mutex);

    vm_write64(tag_ea, t);
    return CELL_OK;
}

s32 cellAudioGetPortTimestamp(u32 portNum, u64 tag, u64* stamp)
{
    uint32_t stamp_ea = (uint32_t)(uintptr_t)stamp;
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PARAM;
    if (!s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    if (!stamp_ea)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);
    u64 global_counter = s_ports[portNum].read_index;
    mutex_unlock(&s_audio_mutex);
    if (tag > global_counter)
        return CELL_AUDIO_ERROR_TAG_NOT_FOUND;

    u64 t = s_audio_start_us + tag * 256000000ULL / 48000ULL;
    vm_write64(stamp_ea, t);
    return CELL_OK;
}

/* cellAudioCreateNotifyEventQueue(sys_event_queue_t* id, u64* key)
 *
 * Creates the queue the game will block on for audio-period events, and
 * registers it for notification in one step -- the game never calls
 * SetNotifyEventQueue for this one.
 *
 * This was missing entirely. YDKJ imports it, got the unimplemented-NID path,
 * and then blocked on an id nothing had created: sys_event_queue_receive
 * answered CELL_ESRCH every time and the title logged 1.7 MILLION
 * "ERROR - LIBAUDIO DROPOUT" lines in a 60 s run.
 *
 * Both params are GUEST addresses and both are big-endian out-values; the id
 * is 32-bit and the key 64-bit, so they cannot be written with a plain store. */
s32 cellAudioCreateNotifyEventQueue(u32* id, u64* key)
{
    uint32_t id_ea  = (uint32_t)(uintptr_t)id;
    uint32_t key_ea = (uint32_t)(uintptr_t)key;

    printf("[cellAudio] CreateNotifyEventQueue(id_ea=0x%08X key_ea=0x%08X)\n",
           id_ea, key_ea);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (!id_ea || !key_ea)
        return CELL_AUDIO_ERROR_PARAM;

    /* A distinct key per queue: the notify path resolves queues BY KEY, and the
     * game creates its other queues with key 0, so reusing 0 here would make
     * find_queue_by_key ambiguous and post audio events to whichever matched. */
    static uint64_t s_next_key = 0x8000000000000001ull;
    uint64_t k = s_next_key++;

    uint32_t qid = sys_event_queue_create_direct(k, 8);
    if (!qid)
        return CELL_AUDIO_ERROR_EVENT_QUEUE;

    mutex_lock(&s_audio_mutex);
    int slot = -1;
    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (!s_notify_queues[i].in_use) { slot = i; break; }
    }
    if (slot < 0) { mutex_unlock(&s_audio_mutex); return CELL_AUDIO_ERROR_PARAM; }
    s_notify_queues[slot].in_use = 1;
    s_notify_queues[slot].key    = k;
    mutex_unlock(&s_audio_mutex);

    vm_write32(id_ea, qid);
    vm_write64(key_ea, k);
    printf("[cellAudio] CreateNotifyEventQueue -> id=%u key=0x%llX\n",
           qid, (unsigned long long)k);
    return CELL_OK;
}

/* libmixer (a static library: the title's own code) registers its surround
 * mixer here. cellSurMixerStart passes the key that the mixer's thread,
 * _cellsurMixerMain, stores just before it creates its queue under that key.
 * On a PS3 that thread (priority 400) runs before its creator gets to Start.
 * Here both run at once, so Start can read the key before the thread has
 * stored it, and passes 0. With key 0 nothing is ever notified: the mixer
 * never mixes, and the title has no sound for the whole session. Demon's
 * Souls then has no music, and its NPC lines skip by at once (no voice
 * stream starts). The thread's key is this one (it takes the next only when a
 * queue already holds it). The queue is found by key at each notify, so the
 * key can go in before the queue exists. */
#define SURMIXER_NOTIFY_KEY 0x8000CAFE02460300ull

s32 cellAudioSetNotifyEventQueue(u64 key)
{
    printf("[cellAudio] SetNotifyEventQueue(key=0x%llX)\n",
           (unsigned long long)key);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (key == 0 && ppu_thread_named("_cellsurMixerMain")) {
        key = SURMIXER_NOTIFY_KEY;
        printf("[cellAudio] SetNotifyEventQueue: key 0 before _cellsurMixerMain stored its own; using 0x%llX\n",
               (unsigned long long)key);
    }

    mutex_lock(&s_audio_mutex);

    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (!s_notify_queues[i].in_use) {
            s_notify_queues[i].in_use = 1;
            s_notify_queues[i].key = key;
            mutex_unlock(&s_audio_mutex);
            return CELL_OK;
        }
    }

    mutex_unlock(&s_audio_mutex);
    return CELL_AUDIO_ERROR_PARAM; /* no free slots */
}

s32 cellAudioRemoveNotifyEventQueue(u64 key)
{
    printf("[cellAudio] RemoveNotifyEventQueue(key=0x%llX)\n",
           (unsigned long long)key);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    mutex_lock(&s_audio_mutex);

    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (s_notify_queues[i].in_use && s_notify_queues[i].key == key) {
            s_notify_queues[i].in_use = 0;
            mutex_unlock(&s_audio_mutex);
            return CELL_OK;
        }
    }

    mutex_unlock(&s_audio_mutex);
    return CELL_AUDIO_ERROR_PARAM;
}

s32 cellAudioGetPortConfig(u32 portNum, CellAudioPortConfig* config)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    if (!config)
        return CELL_AUDIO_ERROR_PARAM;

    /* `config` is a GUEST address; write the BE struct field-by-field at its
     * guest offsets (8-byte aligned u64s). */
    uint32_t cfg = (uint32_t)(uintptr_t)config;
    if (!cfg)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);
    AudioPortSlot* port = &s_ports[portNum];

    /* CellAudioPortConfig (cell/audio.h). sys_addr_t is uintptr_t, which on the
     * 32-bit PPU ABI is FOUR bytes -- not eight. Writing the two sys_addr_t
     * fields as u64 shifted every field past it and left the game reading the
     * high (zero) half of readIndexAddr as its pointer:
     *   sys_addr_t readIndexAddr;  u32 @  0
     *   uint32_t   status;         u32 @  4
     *   uint64_t   nChannel;       u64 @  8
     *   uint64_t   nBlock;         u64 @ 16
     *   uint32_t   portSize;       u32 @ 24
     *   sys_addr_t portAddr;       u32 @ 28      -> 32 bytes */
    vm_write32(cfg +  0, (u32)port->read_idx_addr);                          /* readIndexAddr */
    vm_write32(cfg +  4, port->running ? CELL_AUDIO_STATUS_RUN
                                       : CELL_AUDIO_STATUS_READY);           /* status */
    vm_write64(cfg +  8, port->param.nChannel);                             /* nChannel */
    vm_write64(cfg + 16, port->param.nBlock);                               /* nBlock */
    vm_write32(cfg + 24, port->buf_size);                                   /* portSize */
    vm_write32(cfg + 28, (u32)port->port_addr);                             /* portAddr */

    { static int _n = 0; if (_n < 24 && ++_n)
        fprintf(stderr, "[cellAudio] GetPortConfig(port=%u) status=%s bufEA=0x%08X ridxEA=0x%08X\n",
                portNum, port->running ? "RUN" : "READY",
                (u32)port->port_addr, (u32)port->read_idx_addr); }

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

s32 cellAudioPortGetStatus(u32 portNum, u32* status)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !status)
        return CELL_AUDIO_ERROR_PARAM;

    if (!s_ports[portNum].in_use) {
        vm_write32((u32)(uintptr_t)status, CELL_AUDIO_STATUS_CLOSE);
    } else if (s_ports[portNum].running) {
        vm_write32((u32)(uintptr_t)status, CELL_AUDIO_STATUS_RUN);
    } else {
        vm_write32((u32)(uintptr_t)status, CELL_AUDIO_STATUS_READY);
    }

    return CELL_OK;
}

/* A port's level from now on, which the mixer moves to across one block. A
 * negative level leaves it as it is. Unregistered, the call fell to the
 * unresolved-import default: CELL_OK and no change. Demon's Souls sets it on
 * the port it mixes into, with libmixer's total level: 0 while a level loads,
 * then up to 1 in 15 steps. Only going to 0 and back is logged. */
s32 cellAudioSetPortLevel(u32 portNum, float level)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);

    if (!s_ports[portNum].in_use) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    }

    if (level >= 0.0f) {
        if ((level == 0.0f) != (s_ports[portNum].param.level == 0.0f))
            printf("[cellAudio] port %u %s\n", portNum, level == 0.0f ? "muted (level 0)" : "unmuted");
        s_ports[portNum].param.level = level;
    }

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

/* The level comes in f1, which the import table's plain handlers do not
 * see, so this one takes the context; ppu_sysprx_register registers it. */
extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));

static void hle_cellAudioSetPortLevel(ppu_context* ctx)
{
    ctx->gpr[3] = (uint64_t)(int64_t)cellAudioSetPortLevel((u32)ctx->gpr[3], (float)ctx->fpr[1]);
}

void cell_audio_register_ctx(void)
{
    ps3_hle_register_ctx(ps3_compute_nid("cellAudioSetPortLevel"), "cellAudioSetPortLevel",
                         hle_cellAudioSetPortLevel);
}

s32 cellAudioSetPersonalDevice(s32 iPersonalStream, s32 iDevice)
{
    (void)iPersonalStream;
    (void)iDevice;
    printf("[cellAudio] SetPersonalDevice(stream=%d, device=%d) - stub\n",
           iPersonalStream, iDevice);
    return CELL_OK;
}

s32 cellAudioUnsetPersonalDevice(s32 iPersonalStream)
{
    (void)iPersonalStream;
    printf("[cellAudio] UnsetPersonalDevice(stream=%d) - stub\n", iPersonalStream);
    return CELL_OK;
}

/*
 * ps3recomp - cellAudio HLE implementation
 *
 * Real audio mixing and output. A background mixing thread reads audio data
 * from each active port's buffer in guest memory, mixes them, and outputs
 * to the host audio device.
 *
 * Backend selection:
 *   - Windows default: WASAPI (via mmdeviceapi)
 *   - Everywhere else / if PS3RECOMP_AUDIO_USE_SDL2 defined: SDL2 audio
 *
 * Define PS3RECOMP_AUDIO_USE_SDL2 to force SDL2 backend on Windows.
 */

#include "../../runtime/memory/vm.h"   /* vm_commit */
#include "cellAudio.h"
#include "../../runtime/diagnostics/audio_chronology.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base, vm_read64, vm_write32 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "ps3emu/log_first.h"
#include "ps3emu/audio_host_stats.h"
#include <errno.h>
#include <stdatomic.h>

/* Event-queue push/lookup (runtime/syscalls/sys_event.c). Forward-declared
 * rather than including sys_event.h to avoid pulling PPU context/syscall
 * table types into the HLE audio module. */
extern int      sys_event_queue_push_by_id(uint32_t queue_id,
                                            uint64_t source, uint64_t data1,
                                            uint64_t data2,  uint64_t data3);
extern uint32_t sys_event_find_queue_by_key(uint64_t key);
extern uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size);

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#if defined(PS3RECOMP_AUDIO_USE_SDL2)
  #define AUDIO_BACKEND_SDL2    1
  #define AUDIO_BACKEND_WASAPI  0
#elif defined(_WIN32)
  #define AUDIO_BACKEND_SDL2    0
  #define AUDIO_BACKEND_WASAPI  1
#else
  #define AUDIO_BACKEND_SDL2    1
  #define AUDIO_BACKEND_WASAPI  0
#endif

#if AUDIO_BACKEND_WASAPI
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <mmdeviceapi.h>
  #include <audioclient.h>
  #include <process.h>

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

  /* Map to the names used in the code */
  #define IID_IMMDeviceEnumerator  ps3r_IID_IMMDeviceEnumerator
  #define CLSID_MMDeviceEnumerator ps3r_CLSID_MMDeviceEnumerator
  #define IID_IAudioClient         ps3r_IID_IAudioClient
  #define IID_IAudioRenderClient   ps3r_IID_IAudioRenderClient
#endif

#if AUDIO_BACKEND_SDL2
  #include <SDL2/SDL.h>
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
static volatile int  s_mix_thread_running = 0;
static thread_t      s_mix_thread;
#ifndef _WIN32
/* Is s_mix_thread a thread that exists and has not been joined? The Win32
 * branch asks that of the HANDLE itself, which it nulls after closing;
 * pthread_t has no such value, so carry the flag. */
static int           s_mix_thread_live = 0;
#endif
static mutex_t       s_audio_mutex;

/* Host timing counters (include/ps3emu/audio_host_stats.h): always on, relaxed
 * atomics, at most a few increments per period. Cumulative for the process. */
static atomic_ullong s_stats_periods, s_stats_underruns, s_stats_starved_frames,
                     s_stats_late_periods, s_stats_dropped_periods, s_stats_device_errors;
static atomic_ullong s_stats_reads;           /* guest block reads */
static atomic_ullong s_stats_first_read_ns;   /* 0 until the first read */
static atomic_ullong s_stats_last_read_ns;
static char          s_stats_backend[16];     /* set by cellAudioInit before the mixer starts */
#define AUDIO_STAT_ADD(counter, n) atomic_fetch_add_explicit(&(counter), (unsigned long long)(n), memory_order_relaxed)

/* One guest block read at now_ns (the mixing loop's own monotonic clock). */
static void audio_stats_read(u64 now_ns)
{
    if (!now_ns) now_ns = 1;
    unsigned long long none = 0;
    atomic_compare_exchange_strong_explicit(&s_stats_first_read_ns, &none, now_ns,
                                            memory_order_relaxed, memory_order_relaxed);
    atomic_store_explicit(&s_stats_last_read_ns, now_ns, memory_order_relaxed);
    AUDIO_STAT_ADD(s_stats_reads, 1);
}

int ps3recomp_audio_host_stats(struct ps3recomp_audio_host_stats* out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->version = PS3RECOMP_AUDIO_HOST_STATS_VERSION;
    const unsigned long long first = atomic_load_explicit(&s_stats_first_read_ns, memory_order_relaxed);
    if (!first) return -1;
    out->sample_rate = CELL_AUDIO_SAMPLE_RATE;
    out->periods = atomic_load_explicit(&s_stats_periods, memory_order_relaxed);
    out->underruns = atomic_load_explicit(&s_stats_underruns, memory_order_relaxed);
    out->starved_frames = atomic_load_explicit(&s_stats_starved_frames, memory_order_relaxed);
    out->late_periods = atomic_load_explicit(&s_stats_late_periods, memory_order_relaxed);
    out->dropped_periods = atomic_load_explicit(&s_stats_dropped_periods, memory_order_relaxed);
    out->device_errors = atomic_load_explicit(&s_stats_device_errors, memory_order_relaxed);
    /* The read count and the latest read time are separate relaxed stores, so a
     * concurrent read may pair a count with the previous time: at most one
     * period of error in the drift, never a torn value. */
    const unsigned long long reads = atomic_load_explicit(&s_stats_reads, memory_order_relaxed);
    const unsigned long long last = atomic_load_explicit(&s_stats_last_read_ns, memory_order_relaxed);
    out->clock_frames = reads ? (reads - 1) * CELL_AUDIO_BLOCK_SAMPLES : 0;
    out->clock_ns = last > first ? last - first : 0;
    snprintf(out->backend, sizeof(out->backend), "%s", s_stats_backend[0] ? s_stats_backend : "none");
    return 0;
}

/* Output mix buffer (stereo, one block worth) */
static float s_mix_buffer[CELL_AUDIO_BLOCK_SAMPLES * 2];
/* Silence queued as the device cushion (defined with the pacer below). */
static const float s_silence_block[CELL_AUDIO_BLOCK_SAMPLES * 2];
static inline float ld_be_f32(const float* p);

/* Mixer-thread-owned observation windows. Disabled unless explicitly requested;
 * capture guest PCM before consumption without altering its bytes or routing. */
typedef struct {
    u64 blocks, nonzero, read_index, nonfinite;
    u32 channels, address;
    float peaks[8];
    u32 ring_mask, ring_ridx;
    u64 ring_nonfinite;
    float ring_peak;
    u64 refilled_prev; /* reads where the slot read one period earlier already holds PCM again */
} AudioDiagnosticPort;
static int s_audio_diag_on;
static AudioDiagnosticPort s_audio_diag_ports[CELL_AUDIO_PORT_MAX];
static u64 s_audio_diag_since, s_audio_diag_blocks, s_audio_diag_submit, s_audio_diag_errors;
static float s_audio_diag_mix[2];
static u64 s_audio_diag_nonfinite;
static u32 s_audio_diag_queue_frames;
static char s_audio_diag_error[128];
/* Intervals between consecutive guest block reads in this window, in us. */
#define AUDIO_DIAG_GAPS 1024
static u32 s_audio_diag_gaps[AUDIO_DIAG_GAPS];
static u32 s_audio_diag_ngaps;
static u64 s_audio_diag_last_read_us;
static u64 audio_diagnostics_now(void);

static void audio_diagnostics_init(void)
{
    const char* value = getenv("AUDIO_DIAGNOSTICS");
    s_audio_diag_on = value && !strcmp(value, "1");
    memset(s_audio_diag_ports, 0, sizeof(s_audio_diag_ports));
    memset(s_audio_diag_mix, 0, sizeof(s_audio_diag_mix));
    s_audio_diag_since = s_audio_diag_blocks = s_audio_diag_submit = s_audio_diag_errors = 0;
    s_audio_diag_nonfinite = s_audio_diag_queue_frames = 0;
    s_audio_diag_error[0] = 0;
    s_audio_diag_ngaps = 0;
    s_audio_diag_last_read_us = 0;
}

/* One guest block read (all ports) happens now. */
static void audio_diagnostics_read(void)
{
    const u64 now = audio_diagnostics_now();
    if (s_audio_diag_last_read_us && now >= s_audio_diag_last_read_us &&
        s_audio_diag_ngaps < AUDIO_DIAG_GAPS) {
        const u64 gap = now - s_audio_diag_last_read_us;
        s_audio_diag_gaps[s_audio_diag_ngaps++] = gap > 0xFFFFFFFFu ? 0xFFFFFFFFu : (u32)gap;
    }
    s_audio_diag_last_read_us = now;
}

static int audio_diag_gap_cmp(const void* a, const void* b)
{
    const u32 x = *(const u32*)a, y = *(const u32*)b;
    return x < y ? -1 : x > y;
}

static void audio_diagnostics_port(int p, const AudioPortSlot* port, const float* src)
{
    AudioDiagnosticPort* d = &s_audio_diag_ports[p];
    d->channels = (u32)port->param.nChannel;
    d->address = (u32)port->port_addr;
    d->read_index = port->read_index;
    /* One complete ring snapshot per reporting window. Sampling only the
     * consumed slot cannot distinguish silence from PCM in a different slot;
     * a stride through the raw ring can also miss entire surround channels.
     * Observe before this block is consumed, without changing any sample. */
    if (!d->blocks) {
        d->ring_ridx = (u32)(port->read_index % port->param.nBlock);
        for (u32 b = 0; b < port->param.nBlock && b < 32; ++b) {
            const float* block = port->buffer + b * CELL_AUDIO_BLOCK_SAMPLES * d->channels;
            for (u32 n = 0; n < CELL_AUDIO_BLOCK_SAMPLES * d->channels; ++n) {
                const float sample = ld_be_f32(block + n);
                if (!isfinite(sample)) { d->ring_nonfinite++; continue; }
                const float a = fabsf(sample);
                if (a != 0.0f) d->ring_mask |= (u32)1 << b;
                if (a > d->ring_peak) d->ring_peak = a;
            }
        }
    }
    d->blocks++;
    {   /* The slot this port read one period ago was cleared after that read.
         * PCM there now was written after it was read: normal for a writer
         * that runs ahead of the read index (it refills the freed slot), but
         * for a writer that targets the next slot just in time it means the
         * write came too late for that read. */
        const u32 nblock = (u32)port->param.nBlock;
        const u32 prev = (u32)((port->read_index + nblock - 1) % nblock);
        const float* block = port->buffer + prev * CELL_AUDIO_BLOCK_SAMPLES * d->channels;
        for (u32 n = 0; n < CELL_AUDIO_BLOCK_SAMPLES * d->channels; n += 7)
            if (ld_be_f32(block + n) != 0.0f) { d->refilled_prev++; break; }
    }
    int nonzero = 0;
    for (u32 n = 0; n < CELL_AUDIO_BLOCK_SAMPLES; ++n) {
        for (u32 c = 0; c < d->channels && c < 8; ++c) {
            const float sample = ld_be_f32(&src[n * d->channels + c]);
            if (!isfinite(sample)) { d->nonfinite++; continue; }
            const float a = fabsf(sample);
            if (a > d->peaks[c]) d->peaks[c] = a;
            if (a != 0.0f) nonzero = 1;
        }
    }
    d->nonzero += nonzero;
}

static void audio_diagnostics_report(u64 now)
{
    if (!s_audio_diag_on) return;
    if (!s_audio_diag_since) { s_audio_diag_since = now; return; }
    if (now < s_audio_diag_since || now - s_audio_diag_since < 1000000) return;
    for (int p = 0; p < CELL_AUDIO_PORT_MAX; ++p) {
        AudioDiagnosticPort* d = &s_audio_diag_ports[p];
        if (!d->blocks) continue;
        fprintf(stderr, "[audio-diag] time_us=%llu port=%d address=%08X channels=%u "
                "ridx=%llu blocks=%llu nonzero=%llu nonfinite=%llu peaks=[",
                (unsigned long long)now, p, d->address, d->channels,
                (unsigned long long)d->read_index, (unsigned long long)d->blocks,
                (unsigned long long)d->nonzero, (unsigned long long)d->nonfinite);
        for (u32 c = 0; c < d->channels && c < 8; ++c)
            fprintf(stderr, "%s%.4g", c ? "," : "", d->peaks[c]);
        fprintf(stderr, "] ring_ridx=%u ring_mask=%08X ring_peak=%.4g ring_nonfinite=%llu refilled_prev=%llu\n",
                d->ring_ridx, d->ring_mask, d->ring_peak, (unsigned long long)d->ring_nonfinite,
                (unsigned long long)d->refilled_prev);
    }
    u32 gmin = 0, gmed = 0, gmax = 0, gshort = 0;
    if (s_audio_diag_ngaps) {
        qsort(s_audio_diag_gaps, s_audio_diag_ngaps, sizeof(u32), audio_diag_gap_cmp);
        gmin = s_audio_diag_gaps[0];
        gmed = s_audio_diag_gaps[s_audio_diag_ngaps / 2];
        gmax = s_audio_diag_gaps[s_audio_diag_ngaps - 1];
        for (u32 i = 0; i < s_audio_diag_ngaps && s_audio_diag_gaps[i] < 2000; ++i) gshort++;
    }
    fprintf(stderr, "[audio-diag] time_us=%llu duration_us=%llu blocks=%llu mix=[%.4g,%.4g] "
            "nonfinite=%llu backend=%s submit=%llu errors=%llu queue_frames=%u error=\"%s\" "
            "read_gap_us=[%u,%u,%u] short_gaps=%u\n",
            (unsigned long long)now, (unsigned long long)(now - s_audio_diag_since),
            (unsigned long long)s_audio_diag_blocks, s_audio_diag_mix[0], s_audio_diag_mix[1],
            (unsigned long long)s_audio_diag_nonfinite,
            AUDIO_BACKEND_SDL2 ? "SDL" : "WASAPI",
            (unsigned long long)s_audio_diag_submit, (unsigned long long)s_audio_diag_errors,
            s_audio_diag_queue_frames, s_audio_diag_error, gmin, gmed, gmax, gshort);
    s_audio_diag_ngaps = 0;
    memset(s_audio_diag_ports, 0, sizeof(s_audio_diag_ports));
    memset(s_audio_diag_mix, 0, sizeof(s_audio_diag_mix));
    s_audio_diag_blocks = s_audio_diag_submit = s_audio_diag_errors = s_audio_diag_nonfinite = 0;
    s_audio_diag_error[0] = 0;
    s_audio_diag_since = now;
}

static u64 audio_diagnostics_now(void)
{
#ifdef _WIN32
    /* The performance counter: GetTickCount64 advances in 15-16 ms steps,
     * too coarse to time 5.33 ms reads. */
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (u64)(c.QuadPart / f.QuadPart) * 1000000ULL +
           (u64)(c.QuadPart % f.QuadPart) * 1000000ULL / (u64)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000 + (u64)ts.tv_nsec / 1000;
#endif
}

/* ---------------------------------------------------------------------------
 * Host audio output backend
 * -----------------------------------------------------------------------*/

static int audio_pacing_queue_gated(void);

/* PS3RECOMP_AUDIO_BUFFER_MS=N (opt-in, clock pacing only): the device cushion in
 * milliseconds, 20 to 200. Half of it is primed as silence, as with the defaults.
 * Windows asks WASAPI for an N ms endpoint buffer (default 40). POSIX primes
 * N/2 ms in whole blocks (default 4 blocks, about 21 ms) and moves the high-water
 * mark to three times the prime when that is above its default 12 blocks. A larger
 * cushion rides out longer late wake-ups of the mixing thread, for example on a
 * loaded host, at the cost of N/2 ms more output latency. 0: unset or invalid. */
static unsigned audio_buffer_ms(void)
{
    static int ms = -1;
    if (ms < 0) {
        const char* e = getenv("PS3RECOMP_AUDIO_BUFFER_MS");
        char* end = NULL;
        const long v = e ? strtol(e, &end, 10) : 0;
        ms = (e && end != e && !*end && v >= 20 && v <= 200) ? (int)v : 0;
        if (e && !ms) printf("[cellAudio] PS3RECOMP_AUDIO_BUFFER_MS=%s ignored (20 to 200)\n", e);
        else if (ms) printf("[cellAudio] device cushion %d ms (PS3RECOMP_AUDIO_BUFFER_MS)\n", ms);
    }
    return (unsigned)ms;
}

/* Blocks of silence to prime for a cushion of ms: half of it, rounded up. */
static unsigned audio_buffer_prime_blocks(unsigned ms)
{
    const unsigned frames = ms * CELL_AUDIO_SAMPLE_RATE / 2000;
    const unsigned blocks = (frames + CELL_AUDIO_BLOCK_SAMPLES - 1) / CELL_AUDIO_BLOCK_SAMPLES;
    return blocks ? blocks : 1;
}

/* PS3RECOMP_AUDIO_THREAD_PRIORITY=1 (opt-in): raise the mixing thread so a busy
 * host does not wake it late. It sleeps between reads and works for a few
 * microseconds a period, so the raise takes little from other threads. Windows
 * registers it with MMCSS as "Pro Audio" (falling back to time-critical
 * priority), macOS gives it the user-interactive QoS class. Elsewhere the
 * request is logged as unavailable. */
static void audio_mix_thread_raise_priority(void)
{
    const char* e = getenv("PS3RECOMP_AUDIO_THREAD_PRIORITY");
    if (!e || strcmp(e, "1")) return;
#ifdef _WIN32
    typedef HANDLE (WINAPI *AvSetMmThreadCharacteristicsW_fn)(LPCWSTR, LPDWORD);
    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    AvSetMmThreadCharacteristicsW_fn set_task = avrt ?
        (AvSetMmThreadCharacteristicsW_fn)(void*)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW") : NULL;
    DWORD task_index = 0;
    if (set_task && set_task(L"Pro Audio", &task_index)) {
        printf("[cellAudio] mixing thread registered with MMCSS (Pro Audio)\n");
        return;   /* the registration lasts as long as the thread; avrt stays loaded */
    }
    if (avrt) FreeLibrary(avrt);
    printf("[cellAudio] mixing thread %s time-critical priority (MMCSS unavailable)\n",
           SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) ? "raised to" : "could not take");
#elif defined(__APPLE__)
    printf("[cellAudio] mixing thread %s the user-interactive QoS class\n",
           pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0 ? "raised to" : "could not take");
#else
    printf("[cellAudio] PS3RECOMP_AUDIO_THREAD_PRIORITY=1 is not available on this host\n");
#endif
}

#if AUDIO_BACKEND_SDL2

static SDL_AudioDeviceID s_sdl_audio_dev = 0;

static int audio_backend_init(void)
{
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
            printf("[cellAudio] SDL audio init failed: %s\n", SDL_GetError());
            return -1;
        }
    }

    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq     = CELL_AUDIO_SAMPLE_RATE;
    want.format   = AUDIO_F32SYS;
    want.channels = 2;
    want.samples  = CELL_AUDIO_BLOCK_SAMPLES;
    want.callback = NULL; /* We'll use SDL_QueueAudio */

    s_sdl_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (s_sdl_audio_dev == 0) {
        printf("[cellAudio] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        return -1;
    }

    SDL_PauseAudioDevice(s_sdl_audio_dev, 0); /* Start playback */
    return 0;
}

static void audio_backend_shutdown(void)
{
    if (s_sdl_audio_dev) {
        SDL_CloseAudioDevice(s_sdl_audio_dev);
        s_sdl_audio_dev = 0;
    }
}

/* Read-only diagnostic query must not replace the host API error state. */
static u32 audio_backend_chronology_queue(void)
{
    int saved_errno = errno;
#ifdef _WIN32
    DWORD saved_error = GetLastError();
#endif
    u32 frames = SDL_GetQueuedAudioSize(s_sdl_audio_dev) / (2 * sizeof(float));
    errno = saved_errno;
#ifdef _WIN32
    SetLastError(saved_error);
#endif
    return frames;
}

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
    if (s_sdl_audio_dev) {
        const int chronology = audio_chronology_enabled();
        const u32 chronology_before = chronology ? audio_backend_chronology_queue() : 0;
        const int rc = SDL_QueueAudio(s_sdl_audio_dev, stereo_samples,
                       num_samples * 2 * sizeof(float));
        if (chronology) audio_chronology_backend(chronology_before,
            audio_backend_chronology_queue(), rc, num_samples);
        if (rc < 0) AUDIO_STAT_ADD(s_stats_device_errors, 1);
        else if (stereo_samples != s_silence_block) AUDIO_STAT_ADD(s_stats_periods, 1);
        if (s_audio_diag_on) {
            s_audio_diag_submit++;
            if (rc < 0) {
                s_audio_diag_errors++;
                snprintf(s_audio_diag_error, sizeof(s_audio_diag_error), "%s", SDL_GetError());
            }
            s_audio_diag_queue_frames = SDL_GetQueuedAudioSize(s_sdl_audio_dev) / (2 * sizeof(float));
        }
    }
}

/* SDL queues without bound: keep about four blocks ahead of the device. */
static int audio_backend_room(void)
{
    if (!s_sdl_audio_dev) return -1;
    return SDL_GetQueuedAudioSize(s_sdl_audio_dev) / (2 * sizeof(float)) <
           CELL_AUDIO_BLOCK_SAMPLES * 4 ? CELL_AUDIO_BLOCK_SAMPLES : 0;
}

static void audio_backend_wait(void) { SDL_Delay(1); }

static u32 audio_backend_queued_samples(void)
{
    if (s_sdl_audio_dev) {
        return SDL_GetQueuedAudioSize(s_sdl_audio_dev) / (2 * sizeof(float));
    }
    return 0;
}

/* The clock pacer's view of the device: frames queued (-1 with no device) and
 * a fixed capacity (0: SDL's queue is unbounded). */
static inline long long audio_backend_queue_frames(void)
{
    return s_sdl_audio_dev ? (long long)audio_backend_queued_samples() : -1;
}
#ifdef _WIN32
static inline u32 audio_backend_capacity(void) { return 0; }
#endif

#endif /* AUDIO_BACKEND_SDL2 */

#if AUDIO_BACKEND_WASAPI

static IAudioClient*        s_wasapi_client = NULL;
static IAudioRenderClient*  s_wasapi_render = NULL;
static HANDLE               s_wasapi_event  = NULL;
static UINT32               s_wasapi_buf_frames = 0;
/* Why the latest open failed (the step, its HRESULT, the output and its mix
 * format), for the log. */
static char                 s_wasapi_error[320];
/* With no output open, how long the mixing thread waits between attempts to
 * open the default output again (audio_backend_recover). */
static u64                  s_wasapi_retry_ns = 2000000000ull;

#ifndef STGM_READ
#define STGM_READ 0x00000000L
#endif
/* PKEY_Device_FriendlyName, defined here like the GUIDs above. */
static const PROPERTYKEY ps3r_PKEY_Device_FriendlyName =
    { { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14 };

/* The output's name as Windows shows it, in UTF-8; "?" when it has none. */
static void audio_wasapi_device_name(IMMDevice* device, char* out, size_t n)
{
    snprintf(out, n, "?");
    IPropertyStore* props = NULL;
    if (FAILED(device->lpVtbl->OpenPropertyStore(device, STGM_READ, &props)) || !props) return;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(props->lpVtbl->GetValue(props, &ps3r_PKEY_Device_FriendlyName, &value)) &&
        value.vt == VT_LPWSTR && value.pwszVal &&
        !WideCharToMultiByte(CP_UTF8, 0, value.pwszVal, -1, out, (int)n, NULL, NULL))
        snprintf(out, n, "?");
    PropVariantClear(&value);
    props->lpVtbl->Release(props);
}

/* "8 ch 44100 Hz 32-bit float". WAVE_FORMAT_EXTENSIBLE keeps the sample type in
 * its SubFormat GUID (at byte 24), whose first field is the plain format tag. */
static void audio_wasapi_format_text(const WAVEFORMATEX* f, char* out, size_t n)
{
    unsigned tag = f->wFormatTag;
    if (tag == 0xFFFE && f->cbSize >= 22) {
        DWORD sub;
        memcpy(&sub, (const BYTE*)f + 24, sizeof(sub));
        tag = (unsigned)sub;
    }
    char kind[24];
    if (tag == WAVE_FORMAT_IEEE_FLOAT) snprintf(kind, sizeof(kind), "float");
    else if (tag == 1) snprintf(kind, sizeof(kind), "PCM");
    else snprintf(kind, sizeof(kind), "format 0x%X", tag);
    snprintf(out, n, "%u ch %lu Hz %u-bit %s", (unsigned)f->nChannels,
             (unsigned long)f->nSamplesPerSec, (unsigned)f->wBitsPerSample, kind);
}

static void audio_wasapi_close(void)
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
    s_wasapi_buf_frames = 0;
}

/* Open the default output for a shared-mode stream and start it. 0, or -1 with
 * nothing left open and s_wasapi_error saying why. Logs the output it opened.
 * The calling thread has COM initialised. */
static int audio_wasapi_open(void)
{
    HRESULT hr;
    s_wasapi_error[0] = 0;

    IMMDeviceEnumerator* enumerator = NULL;
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &IID_IMMDeviceEnumerator, (void**)&enumerator);
    if (FAILED(hr)) {
        snprintf(s_wasapi_error, sizeof(s_wasapi_error),
                 "creating the device enumerator failed: 0x%08lX", (unsigned long)hr);
        return -1;
    }

    IMMDevice* device = NULL;
    hr = enumerator->lpVtbl->GetDefaultAudioEndpoint(enumerator, eRender,
                                                      eConsole, &device);
    enumerator->lpVtbl->Release(enumerator);
    if (FAILED(hr)) {
        snprintf(s_wasapi_error, sizeof(s_wasapi_error),
                 "no default output: 0x%08lX", (unsigned long)hr);
        return -1;
    }

    char name[128];
    audio_wasapi_device_name(device, name, sizeof(name));
    hr = device->lpVtbl->Activate(device, &IID_IAudioClient, CLSCTX_ALL,
                                   NULL, (void**)&s_wasapi_client);
    device->lpVtbl->Release(device);
    if (FAILED(hr)) {
        s_wasapi_client = NULL;
        snprintf(s_wasapi_error, sizeof(s_wasapi_error),
                 "activating output \"%s\" failed: 0x%08lX", name, (unsigned long)hr);
        return -1;
    }

    /* The format the output mixes in, for the log: a virtual mixer's output
     * often runs 8 channels, or 44.1 kHz. */
    char mix[64];
    snprintf(mix, sizeof(mix), "unknown");
    WAVEFORMATEX* mix_format = NULL;
    if (SUCCEEDED(s_wasapi_client->lpVtbl->GetMixFormat(s_wasapi_client, &mix_format)) && mix_format) {
        audio_wasapi_format_text(mix_format, mix, sizeof(mix));
        CoTaskMemFree(mix_format);
    }

    WAVEFORMATEX wfx;
    wfx.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = CELL_AUDIO_SAMPLE_RATE;
    wfx.wBitsPerSample  = 32;
    wfx.nBlockAlign     = wfx.nChannels * (wfx.wBitsPerSample / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize          = 0;

    /* Request event-driven mode with a ~20ms buffer */
    /* 20 ms; 40 ms with clock pacing, which keeps half of it queued as the
     * cushion for the device's period-sized pulls (see audio_pace). */
    REFERENCE_TIME buf_duration = audio_pacing_queue_gated() ? 200000 : 400000; /* 100 ns units */
    if (!audio_pacing_queue_gated() && audio_buffer_ms())   /* PS3RECOMP_AUDIO_BUFFER_MS */
        buf_duration = (REFERENCE_TIME)audio_buffer_ms() * 10000;
    s_wasapi_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* Shared mode only takes the device's own mix format unless the stream
     * asks the audio engine to convert: on a device not running 48 kHz stereo
     * float (a 44.1 kHz or 5.1 output) Initialize failed with
     * AUDCLNT_E_UNSUPPORTED_FORMAT and every title ran silent. */
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM      0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif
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
        if (s_wasapi_event) CloseHandle(s_wasapi_event);
        s_wasapi_event = NULL;
        if (FAILED(hr)) {
            snprintf(s_wasapi_error, sizeof(s_wasapi_error),
                     "Initialize failed: 0x%08lX (output \"%s\", mix format %s)",
                     (unsigned long)hr, name, mix);
            audio_wasapi_close();
            return -1;
        }
    } else {
        s_wasapi_client->lpVtbl->SetEventHandle(s_wasapi_client, s_wasapi_event);
    }

    s_wasapi_client->lpVtbl->GetBufferSize(s_wasapi_client, &s_wasapi_buf_frames);

    hr = s_wasapi_client->lpVtbl->GetService(
        s_wasapi_client, &IID_IAudioRenderClient, (void**)&s_wasapi_render);
    if (FAILED(hr)) {
        s_wasapi_render = NULL;
        snprintf(s_wasapi_error, sizeof(s_wasapi_error),
                 "getting the render client failed: 0x%08lX (output \"%s\")", (unsigned long)hr, name);
        audio_wasapi_close();
        return -1;
    }

    hr = s_wasapi_client->lpVtbl->Start(s_wasapi_client);
    if (FAILED(hr)) {
        snprintf(s_wasapi_error, sizeof(s_wasapi_error),
                 "Start failed: 0x%08lX (output \"%s\")", (unsigned long)hr, name);
        audio_wasapi_close();
        return -1;
    }
    printf("[cellAudio] WASAPI output \"%s\", mix format %s; stream 2 ch %u Hz float, "
           "converted by Windows; buffer %u frames, %s\n", name, mix, (unsigned)CELL_AUDIO_SAMPLE_RATE,
           (unsigned)s_wasapi_buf_frames, s_wasapi_event ? "event-driven" : "polled");
    return 0;
}

static int audio_backend_init(void)
{
    HRESULT hr;

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != S_FALSE && hr != RPC_E_CHANGED_MODE) {
        printf("[cellAudio] CoInitializeEx failed: 0x%08lX\n", hr);
        return -1;
    }
    if (audio_wasapi_open() < 0) {
        printf("[cellAudio] WASAPI %s\n", s_wasapi_error);
        return -1;
    }
    return 0;
}

static void audio_backend_shutdown(void)
{
    audio_wasapi_close();
}

/* No output open: the default output failed to open at cellAudioInit, or the
 * stream died. A shared-mode stream stays bound to the output it opened on; once
 * Windows invalidates it (AUDCLNT_E_DEVICE_INVALIDATED: the output was removed or
 * disabled, its format changed, a virtual mixer restarted its engine, the audio
 * service restarted) every call on it fails, and the title played silence for
 * the rest of the session. The mixing thread, which alone uses the stream while
 * it runs, closes the dead stream and opens the default output again: at once,
 * then at most once per s_wasapi_retry_ns. */
static void audio_backend_recover(u64 now_ns)
{
    static u64 next_ns;
    static unsigned attempts;
    static int com;  /* this thread's COM: 1 ready, -1 unavailable */
    if (next_ns && now_ns < next_ns) return;
    next_ns = now_ns + s_wasapi_retry_ns;
    if (!com) {
        const HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        com = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE ? 1 : -1;
        if (com < 0) printf("[cellAudio] mixing thread CoInitializeEx failed: 0x%08lX -- output not reopened\n",
                            (unsigned long)hr);
    }
    if (com < 0) return;
    audio_wasapi_close();
    attempts++;
    if (audio_wasapi_open() == 0) {
        printf("[cellAudio] WASAPI output reopened (attempt %u)\n", attempts);
        attempts = 0;
        if (strcmp(s_stats_backend, "wasapi")) snprintf(s_stats_backend, sizeof(s_stats_backend), "wasapi");
        return;
    }
    if (attempts <= 3 || attempts % 30 == 0)
        printf("[cellAudio] WASAPI reopen attempt %u: %s; retrying every %llu ms\n", attempts,
               s_wasapi_error, (unsigned long long)(s_wasapi_retry_ns / 1000000ull));
}

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
    if (!s_wasapi_render) return;

    UINT32 padding = 0;
    s_wasapi_client->lpVtbl->GetCurrentPadding(s_wasapi_client, &padding);

    UINT32 available = s_wasapi_buf_frames - padding;
    if (num_samples > available) {
        g_audio_dropped += num_samples - available;
        AUDIO_STAT_ADD(s_stats_dropped_periods, 1);  /* a submission is at most one block */
        num_samples = available;
    }
    if (num_samples == 0) return;

    BYTE* buf = NULL;
    HRESULT hr = s_wasapi_render->lpVtbl->GetBuffer(s_wasapi_render, num_samples, &buf);
    if (SUCCEEDED(hr) && buf) {
        /* PS3_MUTE=1: silence at the device, nothing else changes -- the
         * title still gets a working cellAudio and the device still paces
         * it, unlike PS3_NO_AUDIO, which sends the title down its no-audio
         * path. For unattended runs. */
        static int mute = -1;
        if (mute < 0) mute = getenv("PS3_MUTE") ? 1 : 0;
        memcpy(buf, stereo_samples, num_samples * 2 * sizeof(float));
        s_wasapi_render->lpVtbl->ReleaseBuffer(s_wasapi_render, num_samples,
                                               mute ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
        if (stereo_samples != s_silence_block) AUDIO_STAT_ADD(s_stats_periods, 1);
    }
}

/* Frames the device can take right now; -1 with no device open. */
static int audio_backend_room(void)
{
    if (!s_wasapi_client) return -1;
    UINT32 padding = 0;
    const HRESULT hr = s_wasapi_client->lpVtbl->GetCurrentPadding(s_wasapi_client, &padding);
    static int failing;  /* mixing thread only: one device error per failing spell */
    if (FAILED(hr) && !failing) AUDIO_STAT_ADD(s_stats_device_errors, 1);
    failing = FAILED(hr);
    if (FAILED(hr)) {
        /* Device gone (AUDCLNT_E_DEVICE_INVALIDATED on a default-device
         * change, sleep, ...): pace on the clock rather than spin, while the
         * mixing thread opens the default output again (audio_backend_recover). */
        static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
            fprintf(stderr, "[cellAudio] GetCurrentPadding failed 0x%08lX -- clock pacing, reopening the output%c", (unsigned long)hr, 10);
        return -1;
    }
    return (int)(s_wasapi_buf_frames - padding);
}

/* Block until the device has consumed some of its buffer. */
static void audio_backend_wait(void)
{
    if (s_wasapi_event) WaitForSingleObject(s_wasapi_event, 10);
    else Sleep(1);
}


static inline long long audio_backend_queue_frames(void)
{
    const int room = audio_backend_room();
    return room < 0 ? -1 : (long long)s_wasapi_buf_frames - room;
}
static inline u32 audio_backend_capacity(void) { return s_wasapi_buf_frames; }

#endif /* AUDIO_BACKEND_WASAPI */

/* ---------------------------------------------------------------------------
 * Guest block pacing
 * -----------------------------------------------------------------------*/

/* The guest reads one port block per 256 frames of the 48 kHz clock, evenly
 * spaced, whatever chunk size the host device pulls. Devices drain their queue
 * in chunks (CoreAudio through SDL takes 512 frames, two blocks, at a time; a
 * shared-mode WASAPI period is about 480 frames). Reading a guest block for
 * each frame of room the device frees reads two blocks back to back, about 1 ms
 * apart, then none for about 10 ms. A guest mixer that writes exactly one block
 * per period notification, just in time (MAG's surMixer feeding its movie
 * audio), has had no chance to write the second block, so about half of what
 * it plays reads as silence. The cushion for the device's chunked pulls is
 * silence queued once at the device, not guest blocks read ahead of time.
 *
 * PS3RECOMP_AUDIO_PACING=queue restores the previous queue-gated pacing for
 * comparisons. */
typedef struct {
    u64 epoch_ns;      /* guest block k is read at epoch_ns + k * 256 frames */
    u64 blocks;
    u32 prime_frames;  /* device queue filled with silence before the first read */
    u32 low_frames;    /* below this at a read, queue one more silence block */
    u32 high_frames;   /* at or above this, move the schedule one period later */
    int primed;
    u64 last_read_ns;  /* kept across restarts: reads are never closer than half a period */
} AudioPacer;

static u64 audio_pace_block_time(u64 blocks)
{
    return blocks * CELL_AUDIO_BLOCK_SAMPLES * 1000000000ULL / CELL_AUDIO_SAMPLE_RATE;
}

static void audio_pace_restart(AudioPacer* p, u64 now_ns)
{
    p->epoch_ns = now_ns;
    p->blocks = 0;
    p->primed = 0;
}

/* One step of the schedule. Returns 1 when a guest block is due now, after
 * setting *silence to the silence blocks to queue at the device first. queued
 * is the device queue in frames, or -1 with no device (pure clock pacing).
 * A suspension or a long stall drops the elapsed backlog and restarts the
 * schedule instead of spending it in a burst of guest reads. */
static int audio_pace(AudioPacer* p, u64 now_ns, long long queued, unsigned* silence)
{
    const u64 block_ns = audio_pace_block_time(1);
    u64 due = p->epoch_ns + audio_pace_block_time(p->blocks);
    *silence = 0;
    if (now_ns < p->epoch_ns || (now_ns > due && now_ns - due > 4 * block_ns)) {
        if (now_ns > due && now_ns >= p->epoch_ns) AUDIO_STAT_ADD(s_stats_dropped_periods, (now_ns - due) / block_ns);
        audio_pace_restart(p, now_ns);
        due = now_ns;
    }
    if (now_ns < due) return 0;
    /* A wake-up that comes late (a coarse sleep, a busy host) must not turn
     * into reads back to back: a writer notified at a read gets at least half
     * a period before the next one. The schedule catches up at that spacing. */
    if (p->last_read_ns && now_ns - p->last_read_ns < block_ns / 2) return 0;
    if (queued >= 0) {
        if (queued >= (long long)p->high_frames) {
            /* The device is slower than the clock, or stalled: one longer
             * period now, rather than two reads back to back later. */
            p->epoch_ns += block_ns;
            AUDIO_STAT_ADD(s_stats_late_periods, 1);
            return 0;
        }
        if (!p->primed) {
            if (queued < (long long)p->prime_frames)
                *silence = (unsigned)((p->prime_frames - (u32)queued + CELL_AUDIO_BLOCK_SAMPLES - 1) /
                                      CELL_AUDIO_BLOCK_SAMPLES);
            p->primed = 1;
        } else if (queued < (long long)p->low_frames) {
            *silence = 1; /* the device runs faster than the clock, or just returned */
            AUDIO_STAT_ADD(s_stats_underruns, 1);
            AUDIO_STAT_ADD(s_stats_starved_frames, CELL_AUDIO_BLOCK_SAMPLES);
        }
    }
    if (now_ns - due >= block_ns) AUDIO_STAT_ADD(s_stats_late_periods, 1);  /* woken a period late */
    p->blocks++;
    p->last_read_ns = now_ns;
    return 1;
}

/* The earliest time audio_pace can next return a read (for timed waits). */
static u64 audio_pace_next_ns(const AudioPacer* p)
{
    const u64 due = p->epoch_ns + audio_pace_block_time(p->blocks);
    const u64 spaced = p->last_read_ns ? p->last_read_ns + audio_pace_block_time(1) / 2 : 0;
    return due > spaced ? due : spaced;
}

static int audio_pacing_queue_gated(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_AUDIO_PACING");
        on = e && !strcmp(e, "queue");
        if (on) printf("[cellAudio] PS3RECOMP_AUDIO_PACING=queue: queue-gated block reads\n");
    }
    return on;
}

/* The SDL pacer's cushion: 4 blocks primed and a 12-block high-water mark, or
 * PS3RECOMP_AUDIO_BUFFER_MS's (see audio_buffer_ms). */
static void audio_pacer_sdl_cushion(AudioPacer* p)
{
    unsigned prime = 4, high = 12;
    const unsigned ms = audio_buffer_ms();
    if (ms) {
        prime = audio_buffer_prime_blocks(ms);
        if (3 * prime > high) high = 3 * prime;
    }
    p->prime_frames = CELL_AUDIO_BLOCK_SAMPLES * prime;
    p->high_frames = CELL_AUDIO_BLOCK_SAMPLES * high;
}

static const float s_silence_block[CELL_AUDIO_BLOCK_SAMPLES * 2];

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

/* Mix one block from all active ports into s_mix_buffer (stereo float) */
static void audio_mix_one_block(void)
{
    if (s_audio_diag_on) audio_diagnostics_read();
    memset(s_mix_buffer, 0, sizeof(s_mix_buffer));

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
        float level = port->param.level;
        if (level <= 0.0f) level = 1.0f;
        if (level > 1.0f) level = 1.0f;

        /* Read one block at the current read_index */
        u32 block_idx = (u32)(port->read_index % nblock);
        u32 block_offset = block_idx * CELL_AUDIO_BLOCK_SAMPLES * nch;
        float* src = port->buffer + block_offset;
        audio_chronology_consume((unsigned)p, 0, port->read_index, (const uint8_t*)src,
            CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float), port->read_index % nblock);
        if (s_audio_diag_on) audio_diagnostics_port(p, port, src);

        /* AUDIO_PEAK diag: which blocks of this port's WHOLE ring hold data,
         * vs which block the read cursor is on -- distinguishes "writer never
         * writes" from "writer and reader cycle out of phase". */
        { static int s_pk = -1; if (s_pk < 0) s_pk = getenv("AUDIO_PEAK") ? 1 : 0;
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
            float left, right;
            if (nch >= 2) {
                left  = ld_be_f32(&src[s * nch + 0]) * level;
                right = ld_be_f32(&src[s * nch + 1]) * level;
            } else {
                /* Mono: duplicate to both channels */
                left = right = ld_be_f32(&src[s]) * level;
            }

            /* If 7.1, mix center and other channels into stereo */
            if (nch == 8) {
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
        audio_chronology_consume((unsigned)p, 1, port->read_index, NULL,
            CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float), port->read_index % nblock);
        memset(src, 0, CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float));
        audio_chronology_consume((unsigned)p, 2, port->read_index, NULL,
            CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float), port->read_index % nblock);

        /* Keep the monotonic counter for tags/timestamps, but publish the
         * ring slot to the guest. SurMixer multiplies this value by the block
         * size directly; an unbounded counter walks beyond the audio buffer. */
        port->read_index++;
        if (port->read_idx_addr)
            vm_write64((u32)port->read_idx_addr, port->read_index % nblock);
        audio_chronology_consume((unsigned)p, 3, port->read_index - 1, NULL,
            CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float), port->read_index % nblock);
    }

    mutex_unlock(&s_audio_mutex);

    /* Clip to [-1.0, 1.0] */
    for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) {
        if (s_mix_buffer[i] > 1.0f) s_mix_buffer[i] = 1.0f;
        if (s_mix_buffer[i] < -1.0f) s_mix_buffer[i] = -1.0f;
        if (s_audio_diag_on) {
            const float a = fabsf(s_mix_buffer[i]);
            if (!isfinite(a)) s_audio_diag_nonfinite++;
            else if (a > s_audio_diag_mix[i & 1]) s_audio_diag_mix[i & 1] = a;
        }
    }
    if (s_audio_diag_on) s_audio_diag_blocks++;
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
        int chronology_rc = -2; /* Unresolved queue, observation only. */
        if (qid)
            chronology_rc = sys_event_queue_push_by_id(qid, s_notify_queues[i].key,
                                       0 /*CELL_AUDIO_EVENT_MIX*/, 0, 0);
        audio_chronology_notify(qid, s_notify_queues[i].key, chronology_rc);
    }
}

#ifdef _WIN32
/* AUDIO_PEAK / AUDIO_WAV diagnostics on the block just mixed (before submit). */
static void audio_win32_mixed_block_diagnostics(void)
{
    /* AUDIO_PEAK=1: report the mixed block's peak amplitude periodically so
     * "is any port producing sound" is answerable (LBP Bink movie audio). */
    { static int _ap = -1; if (_ap < 0) _ap = getenv("AUDIO_PEAK") ? 1 : 0;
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
}

/* AUDIO_RATE diagnostic, after the block was submitted. */
static void audio_win32_rate_diagnostic(void)
{
    /* AUDIO_RATE=1: blocks mixed vs real time, and frames dropped. */
    { static int on = -1; if (on < 0) on = getenv("AUDIO_RATE") ? 1 : 0;
      if (on) { static ULONGLONG t0; static unsigned n, z; static unsigned long long d0;
        ULONGLONG now = GetTickCount64(); if (!t0) t0 = now; n++;
        { int nz = 0; for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) if (s_mix_buffer[i] != 0.0f) { nz = 1; break; }
          if (!nz) z++; }
        if (now - t0 >= 5000) {
            fprintf(stderr, "[audio-rate] %.1f blocks/s (real time 187.5), silent %.1f%%, dropped %.0f frames/s, device buf %u%c",
                    n * 1000.0 / (now - t0), n ? 100.0 * z / n : 0.0, (g_audio_dropped - d0) * 1000.0 / (now - t0),
            #if AUDIO_BACKEND_WASAPI
                    (unsigned)s_wasapi_buf_frames, 10);
#else
                    0u, 10);
#endif
            n = z = 0; d0 = g_audio_dropped; t0 = now; } } }
}

static u64 audio_win32_now_ns(LARGE_INTEGER qf)
{
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    return (u64)(now.QuadPart / qf.QuadPart) * 1000000000ULL +
           (u64)(now.QuadPart % qf.QuadPart) * 1000000000ULL / (u64)qf.QuadPart;
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
/* Sleep for about ns. Sleep(1) lasts a whole 15.6 ms system tick unless the
 * process raised the timer resolution (timeBeginPeriod), and Windows 11 may
 * ignore that request for an occluded or minimized window. Woken that late, a
 * clock schedule falls three reads behind at once. A high-resolution waitable
 * timer (Windows 10 1803 and later) does not depend on the system tick. */
static void audio_win32_wait_ns(u64 ns)
{
    static HANDLE timer;
    static int tried;
    if (!tried) {
        tried = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        printf("[cellAudio] block pacing waits on a %s timer\n", timer ? "high-resolution" : "Sleep(1)");
    }
    if (ns < 200000) ns = 200000;      /* 0.2 ms */
    if (ns > 10000000) ns = 10000000;  /* 10 ms: stay responsive to device changes */
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(ns / 100);  /* relative, 100 ns units */
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE) &&
            WaitForSingleObject(timer, 50) == WAIT_OBJECT_0)
            return;
    }
    Sleep(1);
}

static unsigned __stdcall audio_mix_thread_func(void* arg)
{
    (void)arg;
    printf("[cellAudio] Mixing thread started\n");
    audio_mix_thread_raise_priority();

    LARGE_INTEGER qf, q0; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    if (!audio_pacing_queue_gated()) {
        /* Clock-paced guest reads (audio_pace). WASAPI releases room one device
         * period (about 10 ms, 480 frames) at a time; a read per 256 frames of
         * room read about two guest blocks back to back. The device cushion is
         * silence queued once, half the endpoint buffer (40 ms requested in
         * this mode), so it holds about 20-30 ms. */
        AudioPacer pacer = { 0 };
        audio_pace_restart(&pacer, audio_win32_now_ns(qf));
        int had = -1;
        while (s_mix_thread_running) {
            const u64 now_ns = audio_win32_now_ns(qf);
            long long queued = audio_backend_queue_frames();
#if AUDIO_BACKEND_WASAPI
            if (queued < 0) {   /* no output: open the default one again */
                audio_backend_recover(now_ns);
                queued = audio_backend_queue_frames();
            }
#endif
            const int have_device = queued >= 0;
            if (have_device != had) { pacer.primed = 0; had = have_device; }
            if (have_device) {
                const u32 buf = audio_backend_capacity();
                if (buf) {
                    u32 prime = buf / 2 / CELL_AUDIO_BLOCK_SAMPLES * CELL_AUDIO_BLOCK_SAMPLES;
                    if (prime < CELL_AUDIO_BLOCK_SAMPLES) prime = CELL_AUDIO_BLOCK_SAMPLES;
                    pacer.prime_frames = prime;
                    /* A block needs 256 frames of room. */
                    pacer.high_frames = buf > CELL_AUDIO_BLOCK_SAMPLES ? buf - CELL_AUDIO_BLOCK_SAMPLES + 1 : 1;
                } else { /* SDL (PS3RECOMP_AUDIO_USE_SDL2): as on POSIX */
                    audio_pacer_sdl_cushion(&pacer);
                }
                pacer.low_frames = CELL_AUDIO_BLOCK_SAMPLES;
            }
            unsigned silence;
            if (!audio_pace(&pacer, now_ns, queued, &silence)) {
                const u64 next = audio_pace_next_ns(&pacer);
                audio_win32_wait_ns(next > now_ns ? next - now_ns : 0);
                continue;
            }
            while (silence--) audio_backend_submit(s_silence_block, CELL_AUDIO_BLOCK_SAMPLES);
            audio_stats_read(now_ns);
            audio_mix_one_block();
            audio_win32_mixed_block_diagnostics();
            if (have_device) audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
            audio_win32_rate_diagnostic();
            audio_notify_event_queues();
            if (s_audio_diag_on) audio_diagnostics_report(audio_diagnostics_now());
            audio_chronology_poll();
        }
        printf("[cellAudio] Mixing thread stopped\n");
        return 0;
    }

    /* PS3RECOMP_AUDIO_PACING=queue: the previous pacing. Pace to the device
     * clock. The PS3 consumes one block every 5.33 ms;
     * the old Sleep(2)/Sleep(5) loop keyed on a queue depth the 1056-frame
     * WASAPI buffer can never reach, so it mixed ~225 blocks/s and the device
     * dropped the surplus: 20% of the audio thrown away, and a guest mixer
     * (GH3's FMOD) that could not keep ahead of the read index played gaps.
     * With no device, pace on the performance counter instead. */
    unsigned long long blocks = 0;
    while (s_mix_thread_running) {
        const int room = audio_backend_room();
        if (room >= 0 && room < CELL_AUDIO_BLOCK_SAMPLES) { audio_backend_wait(); continue; }
        if (room < 0) {
#if AUDIO_BACKEND_WASAPI
            audio_backend_recover(audio_win32_now_ns(qf));   /* no output: open the default one again */
            if (audio_backend_room() >= 0) continue;
#endif
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            const long long due = q0.QuadPart +
                (long long)(blocks * CELL_AUDIO_BLOCK_SAMPLES * qf.QuadPart / CELL_AUDIO_SAMPLE_RATE);
            if (now.QuadPart < due) { Sleep(1); continue; }
            /* More than 50 ms behind (device just went away, a debugger
             * stop): drop the backlog instead of mixing it in a burst. */
            if (now.QuadPart - due > qf.QuadPart / 20) {
                AUDIO_STAT_ADD(s_stats_dropped_periods, (unsigned long long)(now.QuadPart - due) *
                               CELL_AUDIO_SAMPLE_RATE / (unsigned long long)qf.QuadPart / CELL_AUDIO_BLOCK_SAMPLES);
                q0.QuadPart = now.QuadPart -
                    (long long)(blocks * CELL_AUDIO_BLOCK_SAMPLES * qf.QuadPart / CELL_AUDIO_SAMPLE_RATE);
            }
        }
        blocks++;
        audio_stats_read(audio_win32_now_ns(qf));
        /* Mix and submit one block */
        audio_mix_one_block();
        audio_win32_mixed_block_diagnostics();
        audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
        audio_win32_rate_diagnostic();

        /* Notify event queues */
        audio_notify_event_queues();
        if (s_audio_diag_on) audio_diagnostics_report(audio_diagnostics_now());
        audio_chronology_poll();
    }

    printf("[cellAudio] Mixing thread stopped\n");
    return 0;
}
#else
/* PS3RECOMP_AUDIO_DUMMY_CLOCK=1 (opt-in): with SDL's "dummy" audio driver, pace
 * the mix on the 48 kHz clock as if no device were open, and do not queue to it.
 * The dummy device consumes on its own coarse sleep, so pacing to its queue ran
 * the guest's audio period (and the title work clocked by it) about 1% slow at
 * best and several percent slow on average on a loaded host. Its output is
 * discarded either way. Other drivers are unaffected. */
static int audio_pace_on_clock(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_AUDIO_DUMMY_CLOCK");
        const char* driver = s_sdl_audio_dev ? SDL_GetCurrentAudioDriver() : NULL;
        on = e && !strcmp(e, "1") && driver && !strcmp(driver, "dummy");
        if (on) printf("[cellAudio] dummy audio driver: pacing on the 48 kHz clock\n");
    }
    return on;
}
static void* audio_mix_thread_func(void* arg)
{
    (void)arg;
    printf("[cellAudio] Mixing thread started\n");
    audio_mix_thread_raise_priority();

    /* Default: clock-paced guest reads (audio_pace above). Waiting must not
     * consume a guest slot or send its period notification, and the guest
     * advances at 48 kHz even when the backend is absent or rejects
     * submissions.
     *
     * PS3RECOMP_AUDIO_PACING=queue keeps the previous queue-before-consume
     * pacing, adapted from Noah Peterson's
     * 93aa8dfe536d5f5a5d0630b83e93f3bf47573e28 (upstream PR #213): prime at
     * most four blocks with a device, reading a guest block whenever the device
     * queue has room. */
    struct timespec clock;
    clock_gettime(CLOCK_MONOTONIC, &clock);
    u64 epoch_ns = (u64)clock.tv_sec * 1000000000ULL + (u64)clock.tv_nsec;
    u64 blocks = 0;
    const int pace_clock = audio_pace_on_clock();
    if (!audio_pacing_queue_gated()) {
        /* About 21 ms of silence absorbs the device's two-block pulls; the queue
         * then holds 3-5 blocks (16-27 ms) and never grows past 12 (64 ms). */
        AudioPacer pacer = { 0 };
        audio_pacer_sdl_cushion(&pacer);
        pacer.low_frames = CELL_AUDIO_BLOCK_SAMPLES;
        audio_pace_restart(&pacer, epoch_ns);
        int had = s_sdl_audio_dev != 0 && !pace_clock;
        while (s_mix_thread_running) {
            clock_gettime(CLOCK_MONOTONIC, &clock);
            const u64 now_ns = (u64)clock.tv_sec * 1000000000ULL + (u64)clock.tv_nsec;
            const int have_device = s_sdl_audio_dev != 0 && !pace_clock;
            /* A device that goes away or returns keeps the guest's schedule;
             * only the device cushion is rebuilt. */
            if (have_device != had) { pacer.primed = 0; had = have_device; }
            unsigned silence;
            if (!audio_pace(&pacer, now_ns, have_device ? audio_backend_queue_frames() : -1, &silence)) {
                /* Up to 1 ms, ending at the next read when that is sooner. */
                const u64 next = audio_pace_next_ns(&pacer);
                u64 wait_us = next > now_ns ? (next - now_ns) / 1000 : 0;
                if (wait_us < 100) wait_us = 100;
                if (wait_us > 1000) wait_us = 1000;
                usleep((useconds_t)wait_us);
                continue;
            }
            while (silence--) audio_backend_submit(s_silence_block, CELL_AUDIO_BLOCK_SAMPLES);
            audio_stats_read(now_ns);
            audio_mix_one_block();
            if (have_device) audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
            audio_notify_event_queues();
            if (s_audio_diag_on) audio_diagnostics_report(audio_diagnostics_now());
            audio_chronology_poll();
        }
        printf("[cellAudio] Mixing thread stopped\n");
        return NULL;
    }
    unsigned lead = s_sdl_audio_dev && !pace_clock ? 3 : 0;
    int had_device = s_sdl_audio_dev != 0 && !pace_clock;
    const u64 block_ns = (u64)CELL_AUDIO_BLOCK_SAMPLES * 1000000000ULL /
                         CELL_AUDIO_SAMPLE_RATE;
    while (s_mix_thread_running) {
        clock_gettime(CLOCK_MONOTONIC, &clock);
        const u64 now_ns = (u64)clock.tv_sec * 1000000000ULL + (u64)clock.tv_nsec;
        const int have_device = s_sdl_audio_dev != 0 && !pace_clock;
        u64 due_ns = epoch_ns + (blocks > lead ? blocks - lead : 0) *
            CELL_AUDIO_BLOCK_SAMPLES * 1000000000ULL / CELL_AUDIO_SAMPLE_RATE;
        /* Discard elapsed backlog after a suspension, a frozen device queue,
         * or device availability change. Recovery admits one block, without
         * spending the pause in a burst of guest cursor advances. Convert
         * absolute times first, so crossing a second never casts a negative
         * nanosecond component to an unsigned elapsed duration. */
        if (have_device != had_device || now_ns < epoch_ns ||
            (now_ns > due_ns && now_ns - due_ns > 4 * block_ns)) {
            if (now_ns > due_ns && now_ns - due_ns > 4 * block_ns)
                AUDIO_STAT_ADD(s_stats_dropped_periods, (now_ns - due_ns) / block_ns);
            epoch_ns = due_ns = now_ns;
            blocks = lead = 0;
            had_device = have_device;
        }
        if ((!pace_clock && audio_backend_queued_samples() >= CELL_AUDIO_BLOCK_SAMPLES * 4) ||
            now_ns < due_ns) {
            usleep(1000);
            continue;
        }
        blocks++;
        audio_stats_read(now_ns);
        audio_mix_one_block();
        if (!pace_clock) audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
        audio_notify_event_queues();
        if (s_audio_diag_on) audio_diagnostics_report(audio_diagnostics_now());
        audio_chronology_poll();
    }

    printf("[cellAudio] Mixing thread stopped\n");
    return NULL;
}
#endif

static int audio_start_mix_thread(void)
{
    s_mix_thread_running = 1;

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

    audio_diagnostics_init();

    memset(s_ports, 0, sizeof(s_ports));
    memset(s_notify_queues, 0, sizeof(s_notify_queues));
    mutex_init(&s_audio_mutex);

    if (audio_backend_init() < 0) {
        printf("[cellAudio] WARNING: Audio backend init failed, continuing silently\n");
        /* Don't fail -- games should still run without audio */
        AUDIO_STAT_ADD(s_stats_device_errors, 1);
        snprintf(s_stats_backend, sizeof(s_stats_backend), "none");
    } else {
#if AUDIO_BACKEND_SDL2
        const char* driver = SDL_GetCurrentAudioDriver();
        snprintf(s_stats_backend, sizeof(s_stats_backend), "%s",
                 driver && !strcmp(driver, "dummy") ? "dummy" : "sdl2");
#else
        snprintf(s_stats_backend, sizeof(s_stats_backend), "wasapi");
#endif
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
    audio_chronology_finish();
    audio_backend_shutdown();

    /* Port buffers live in the guest vm_base arena (bump-allocated, not host
     * malloc) -- just drop the references; never free() them. */
    for (int i = 0; i < CELL_AUDIO_PORT_MAX; i++) {
        audio_chronology_port((unsigned)i, 0, 0, 0, 0);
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
    printf("[cellAudio] PortOpen(nChannel=%llu, nBlock=%llu)\n",
           (unsigned long long)nch, (unsigned long long)nblk);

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
    port->read_index  = 0;
    port->write_index = 0;

    /* Allocate the audio buffer in GUEST memory so portAddr/readIndexAddr are
     * real guest addresses (the game's mixer -- FMOD here -- writes PCM there
     * and validates them as 1 MB-aligned guest pointers; a host pointer trips
     * its "invalid parameter" check). Bump from a free main-memory window; the
     * host-side `buffer` is just the vm_base view of the same bytes. */
    u32 buf_samples = (u32)(nblk * CELL_AUDIO_BLOCK_SAMPLES * nch);
    port->buf_size = buf_samples * (u32)sizeof(float);

    /* Each port reuses its own two pages in the runtime-owned audio window. */
    _Static_assert(CELL_AUDIO_PORT_MAX * VM_AUDIO_PORT_SIZE <= VM_AUDIO_SIZE,
                   "Audio port storage exceeds its reserved VM window");
    u32 guest_buf = VM_AUDIO_BASE + (u32)found * VM_AUDIO_PORT_SIZE;
    u32 guest_ridx = guest_buf + 0x100000u;
    if (vm_commit(guest_buf, VM_AUDIO_PORT_SIZE) != CELL_OK) {
        port->in_use = 0;
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_AUDIOSYSTEM;
    }

    port->buffer = (float*)(vm_base + guest_buf);     /* host view of guest buffer */
    memset(port->buffer, 0, port->buf_size);
    vm_write64(guest_ridx, 0);                        /* read index counter (u64, see below) */

    port->port_addr     = guest_buf;
    port->read_idx_addr = guest_ridx;
    audio_chronology_port((unsigned)found, guest_buf, (u32)nch, (u32)nblk, 1);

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
    audio_chronology_port(portNum, 0, 0, 0, 0);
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
    if (!s_audio_initialized) {
        audio_chronology_api(0, portNum, blockNo, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_NOT_INIT);
        return CELL_AUDIO_ERROR_NOT_INIT;
    }
    if (portNum >= CELL_AUDIO_PORT_MAX) {
        audio_chronology_api(0, portNum, blockNo, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_PARAM);
        return CELL_AUDIO_ERROR_PARAM;
    }
    if (!s_ports[portNum].in_use) {
        audio_chronology_api(0, portNum, blockNo, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_PORT_NOT_OPEN);
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    }
    if (!tag_ea) {
        audio_chronology_api(0, portNum, blockNo, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_PARAM);
        return CELL_AUDIO_ERROR_PARAM;
    }

    mutex_lock(&s_audio_mutex);
    AudioPortSlot* port = &s_ports[portNum];
    u64 nblk = port->param.nBlock ? port->param.nBlock : 1;
    if (blockNo >= nblk) {
        u64 chronology_counter_error = port->read_index;
        mutex_unlock(&s_audio_mutex);
        audio_chronology_api(0, portNum, blockNo, chronology_counter_error, UINT64_MAX, CELL_AUDIO_ERROR_PARAM);
        return CELL_AUDIO_ERROR_PARAM;
    }
    u64 chronology_counter = port->read_index;
    u64 t = port->read_index + blockNo - (port->read_index % nblk);
    if (blockNo < port->read_index % nblk) t += nblk;
    mutex_unlock(&s_audio_mutex);

    vm_write64(tag_ea, t);
    audio_chronology_api(0, portNum, blockNo, chronology_counter, t, CELL_OK);
    return CELL_OK;
}

s32 cellAudioGetPortTimestamp(u32 portNum, u64 tag, u64* stamp)
{
    uint32_t stamp_ea = (uint32_t)(uintptr_t)stamp;
    if (!s_audio_initialized) {
        audio_chronology_api(1, portNum, tag, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_NOT_INIT);
        return CELL_AUDIO_ERROR_NOT_INIT;
    }
    if (portNum >= CELL_AUDIO_PORT_MAX) {
        audio_chronology_api(1, portNum, tag, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_PARAM);
        return CELL_AUDIO_ERROR_PARAM;
    }
    if (!s_ports[portNum].in_use) {
        audio_chronology_api(1, portNum, tag, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_PORT_NOT_OPEN);
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    }
    if (!stamp_ea) {
        audio_chronology_api(1, portNum, tag, UINT64_MAX, UINT64_MAX, CELL_AUDIO_ERROR_PARAM);
        return CELL_AUDIO_ERROR_PARAM;
    }

    mutex_lock(&s_audio_mutex);
    u64 global_counter = s_ports[portNum].read_index;
    mutex_unlock(&s_audio_mutex);
    if (tag > global_counter) {
        audio_chronology_api(1, portNum, tag, global_counter, UINT64_MAX, CELL_AUDIO_ERROR_TAG_NOT_FOUND);
        return CELL_AUDIO_ERROR_TAG_NOT_FOUND;
    }

    u64 t = s_audio_start_us + tag * 256000000ULL / 48000ULL;
    vm_write64(stamp_ea, t);
    audio_chronology_api(1, portNum, tag, global_counter, t, CELL_OK);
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

s32 cellAudioSetNotifyEventQueue(u64 key)
{
    printf("[cellAudio] SetNotifyEventQueue(key=0x%llX)\n",
           (unsigned long long)key);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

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

    { static int _n = 0; if (PS3_LOG_FIRST(_n, 24))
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

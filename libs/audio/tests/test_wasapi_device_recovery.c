/* The real Windows mixer and WASAPI backend against a synthetic output: fake COM
 * objects, no audio device. tools/test_wasapi_device_recovery.py builds and runs it.
 *
 * argv[1]:
 *   reject  Initialize refuses every format: the backend reports why, naming the
 *           output and its mix format, and leaves nothing open.
 *   loss    The stream opens and plays, then Windows invalidates it and the output
 *           is absent for a while: the mixing thread opens the default output again
 *           when it returns, and playback resumes.
 *   late    Initialize refuses at cellAudioInit and accepts later: the mixing
 *           thread opens the output then.
 * cellAudioQuit releases every COM object. */
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HRESULT WINAPI fake_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD context, REFIID iid, LPVOID* out);
static HRESULT WINAPI fake_CoInitializeEx(LPVOID reserved, DWORD model);
#define CoCreateInstance fake_CoCreateInstance
#define CoInitializeEx fake_CoInitializeEx
#include "../../../runtime/diagnostics/audio_chronology_impl.h"
#include "../cellAudio.c"
#undef CoCreateInstance
#undef CoInitializeEx

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static uint8_t memory[0x20000];
uint8_t* vm_base = memory;
uint32_t ppu_vm_size = sizeof(memory);
uint8_t g_vm_page_bitmap[65536 / 8];
uint32_t g_ww_lo, g_ww_hi;
int g_resv_store_active;
void ppu_resv_break_store(uint64_t a) { (void)a; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
uint32_t sys_event_find_queue_by_key(uint64_t key) { (void)key; return 0; }
uint32_t sys_event_queue_create_direct(uint64_t k, int32_t n) { (void)k; (void)n; return 0; }
int sys_event_queue_push_by_id(uint32_t q, uint64_t k, uint64_t a, uint64_t b, uint64_t c)
{ (void)q; (void)k; (void)a; (void)b; (void)c; return 0; }

/* ---- The synthetic output ------------------------------------------------ */

static enum { REJECT, LOSS, LATE } s_mode;
static LARGE_INTEGER s_qf, s_t0;
static double ms_now(void)
{
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - s_t0.QuadPart) * 1000.0 / (double)s_qf.QuadPart;
}

/* Times in ms from the start. LOSS invalidates the first stream at 150, and the
 * output is absent until 400; LATE accepts formats from 200. */
static int output_present(void) { return s_mode != LOSS || ms_now() < 150 || ms_now() >= 400; }
static int formats_accepted(void) { return s_mode == LOSS || (s_mode == LATE && ms_now() >= 200); }

static volatile LONG s_live;   /* fake COM objects not yet released */
static int s_enumerators, s_activations, s_started, s_name_reads, s_com_inits;

typedef struct { IMMDeviceEnumerator iface; LONG refs; } FakeEnumerator;
typedef struct { IMMDevice iface; LONG refs; } FakeDevice;
typedef struct { IPropertyStore iface; LONG refs; } FakeProps;
typedef struct FakeClient FakeClient;
typedef struct { IAudioRenderClient iface; LONG refs; FakeClient* client; } FakeRender;
struct FakeClient {
    IAudioClient iface; LONG refs;
    int index, initialized, started;
    UINT32 frames;              /* buffer size */
    double start_ms;
    unsigned long long written; /* frames released to the output */
    unsigned long long blocks;  /* 256-frame releases */
    BYTE buffer[1 << 16];
};
static FakeClient* s_clients[16];

static int invalidated(const FakeClient* c) { return s_mode == LOSS && c->index == 0 && ms_now() >= 150; }

/* Objects stay allocated after their last release (the fixture is short), so a
 * use after release still reads a valid object and fails a CHECK instead. */
#define REFCOUNT(type, iface_type)                                                                       \
    static ULONG STDMETHODCALLTYPE type##_AddRef(iface_type* self)                                        \
    { return (ULONG)InterlockedIncrement(&((type*)self)->refs); }                                        \
    static ULONG STDMETHODCALLTYPE type##_Release(iface_type* self) {                                     \
        const LONG n = InterlockedDecrement(&((type*)self)->refs);                                        \
        CHECK(n >= 0);                                                                                    \
        if (!n) InterlockedDecrement(&s_live);                                                            \
        return (ULONG)n; }                                                                                \
    static HRESULT STDMETHODCALLTYPE type##_QueryInterface(iface_type* self, REFIID iid, void** out)      \
    { (void)self; (void)iid; *out = NULL; return E_NOINTERFACE; }
REFCOUNT(FakeEnumerator, IMMDeviceEnumerator)
REFCOUNT(FakeDevice, IMMDevice)
REFCOUNT(FakeProps, IPropertyStore)
REFCOUNT(FakeClient, IAudioClient)
REFCOUNT(FakeRender, IAudioRenderClient)

/* PKEY_Device_FriendlyName as Windows documents it: {a45c254e-df1c-4efd-8020-67d146a850e0}, 14. */
static HRESULT STDMETHODCALLTYPE props_GetValue(IPropertyStore* self, REFPROPERTYKEY key, PROPVARIANT* value)
{
    (void)self;
    static const GUID friendly = { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } };
    PropVariantInit(value);
    if (memcmp(&key->fmtid, &friendly, sizeof(GUID)) || key->pid != 14) return S_OK;   /* VT_EMPTY */
    static const wchar_t name[] = L"Fixture Output (virtual mixer é)";
    value->pwszVal = (LPWSTR)CoTaskMemAlloc(sizeof(name));
    memcpy(value->pwszVal, name, sizeof(name));
    value->vt = VT_LPWSTR;
    s_name_reads++;
    return S_OK;
}
static IPropertyStoreVtbl s_props_vtbl = {
    .QueryInterface = FakeProps_QueryInterface, .AddRef = FakeProps_AddRef, .Release = FakeProps_Release,
    .GetValue = props_GetValue,
};

static HRESULT STDMETHODCALLTYPE client_Initialize(IAudioClient* self, AUDCLNT_SHAREMODE mode, DWORD flags,
    REFERENCE_TIME duration, REFERENCE_TIME period, const WAVEFORMATEX* f, LPCGUID session)
{
    FakeClient* c = (FakeClient*)self;
    (void)session;
    CHECK(mode == AUDCLNT_SHAREMODE_SHARED && !period && !c->initialized);
    CHECK(flags & 0x80000000u);   /* AUTOCONVERTPCM: the output mixes 8 ch at 44.1 kHz */
    CHECK(f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && f->nChannels == 2 && f->nSamplesPerSec == 48000);
    if (!formats_accepted()) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    c->initialized = 1;
    c->frames = (UINT32)(duration * 48000 / 10000000);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_GetBufferSize(IAudioClient* self, UINT32* frames)
{ *frames = ((FakeClient*)self)->frames; return S_OK; }
/* The output drains at 48 kHz from Start. */
static UINT32 client_padding(const FakeClient* c)
{
    const double drained = (ms_now() - c->start_ms) * 48.0;
    const double left = (double)c->written - drained;
    return left <= 0 ? 0 : (UINT32)left;
}
static HRESULT STDMETHODCALLTYPE client_GetCurrentPadding(IAudioClient* self, UINT32* padding)
{
    FakeClient* c = (FakeClient*)self;
    CHECK(c->started && c->refs > 0);
    if (invalidated(c)) return AUDCLNT_E_DEVICE_INVALIDATED;
    *padding = client_padding(c);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_GetMixFormat(IAudioClient* self, WAVEFORMATEX** out)
{
    (void)self;
    /* WAVEFORMATEXTENSIBLE, 8 channels of 44.1 kHz float, built from its bytes. */
    BYTE* raw = (BYTE*)CoTaskMemAlloc(40);
    memset(raw, 0, 40);
    WAVEFORMATEX* f = (WAVEFORMATEX*)raw;
    f->wFormatTag = 0xFFFE; f->nChannels = 8; f->nSamplesPerSec = 44100; f->wBitsPerSample = 32;
    f->nBlockAlign = 32; f->nAvgBytesPerSec = 44100 * 32; f->cbSize = 22;
    static const GUID ieee_float = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
    memcpy(raw + 24, &ieee_float, sizeof(GUID));
    *out = f;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_Start(IAudioClient* self)
{
    FakeClient* c = (FakeClient*)self;
    CHECK(c->initialized && !c->started);
    c->started = 1; c->start_ms = ms_now(); s_started++;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_Stop(IAudioClient* self) { (void)self; return S_OK; }
static HRESULT STDMETHODCALLTYPE client_SetEventHandle(IAudioClient* self, HANDLE event)
{ (void)self; CHECK(event != NULL); return S_OK; }

static HRESULT STDMETHODCALLTYPE render_GetBuffer(IAudioRenderClient* self, UINT32 frames, BYTE** data)
{
    FakeClient* c = ((FakeRender*)self)->client;
    CHECK(((FakeRender*)self)->refs > 0 && c->refs > 0);
    if (invalidated(c)) return AUDCLNT_E_DEVICE_INVALIDATED;
    if (frames > c->frames - client_padding(c)) return AUDCLNT_E_BUFFER_TOO_LARGE;
    CHECK(frames * 8u <= sizeof(c->buffer));
    *data = c->buffer;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE render_ReleaseBuffer(IAudioRenderClient* self, UINT32 frames, DWORD flags)
{
    FakeClient* c = ((FakeRender*)self)->client;
    CHECK(!flags);   /* PS3_MUTE is unset */
    c->written += frames;
    if (frames == CELL_AUDIO_BLOCK_SAMPLES) c->blocks++;
    return S_OK;
}
static IAudioRenderClientVtbl s_render_vtbl = {
    .QueryInterface = FakeRender_QueryInterface, .AddRef = FakeRender_AddRef, .Release = FakeRender_Release,
    .GetBuffer = render_GetBuffer, .ReleaseBuffer = render_ReleaseBuffer,
};
static HRESULT STDMETHODCALLTYPE client_GetService(IAudioClient* self, REFIID iid, void** out)
{
    FakeClient* c = (FakeClient*)self;
    CHECK(!memcmp(iid, &IID_IAudioRenderClient, sizeof(GUID)) && c->initialized);
    FakeRender* r = (FakeRender*)calloc(1, sizeof(*r));
    r->iface.lpVtbl = &s_render_vtbl; r->refs = 1; r->client = c;
    InterlockedIncrement(&s_live);
    *out = r;
    return S_OK;
}
static IAudioClientVtbl s_client_vtbl = {
    .QueryInterface = FakeClient_QueryInterface, .AddRef = FakeClient_AddRef, .Release = FakeClient_Release,
    .Initialize = client_Initialize, .GetBufferSize = client_GetBufferSize,
    .GetCurrentPadding = client_GetCurrentPadding, .GetMixFormat = client_GetMixFormat,
    .Start = client_Start, .Stop = client_Stop, .SetEventHandle = client_SetEventHandle,
    .GetService = client_GetService,
};

static HRESULT STDMETHODCALLTYPE device_Activate(IMMDevice* self, REFIID iid, DWORD context,
                                                 PROPVARIANT* params, void** out)
{
    (void)self; (void)context; (void)params;
    CHECK(!memcmp(iid, &IID_IAudioClient, sizeof(GUID)));
    CHECK(s_activations < 16);
    FakeClient* c = (FakeClient*)calloc(1, sizeof(*c));
    c->iface.lpVtbl = &s_client_vtbl; c->refs = 1; c->index = s_activations;
    s_clients[s_activations++] = c;
    InterlockedIncrement(&s_live);
    *out = c;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE device_OpenPropertyStore(IMMDevice* self, DWORD access, IPropertyStore** out)
{
    (void)self;
    CHECK(access == STGM_READ);
    FakeProps* p = (FakeProps*)calloc(1, sizeof(*p));
    p->iface.lpVtbl = &s_props_vtbl; p->refs = 1;
    InterlockedIncrement(&s_live);
    *out = &p->iface;
    return S_OK;
}
static IMMDeviceVtbl s_device_vtbl = {
    .QueryInterface = FakeDevice_QueryInterface, .AddRef = FakeDevice_AddRef, .Release = FakeDevice_Release,
    .Activate = device_Activate, .OpenPropertyStore = device_OpenPropertyStore,
};

static HRESULT STDMETHODCALLTYPE enumerator_GetDefaultAudioEndpoint(IMMDeviceEnumerator* self, EDataFlow flow,
                                                                    ERole role, IMMDevice** out)
{
    (void)self;
    CHECK(flow == eRender && role == eConsole);
    if (!output_present()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    FakeDevice* d = (FakeDevice*)calloc(1, sizeof(*d));
    d->iface.lpVtbl = &s_device_vtbl; d->refs = 1;
    InterlockedIncrement(&s_live);
    *out = &d->iface;
    return S_OK;
}
static IMMDeviceEnumeratorVtbl s_enumerator_vtbl = {
    .QueryInterface = FakeEnumerator_QueryInterface, .AddRef = FakeEnumerator_AddRef, .Release = FakeEnumerator_Release,
    .GetDefaultAudioEndpoint = enumerator_GetDefaultAudioEndpoint,
};

static HRESULT WINAPI fake_CoCreateInstance(REFCLSID clsid, LPUNKNOWN outer, DWORD context, REFIID iid, LPVOID* out)
{
    (void)context;
    CHECK(!outer && !memcmp(clsid, &CLSID_MMDeviceEnumerator, sizeof(GUID)) &&
          !memcmp(iid, &IID_IMMDeviceEnumerator, sizeof(GUID)));
    FakeEnumerator* e = (FakeEnumerator*)calloc(1, sizeof(*e));
    e->iface.lpVtbl = &s_enumerator_vtbl; e->refs = 1;
    InterlockedIncrement(&s_live);
    s_enumerators++;
    *out = &e->iface;
    return S_OK;
}
static HRESULT WINAPI fake_CoInitializeEx(LPVOID reserved, DWORD model)
{
    CHECK(!reserved && model == COINIT_MULTITHREADED);
    s_com_inits++;
    return S_OK;
}

/* ---- Scenarios ------------------------------------------------------------ */

int main(int argc, char** argv)
{
    CHECK(argc == 2);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!strcmp(argv[1], "reject")) s_mode = REJECT;
    else if (!strcmp(argv[1], "loss")) s_mode = LOSS;
    else if (!strcmp(argv[1], "late")) s_mode = LATE;
    else CHECK(!"unknown scenario");
    QueryPerformanceFrequency(&s_qf); QueryPerformanceCounter(&s_t0);
    s_wasapi_retry_ns = 100000000ull;   /* 100 ms instead of 2 s */

    if (s_mode == REJECT) {
        /* The backend alone: why it failed, and nothing left open. */
        CHECK(audio_backend_init() == -1);
        CHECK(strstr(s_wasapi_error, "Initialize failed: 0x88890008"));
        CHECK(strstr(s_wasapi_error, "mix format 8 ch 44100 Hz 32-bit float"));
        CHECK(!s_wasapi_client && !s_wasapi_render && !s_wasapi_event && !s_started);
        CHECK(s_live == 0);
        printf("PASS reject\n");
        return 0;
    }

    CHECK(cellAudioInit() == CELL_OK);
    CHECK(!strcmp(s_stats_backend, s_mode == LOSS ? "wasapi" : "none"));
    while (ms_now() < 900) Sleep(10);
    struct ps3recomp_audio_host_stats st;
    CHECK(ps3recomp_audio_host_stats(&st) == 0);
    CHECK(cellAudioQuit() == CELL_OK);
    printf("scenario=%s enumerators=%d activations=%d started=%d first_blocks=%llu last_blocks=%llu "
           "periods=%llu device_errors=%llu backend=%s live=%ld\n", argv[1], s_enumerators, s_activations,
           s_started, s_activations > 0 ? s_clients[0]->blocks : 0ull,
           s_activations > 0 ? s_clients[s_activations - 1]->blocks : 0ull,
           (unsigned long long)st.periods, (unsigned long long)st.device_errors, st.backend, (long)s_live);
    CHECK(s_live == 0);   /* every enumerator, device, property store, client and render client */
    CHECK(!strcmp(st.backend, "wasapi"));
    CHECK(s_name_reads == s_activations);
    CHECK(st.device_errors == 1);   /* one failing spell: the loss, or the refusal at cellAudioInit */
    if (s_mode == LOSS) {
        /* Played until 150 ms; absent until 400 ms (attempts every 100 ms find no
         * output); then a second stream to the end. */
        CHECK(s_started == 2 && s_activations == 2);
        CHECK(s_enumerators >= 3 && s_enumerators <= 7);
        CHECK(s_clients[0]->blocks >= 10);
        CHECK(s_clients[1]->blocks >= 60);   /* about 450 ms: 84 blocks */
        CHECK(s_com_inits == 2);             /* cellAudioInit's thread and the mixing thread */
    } else {
        /* Refused at cellAudioInit and by the mixing thread until 200 ms, then open. */
        CHECK(s_started == 1 && s_activations >= 2 && s_activations <= 5);
        CHECK(s_clients[s_activations - 1]->blocks >= 80);   /* about 650 ms: 122 blocks */
    }
    printf("PASS %s\n", argv[1]);
    return 0;
}

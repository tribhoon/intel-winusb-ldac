// LdacSource: WASAPI loopback capture of a Windows render endpoint.
//
// Windows has no virtual audio device without a kernel driver, so the user
// picks an output (the default one, an unused HDMI/line output, ...) and we
// mirror what Windows mixes for it. The capture thread polls the loopback
// stream every 2 ms (high-resolution waitable timer), converts to S16 stereo
// and pushes into the PCM FIFO.
//
// Run state (the driver got Run/Pause from ACX): loopback delivers nothing
// while the audio engine renders nothing, so a run starts with the first data
// and ends after PAUSE_MS without any.
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "ldacsrc.h"

#define PAUSE_MS        200     // no data this long: the engine stopped
#define POLL_MS         2       // streaming
#define POLL_IDLE_MS    10      // connected, nothing playing: only to see audio start
#define POLL_UNLINKED_MS 50     // no headset: the audio is thrown away anyway
#define BUFFER_100NS    10000000LL   // 1 s loopback buffer: survives long stalls of our thread
#define REOPEN_MS       1000
#define GAIN_HOLD_MS    30      // a level change reaches the loopback within an engine period or so
#define DRIFT_REPORT_S  60

// Context GUID on our own SetMasterVolumeLevelScalar calls, so the change
// notification they cause isn't sent back to the headset.
static const GUID g_VolCtx = { 0x6a1d3c3e, 0x4f0b, 0x4c55, { 0x9a, 0x2e, 0x1b, 0x7f, 0x53, 0x0c, 0x2d, 0x61 } };

static PCM_FIFO *g_Fifo;
static HANDLE    g_Wake;
static HANDLE    g_Thread;
static HANDLE    g_StopEvent;
static WCHAR     g_DeviceId[512];
static char      g_Selector[256];
static SRWLOCK   g_NameLock = SRWLOCK_INIT;
static char      g_DeviceName[128];     // endpoint being captured, for the tray
static volatile LONG g_Linked = 1;      // a headset is connected (tests: always)
static volatile LONG g_Rate;            // rate pushed into the FIFO
static volatile LONG g_MixRate;         // the endpoint's own mix rate
static volatile LONG g_WantRate;        // CaptureSetRate: 0 = the native rate (NativeRate)
static volatile LONG g_OpenWant = -1;   // the g_WantRate the open loopback was set up for
static volatile LONG g_FailedRate;      // a rate Windows wouldn't convert to
static void    (*g_VolCb)(float);
static volatile LONG g_CurVolBits = -1; // float bits of the endpoint level, -1 = unknown
static volatile LONG g_WantVolBits;
static volatile LONG g_WantVolPending;
static volatile LONG g_VolChanged;       // endpoint level moved: recompute the gain
static volatile LONG g_Compensate;       // AVRCP drives the headset: undo software volume
static volatile LONG g_Muted;            // the endpoint is muted
static volatile LONG64 g_VolChangedAt;   // NowTicks of the last level or mute change
static volatile LONG g_DefaultMoved;     // "default output" mode: Windows' default changed
static volatile LONG g_KeepRate;         // reopen at this rate (0: as g_WantRate says)
static WCHAR     g_OpenId[512];          // endpoint of the open loopback (capture thread only)

static LONG  FloatBits(float f) { LONG l; memcpy(&l, &f, 4); return l; }
static float BitsFloat(LONG l)  { float f; memcpy(&f, &l, 4); return f; }

static void
Utf8(const WCHAR *W, char *Out, int Cap)
{
    if (!W || !WideCharToMultiByte(CP_UTF8, 0, W, -1, Out, Cap, NULL, NULL)) {
        Out[0] = '\0';
    }
}

static void
FriendlyName(IMMDevice *Dev, char *Out, int Cap)
{
    IPropertyStore *ps = NULL;
    PROPVARIANT pv;

    Out[0] = '\0';
    PropVariantInit(&pv);
    if (SUCCEEDED(Dev->OpenPropertyStore(STGM_READ, &ps))) {
        if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
            Utf8(pv.pwszVal, Out, Cap);
        }
        PropVariantClear(&pv);
        ps->Release();
    }
}

// ---------------------------------------------------------------------------
// Endpoint volume notifications.

class VolumeCallback : public IAudioEndpointVolumeCallback {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpointVolumeCallback)) {
            *ppv = static_cast<IAudioEndpointVolumeCallback *>(this);
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA Data) override
    {
        InterlockedExchange(&g_CurVolBits, FloatBits(Data->fMasterVolume));
        InterlockedExchange(&g_Muted, Data->bMuted ? 1 : 0);
        InterlockedExchange64(&g_VolChangedAt, (LONG64)NowTicks());
        InterlockedExchange(&g_VolChanged, 1);
        if (Data->guidEventContext != g_VolCtx && g_VolCb) {
            g_VolCb(Data->fMasterVolume);
        }
        return S_OK;
    }
};
static VolumeCallback g_VolumeCallback;

// ---------------------------------------------------------------------------
// Default endpoint notifications: with "the default output" selected, a
// switch in Windows leaves the old loopback stream working (the old device is
// still there), so nothing would notice without these.

class DeviceCallback : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient *>(this);
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow Flow, ERole Role, LPCWSTR) override
    {
        if (Flow == eRender && Role == eConsole) {
            InterlockedExchange(&g_DefaultMoved, 1);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
static DeviceCallback g_DeviceCallback;

// ---------------------------------------------------------------------------
// Device lookup.

static bool
ContainsNoCase(const char *Hay, const char *Needle)
{
    size_t n = strlen(Needle);
    for (; *Hay; Hay++) {
        if (!_strnicmp(Hay, Needle, n)) {
            return true;
        }
    }
    return n == 0;
}

static HRESULT
FindDevice(IMMDeviceEnumerator *En, const char *Selector, IMMDevice **Dev)
{
    IMMDeviceCollection *col = NULL;
    UINT count = 0, i;
    HRESULT hr;

    *Dev = NULL;
    if (!Selector[0]) {
        return En->GetDefaultAudioEndpoint(eRender, eConsole, Dev);
    }
    hr = En->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(hr)) {
        return hr;
    }
    col->GetCount(&count);
    bool numeric = Selector[strspn(Selector, "0123456789")] == '\0';
    for (i = 0; i < count && !*Dev; i++) {
        IMMDevice *d = NULL;
        char name[256];
        if (FAILED(col->Item(i, &d))) {
            continue;
        }
        FriendlyName(d, name, sizeof(name));
        if (numeric ? (i == (UINT)atoi(Selector)) : ContainsNoCase(name, Selector)) {
            *Dev = d;
        } else {
            d->Release();
        }
    }
    col->Release();
    return *Dev ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

extern "C" void
CaptureListDevices(void)
{
    IMMDeviceEnumerator *en = NULL;
    IMMDeviceCollection *col = NULL;
    IMMDevice *def = NULL;
    LPWSTR defId = NULL;
    UINT count = 0, i;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        printf("can't create the audio device enumerator\n");
        return;
    }
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))) {
        def->GetId(&defId);
        def->Release();
    }
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
        col->GetCount(&count);
        printf("Render endpoints (use --device <index> or --device \"<part of the name>\"):\n");
        for (i = 0; i < count; i++) {
            IMMDevice *d = NULL;
            IAudioClient *ac = NULL;
            WAVEFORMATEX *mix = NULL;
            LPWSTR id = NULL;
            char name[256];
            if (FAILED(col->Item(i, &d))) {
                continue;
            }
            FriendlyName(d, name, sizeof(name));
            d->GetId(&id);
            if (SUCCEEDED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&ac))) {
                ac->GetMixFormat(&mix);
            }
            printf("  %u: %s%s", i, name, (id && defId && !wcscmp(id, defId)) ? "  [default]" : "");
            if (mix) {
                printf("  (%lu Hz, %u ch)", mix->nSamplesPerSec, mix->nChannels);
                CoTaskMemFree(mix);
            }
            printf("\n");
            if (ac) ac->Release();
            CoTaskMemFree(id);
            d->Release();
        }
        col->Release();
    }
    CoTaskMemFree(defId);
    en->Release();
}

extern "C" void
CaptureDeviceName(char *Out, int Cap)
{
    AcquireSRWLockShared(&g_NameLock);
    strncpy(Out, g_DeviceName, Cap - 1);
    Out[Cap - 1] = 0;
    ReleaseSRWLockShared(&g_NameLock);
}

extern "C" int
CaptureEnumDevices(char (*Names)[128], int Max, int *Default)
{
    IMMDeviceEnumerator *en = NULL;
    IMMDeviceCollection *col = NULL;
    IMMDevice *def = NULL;
    LPWSTR defId = NULL;
    UINT count = 0, i;
    int n = 0;
    HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    *Default = -1;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))) {
            def->GetId(&defId);
            def->Release();
        }
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
            col->GetCount(&count);
            for (i = 0; i < count && n < Max; i++) {
                IMMDevice *d = NULL;
                LPWSTR id = NULL;
                if (FAILED(col->Item(i, &d))) {
                    continue;
                }
                FriendlyName(d, Names[n], 128);
                if (SUCCEEDED(d->GetId(&id)) && defId && !wcscmp(id, defId)) {
                    *Default = n;
                }
                CoTaskMemFree(id);
                d->Release();
                n++;
            }
            col->Release();
        }
        CoTaskMemFree(defId);
        en->Release();
    }
    if (SUCCEEDED(init)) {
        CoUninitialize();
    }
    return n;
}

// ---------------------------------------------------------------------------
// One open loopback stream.

enum SampleKind { KindFloat32, KindInt16, KindInt32, KindInt24In32 };

struct LOOPBACK {
    IMMDevice          *Dev;
    IAudioClient       *Client;
    IAudioCaptureClient *Capture;
    IAudioEndpointVolume *Volume;
    bool                VolRegistered;
    bool                HwVolume;      // volume applied in hardware: loopback doesn't see it
    bool                Compensating;
    float               Gain;          // applied to float samples (undoes software volume)
    float               OldGain;       // the one before the last level change ...
    uint64_t            HoldUntil;     // ... and audio rendered before this gets the smaller of the two
    bool                Muted;
    bool                Silenced;      // muted and sending silence
    uint32_t            Clipped;       // samples clipped by the gain since the last report
    float               RawPeak;       // largest sample before the gain, same window
    float               PeakGain;      // the gain when it was seen
    uint32_t            Rate;
    uint32_t            Channels;
    SampleKind          Kind;
    uint32_t            BlockAlign;
    int16_t            *Conv;          // S16 stereo conversion buffer
    uint32_t            ConvFrames;
};

static void
LoopbackClose(LOOPBACK *L)
{
    if (L->Client) {
        L->Client->Stop();
    }
    if (L->Volume) {
        if (L->VolRegistered) {
            L->Volume->UnregisterControlChangeNotify(&g_VolumeCallback);
        }
        L->Volume->Release();
    }
    if (L->Capture) L->Capture->Release();
    if (L->Client) L->Client->Release();
    if (L->Dev) L->Dev->Release();
    free(L->Conv);
    memset(L, 0, sizeof(*L));
}

static bool
KindFromFormat(const WAVEFORMATEX *F, SampleKind *Kind)
{
    WORD tag = F->wFormatTag;
    WORD valid = F->wBitsPerSample;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *x = (const WAVEFORMATEXTENSIBLE *)F;
        tag = IsEqualGUID(x->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ? WAVE_FORMAT_IEEE_FLOAT :
              IsEqualGUID(x->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ? WAVE_FORMAT_PCM : 0;
        valid = x->Samples.wValidBitsPerSample ? x->Samples.wValidBitsPerSample : F->wBitsPerSample;
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && F->wBitsPerSample == 32) { *Kind = KindFloat32; return true; }
    if (tag == WAVE_FORMAT_PCM && F->wBitsPerSample == 16)        { *Kind = KindInt16; return true; }
    if (tag == WAVE_FORMAT_PCM && F->wBitsPerSample == 32)        { *Kind = valid == 24 ? KindInt24In32 : KindInt32; return true; }
    return false;
}

// The rate every codec takes: the mix rate if it's 44.1 or 48 kHz, else the
// one of those in the same family (Windows converts).
static uint32_t
NativeRate(uint32_t Mix)
{
    return Mix == 44100 || Mix == 48000 ? Mix : Mix % 11025 == 0 ? 44100 : 48000;
}

static void
FloatFormat(WAVEFORMATEXTENSIBLE *W, uint32_t Rate)
{
    memset(W, 0, sizeof(*W));
    W->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    W->Format.nChannels = 2;
    W->Format.nSamplesPerSec = Rate;
    W->Format.wBitsPerSample = 32;
    W->Format.nBlockAlign = 8;
    W->Format.nAvgBytesPerSec = Rate * 8;
    W->Format.cbSize = sizeof(*W) - sizeof(WAVEFORMATEX);
    W->Samples.wValidBitsPerSample = 32;
    W->dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    W->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
}

// Opens Selector's endpoint (or the remembered device id). Format: the mix
// format if it runs at the wanted rate (CaptureSetRate; by default 44.1 or
// 48 kHz, which every codec takes), else float stereo at that rate through
// Windows' converter.
static HRESULT
LoopbackOpen(LOOPBACK *L, bool Log)
{
    IMMDeviceEnumerator *en = NULL;
    WAVEFORMATEX *mix = NULL;
    WAVEFORMATEXTENSIBLE want;
    const WAVEFORMATEX *use;
    LPWSTR id = NULL;
    char name[256];
    UINT32 bufFrames = 0;
    DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK;
    HRESULT hr;
    LONG wantReq = g_WantRate;
    uint32_t target;

    memset(L, 0, sizeof(*L));
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) {
        return hr;
    }
    hr = g_DeviceId[0] ? en->GetDevice(g_DeviceId, &L->Dev) : FindDevice(en, g_Selector, &L->Dev);
    if (FAILED(hr) && g_DeviceId[0] && !g_Selector[0]) {
        hr = FindDevice(en, g_Selector, &L->Dev);    // default endpoint moved on
    }
    en->Release();
    if (FAILED(hr)) {
        if (Log) LOG("capture: render endpoint \"%s\" not found (0x%08lX)", g_Selector[0] ? g_Selector : "default", hr);
        return hr;
    }
    g_OpenId[0] = 0;
    if (SUCCEEDED(L->Dev->GetId(&id))) {
        wcsncpy(g_OpenId, id, ARRAYSIZE(g_OpenId) - 1);
        CoTaskMemFree(id);
    }
    if (!g_Selector[0]) {
        g_DeviceId[0] = 0;                 // follow the default endpoint on reopen
    } else {
        wcscpy(g_DeviceId, g_OpenId);
    }
    FriendlyName(L->Dev, name, sizeof(name));
    AcquireSRWLockExclusive(&g_NameLock);
    strncpy(g_DeviceName, name, sizeof(g_DeviceName) - 1);
    ReleaseSRWLockExclusive(&g_NameLock);

    hr = L->Dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&L->Client);
    if (FAILED(hr) || FAILED(hr = L->Client->GetMixFormat(&mix))) {
        LOG("capture: can't open \"%s\" (0x%08lX)", name, hr);
        LoopbackClose(L);
        return hr;
    }

    use = mix;
    InterlockedExchange(&g_MixRate, (LONG)mix->nSamplesPerSec);
    LONG keep = InterlockedExchange(&g_KeepRate, 0);
    if (keep && !wantReq && NativeRate(mix->nSamplesPerSec) != (uint32_t)keep &&
        InterlockedCompareExchange(&g_WantRate, keep, 0) == 0) {
        // Another default output: the stream's rate carries on (Windows
        // converts), so Bluetooth needn't be set up again.
        wantReq = keep;
    }
    target = wantReq ? (uint32_t)wantReq : NativeRate(mix->nSamplesPerSec);
    if (mix->nSamplesPerSec != target) {
        FloatFormat(&want, target);
        hr = L->Client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                   flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                   BUFFER_100NS, 0, &want.Format, NULL);
        if (FAILED(hr) && wantReq && NativeRate(mix->nSamplesPerSec) != mix->nSamplesPerSec) {
            // The rate asked for didn't work: at least the native one.
            InterlockedExchange(&g_FailedRate, wantReq);
            LOG("capture: Windows won't convert %lu Hz to %lu Hz for loopback (0x%08lX)", mix->nSamplesPerSec,
                target, hr);
            L->Client->Release();
            L->Client = NULL;
            hr = L->Dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&L->Client);
            if (SUCCEEDED(hr)) {
                target = NativeRate(mix->nSamplesPerSec);
                FloatFormat(&want, target);
                hr = L->Client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                           AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, BUFFER_100NS, 0, &want.Format, NULL);
            }
        }
        if (SUCCEEDED(hr)) {
            use = &want.Format;
        } else {
            if (wantReq) {
                InterlockedExchange(&g_FailedRate, wantReq);
            }
            LOG("capture: Windows won't convert %lu Hz to %lu Hz for loopback (0x%08lX): using %lu Hz",
                mix->nSamplesPerSec, target, hr, mix->nSamplesPerSec);
            L->Client->Release();
            L->Client = NULL;
            hr = L->Dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&L->Client);
            if (FAILED(hr)) {
                CoTaskMemFree(mix);
                LoopbackClose(L);
                return hr;
            }
        }
    }
    if (use == mix) {
        hr = L->Client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, BUFFER_100NS, 0, mix, NULL);
    }
    if (FAILED(hr) || !KindFromFormat(use, &L->Kind)) {
        LOG("capture: loopback init on \"%s\" failed (0x%08lX, format tag 0x%04X, %u bits)", name, hr,
            use->wFormatTag, use->wBitsPerSample);
        CoTaskMemFree(mix);
        LoopbackClose(L);
        return FAILED(hr) ? hr : E_FAIL;
    }
    L->Rate = use->nSamplesPerSec;
    L->Channels = use->nChannels;
    L->BlockAlign = use->nBlockAlign;
    CoTaskMemFree(mix);

    hr = L->Client->GetService(IID_PPV_ARGS(&L->Capture));
    if (SUCCEEDED(hr)) {
        L->Client->GetBufferSize(&bufFrames);
        L->ConvFrames = bufFrames ? bufFrames : L->Rate;
        L->Conv = (int16_t *)malloc((size_t)L->ConvFrames * 4);
        hr = L->Conv ? L->Client->Start() : E_OUTOFMEMORY;
    }
    if (FAILED(hr)) {
        LOG("capture: starting the loopback stream failed (0x%08lX)", hr);
        LoopbackClose(L);
        return hr;
    }

    // Endpoint volume, for AVRCP absolute volume.
    if (SUCCEEDED(L->Dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, NULL, (void **)&L->Volume))) {
        float level = 0;
        BOOL muted = FALSE;
        if (SUCCEEDED(L->Volume->GetMasterVolumeLevelScalar(&level))) {
            InterlockedExchange(&g_CurVolBits, FloatBits(level));
        }
        InterlockedExchange(&g_Muted, SUCCEEDED(L->Volume->GetMute(&muted)) && muted ? 1 : 0);
        L->VolRegistered = SUCCEEDED(L->Volume->RegisterControlChangeNotify(&g_VolumeCallback));
        DWORD hw = 0;
        L->HwVolume = SUCCEEDED(L->Volume->QueryHardwareSupport(&hw)) && (hw & ENDPOINT_HARDWARE_SUPPORT_VOLUME);
    }
    L->Gain = 1.0f;
    InterlockedExchange(&g_VolChanged, 1);
    InterlockedExchange(&g_Rate, (LONG)L->Rate);
    InterlockedExchange(&g_OpenWant, wantReq);
    if (Log) {
        float v = BitsFloat(g_CurVolBits);
        LOG("capture: mirroring \"%s\": %lu Hz, %lu ch, %s%s, volume %d%%", name, L->Rate, L->Channels,
            L->Kind == KindFloat32 ? "float" : L->Kind == KindInt16 ? "16-bit" : "32-bit",
            use == &want.Format ? " (converted by Windows)" : "", g_CurVolBits == -1 ? -1 : (int)(v * 100 + 0.5f));
        LOG("capture: %s; muting it %s", !L->Volume ? "no endpoint volume control" : L->HwVolume ?
            "the endpoint's volume is in hardware: the capture doesn't hear it" :
            "the endpoint's volume is software: it scales the capture (undone while the headset does absolute "
            "volume)", g_Set.MuteSilences ? "silences the headset" : "doesn't silence the headset (--mute-passthrough)");
    }
    return S_OK;
}

static inline int16_t
F2S(float X)
{
    float v = X * 32768.0f;
    if (v >= 32767.0f) return 32767;
    if (v <= -32768.0f) return -32768;
    return (int16_t)lrintf(v);
}

static void
Convert(LOOPBACK *L, const BYTE *Data, uint32_t Frames, int16_t *Out, float Gain)
{
    uint32_t i, ch = L->Channels, r = ch > 1 ? 1 : 0;
    for (i = 0; i < Frames; i++) {
        const BYTE *f = Data + (size_t)i * L->BlockAlign;
        switch (L->Kind) {
        case KindFloat32: {
            const float *s = (const float *)f;
            float a = fabsf(s[0]), b = fabsf(s[r]), m = a > b ? a : b;
            if (m > L->RawPeak) {
                L->RawPeak = m;
                L->PeakGain = Gain;
            }
            if (m * Gain >= 1.0f) {
                L->Clipped++;
            }
            Out[2 * i] = F2S(s[0] * Gain);
            Out[2 * i + 1] = F2S(s[r] * Gain);
            break;
        }
        case KindInt16: {
            const int16_t *s = (const int16_t *)f;
            Out[2 * i] = s[0];
            Out[2 * i + 1] = s[r];
            break;
        }
        default: {
            const int32_t *s = (const int32_t *)f;
            Out[2 * i] = (int16_t)(s[0] >> 16);
            Out[2 * i + 1] = (int16_t)(s[r] >> 16);
            break;
        }
        }
    }
}

static DWORD WINAPI
CaptureThread(LPVOID Arg)
{
    LOOPBACK L;
    DWORD taskIdx = 0;
    HANDLE task, timer;
    IMMDeviceEnumerator *notify = NULL;
    bool open = false, active = false, first = true;
    uint64_t lastData = 0, runStart = 0, runFrames = 0, nextDrift = 0;
    uint32_t discont = 0, rDiscont = 0, rMaxPkt = 0;
    uint64_t lastPoll = 0, rMaxGap = 0, rNext = NowTicks() + 10 * TICKS_PER_SEC;
    LONG pollMs = 0;
    UNREFERENCED_PARAMETER(Arg);

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    if (!task) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }
    timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        timer = CreateWaitableTimerW(NULL, FALSE, NULL);    // + timeBeginPeriod(1) in main
    }
    memset(&L, 0, sizeof(L));
    if (!g_Selector[0] &&
        SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&notify))) &&
        FAILED(notify->RegisterEndpointNotificationCallback(&g_DeviceCallback))) {
        LOG("capture: can't watch for default output changes");
        notify->Release();
        notify = NULL;
    }

    for (;;) {
        HANDLE h[2] = { g_StopEvent, timer };
        DWORD w;
        uint64_t now;
        bool pushed = false;
        HRESULT hr = S_OK;
        // Poll fast only while it matters: the 1 s loopback buffer holds the rest.
        LONG period = !g_Linked ? POLL_UNLINKED_MS : active ? POLL_MS : POLL_IDLE_MS;

        if (period != pollMs) {
            LARGE_INTEGER due;
            due.QuadPart = -10000LL * period;
            SetWaitableTimer(timer, &due, period, NULL, NULL, FALSE);
            pollMs = period;
            lastPoll = 0;
        }
        w = WaitForMultipleObjects(2, h, FALSE, 100);
        if (w == WAIT_OBJECT_0) {
            break;
        }
        now = NowTicks();
        if (pollMs == POLL_MS && lastPoll && now - lastPoll > rMaxGap) {
            rMaxGap = now - lastPoll;
        }
        lastPoll = now;
        if (now >= rNext) {
            // Every 10 s, if anything looked off: loopback discontinuities
            // (the engine overwrote audio we hadn't read, or glitched itself),
            // the longest gap between our polls, the biggest packet.
            if (rDiscont || rMaxGap > 20 * TICKS_PER_MS) {
                LOG("capture: %lu loopback discontinuities in 10 s, longest poll gap %.1f ms, "
                    "largest packet %lu frames", rDiscont, rMaxGap / 10000.0, rMaxPkt);
            }
            if (L.Clipped) {
                LOG("capture: %lu samples clipped in 10 s (peak %.1f dBFS before the gain of %+.1f dB)", L.Clipped,
                    20 * log10f(L.RawPeak), 20 * log10f(L.PeakGain));
            }
            L.Clipped = 0;
            L.RawPeak = 0;
            rDiscont = 0;
            rMaxGap = 0;
            rMaxPkt = 0;
            rNext = now + 10 * TICKS_PER_SEC;
        }
        if (!open) {
            if (now < lastData) {
                continue;                   // waiting to retry
            }
            if (SUCCEEDED(LoopbackOpen(&L, true))) {
                open = true;
            } else {
                lastData = now + REOPEN_MS * TICKS_PER_MS;
                if (first) {
                    LOG("capture: retrying every %u ms", REOPEN_MS);
                }
                first = false;
                continue;
            }
            first = false;
        }

        if (g_DefaultMoved) {
            WCHAR def[512];
            char name[128];
            IMMDevice *d = NULL;
            InterlockedExchange(&g_DefaultMoved, 0);
            def[0] = 0;
            name[0] = 0;
            if (notify && SUCCEEDED(notify->GetDefaultAudioEndpoint(eRender, eConsole, &d))) {
                LPWSTR id = NULL;
                if (SUCCEEDED(d->GetId(&id))) {
                    wcsncpy(def, id, ARRAYSIZE(def) - 1);
                    def[ARRAYSIZE(def) - 1] = 0;
                    CoTaskMemFree(id);
                }
                FriendlyName(d, name, sizeof(name));
                d->Release();
            }
            if (open && def[0] && wcscmp(def, g_OpenId) != 0) {
                // A new run on the new output, at the same rate if a stream is set up.
                LOG("capture: Windows' default output is now \"%s\": switching to it", name);
                InterlockedExchange(&g_KeepRate, g_Linked ? g_Rate : 0);
                LoopbackClose(&L);
                open = false;
                if (active) {
                    active = false;
                    FifoEnd(g_Fifo);
                    SetEvent(g_Wake);
                }
                lastData = 0;
                continue;
            }
        }
        if (open && g_OpenWant != g_WantRate) {
            // CaptureSetRate: start over at the new rate (a new run, so the
            // sender sets up its encoder again).
            LOG("capture: switching to %lu Hz", g_WantRate ? (unsigned long)g_WantRate : NativeRate((uint32_t)g_MixRate));
            LoopbackClose(&L);
            open = false;
            if (active) {
                active = false;
                FifoEnd(g_Fifo);
                SetEvent(g_Wake);
            }
            lastData = 0;
            continue;
        }
        if (g_WantVolPending && L.Volume) {
            InterlockedExchange(&g_WantVolPending, 0);
            L.Volume->SetMasterVolumeLevelScalar(BitsFloat(g_WantVolBits), &g_VolCtx);
        }
        if (L.Volume && (g_VolChanged || L.Compensating != (g_Compensate != 0 && !L.HwVolume))) {
            // Software volume scales the loopback by exactly its dB level (measured on
            // this PC): while the headset does the attenuation, take it back out
            // (float, so nothing is lost). Muted, the loopback isn't scaled at
            // all (Steam Streaming Speakers: full level; hardware volume never
            // is): silence, or the audio as it is (--mute-passthrough).
            float db = 0, gain = 1.0f;
            bool comp = g_Compensate != 0 && !L.HwVolume, muted = g_Muted != 0;
            bool silence = muted && g_Set.MuteSilences;
            InterlockedExchange(&g_VolChanged, 0);
            if (comp && SUCCEEDED(L.Volume->GetMasterVolumeLevel(&db))) {
                gain = powf(10.0f, -db / 20.0f);
                if (gain > 1000.0f) gain = 1000.0f;      // at most +60 dB
                if (gain < 1.0f) gain = 1.0f;
            }
            if (muted) {
                gain = silence ? 0.0f : 1.0f;
            }
            if (comp != L.Compensating) {
                LOG("capture: %s software volume (%.1f dB)", comp ? "undoing" : "applying", db);
            }
            if (muted != L.Muted || silence != L.Silenced) {
                LOG("capture: the output is %s", !muted ? "unmuted" : silence ? "muted: sending silence" :
                    "muted: still sending the audio (the headset's own volume sets the level)");
            }
            L.Silenced = silence;
            if (gain != L.Gain) {
                // Audio rendered before the change still has the old level:
                // until a little after it, the smaller gain (a short dip, never
                // a clip).
                L.OldGain = L.Gain;
                L.HoldUntil = (uint64_t)g_VolChangedAt + GAIN_HOLD_MS * TICKS_PER_MS;
            }
            L.Compensating = comp;
            L.Muted = muted;
            L.Gain = gain;
        }

        for (;;) {
            UINT32 next = 0, frames = 0;
            BYTE *data = NULL;
            DWORD flags = 0;
            UINT64 qpc = 0;
            float gain;

            hr = L.Capture->GetNextPacketSize(&next);
            if (FAILED(hr) || !next) {
                break;
            }
            hr = L.Capture->GetBuffer(&data, &frames, &flags, NULL, &qpc);
            if (FAILED(hr)) {
                break;
            }
            if (!qpc || (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) {
                qpc = now;
            }
            gain = qpc < L.HoldUntil ? min(L.OldGain, L.Gain) : L.Gain;
            if (!active) {
                active = true;
                FifoBegin(g_Fifo, L.Rate);
                LOG("capture: audio started");
                runStart = now;
                runFrames = 0;
                nextDrift = now + DRIFT_REPORT_S * TICKS_PER_SEC;
                discont = 0;
            } else if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
                discont++;
                rDiscont++;
            }
            if (frames > rMaxPkt) {
                rMaxPkt = frames;
            }
            for (UINT32 done = 0; done < frames; ) {
                uint32_t n = min(frames - done, L.ConvFrames);
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || gain == 0.0f) {
                    memset(L.Conv, 0, (size_t)n * 4);
                } else {
                    Convert(&L, data + (size_t)done * L.BlockAlign, n, L.Conv, gain);
                }
                FifoPush(g_Fifo, L.Conv, n);
                done += n;
            }
            runFrames += frames;
            L.Capture->ReleaseBuffer(frames);
            pushed = true;
            lastData = now;
        }

        if (FAILED(hr)) {
            LOG("capture: loopback stream lost (0x%08lX), e.g. the endpoint was disabled or its format "
                "changed; reopening", hr);
            LoopbackClose(&L);
            open = false;
            first = true;
            if (active) {
                active = false;
                FifoEnd(g_Fifo);
                SetEvent(g_Wake);
            }
            lastData = now + REOPEN_MS * TICKS_PER_MS;
            continue;
        }
        if (active && !pushed && now - lastData >= PAUSE_MS * TICKS_PER_MS) {
            LOG("capture: audio stopped (nothing rendered for %u ms)", PAUSE_MS);
            active = false;
            FifoEnd(g_Fifo);
            SetEvent(g_Wake);
            continue;
        }
        if (active && now >= nextDrift && now > runStart) {
            // The endpoint's clock vs QPC, for clock-drift diagnosis.
            double secs = (double)(now - runStart) / TICKS_PER_SEC;
            LOG("capture: %.0f s of audio, endpoint clock %.1f Hz (nominal %lu)%s", secs,
                (double)runFrames / secs, L.Rate, discont ? ", with loopback glitches" : "");
            nextDrift = now + DRIFT_REPORT_S * TICKS_PER_SEC;
        }
        if (pushed) {
            SetEvent(g_Wake);
        }
    }

    if (active) {
        FifoEnd(g_Fifo);
        SetEvent(g_Wake);
    }
    LoopbackClose(&L);
    if (notify) {
        notify->UnregisterEndpointNotificationCallback(&g_DeviceCallback);
        notify->Release();
    }
    CancelWaitableTimer(timer);
    CloseHandle(timer);
    if (task) {
        AvRevertMmThreadCharacteristics(task);
    }
    CoUninitialize();
    return 0;
}

extern "C" bool
CaptureStart(const char *Selector, PCM_FIFO *Fifo, void *WakeEvent)
{
    LOOPBACK probe;

    g_Fifo = Fifo;
    g_Wake = (HANDLE)WakeEvent;
    strncpy(g_Selector, Selector ? Selector : "", sizeof(g_Selector) - 1);
    g_DeviceId[0] = 0;

    // Probe once here so the rate is known before Bluetooth configures the stream.
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(LoopbackOpen(&probe, true))) {
        return false;
    }
    LoopbackClose(&probe);

    g_StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_Thread = CreateThread(NULL, 0, CaptureThread, NULL, 0, NULL);
    return g_Thread != NULL;
}

extern "C" void
CaptureSetLinked(bool Linked)
{
    InterlockedExchange(&g_Linked, Linked ? 1 : 0);
}

extern "C" void
CaptureStop(void)
{
    if (g_Thread) {
        SetEvent(g_StopEvent);
        WaitForSingleObject(g_Thread, 5000);
        CloseHandle(g_Thread);
        g_Thread = NULL;
    }
    if (g_StopEvent) {
        CloseHandle(g_StopEvent);
        g_StopEvent = NULL;
    }
}

extern "C" uint32_t
CaptureRate(void)
{
    return (uint32_t)g_Rate;
}

extern "C" uint32_t
CaptureMixRate(void)
{
    return (uint32_t)g_MixRate;
}

extern "C" uint32_t
CaptureNativeRate(void)
{
    return NativeRate((uint32_t)g_MixRate);
}

extern "C" void
CaptureSetRate(uint32_t Rate)
{
    LONG want = Rate == CaptureNativeRate() ? 0 : (LONG)Rate;
    if (want != g_WantRate) {
        InterlockedExchange(&g_WantRate, want);
        SetEvent(g_Wake);
    }
}

extern "C" bool
CaptureRatePending(void)
{
    return g_OpenWant != g_WantRate;
}

extern "C" bool
CaptureRateFailed(uint32_t Rate)
{
    return Rate && (uint32_t)g_FailedRate == Rate;
}


extern "C" void
CaptureSetVolumeCallback(void (*Cb)(float Level))
{
    g_VolCb = Cb;
}

extern "C" float
CaptureGetVolume(void)
{
    LONG bits = g_CurVolBits;
    return bits == -1 ? -1.0f : BitsFloat(bits);
}

// ---------------------------------------------------------------------------
// Default output switching: while the headset is connected, the mirrored
// endpoint is Windows' default output (all three roles), so it behaves like
// the headset's own device. Windows has no public API for this; IPolicyConfig
// (undocumented, stable since Windows 7, what the Sound control panel uses) does it.

struct IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
static const CLSID CLSID_PolicyConfigClient =
    { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };
static const IID IID_IPolicyConfig =
    { 0xf8679f50, 0x850a, 0x41cf, { 0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8 } };

static const ERole g_Roles[3] = { eConsole, eMultimedia, eCommunications };
// Next to the exe (the working directory): the defaults to put back, one id
// per role, while the mirror is the default. Lets a later run recover after a kill.
#define SAVED_DEFAULT_FILE L"default-output.saved"
static WCHAR g_SavedDefault[3][512];   // what was default before we switched ("" = nothing saved)
static bool  g_Switched;

static bool
DefaultId(IMMDeviceEnumerator *En, ERole Role, WCHAR *Out, size_t Cap)
{
    IMMDevice *d = NULL;
    LPWSTR id = NULL;
    Out[0] = 0;
    if (SUCCEEDED(En->GetDefaultAudioEndpoint(eRender, Role, &d))) {
        if (SUCCEEDED(d->GetId(&id))) {
            wcsncpy(Out, id, Cap - 1);
            Out[Cap - 1] = 0;
            CoTaskMemFree(id);
        }
        d->Release();
    }
    return Out[0] != 0;
}

static void
NameOfId(IMMDeviceEnumerator *En, const WCHAR *Id, char *Out, int Cap)
{
    IMMDevice *d = NULL;
    Out[0] = 0;
    if (Id[0] && SUCCEEDED(En->GetDevice(Id, &d))) {
        FriendlyName(d, Out, Cap);
        d->Release();
    }
    if (!Out[0]) {
        strncpy(Out, "?", Cap);
    }
}

extern "C" void
CaptureSetAsDefault(bool On)
{
    IMMDeviceEnumerator *en = NULL;
    IPolicyConfig *pc = NULL;
    WCHAR mirror[512], cur[512];
    char name[256], prev[256];
    int i;

    wcsncpy(mirror, g_DeviceId, ARRAYSIZE(mirror) - 1);
    mirror[ARRAYSIZE(mirror) - 1] = 0;
    if (!g_Selector[0] || !mirror[0] || On == g_Switched) {
        return;                      // mirroring "the default output": nothing to switch
    }
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        return;
    }
    if (FAILED(CoCreateInstance(CLSID_PolicyConfigClient, NULL, CLSCTX_ALL, IID_IPolicyConfig, (void **)&pc))) {
        LOG("default output: can't switch it on this Windows (IPolicyConfig unavailable)");
        en->Release();
        return;
    }
    NameOfId(en, mirror, name, sizeof(name));
    if (On) {
        // A run that was killed before it could switch back left its saved
        // defaults in SAVED_DEFAULT_FILE: use them where the mirror is default now.
        WCHAR fromFile[3][512] = { { 0 } };
        FILE *f = _wfopen(SAVED_DEFAULT_FILE, L"r, ccs=UTF-8");
        if (f) {
            for (i = 0; i < 3 && fgetws(fromFile[i], 512, f); i++) {
                fromFile[i][wcscspn(fromFile[i], L"\r\n")] = 0;
            }
            fclose(f);
        }
        for (i = 0; i < 3; i++) {
            DefaultId(en, g_Roles[i], cur, ARRAYSIZE(cur));
            g_SavedDefault[i][0] = 0;
            if (wcscmp(cur, mirror) != 0) {
                wcscpy(g_SavedDefault[i], cur);
                pc->SetDefaultEndpoint(mirror, g_Roles[i]);
            } else if (fromFile[i][0] && wcscmp(fromFile[i], mirror) != 0) {
                wcscpy(g_SavedDefault[i], fromFile[i]);    // recovered from the killed run
            }
        }
        f = _wfopen(SAVED_DEFAULT_FILE, L"w, ccs=UTF-8");
        if (f) {
            for (i = 0; i < 3; i++) {
                fwprintf(f, L"%s\n", g_SavedDefault[i]);
            }
            fclose(f);
        }
        NameOfId(en, g_SavedDefault[0], prev, sizeof(prev));
        LOG("default output: \"%s\" while the headset is connected%s%s%s", name,
            g_SavedDefault[0][0] ? " (was \"" : " (already was)", g_SavedDefault[0][0] ? prev : "",
            g_SavedDefault[0][0] ? "\")" : "");
    } else {
        bool restored = false;
        for (i = 0; i < 3; i++) {
            // Only if it's still ours: don't undo a choice the user made meanwhile.
            if (g_SavedDefault[i][0] && DefaultId(en, g_Roles[i], cur, ARRAYSIZE(cur)) && !wcscmp(cur, mirror)) {
                restored |= SUCCEEDED(pc->SetDefaultEndpoint(g_SavedDefault[i], g_Roles[i]));
            }
            g_SavedDefault[i][0] = 0;
        }
        if (restored) {
            DefaultId(en, eConsole, cur, ARRAYSIZE(cur));
            NameOfId(en, cur, prev, sizeof(prev));
            LOG("default output: back to \"%s\"", prev);
        }
        _wremove(SAVED_DEFAULT_FILE);
    }
    g_Switched = On;
    pc->Release();
    en->Release();
}

extern "C" void
CaptureMuteModeChanged(void)
{
    InterlockedExchange(&g_VolChanged, 1);
}

extern "C" void
CaptureSetCompensation(bool On)
{
    InterlockedExchange(&g_Compensate, On ? 1 : 0);
}

extern "C" void
CaptureSetVolume(float Level)
{
    if (Level < 0) Level = 0;
    if (Level > 1) Level = 1;
    InterlockedExchange(&g_WantVolBits, FloatBits(Level));
    InterlockedExchange(&g_CurVolBits, FloatBits(Level));
    InterlockedExchange(&g_WantVolPending, 1);
}

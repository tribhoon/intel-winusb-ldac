// LdacSource: AAC-LC encoder on Windows' built-in Media Foundation AAC
// encoder MFT (CLSID_AACMFTEncoder: 44.1/48 kHz, 16-bit PCM in, raw AAC
// frames out, CBR 96/128/160/192 kbps). No licence or extra DLL needed.
//
// A2DP wraps each raw frame in LATM (source.c); this file only turns PCM
// into raw access units of 1024 samples. Runs on whichever thread calls it
// (the BTstack thread); that thread must have COM initialized (EngineMain).
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <stdlib.h>
#include <string.h>
#include "ldacsrc.h"

#define AAC_QUEUE 8

struct AAC_ENC {
    IMFTransform *Mft;
    uint32_t      Rate, Channels, Kbps;
    DWORD         OutCb;                 // output buffer size the MFT asks for
    uint64_t      InFrames;              // for sample times
    // Encoded frames waiting to be sent.
    uint8_t      *Q[AAC_QUEUE];
    uint32_t      QLen[AAC_QUEUE];
    uint32_t      QHead, QCount;
    uint32_t      Dropped;
};

static LONG g_MfStarted;

static bool
MfStart(void)
{
    if (InterlockedCompareExchange(&g_MfStarted, 1, 0) == 0) {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hr)) {
            LOG("AAC: MFStartup failed (0x%08lX)", hr);
            InterlockedExchange(&g_MfStarted, 0);
            return false;
        }
    }
    return true;
}

// The MF encoder's bitrates: 96, 128, 160 or 192 kbps.
extern "C" uint32_t
AacSnapKbps(uint32_t Kbps)
{
    return Kbps >= 192 ? 192 : Kbps >= 160 ? 160 : Kbps >= 128 ? 128 : 96;
}

extern "C" void
AacClose(AAC_ENC *E)
{
    if (!E) {
        return;
    }
    if (E->Mft) {
        E->Mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        E->Mft->Release();
    }
    for (int i = 0; i < AAC_QUEUE; i++) {
        free(E->Q[i]);
    }
    free(E);
}

extern "C" AAC_ENC *
AacOpen(uint32_t Rate, uint32_t Kbps)
{
    AAC_ENC *e;
    IMFMediaType *out = NULL, *in = NULL;
    MFT_OUTPUT_STREAM_INFO osi = {};
    HRESULT hr;

    if ((Rate != 44100 && Rate != 48000) || !MfStart()) {
        return NULL;
    }
    e = (AAC_ENC *)calloc(1, sizeof(*e));
    if (!e) {
        return NULL;
    }
    e->Rate = Rate;
    e->Channels = 2;
    e->Kbps = AacSnapKbps(Kbps);
    hr = CoCreateInstance(CLSID_AACMFTEncoder, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&e->Mft));
    if (FAILED(hr)) {
        LOG("AAC: Windows' AAC encoder isn't available (0x%08lX; an N edition without the Media Feature Pack?)", hr);
        free(e);
        return NULL;
    }
    // Output first, then input (the encoder's rule).
    hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr)) {
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, Rate);
        out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, e->Kbps * 1000 / 8);
        out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);                     // raw access units
        out->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29); // AAC LC, level 2
        hr = e->Mft->SetOutputType(0, out, 0);
        out->Release();
    }
    if (SUCCEEDED(hr)) {
        hr = MFCreateMediaType(&in);
    }
    if (SUCCEEDED(hr)) {
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, Rate);
        in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, Rate * 4);
        hr = e->Mft->SetInputType(0, in, 0);
        in->Release();
    }
    if (SUCCEEDED(hr)) {
        hr = e->Mft->GetOutputStreamInfo(0, &osi);
    }
    if (SUCCEEDED(hr)) {
        e->OutCb = osi.cbSize ? osi.cbSize : 8192;
        e->Mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        e->Mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        for (int i = 0; i < AAC_QUEUE && SUCCEEDED(hr); i++) {
            e->Q[i] = (uint8_t *)malloc(AAC_MAX_FRAME);
            hr = e->Q[i] ? S_OK : E_OUTOFMEMORY;
        }
    }
    if (FAILED(hr)) {
        LOG("AAC: setting up the encoder for %lu Hz, %lu kbps failed (0x%08lX)", Rate, e->Kbps, hr);
        AacClose(e);
        return NULL;
    }
    return e;
}

extern "C" uint32_t
AacKbps(AAC_ENC *E)
{
    return E ? E->Kbps : 0;
}

// Collects whatever the MFT has ready into the queue.
static bool
Drain(AAC_ENC *E)
{
    for (;;) {
        IMFSample *s = NULL;
        IMFMediaBuffer *b = NULL;
        MFT_OUTPUT_DATA_BUFFER ob = {};
        DWORD status = 0;
        HRESULT hr;

        if (FAILED(MFCreateSample(&s)) || FAILED(MFCreateMemoryBuffer(E->OutCb, &b))) {
            if (s) s->Release();
            return false;
        }
        s->AddBuffer(b);
        ob.pSample = s;
        hr = E->Mft->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) {
            ob.pEvents->Release();
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            b->Release();
            s->Release();
            return true;
        }
        if (FAILED(hr)) {
            LOG("AAC: ProcessOutput failed (0x%08lX)", hr);
            b->Release();
            s->Release();
            return false;
        }
        {
            IMFMediaBuffer *cb = NULL;
            BYTE *p = NULL;
            DWORD len = 0;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&cb)) && SUCCEEDED(cb->Lock(&p, NULL, &len))) {
                if (len && len <= AAC_MAX_FRAME) {
                    if (E->QCount == AAC_QUEUE) {
                        // The sender fell far behind: drop the oldest.
                        E->QHead = (E->QHead + 1) % AAC_QUEUE;
                        E->QCount--;
                        E->Dropped++;
                    }
                    uint32_t slot = (E->QHead + E->QCount) % AAC_QUEUE;
                    memcpy(E->Q[slot], p, len);
                    E->QLen[slot] = len;
                    E->QCount++;
                } else if (len) {
                    LOG("AAC: %lu-byte frame is too big, dropped", len);
                    E->Dropped++;
                }
                cb->Unlock();
            }
            if (cb) cb->Release();
        }
        b->Release();
        s->Release();
    }
}

// Feeds Frames stereo S16 frames.
extern "C" bool
AacPut(AAC_ENC *E, const int16_t *Pcm, uint32_t Frames)
{
    IMFSample *s = NULL;
    IMFMediaBuffer *b = NULL;
    BYTE *p = NULL;
    DWORD bytes = Frames * 4;
    HRESULT hr;

    hr = MFCreateMemoryBuffer(bytes, &b);
    if (SUCCEEDED(hr)) {
        hr = b->Lock(&p, NULL, NULL);
    }
    if (SUCCEEDED(hr)) {
        memcpy(p, Pcm, bytes);
        b->Unlock();
        b->SetCurrentLength(bytes);
        hr = MFCreateSample(&s);
    }
    if (SUCCEEDED(hr)) {
        s->AddBuffer(b);
        s->SetSampleTime((LONGLONG)(E->InFrames * 10000000ULL / E->Rate));
        s->SetSampleDuration((LONGLONG)((uint64_t)Frames * 10000000ULL / E->Rate));
        hr = E->Mft->ProcessInput(0, s, 0);
        if (hr == MF_E_NOTACCEPTING) {
            Drain(E);
            hr = E->Mft->ProcessInput(0, s, 0);
        }
    }
    if (s) s->Release();
    if (b) b->Release();
    if (FAILED(hr)) {
        LOG("AAC: ProcessInput failed (0x%08lX)", hr);
        return false;
    }
    E->InFrames += Frames;
    return Drain(E);
}

// Takes the oldest encoded frame: its length, 0 if none is ready.
extern "C" uint32_t
AacGet(AAC_ENC *E, uint8_t *Out, uint32_t Cap)
{
    uint32_t len;
    if (!E || !E->QCount) {
        return 0;
    }
    len = E->QLen[E->QHead];
    if (len > Cap) {
        len = 0;
    } else {
        memcpy(Out, E->Q[E->QHead], len);
    }
    E->QHead = (E->QHead + 1) % AAC_QUEUE;
    E->QCount--;
    return len;
}

extern "C" bool
AacHaveOutput(AAC_ENC *E)
{
    return E && E->QCount != 0;
}

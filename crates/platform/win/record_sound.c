// The sound of screen recordings on Windows: what the speakers play (WASAPI loopback) and the
// microphone, placed on one time line and mixed.
#define COBJMACROS
#include "record_sound.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

#define RING (SOUND_RATE * 4)
#define SLACK (SOUND_RATE / 50)

static const GUID ENUMERATOR_CLASS = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID ENUMERATOR_ID = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID CLIENT_ID = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID CAPTURE_ID = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };

typedef struct {
    IAudioClient *client;
    IAudioCaptureClient *capture;
    int64_t end; // frames up to here are known
    int16_t ring[RING * 2];
} Source;

struct Sound {
    Source *sources[2];
    int64_t start_100ns, at;
};

static void source_close(Source *s) {
    if (!s) return;
    if (s->client) IAudioClient_Stop(s->client);
    if (s->capture) IAudioCaptureClient_Release(s->capture);
    if (s->client) IAudioClient_Release(s->client);
    free(s);
}

static Source *source_open(IMMDeviceEnumerator *all, bool speakers) {
    Source *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    IMMDevice *device = NULL;
    WAVEFORMATEX f = { WAVE_FORMAT_PCM, 2, SOUND_RATE, SOUND_RATE * 4, 4, 16, 0 };
    DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (speakers) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, speakers ? eRender : eCapture, eConsole, &device);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(device, &CLIENT_ID, CLSCTX_ALL, NULL, (void **)&s->client);
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(s->client, AUDCLNT_SHAREMODE_SHARED, flags, 10000000, 0, &f, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(s->client, &CAPTURE_ID, (void **)&s->capture);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(s->client);
    if (device) IMMDevice_Release(device);
    if (SUCCEEDED(hr)) return s;
    source_close(s);
    return NULL;
}

Sound *sound_open(uint32_t *flags) {
    uint32_t wanted = *flags;
    *flags = 0;
    if (!wanted) return NULL;
    Sound *s = calloc(1, sizeof *s);
    IMMDeviceEnumerator *all = NULL;
    if (!s || FAILED(CoCreateInstance(&ENUMERATOR_CLASS, NULL, CLSCTX_ALL, &ENUMERATOR_ID, (void **)&all))) {
        free(s);
        return NULL;
    }
    if ((wanted & SOUND_COMPUTER) && (s->sources[0] = source_open(all, true))) *flags |= SOUND_COMPUTER;
    if ((wanted & SOUND_MICROPHONE) && (s->sources[1] = source_open(all, false))) *flags |= SOUND_MICROPHONE;
    IMMDeviceEnumerator_Release(all);
    if (*flags) return s;
    free(s);
    return NULL;
}

void sound_start(Sound *s, int64_t start, int64_t freq) {
    if (s) s->start_100ns = (int64_t)((double)start * 1e7 / (double)freq);
}

static void put(Source *s, int64_t at, const int16_t *frames, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        int16_t *d = s->ring + ((at + i) % RING) * 2;
        d[0] = frames ? frames[i * 2] : 0;
        d[1] = frames ? frames[i * 2 + 1] : 0;
    }
    s->end = at + n;
}

static void source_read(Source *s, int64_t start_100ns, int64_t from) {
    UINT32 waiting = 0;
    while (SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(s->capture, &waiting)) && waiting) {
        BYTE *data = NULL;
        UINT32 n = 0;
        DWORD flags = 0;
        UINT64 when = 0;
        if (IAudioCaptureClient_GetBuffer(s->capture, &data, &n, &flags, NULL, &when) != S_OK) break;
        int64_t at = ((int64_t)when - start_100ns) * SOUND_RATE / 10000000, skip = 0;
        if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) at = s->end;
        // Small differences are jitter in the time stamps. Speakers that play nothing send
        // nothing, which leaves a gap.
        if (at > s->end + SLACK) {
            if (at - s->end < RING) put(s, s->end, NULL, at - s->end);
            else { memset(s->ring, 0, sizeof s->ring); s->end = at; }
        } else if (at < s->end - SLACK) {
            skip = s->end - at < (int64_t)n ? s->end - at : (int64_t)n;
        }
        const int16_t *frames = (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? NULL : (const int16_t *)data;
        // Never run over what has not been taken yet.
        int64_t left = (int64_t)n - skip, room = from + RING - s->end;
        if (left > room) left = room > 0 ? room : 0;
        if (left > 0) put(s, s->end, frames ? frames + skip * 2 : NULL, left);
        IAudioCaptureClient_ReleaseBuffer(s->capture, n);
    }
}

void sound_read(Sound *s) {
    for (int i = 0; i < 2; i++)
        if (s->sources[i]) source_read(s->sources[i], s->start_100ns, s->at);
}

int64_t sound_position(const Sound *s) { return s->at; }

void sound_take(Sound *s, int16_t *out, uint32_t n) {
    for (int i = 0; i < 2; i++) {
        Source *c = s->sources[i];
        if (c && c->end < s->at + n) put(c, c->end, NULL, s->at + n - c->end);
    }
    for (int64_t i = 0; i < (int64_t)n * 2; i++) {
        int mix = 0;
        for (int k = 0; k < 2; k++)
            if (s->sources[k]) mix += s->sources[k]->ring[((s->at * 2) + i) % (RING * 2)];
        out[i] = (int16_t)(mix > 32767 ? 32767 : mix < -32768 ? -32768 : mix);
    }
    s->at += n;
}

void sound_close(Sound *s) {
    if (!s) return;
    source_close(s->sources[0]);
    source_close(s->sources[1]);
    free(s);
}

// MP4 (H.264) screen recording on Windows with the system's own encoder, Media Foundation.
// A thread copies the area with GDI, converts it to NV12 and hands it to an IMFSinkWriter.
//
// Media Foundation is loaded at run time: Windows N editions do not ship it, and linking its DLLs
// would stop the whole app from starting there.
#define COBJMACROS
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include "record_sound.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#define RECORD_NO_MEDIA_FOUNDATION 1
#define RECORD_BUSY 2
#define RECORD_LACKS_SOUND 16 // plus the sounds that could not be opened
#define SECOND_100NS 10000000LL

typedef struct {
    HRESULT (WINAPI *Startup)(ULONG, DWORD);
    HRESULT (WINAPI *Shutdown)(void);
    HRESULT (WINAPI *CreateAttributes)(IMFAttributes **, UINT32);
    HRESULT (WINAPI *CreateMediaType)(IMFMediaType **);
    HRESULT (WINAPI *CreateSample)(IMFSample **);
    HRESULT (WINAPI *CreateMemoryBuffer)(DWORD, IMFMediaBuffer **);
    HRESULT (WINAPI *CreateSinkWriterFromURL)(LPCWSTR, IMFByteStream *, IMFAttributes *, IMFSinkWriter **);
} MfApi;

typedef struct {
    MfApi mf;
    wchar_t path[1024];
    int x, y, w, h;   // recorded area in physical screen pixels
    int out_w, out_h; // video size, both even
    uint32_t fps, bitrate;
    uint32_t audio;   // SOUND_* wanted, then the ones that opened
    HANDLE ready, stop, thread;
    HRESULT hr;
} Recorder;

typedef struct {
    HDC screen, mem;
    HBITMAP bitmap;
    HGDIOBJ previous;
    uint8_t *bgrx;
} Canvas;

static Recorder g_rec;

static bool load_media_foundation(MfApi *mf) {
    HMODULE plat = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!plat || !rw) return false;
    mf->Startup = (void *)GetProcAddress(plat, "MFStartup");
    mf->Shutdown = (void *)GetProcAddress(plat, "MFShutdown");
    mf->CreateAttributes = (void *)GetProcAddress(plat, "MFCreateAttributes");
    mf->CreateMediaType = (void *)GetProcAddress(plat, "MFCreateMediaType");
    mf->CreateSample = (void *)GetProcAddress(plat, "MFCreateSample");
    mf->CreateMemoryBuffer = (void *)GetProcAddress(plat, "MFCreateMemoryBuffer");
    mf->CreateSinkWriterFromURL = (void *)GetProcAddress(rw, "MFCreateSinkWriterFromURL");
    return mf->Startup && mf->Shutdown && mf->CreateAttributes && mf->CreateMediaType
        && mf->CreateSample && mf->CreateMemoryBuffer && mf->CreateSinkWriterFromURL;
}

static UINT64 pair64(UINT32 high, UINT32 low) { return ((UINT64)high << 32) | low; }

static HRESULT video_type(const Recorder *r, const GUID *format, IMFMediaType **out) {
    IMFMediaType *t = NULL;
    HRESULT hr = r->mf.CreateMediaType(&t);
    if (FAILED(hr)) return hr;
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, format);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, pair64((UINT32)r->out_w, (UINT32)r->out_h));
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, pair64(r->fps, 1));
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_PIXEL_ASPECT_RATIO, pair64(1, 1));
    // Without these, players guess the colour matrix from the video size.
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (FAILED(hr)) {
        IMFMediaType_Release(t);
        return hr;
    }
    *out = t;
    return S_OK;
}

static HRESULT sound_type(const Recorder *r, const GUID *format, UINT32 bytes_per_second, IMFMediaType **out) {
    IMFMediaType *t = NULL;
    HRESULT hr = r->mf.CreateMediaType(&t);
    if (FAILED(hr)) return hr;
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, format);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, SOUND_RATE);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, bytes_per_second);
    if (SUCCEEDED(hr) && format == &MFAudioFormat_PCM) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    if (FAILED(hr)) {
        IMFMediaType_Release(t);
        return hr;
    }
    *out = t;
    return S_OK;
}

static HRESULT add_sound(const Recorder *r, IMFSinkWriter *writer, DWORD *stream) {
    IMFMediaType *aac = NULL, *pcm = NULL;
    HRESULT hr = sound_type(r, &MFAudioFormat_AAC, 20000, &aac); // 160 kbit/s
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(writer, aac, stream);
    if (SUCCEEDED(hr)) hr = sound_type(r, &MFAudioFormat_PCM, SOUND_RATE * 4, &pcm);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(writer, *stream, pcm, NULL);
    if (pcm) IMFMediaType_Release(pcm);
    if (aac) IMFMediaType_Release(aac);
    return hr;
}

static HRESULT open_writer(const Recorder *r, bool hardware, IMFSinkWriter **out, DWORD *stream, DWORD *sound_stream) {
    IMFAttributes *attrs = NULL;
    IMFSinkWriter *writer = NULL;
    IMFMediaType *h264 = NULL, *nv12 = NULL;
    HRESULT hr = r->mf.CreateAttributes(&attrs, 1);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(attrs, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware);
    if (SUCCEEDED(hr)) hr = r->mf.CreateSinkWriterFromURL(r->path, NULL, attrs, &writer);
    if (SUCCEEDED(hr)) hr = video_type(r, &MFVideoFormat_H264, &h264);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(h264, &MF_MT_AVG_BITRATE, r->bitrate);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(h264, &MF_MT_MPEG2_PROFILE, 100); // High
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(writer, h264, stream);
    if (SUCCEEDED(hr)) hr = video_type(r, &MFVideoFormat_NV12, &nv12);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(writer, *stream, nv12, NULL);
    if (SUCCEEDED(hr) && r->audio) hr = add_sound(r, writer, sound_stream);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_BeginWriting(writer);
    if (nv12) IMFMediaType_Release(nv12);
    if (h264) IMFMediaType_Release(h264);
    if (attrs) IMFAttributes_Release(attrs);
    if (FAILED(hr)) {
        if (writer) IMFSinkWriter_Release(writer);
        return hr;
    }
    *out = writer;
    return S_OK;
}

static void canvas_close(Canvas *c) {
    if (c->previous) SelectObject(c->mem, c->previous);
    if (c->bitmap) DeleteObject(c->bitmap);
    if (c->mem) DeleteDC(c->mem);
    if (c->screen) ReleaseDC(NULL, c->screen);
    memset(c, 0, sizeof(*c));
}

static bool canvas_open(Canvas *c, int w, int h) {
    memset(c, 0, sizeof(*c));
    c->screen = GetDC(NULL);
    c->mem = c->screen ? CreateCompatibleDC(c->screen) : NULL;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    if (c->mem) c->bitmap = CreateDIBSection(c->mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!c->bitmap) {
        canvas_close(c);
        return false;
    }
    c->bgrx = bits;
    c->previous = SelectObject(c->mem, c->bitmap);
    SetStretchBltMode(c->mem, HALFTONE);
    SetBrushOrgEx(c->mem, 0, 0, NULL);
    return true;
}

// Screen copies leave the pointer out.
static void draw_pointer(const Canvas *c, const Recorder *r) {
    CURSORINFO ci;
    memset(&ci, 0, sizeof(ci));
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    ICONINFO info;
    if (!GetIconInfo(ci.hCursor, &info)) return;
    BITMAP bm;
    memset(&bm, 0, sizeof(bm));
    GetObjectW(info.hbmColor ? info.hbmColor : info.hbmMask, sizeof(bm), &bm);
    // A pointer without a colour bitmap stacks its two masks in one of double height.
    int ph = info.hbmColor ? bm.bmHeight : bm.bmHeight / 2;
    int px = ci.ptScreenPos.x - r->x - (int)info.xHotspot;
    int py = ci.ptScreenPos.y - r->y - (int)info.yHotspot;
    DrawIconEx(c->mem, MulDiv(px, r->out_w, r->w), MulDiv(py, r->out_h, r->h), ci.hCursor,
               MulDiv(bm.bmWidth, r->out_w, r->w), MulDiv(ph, r->out_h, r->h), 0, NULL, DI_NORMAL);
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.hbmMask) DeleteObject(info.hbmMask);
}

static bool canvas_grab(const Canvas *c, const Recorder *r) {
    BOOL ok;
    if (r->w == r->out_w && r->h == r->out_h) {
        ok = BitBlt(c->mem, 0, 0, r->w, r->h, c->screen, r->x, r->y, SRCCOPY | CAPTUREBLT);
    } else {
        ok = StretchBlt(c->mem, 0, 0, r->out_w, r->out_h, c->screen, r->x, r->y, r->w, r->h, SRCCOPY | CAPTUREBLT);
    }
    if (ok) draw_pointer(c, r);
    GdiFlush();
    return ok;
}

// BT.709 limited range, chroma averaged over 2x2 pixels. `w` and `h` are even.
static void bgrx_to_nv12(const uint8_t *restrict src, uint8_t *restrict dst, int w, int h) {
    for (int y = 0; y < h; y++) {
        const uint8_t *p = src + (size_t)y * (size_t)w * 4;
        uint8_t *luma = dst + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            luma[x] = (uint8_t)(16 + ((16 * p[x * 4] + 157 * p[x * 4 + 1] + 47 * p[x * 4 + 2] + 128) >> 8));
        }
    }
    uint8_t *chroma = dst + (size_t)w * (size_t)h;
    for (int y = 0; y < h; y += 2) {
        const uint8_t *a = src + (size_t)y * (size_t)w * 4;
        const uint8_t *b = a + (size_t)w * 4;
        uint8_t *uv = chroma + (size_t)(y / 2) * (size_t)w;
        for (int x = 0; x < w; x += 2) {
            const int o = x * 4;
            int bl = a[o] + a[o + 4] + b[o] + b[o + 4];
            int gr = a[o + 1] + a[o + 5] + b[o + 1] + b[o + 5];
            int rd = a[o + 2] + a[o + 6] + b[o + 2] + b[o + 6];
            uv[x] = (uint8_t)(128 + ((112 * bl - 86 * gr - 26 * rd + 512) >> 10));
            uv[x + 1] = (uint8_t)(128 + ((112 * rd - 102 * gr - 10 * bl + 512) >> 10));
        }
    }
}

static HRESULT write_frame(const Recorder *r, IMFSinkWriter *writer, DWORD stream, const Canvas *c, int64_t slot) {
    IMFMediaBuffer *buffer = NULL;
    IMFSample *sample = NULL;
    BYTE *data = NULL;
    DWORD bytes = (DWORD)((size_t)r->out_w * (size_t)r->out_h * 3 / 2);
    HRESULT hr = r->mf.CreateMemoryBuffer(bytes, &buffer);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buffer, &data, NULL, NULL);
    if (SUCCEEDED(hr)) {
        bgrx_to_nv12(c->bgrx, data, r->out_w, r->out_h);
        IMFMediaBuffer_Unlock(buffer);
        hr = IMFMediaBuffer_SetCurrentLength(buffer, bytes);
    }
    int64_t at = slot * SECOND_100NS / r->fps;
    if (SUCCEEDED(hr)) hr = r->mf.CreateSample(&sample);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(sample, buffer);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(sample, at);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(sample, (slot + 1) * SECOND_100NS / r->fps - at);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_WriteSample(writer, stream, sample);
    if (sample) IMFSample_Release(sample);
    if (buffer) IMFMediaBuffer_Release(buffer);
    return hr;
}

// Writes the sound up to `end`, counted in sound frames from the start of the video.
static HRESULT write_sound(const Recorder *r, IMFSinkWriter *writer, DWORD stream, Sound *sound, int64_t end) {
    HRESULT hr = S_OK;
    while (SUCCEEDED(hr) && sound_position(sound) < end) {
        int64_t from = sound_position(sound), n = end - from < SOUND_RATE / 10 ? end - from : SOUND_RATE / 10;
        IMFMediaBuffer *buffer = NULL;
        IMFSample *sample = NULL;
        BYTE *data = NULL;
        hr = r->mf.CreateMemoryBuffer((DWORD)n * 4, &buffer);
        if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buffer, &data, NULL, NULL);
        if (SUCCEEDED(hr)) {
            sound_take(sound, (int16_t *)data, (uint32_t)n);
            IMFMediaBuffer_Unlock(buffer);
            hr = IMFMediaBuffer_SetCurrentLength(buffer, (DWORD)n * 4);
        }
        int64_t at = from * SECOND_100NS / SOUND_RATE;
        if (SUCCEEDED(hr)) hr = r->mf.CreateSample(&sample);
        if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(sample, buffer);
        if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(sample, at);
        if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(sample, (from + n) * SECOND_100NS / SOUND_RATE - at);
        if (SUCCEEDED(hr)) hr = IMFSinkWriter_WriteSample(writer, stream, sample);
        if (sample) IMFSample_Release(sample);
        if (buffer) IMFMediaBuffer_Release(buffer);
    }
    return hr;
}

// Writes frames at the wanted rate until asked to stop. A frame that takes too long skips the ones
// it ran over, so the video keeps real time.
static HRESULT record_frames(const Recorder *r, IMFSinkWriter *writer, DWORD stream, const Canvas *c, Sound *sound, DWORD sound_stream) {
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    if (!timer) return HRESULT_FROM_WIN32(GetLastError());
    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    sound_start(sound, start.QuadPart, freq.QuadPart);
    HRESULT hr = S_OK;
    int64_t slot = 0;
    for (;;) {
        // A locked screen or a permission prompt refuses copies; the last picture stands in.
        canvas_grab(c, r);
        hr = write_frame(r, writer, stream, c, slot);
        if (FAILED(hr)) break;
        QueryPerformanceCounter(&now);
        int64_t ticks = now.QuadPart - start.QuadPart;
        if (sound) {
            sound_read(sound);
            // Devices hand their sound over a little late.
            hr = write_sound(r, writer, sound_stream, sound, ticks * SOUND_RATE / freq.QuadPart - SOUND_RATE / 5);
            if (FAILED(hr)) break;
        }
        int64_t current = ticks * r->fps / freq.QuadPart;
        slot = (current > slot ? current : slot) + 1;
        LARGE_INTEGER due;
        due.QuadPart = ticks * (SECOND_100NS / 1000) / (freq.QuadPart / 1000) - slot * SECOND_100NS / r->fps;
        if (due.QuadPart > -1) due.QuadPart = -1; // negative is relative
        SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        HANDLE waits[2] = { r->stop, timer };
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) break;
    }
    if (sound && SUCCEEDED(hr)) {
        QueryPerformanceCounter(&now);
        Sleep(60);
        sound_read(sound);
        hr = write_sound(r, writer, sound_stream, sound, (now.QuadPart - start.QuadPart) * SOUND_RATE / freq.QuadPart);
    }
    CloseHandle(timer);
    return hr;
}

static DWORD WINAPI record_thread(LPVOID param) {
    Recorder *r = param;
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = r->mf.Startup(MF_VERSION, MFSTARTUP_FULL);
    bool started = SUCCEEDED(hr);
    IMFSinkWriter *writer = NULL;
    DWORD stream = 0, sound_stream = 0;
    Canvas canvas = { 0 };
    if (SUCCEEDED(hr) && !canvas_open(&canvas, r->out_w, r->out_h)) hr = E_OUTOFMEMORY;
    Sound *sound = SUCCEEDED(hr) ? sound_open(&r->audio) : NULL;
    if (SUCCEEDED(hr)) {
        hr = open_writer(r, true, &writer, &stream, &sound_stream);
        // Some graphics drivers refuse small or odd sizes that the software encoder takes.
        if (FAILED(hr)) hr = open_writer(r, false, &writer, &stream, &sound_stream);
    }
    r->hr = hr;
    SetEvent(r->ready);
    if (SUCCEEDED(hr)) {
        hr = record_frames(r, writer, stream, &canvas, sound, sound_stream);
        HRESULT closed = IMFSinkWriter_Finalize(writer);
        r->hr = FAILED(hr) ? hr : closed;
        IMFSinkWriter_Release(writer);
    } else {
        DeleteFileW(r->path);
    }
    sound_close(sound);
    canvas_close(&canvas);
    if (started) r->mf.Shutdown();
    if (SUCCEEDED(com)) CoUninitialize();
    return 0;
}

static void recorder_reset(void) {
    if (g_rec.thread) CloseHandle(g_rec.thread);
    if (g_rec.ready) CloseHandle(g_rec.ready);
    if (g_rec.stop) CloseHandle(g_rec.stop);
    memset(&g_rec, 0, sizeof(g_rec));
}

// Starts recording an area given in physical pixels. Returns 0 once frames are being written,
// RECORD_* above, or a failed HRESULT. `audio` takes SOUND_* flags.
int32_t anyshot_os_record_start(const char *path, int32_t x, int32_t y, uint32_t w, uint32_t h,
                                uint32_t out_w, uint32_t out_h, uint32_t fps, uint32_t bitrate, uint32_t audio) {
    if (g_rec.thread) return RECORD_BUSY;
    if (!path || !w || !h || out_w < 2 || out_h < 2 || !fps) return E_INVALIDARG;
    if (!load_media_foundation(&g_rec.mf)) return RECORD_NO_MEDIA_FOUNDATION;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, g_rec.path, 1024)) return E_INVALIDARG;
    for (wchar_t *p = g_rec.path; *p; p++) if (*p == L'/') *p = L'\\';
    g_rec.x = x;
    g_rec.y = y;
    g_rec.w = (int)w;
    g_rec.h = (int)h;
    g_rec.out_w = (int)(out_w & ~1u);
    g_rec.out_h = (int)(out_h & ~1u);
    g_rec.fps = fps;
    g_rec.bitrate = bitrate;
    g_rec.audio = audio;
    g_rec.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_rec.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_rec.ready && g_rec.stop) g_rec.thread = CreateThread(NULL, 0, record_thread, &g_rec, 0, NULL);
    if (!g_rec.thread) {
        recorder_reset();
        return E_OUTOFMEMORY;
    }
    WaitForSingleObject(g_rec.ready, INFINITE);
    if (FAILED(g_rec.hr)) {
        HRESULT hr = g_rec.hr;
        WaitForSingleObject(g_rec.thread, INFINITE);
        recorder_reset();
        return hr;
    }
    uint32_t missing = audio & ~g_rec.audio;
    return missing ? (int32_t)(RECORD_LACKS_SOUND + missing) : 0;
}

// Ends the recording and waits for the file to be complete. Returns 0 or a failed HRESULT.
int32_t anyshot_os_record_stop(void) {
    if (!g_rec.thread) return 0;
    SetEvent(g_rec.stop);
    WaitForSingleObject(g_rec.thread, INFINITE);
    HRESULT hr = g_rec.hr;
    recorder_reset();
    return FAILED(hr) ? hr : 0;
}

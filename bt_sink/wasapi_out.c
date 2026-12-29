#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <propsys.h>
#include <propidl.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "wasapi_out.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

/* PKEY_Device_FriendlyName defined directly to avoid MinGW64 linker mismatches */
static const PROPERTYKEY MY_PKEY_Device_FriendlyName = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } },
    14
};

#define RING_FRAMES 16384  /* Power of two (~341 ms at 48 kHz) */
#define RING_MASK   (RING_FRAMES - 1)

/* Cutlat Named Pipe PCM Bridge packet header (16 bytes, little-endian) */
#define CBTP_FLAG_AUDIO 0
#define CBTP_FLAG_RESET 1

typedef struct {
    char     magic[4];    /* "CBTP" */
    uint32_t sample_rate; /* 44100 or 48000 */
    uint32_t frame_count; /* stereo float32 frames following */
    uint32_t flags;       /* 0=audio, 1=reset/pause */
} cbtp_header_t;

typedef enum {
    OUT_FMT_FLOAT32 = 0,
    OUT_FMT_INT24IN32,
    OUT_FMT_INT16
} out_sample_fmt_t;

static float            g_ring[RING_FRAMES * 2];
static uint32_t         g_read_idx  = 0;
static uint32_t         g_write_idx = 0;
static uint32_t         g_buffer_ms = 15;
static uint32_t         g_prebuf_frames  = 720;   /* ~15 ms initial jitter buffer */
static uint32_t         g_max_buf_frames = 2880;  /* ~60 ms drift cap */
static int              g_primed = 0;
static int              g_exclusive = 0;
static out_sample_fmt_t g_out_fmt = OUT_FMT_FLOAT32;
static char             g_target_device[256] = "";

/* Named Pipe bridge state */
static char             g_pipe_name[256] = "";
static HANDLE           g_pipe_handle = INVALID_HANDLE_VALUE;
static float            g_pipe_scratch[8192];

static CRITICAL_SECTION g_lock;
static int              g_lock_init = 0;
static HANDLE           g_event  = NULL;
static HANDLE           g_thread = NULL;
static volatile LONG    g_running = 0;

static IMMDeviceEnumerator *g_enum   = NULL;
static IMMDevice           *g_device = NULL;
static IAudioClient        *g_client = NULL;
static IAudioRenderClient  *g_render = NULL;
static UINT32               g_buf_frames = 0;
static uint32_t             g_sample_rate = 0;

static int contains_ci(const char *haystack, const char *needle) {
    if (!needle || !needle[0]) return 1;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void get_device_name(IMMDevice *dev, char *buf, size_t cap) {
    snprintf(buf, cap, "(unknown)");
    IPropertyStore *props = NULL;
    if (FAILED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &props)) || !props) return;

    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(IPropertyStore_GetValue(props, &MY_PKEY_Device_FriendlyName, &var))) {
        if (var.vt == VT_LPWSTR && var.pwszVal) {
            WideCharToMultiByte(CP_UTF8, 0, var.pwszVal, -1, buf, (int)cap, NULL, NULL);
        }
        PropVariantClear(&var);
    }
    IPropertyStore_Release(props);
}

void wasapi_out_set_device(const char *name_substr) {
    if (!name_substr) {
        g_target_device[0] = '\0';
        return;
    }
    snprintf(g_target_device, sizeof(g_target_device), "%s", name_substr);
}

void wasapi_out_set_buffer_ms(uint32_t ms) {
    if (ms < 5) ms = 5;
    if (ms > 120) ms = 120;
    g_buffer_ms = ms;
}

void wasapi_out_set_exclusive(int enable) {
    g_exclusive = enable ? 1 : 0;
}

void wasapi_out_set_pipe(const char *pipe_name) {
    if (!pipe_name || !pipe_name[0]) {
        g_pipe_name[0] = '\0';
        return;
    }
    if (strncmp(pipe_name, "\\\\.\\pipe\\", 9) == 0) {
        snprintf(g_pipe_name, sizeof(g_pipe_name), "%s", pipe_name);
    } else {
        snprintf(g_pipe_name, sizeof(g_pipe_name), "\\\\.\\pipe\\%s", pipe_name);
    }
}

/* --- Named Pipe Bridge Helpers --- */

static int pipe_ensure_connected(void) {
    if (g_pipe_handle != INVALID_HANDLE_VALUE) return 1;
    if (!g_pipe_name[0]) return 0;

    g_pipe_handle = CreateFileA(
        g_pipe_name,
        GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        0,
        NULL
    );
    return (g_pipe_handle != INVALID_HANDLE_VALUE) ? 1 : 0;
}

static void pipe_write_all(const void *buf, DWORD len) {
    if (!pipe_ensure_connected()) return;
    const uint8_t *p = (const uint8_t *)buf;
    DWORD remaining = len;
    while (remaining > 0) {
        DWORD written = 0;
        if (!WriteFile(g_pipe_handle, p, remaining, &written, NULL) || written == 0) {
            CloseHandle(g_pipe_handle);
            g_pipe_handle = INVALID_HANDLE_VALUE;
            return;
        }
        p += written;
        remaining -= written;
    }
}

static void pipe_send_f32(const float *interleaved_lr, size_t frames, uint32_t flags) {
    if (!g_pipe_name[0]) return;
    cbtp_header_t hdr;
    hdr.magic[0] = 'C';
    hdr.magic[1] = 'B';
    hdr.magic[2] = 'T';
    hdr.magic[3] = 'P';
    hdr.sample_rate = (g_sample_rate > 0) ? g_sample_rate : 48000;
    hdr.frame_count = (uint32_t)frames;
    hdr.flags       = flags;

    pipe_write_all(&hdr, (DWORD)sizeof(hdr));
    if (frames > 0 && interleaved_lr) {
        pipe_write_all(interleaved_lr, (DWORD)(frames * 2 * sizeof(float)));
    }
}

void wasapi_out_list_devices(void) {
    CoInitializeEx(NULL, COINIT_MULTITHREADED);

    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                &IID_IMMDeviceEnumerator, (void **)&en)) || !en) {
        printf("WASAPI: Failed to create device enumerator\n");
        CoUninitialize();
        return;
    }

    IMMDeviceCollection *col = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0;
        IMMDeviceCollection_GetCount(col, &count);
        printf("Active WASAPI Playback Devices (%u):\n", (unsigned)count);
        for (UINT i = 0; i < count; i++) {
            IMMDevice *dev = NULL;
            if (SUCCEEDED(IMMDeviceCollection_Item(col, i, &dev)) && dev) {
                char name[256];
                get_device_name(dev, name, sizeof(name));
                printf("  [%u] %s\n", (unsigned)i, name);
                IMMDevice_Release(dev);
            }
        }
        IMMDeviceCollection_Release(col);
    }

    IMMDeviceEnumerator_Release(en);
    CoUninitialize();
}

static HRESULT select_render_device(IMMDeviceEnumerator *en, IMMDevice **out_dev, char *name_out, size_t name_cap) {
    *out_dev = NULL;
    if (g_target_device[0] != '\0') {
        IMMDeviceCollection *col = NULL;
        if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT count = 0;
            IMMDeviceCollection_GetCount(col, &count);
            for (UINT i = 0; i < count; i++) {
                IMMDevice *dev = NULL;
                if (SUCCEEDED(IMMDeviceCollection_Item(col, i, &dev)) && dev) {
                    char name[256];
                    get_device_name(dev, name, sizeof(name));
                    if (contains_ci(name, g_target_device)) {
                        *out_dev = dev;
                        snprintf(name_out, name_cap, "%s", name);
                        IMMDeviceCollection_Release(col);
                        return S_OK;
                    }
                    IMMDevice_Release(dev);
                }
            }
            IMMDeviceCollection_Release(col);
        }
        printf("WASAPI: Device matching \"%s\" not found; falling back to default playback device\n", g_target_device);
    }

    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, out_dev);
    if (SUCCEEDED(hr) && *out_dev) {
        get_device_name(*out_dev, name_out, name_cap);
    }
    return hr;
}

static uint32_t ring_avail_locked(void) {
    return g_write_idx - g_read_idx;
}

static void write_output_sample(BYTE *dst, uint32_t sample_idx, float v) {
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    if (g_out_fmt == OUT_FMT_FLOAT32) {
        ((float *)dst)[sample_idx] = v;
    } else if (g_out_fmt == OUT_FMT_INT24IN32) {
        int32_t s = (int32_t)lrintf(v * 8388607.0f);
        if (s > 8388607) s = 8388607;
        if (s < -8388608) s = -8388608;
        ((int32_t *)dst)[sample_idx] = (int32_t)((uint32_t)s << 8);
    } else {
        int32_t s = (int32_t)lrintf(v * 32767.0f);
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        ((int16_t *)dst)[sample_idx] = (int16_t)s;
    }
}

static DWORD WINAPI render_thread_proc(LPVOID arg) {
    (void)arg;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    size_t bytes_per_frame = (g_out_fmt == OUT_FMT_INT16) ? 4 : 8;

    while (InterlockedCompareExchange(&g_running, 1, 1) == 1) {
        DWORD wait = WaitForSingleObject(g_event, 50);
        if (wait != WAIT_OBJECT_0) continue;

        UINT32 to_write = 0;
        if (g_exclusive) {
            to_write = g_buf_frames;
        } else {
            UINT32 padding = 0;
            if (FAILED(IAudioClient_GetCurrentPadding(g_client, &padding))) continue;
            to_write = (g_buf_frames > padding) ? (g_buf_frames - padding) : 0;
        }
        if (to_write == 0) continue;

        BYTE *dst_bytes = NULL;
        if (FAILED(IAudioRenderClient_GetBuffer(g_render, to_write, &dst_bytes))) continue;

        EnterCriticalSection(&g_lock);
        uint32_t avail = ring_avail_locked();
        if (!g_primed) {
            if (avail >= g_prebuf_frames) {
                g_primed = 1;
            } else {
                memset(dst_bytes, 0, to_write * bytes_per_frame);
                LeaveCriticalSection(&g_lock);
                IAudioRenderClient_ReleaseBuffer(g_render, to_write, AUDCLNT_BUFFERFLAGS_SILENT);
                continue;
            }
        }

        uint32_t copy_frames = (avail < to_write) ? avail : to_write;
        for (uint32_t i = 0; i < copy_frames; i++) {
            uint32_t idx = (g_read_idx & RING_MASK) * 2;
            write_output_sample(dst_bytes, i * 2,     g_ring[idx]);
            write_output_sample(dst_bytes, i * 2 + 1, g_ring[idx + 1]);
            g_read_idx++;
        }
        if (copy_frames < to_write) {
            memset(dst_bytes + copy_frames * bytes_per_frame, 0, (to_write - copy_frames) * bytes_per_frame);
            g_primed = 0;
        }
        LeaveCriticalSection(&g_lock);

        IAudioRenderClient_ReleaseBuffer(g_render, to_write, 0);
    }

    CoUninitialize();
    return 0;
}

void wasapi_out_close(void) {
    if (g_pipe_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_pipe_handle);
        g_pipe_handle = INVALID_HANDLE_VALUE;
    }
    if (InterlockedExchange(&g_running, 0) == 1 && g_thread) {
        if (g_event) SetEvent(g_event);
        WaitForSingleObject(g_thread, 1000);
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_client) { IAudioClient_Stop(g_client); IAudioClient_Release(g_client); g_client = NULL; }
    if (g_render) { IAudioRenderClient_Release(g_render); g_render = NULL; }
    if (g_device) { IMMDevice_Release(g_device); g_device = NULL; }
    if (g_enum)   { IMMDeviceEnumerator_Release(g_enum); g_enum = NULL; }
    if (g_event)  { CloseHandle(g_event); g_event = NULL; }
    g_sample_rate = 0;
}

void wasapi_out_reset(void) {
    if (g_pipe_name[0]) {
        pipe_send_f32(NULL, 0, CBTP_FLAG_RESET);
        return;
    }
    if (!g_lock_init) return;
    EnterCriticalSection(&g_lock);
    g_read_idx = g_write_idx = 0;
    g_primed = 0;
    LeaveCriticalSection(&g_lock);
}

/* Direct GUID definitions to avoid MinGW64 ksmedia/linker quirks */
static const GUID MY_SUBTYPE_PCM = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};
static const GUID MY_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};

static int init_exclusive_client(IMMDevice *dev, IAudioClient **client_io, uint32_t sample_rate,
                                 HANDLE hEvent, UINT32 *out_buf_frames, const char **out_desc) {
    struct {
        WORD bits;
        WORD valid;
        int is_float;
        out_sample_fmt_t fmt;
        const char *desc;
    } cands[3] = {
        { 32, 24, 0, OUT_FMT_INT24IN32, "24-in-32 PCM" },
        { 16, 16, 0, OUT_FMT_INT16,     "16-bit PCM"   },
        { 32, 32, 1, OUT_FMT_FLOAT32,   "32-bit float" }
    };

    WAVEFORMATEXTENSIBLE chosen;
    int found = 0;
    for (int i = 0; i < 3; i++) {
        memset(&chosen, 0, sizeof(chosen));
        chosen.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
        chosen.Format.nChannels       = 2;
        chosen.Format.nSamplesPerSec  = sample_rate;
        chosen.Format.wBitsPerSample  = cands[i].bits;
        chosen.Format.nBlockAlign     = (WORD)(2 * (cands[i].bits / 8));
        chosen.Format.nAvgBytesPerSec = sample_rate * chosen.Format.nBlockAlign;
        chosen.Format.cbSize          = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        chosen.Samples.wValidBitsPerSample = cands[i].valid;
        chosen.dwChannelMask          = KSAUDIO_SPEAKER_STEREO;
        chosen.SubFormat              = cands[i].is_float ? MY_SUBTYPE_IEEE_FLOAT : MY_SUBTYPE_PCM;

        if (IAudioClient_IsFormatSupported(*client_io, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                           (const WAVEFORMATEX *)&chosen, NULL) == S_OK) {
            g_out_fmt = cands[i].fmt;
            *out_desc = cands[i].desc;
            found = 1;
            break;
        }
    }
    if (!found) return -1;

    REFERENCE_TIME def_period = 0, min_period = 0;
    if (FAILED(IAudioClient_GetDevicePeriod(*client_io, &def_period, &min_period))) return -1;
    REFERENCE_TIME period = (min_period > 0) ? min_period : def_period;

    HRESULT hr = IAudioClient_Initialize(*client_io, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                         AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                         period, period, (const WAVEFORMATEX *)&chosen, NULL);
    if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 aligned = 0;
        if (FAILED(IAudioClient_GetBufferSize(*client_io, &aligned))) return -1;
        period = (REFERENCE_TIME)((10000000.0 * (double)aligned / (double)sample_rate) + 0.5);
        IAudioClient_Release(*client_io);
        *client_io = NULL;
        if (FAILED(IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)client_io))) return -1;
        hr = IAudioClient_Initialize(*client_io, AUDCLNT_SHAREMODE_EXCLUSIVE,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                     period, period, (const WAVEFORMATEX *)&chosen, NULL);
    }
    if (FAILED(hr)) return -1;

    IAudioClient_SetEventHandle(*client_io, hEvent);
    IAudioClient_GetBufferSize(*client_io, out_buf_frames);
    return 0;
}

int wasapi_out_init(uint32_t sample_rate) {
    /* Named Pipe bridge mode: skip WASAPI completely and stream 32-bit float PCM to Cutlat */
    if (g_pipe_name[0]) {
        g_sample_rate = sample_rate;
        pipe_ensure_connected();
        pipe_send_f32(NULL, 0, CBTP_FLAG_RESET);
        printf("Cutlat Pipe Bridge active (%s) at %u Hz (32-bit float stereo)\n",
               g_pipe_name, sample_rate);
        return 0;
    }

    if (g_sample_rate == sample_rate && g_client != NULL) {
        wasapi_out_reset();
        return 0;
    }

    wasapi_out_close();
    if (!g_lock_init) {
        InitializeCriticalSection(&g_lock);
        g_lock_init = 1;
    }

    CoInitializeEx(NULL, COINIT_MULTITHREADED);

    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &IID_IMMDeviceEnumerator, (void **)&g_enum);
    if (FAILED(hr)) { printf("WASAPI: CoCreateInstance failed (0x%lx)\n", hr); return -1; }

    char dev_name[256] = "";
    hr = select_render_device(g_enum, &g_device, dev_name, sizeof(dev_name));
    if (FAILED(hr)) { printf("WASAPI: Failed to open render device (0x%lx)\n", hr); wasapi_out_close(); return -1; }

    hr = IMMDevice_Activate(g_device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&g_client);
    if (FAILED(hr)) { printf("WASAPI: Activate failed (0x%lx)\n", hr); wasapi_out_close(); return -1; }

    g_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    const char *fmt_desc = "32-bit float";
    int using_excl = 0;

    if (g_exclusive) {
        if (init_exclusive_client(g_device, &g_client, sample_rate, g_event, &g_buf_frames, &fmt_desc) == 0) {
            using_excl = 1;
        } else {
            printf("WASAPI: Exclusive mode unavailable at %u Hz; falling back to Shared Mode...\n", sample_rate);
            if (g_client) { IAudioClient_Release(g_client); g_client = NULL; }
            if (FAILED(IMMDevice_Activate(g_device, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&g_client))) {
                wasapi_out_close();
                return -1;
            }
        }
    }

    if (!using_excl) {
        g_exclusive = 0;
        g_out_fmt = OUT_FMT_FLOAT32;
        fmt_desc = "32-bit float";

        WAVEFORMATEX wfx;
        memset(&wfx, 0, sizeof(wfx));
        wfx.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
        wfx.nChannels       = 2;
        wfx.nSamplesPerSec  = sample_rate;
        wfx.wBitsPerSample  = 32;
        wfx.nBlockAlign     = 8;
        wfx.nAvgBytesPerSec = sample_rate * 8;

        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                      AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        hr = IAudioClient_Initialize(g_client, AUDCLNT_SHAREMODE_SHARED, flags,
                                     200000 /* 20 ms */, 0, &wfx, NULL);
        if (FAILED(hr)) { printf("WASAPI: Initialize failed (0x%lx)\n", hr); wasapi_out_close(); return -1; }

        IAudioClient_SetEventHandle(g_client, g_event);
        IAudioClient_GetBufferSize(g_client, &g_buf_frames);
    }

    hr = IAudioClient_GetService(g_client, &IID_IAudioRenderClient, (void **)&g_render);
    if (FAILED(hr)) { printf("WASAPI: GetService failed (0x%lx)\n", hr); wasapi_out_close(); return -1; }

    uint32_t max_ms = g_buffer_ms * 3;
    if (max_ms < 60) max_ms = 60;
    g_prebuf_frames  = (sample_rate * g_buffer_ms) / 1000;
    g_max_buf_frames = (sample_rate * max_ms) / 1000;
    g_sample_rate    = sample_rate;
    wasapi_out_reset();

    if (using_excl) {
        BYTE *init_buf = NULL;
        if (SUCCEEDED(IAudioRenderClient_GetBuffer(g_render, g_buf_frames, &init_buf))) {
            IAudioRenderClient_ReleaseBuffer(g_render, g_buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
        }
    }

    InterlockedExchange(&g_running, 1);
    g_thread = CreateThread(NULL, 0, render_thread_proc, NULL, 0, NULL);
    IAudioClient_Start(g_client);

    printf("WASAPI: %s mode active on \"%s\" at %u Hz (%s, buffer %u frames, jitter %u ms)\n",
           using_excl ? "Exclusive" : "Shared",
           dev_name, sample_rate, fmt_desc, (unsigned)g_buf_frames, (unsigned)g_buffer_ms);
    return 0;
}

static void push_frame_locked(float l, float r) {
    uint32_t avail = ring_avail_locked();
    if (avail >= g_max_buf_frames) {
        g_read_idx += (avail - g_prebuf_frames);
    }
    uint32_t idx = (g_write_idx & RING_MASK) * 2;
    g_ring[idx]     = l;
    g_ring[idx + 1] = r;
    g_write_idx++;
}

void wasapi_out_write_s24le(const uint8_t *data, size_t bytes) {
    if (bytes < 6) return;
    size_t frames = bytes / 6;
    const float scale = 1.0f / 8388608.0f;

    if (g_pipe_name[0]) {
        size_t offset = 0;
        while (offset < frames) {
            size_t chunk = frames - offset;
            if (chunk > 4096) chunk = 4096;
            for (size_t i = 0; i < chunk; i++) {
                const uint8_t *p = data + (offset + i) * 6;
                int32_t l = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
                if (l & 0x800000) l |= ~0xFFFFFF;
                int32_t r = (int32_t)((uint32_t)p[3] | ((uint32_t)p[4] << 8) | ((uint32_t)p[5] << 16));
                if (r & 0x800000) r |= ~0xFFFFFF;
                g_pipe_scratch[i * 2]     = (float)l * scale;
                g_pipe_scratch[i * 2 + 1] = (float)r * scale;
            }
            pipe_send_f32(g_pipe_scratch, chunk, CBTP_FLAG_AUDIO);
            offset += chunk;
        }
        return;
    }

    if (!g_client) return;
    EnterCriticalSection(&g_lock);
    for (size_t i = 0; i < frames; i++) {
        const uint8_t *p = data + i * 6;
        int32_t l = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
        if (l & 0x800000) l |= ~0xFFFFFF;
        int32_t r = (int32_t)((uint32_t)p[3] | ((uint32_t)p[4] << 8) | ((uint32_t)p[5] << 16));
        if (r & 0x800000) r |= ~0xFFFFFF;
        push_frame_locked((float)l * scale, (float)r * scale);
    }
    LeaveCriticalSection(&g_lock);
}

void wasapi_out_write_s16le(const int16_t *data, size_t num_frames) {
    if (num_frames == 0) return;
    const float scale = 1.0f / 32768.0f;

    if (g_pipe_name[0]) {
        size_t offset = 0;
        while (offset < num_frames) {
            size_t chunk = num_frames - offset;
            if (chunk > 4096) chunk = 4096;
            for (size_t i = 0; i < chunk; i++) {
                g_pipe_scratch[i * 2]     = (float)data[(offset + i) * 2] * scale;
                g_pipe_scratch[i * 2 + 1] = (float)data[(offset + i) * 2 + 1] * scale;
            }
            pipe_send_f32(g_pipe_scratch, chunk, CBTP_FLAG_AUDIO);
            offset += chunk;
        }
        return;
    }

    if (!g_client) return;
    EnterCriticalSection(&g_lock);
    for (size_t i = 0; i < num_frames; i++) {
        push_frame_locked((float)data[i * 2] * scale, (float)data[i * 2 + 1] * scale);
    }
    LeaveCriticalSection(&g_lock);
}

void wasapi_out_write_f32(const float *data, size_t num_frames, int channels) {
    if (num_frames == 0) return;

    if (g_pipe_name[0]) {
        if (channels == 2) {
            pipe_send_f32(data, num_frames, CBTP_FLAG_AUDIO);
        } else {
            size_t offset = 0;
            while (offset < num_frames) {
                size_t chunk = num_frames - offset;
                if (chunk > 4096) chunk = 4096;
                for (size_t i = 0; i < chunk; i++) {
                    float s = data[offset + i];
                    g_pipe_scratch[i * 2]     = s;
                    g_pipe_scratch[i * 2 + 1] = s;
                }
                pipe_send_f32(g_pipe_scratch, chunk, CBTP_FLAG_AUDIO);
                offset += chunk;
            }
        }
        return;
    }

    if (!g_client) return;
    EnterCriticalSection(&g_lock);
    if (channels == 1) {
        for (size_t i = 0; i < num_frames; i++) {
            push_frame_locked(data[i], data[i]);
        }
    } else {
        for (size_t i = 0; i < num_frames; i++) {
            push_frame_locked(data[i * 2], data[i * 2 + 1]);
        }
    }
    LeaveCriticalSection(&g_lock);
}

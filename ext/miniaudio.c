/* ext/miniaudio.c — the compiled miniaudio implementation + small helpers
 * that keep the Crystal side free of struct-by-value marshalling and
 * version-fragile layout knowledge:
 *
 *   - sizeof accessors for the caller-allocated types (ma_engine,
 *     ma_sound, ma_decoder, ma_context, ma_sound_group are init'd into
 *     caller memory; Crystal allocates opaque byte buffers of these
 *     sizes instead of mirroring every struct)
 *   - decoder init with an f32 conversion config (ma_decoder_config_init
 *     returns a config struct BY VALUE — awkward over FFI, so it is
 *     built here)
 *   - ma_device_info field accessors for enumeration (the struct embeds
 *     unions whose layout differs per backend)
 *
 * Build with `rake build` → lib/libminaudio.a; link flags live in
 * src/minaudio/lib.cr (@[Link] attributes), so an app only needs
 * -L<shard>/lib on its command line.
 */

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING /* no file-writing APIs — playback/decode only */
#include "../vendor/miniaudio.h"

#include <stddef.h>
#include <string.h>

#if defined(__ANDROID__)
#include <android/log.h>

/* Внутренний лог miniaudio (dlerror при dlopen бэкенда, неудачи
 * job-треда/sem_init, трейсы init бэкендов) пишет в свой in-memory
 * ma_log — без колбэка он теряется, наружу выходит только голый
 * ma_result. На Android постим его в logcat: тег "minaudio", INFO
 * покрывает и DEBUG-трейсы init. Лог статический — переживает
 * контексты (ma_context его не владеет, только хранит указатель). */
static void minaudio_android_log(void* pUserData, ma_uint32 level, const char* message) {
    int prio = (level >= MA_LOG_LEVEL_ERROR) ? ANDROID_LOG_ERROR
             : (level >= MA_LOG_LEVEL_WARNING) ? ANDROID_LOG_WARN
             : ANDROID_LOG_INFO;
    (void)pUserData;
    __android_log_print(prio, "minaudio", "%s", message);
}

static ma_log minaudio_android_ma_log;

static ma_log* minaudio_android_log_setup(void) {
    if (ma_log_init(NULL, &minaudio_android_ma_log) == MA_SUCCESS) {
        ma_log_register_callback(&minaudio_android_ma_log,
            ma_log_callback_init(minaudio_android_log, NULL));
        return &minaudio_android_ma_log;
    }
    return NULL;
}
#else
static ma_log* minaudio_android_log_setup(void) { return NULL; }
#endif

/* Диагностика отказов инициализации (см. вызовы ниже): на Android — в
 * logcat, вне его — no-op (проверялось десктопной сборкой). */
#if defined(__ANDROID__)
#define MINAUDIO_DIAG(...) __android_log_print(ANDROID_LOG_ERROR, "minaudio", __VA_ARGS__)
#else
#define MINAUDIO_DIAG(...) do {} while (0)
#endif

size_t minaudio_sizeof_engine(void)      { return sizeof(ma_engine); }
size_t minaudio_sizeof_sound(void)       { return sizeof(ma_sound); }
size_t minaudio_sizeof_decoder(void)     { return sizeof(ma_decoder); }
size_t minaudio_sizeof_context(void)     { return sizeof(ma_context); }
size_t minaudio_sizeof_sound_group(void) { return sizeof(ma_sound_group); }

/* ma_device_id is a 64-byte union blob as far as consumers are concerned. */
size_t minaudio_sizeof_device_id(void) { return sizeof(ma_device_id); }

/* ---- Decoder helpers (f32-converted output) -------------------------- */

/* channels/rate 0 = keep the source's. Config built here because
 * ma_decoder_config_init returns the struct by value. */
ma_result minaudio_decoder_init_memory_f32(const void* data, size_t size,
                                           ma_uint32 channels,
                                           ma_uint32 rate,
                                           ma_decoder* dec) {
    ma_decoder_config cfg =
        ma_decoder_config_init(ma_format_f32, channels, rate);
    return ma_decoder_init_memory(data, size, &cfg, dec);
}

ma_result minaudio_decoder_init_file_f32(const char* path, ma_uint32 channels,
                                         ma_uint32 rate, ma_decoder* dec) {
    ma_decoder_config cfg =
        ma_decoder_config_init(ma_format_f32, channels, rate);
    return ma_decoder_init_file(path, &cfg, dec);
}

/* ---- Backend-pinned engine init ---------------------------------------
 * ma_engine_init(NULL) lets miniaudio pick its highest-priority backend
 * (AAudio on Android). Some vendor builds refuse AAudio stream opens
 * for native-activity apps; pinning the backend list (OpenSL ES is the
 * universally reliable fallback) needs a context created here — the
 * engine keeps the pointer, so the context is heap-allocated and freed
 * by minaudio_context_free AFTER ma_engine_uninit.
 */
ma_result minaudio_context_create(const int* backends, int count,
                                  int android_stream, ma_context** out) {
    ma_backend bs[8];
    int n = (count > 8) ? 8 : count;
    for (int i = 0; i < n; i++) bs[i] = (ma_backend)backends[i];
    ma_context* c = (ma_context*)malloc(sizeof(ma_context));
    if (!c) return MA_OUT_OF_MEMORY;
    ma_context_config cfg = ma_context_config_init();
    cfg.pLog = minaudio_android_log_setup();
    ma_result r = ma_context_init(n > 0 ? bs : NULL, (ma_uint32)n, &cfg, c);
    if (r != MA_SUCCESS) {
        MINAUDIO_DIAG("DIAG context_create failed: r=%d backends[0]=%d", r,
            n > 0 ? backends[0] : -1);
        free(c);
        return r;
    }
    *out = c;
    return MA_SUCCESS;
}

size_t minaudio_sizeof_device(void) { return sizeof(ma_device); }

/* ---- Alarm-lane engine init (Android) ---------------------------------
 * opensl.streamType / aaudio.usage live on the DEVICE config in this
 * miniaudio, and ma_engine_init opens its own device from defaults we
 * cannot reach — so the wake-and-ring path opens the playback device
 * HERE (STREAM_ALARM / USAGE_ALARM: OEM background-audio policy
 * targets the MEDIA lane) and hands it to the engine via
 * ma_engine_config.pDevice. The context is heap-allocated like the
 * backend-pinned path; the DEVICE is init'd into caller memory and
 * must be uninit'd (minaudio_device_uninit) between engine_uninit and
 * context_free.
 */
ma_result minaudio_engine_init_alarm(int backend, void* dev,
                                     ma_context** out_ctx, ma_engine* eng) {
    ma_context* c = (ma_context*)malloc(sizeof(ma_context));
    if (!c) return MA_OUT_OF_MEMORY;
    ma_backend b = (ma_backend)backend;
    ma_context_config ccfg = ma_context_config_init();
    ccfg.pLog = minaudio_android_log_setup();
    ma_result r = ma_context_init(&b, 1, &ccfg, c);
    if (r != MA_SUCCESS) { free(c); return r; }
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = 48000;
    cfg.opensl.streamType = ma_opensl_stream_type_alarm;
    cfg.aaudio.usage = ma_aaudio_usage_alarm;
    r = ma_device_init(c, &cfg, (ma_device*)dev);
    if (r != MA_SUCCESS) {
        MINAUDIO_DIAG("DIAG engine_init_alarm: device_init failed r=%d", r);
        ma_context_uninit(c);
        free(c);
        return r;
    }
    ma_engine_config ecfg = ma_engine_config_init();
    ecfg.pContext = c;
    ecfg.pDevice = (ma_device*)dev;
    r = ma_engine_init(&ecfg, eng);
    if (r != MA_SUCCESS) {
        MINAUDIO_DIAG("DIAG engine_init_alarm: engine_init failed r=%d", r);
        ma_device_uninit((ma_device*)dev);
        ma_context_uninit(c);
        free(c);
        return r;
    }
    *out_ctx = c;
    return MA_SUCCESS;
}

void minaudio_device_uninit(void* dev) {
    if (dev) ma_device_uninit((ma_device*)dev);
}

void minaudio_context_free(ma_context* c) {
    if (c) { ma_context_uninit(c); free(c); }
}

ma_result minaudio_engine_init_ctx(ma_context* ctx, ma_engine* engine) {
    ma_engine_config cfg = ma_engine_config_init();
    cfg.pContext = ctx;
    ma_result r = ma_engine_init(&cfg, engine);
    if (r != MA_SUCCESS) {
        MINAUDIO_DIAG("DIAG engine_init_ctx failed: r=%d", r);
    }
    return r;
}

/* ma_decoder_get_data_format needs five out-params; channels/rate are all
 * the Crystal API exposes (the format is f32 by construction). */
ma_result minaudio_decoder_format(ma_decoder* dec, ma_uint32* channels,
                                  ma_uint32* rate) {
    ma_format fmt;
    return ma_decoder_get_data_format(dec, &fmt, channels, rate, NULL, 0);
}

/* ---- Device enumeration helpers -------------------------------------- */

const char* minaudio_device_info_name(const ma_device_info* info) {
    return info->name;
}

/* Copy the opaque device id (safe across backend layouts). */
void minaudio_device_info_id_copy(const ma_device_info* info,
                                  unsigned char* out) {
    memcpy(out, &info->id, sizeof(ma_device_id));
}

/* ---- Capture helpers (VoiceRecorder) -----------------------------------
 * ma_device in read mode blocks until samples arrive, which the UI frame
 * loop must never do — so the device runs with a data callback that
 * appends s16 samples to a mutex-guarded heap buffer, and the frame
 * thread only ever calls the non-blocking drain below (the audio analog
 * of the camera's latest-frame slot). The whole per-device state is one
 * heap object handed back to Crystal as an opaque pointer.
 */
typedef struct {
    ma_device dev;
    ma_context* ctx;   /* backend-pinned context (NULL = device-internal) */
    ma_mutex lock;     /* guards buf/len/cap */
    unsigned char* buf;
    size_t len, cap;
    ma_uint32 sample_rate, channels;
} minaudio_capture;

static void minaudio_capture_cb(ma_device* pDevice, void* pOutput,
                                const void* pInput, ma_uint32 frameCount) {
    (void)pOutput;
    minaudio_capture* c = (minaudio_capture*)pDevice->pUserData;
    if (!c || !pInput || frameCount == 0) return;
    size_t n = (size_t)frameCount * c->channels * sizeof(ma_int16);
    ma_mutex_lock(&c->lock);
    if (c->len + n > c->cap) {
        size_t ncap = c->cap ? c->cap : 16384;
        while (ncap < c->len + n) ncap *= 2;
        unsigned char* nb = (unsigned char*)realloc(c->buf, ncap);
        if (nb) { c->buf = nb; c->cap = ncap; } else { n = 0; /* OOM: drop */ }
    }
    if (n) { memcpy(c->buf + c->len, pInput, n); c->len += n; }
    ma_mutex_unlock(&c->lock);
}

/* device_id NULL = the default capture device. backends NULL/count 0 =
 * miniaudio's default priority order. *out_result gets the ma_result
 * (the void* return only says success). Init leaves the device STOPPED
 * — call minaudio_capture_start explicitly.
 */
void* minaudio_capture_new(const unsigned char* device_id, int rate,
                           int channels, const int* backends, int count,
                           int* out_result) {
    minaudio_capture* c =
        (minaudio_capture*)calloc(1, sizeof(minaudio_capture));
    if (!c) { *out_result = MA_OUT_OF_MEMORY; return NULL; }
    ma_mutex_init(&c->lock);

    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.sampleRate = (ma_uint32)rate;
    cfg.capture.format = ma_format_s16;
    cfg.capture.channels = (ma_uint32)channels;
    cfg.capture.shareMode = ma_share_mode_shared;
    cfg.dataCallback = minaudio_capture_cb;
    cfg.pUserData = c;

    /* pDeviceID must point at memory living through ma_device_init only —
     * copy the caller's blob onto the heap for that window. */
    ma_device_id* id_copy = NULL;
    if (device_id) {
        id_copy = (ma_device_id*)malloc(sizeof(ma_device_id));
        if (id_copy) {
            memcpy(id_copy, device_id, sizeof(ma_device_id));
            cfg.capture.pDeviceID = id_copy;
        }
    }

    ma_result r;
    if (backends && count > 0) {
        r = minaudio_context_create(backends, count, 0, &c->ctx);
        if (r == MA_SUCCESS)
            r = ma_device_init(c->ctx, &cfg, &c->dev);
    } else {
        r = ma_device_init(NULL, &cfg, &c->dev);
    }
    free(id_copy);
    if (r != MA_SUCCESS) {
        if (c->ctx) minaudio_context_free(c->ctx);
        ma_mutex_uninit(&c->lock);
        free(c);
        *out_result = r;
        return NULL;
    }
    /* The data converter guarantees the configured format/channels/rate
     * in the callback; report what the device actually settled on. */
    c->sample_rate = c->dev.sampleRate > 0 ? c->dev.sampleRate
                                           : (ma_uint32)rate;
    c->channels = c->dev.capture.channels > 0 ? c->dev.capture.channels
                                              : (ma_uint32)channels;
    *out_result = MA_SUCCESS;
    return c;
}

int minaudio_capture_start(void* p) {
    minaudio_capture* c = (minaudio_capture*)p;
    return c ? ma_device_start(&c->dev) : MA_INVALID_ARGS;
}

int minaudio_capture_stop(void* p) {
    minaudio_capture* c = (minaudio_capture*)p;
    return c ? ma_device_stop(&c->dev) : MA_INVALID_ARGS;
}

/* Copy out (and drop) up to cap_len accumulated bytes; returns how many
 * were written — 0 means nothing new since the last drain. Never blocks. */
size_t minaudio_capture_drain(void* p, unsigned char* out, size_t cap_len) {
    minaudio_capture* c = (minaudio_capture*)p;
    if (!c || !out) return 0;
    ma_mutex_lock(&c->lock);
    size_t n = c->len < cap_len ? c->len : cap_len;
    if (n > 0) {
        memcpy(out, c->buf, n);
        memmove(c->buf, c->buf + n, c->len - n);
        c->len -= n;
    }
    ma_mutex_unlock(&c->lock);
    return n;
}

/* Bytes waiting right now (level meters / tests; never blocks). */
size_t minaudio_capture_pending(void* p) {
    minaudio_capture* c = (minaudio_capture*)p;
    if (!c) return 0;
    ma_mutex_lock(&c->lock);
    size_t n = c->len;
    ma_mutex_unlock(&c->lock);
    return n;
}

int minaudio_capture_rate(void* p) {
    minaudio_capture* c = (minaudio_capture*)p;
    return c ? (int)c->sample_rate : 0;
}

int minaudio_capture_channels(void* p) {
    minaudio_capture* c = (minaudio_capture*)p;
    return c ? (int)c->channels : 0;
}

void minaudio_capture_free(void* p) {
    minaudio_capture* c = (minaudio_capture*)p;
    if (!c) return;
    ma_device_uninit(&c->dev); /* stops the device if still running */
    if (c->ctx) minaudio_context_free(c->ctx); /* AFTER device uninit */
    ma_mutex_uninit(&c->lock);
    free(c->buf);
    free(c);
}

/* ---- Audio buffer helpers (0.2.0) ---------------------------------------
 * A fully decoded, in-memory PCM buffer (f32 interleaved, native source
 * channels/rate) wrapped in an ma_audio_buffer — the sample-loading half
 * of the API: decode a file ONCE, then play it any number of times
 * through ma_sound_init_from_audio_buffer (no per-playback file I/O or
 * re-decode). One heap object handed to Crystal as an opaque pointer;
 * free with minaudio_audio_buffer_free AFTER the last sound using it.
 */
typedef struct {
    ma_audio_buffer ab;
    float* data; /* owned PCM; ab references it non-owning */
} minaudio_abuf;

/* Decode everything a decoder still has into an f32 buffer. Chunked read
 * loop (works even when the frame count is unknown up front). */
static ma_result minaudio_abuf_decode(ma_decoder* dec, minaudio_abuf** out) {
    ma_format fmt;
    ma_uint32 channels = 0, rate = 0;
    ma_result r = ma_decoder_get_data_format(dec, &fmt, &channels, &rate,
                                             NULL, 0);
    if (r != MA_SUCCESS || channels == 0) return r != MA_SUCCESS ? r : MA_INVALID_FILE;

    ma_uint64 total = 0;
    r = ma_decoder_get_length_in_pcm_frames(dec, &total);
    if (r != MA_SUCCESS) return r;

    size_t cap = total > 0 ? (size_t)total : 48000;
    float* data = (float*)malloc(cap * channels * sizeof(float));
    minaudio_abuf* b = (minaudio_abuf*)malloc(sizeof(minaudio_abuf));
    if (!data || !b) { free(data); free(b); return MA_OUT_OF_MEMORY; }

    size_t got = 0;
    for (;;) {
        if (got == cap) {
            if (total > 0) break; /* known length: exactly consumed */
            cap *= 2;             /* unknown length: grow and keep reading */
            float* nb = (float*)realloc(data, cap * channels * sizeof(float));
            if (!nb) { free(data); free(b); return MA_OUT_OF_MEMORY; }
            data = nb;
        }
        ma_uint64 n = 0;
        r = ma_decoder_read_pcm_frames(dec, data + (size_t)got * channels,
                                       (ma_uint64)(cap - got), &n);
        if (r != MA_SUCCESS) { free(data); free(b); return r; }
        if (n == 0) break;
        got += (size_t)n;
    }
    if (got == 0) { free(data); free(b); return MA_INVALID_FILE; }

    /* v0.11.22 API: descriptor config (sampleRate is not an init param). */
    ma_audio_buffer_config cfg =
        ma_audio_buffer_config_init(ma_format_f32, channels, (ma_uint64)got,
                                    data, NULL);
    cfg.sampleRate = rate;
    r = ma_audio_buffer_init(&cfg, &b->ab);
    if (r != MA_SUCCESS) { free(data); free(b); return r; }
    b->data = data;
    *out = b;
    return MA_SUCCESS;
}

void* minaudio_audio_buffer_new(const void* data, size_t size,
                                int* out_result) {
    ma_decoder dec;
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 0, 0);
    ma_result r = ma_decoder_init_memory(data, size, &cfg, &dec);
    if (r != MA_SUCCESS) { *out_result = r; return NULL; }
    minaudio_abuf* b = NULL;
    r = minaudio_abuf_decode(&dec, &b);
    ma_decoder_uninit(&dec);
    if (r != MA_SUCCESS) { *out_result = r; return NULL; }
    *out_result = MA_SUCCESS;
    return b;
}

void* minaudio_audio_buffer_new_from_file(const char* path, int* out_result) {
    ma_decoder dec;
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 0, 0);
    ma_result r = ma_decoder_init_file(path, &cfg, &dec);
    if (r != MA_SUCCESS) { *out_result = r; return NULL; }
    minaudio_abuf* b = NULL;
    r = minaudio_abuf_decode(&dec, &b);
    ma_decoder_uninit(&dec);
    if (r != MA_SUCCESS) { *out_result = r; return NULL; }
    *out_result = MA_SUCCESS;
    return b;
}

ma_uint32 minaudio_audio_buffer_channels(void* p) {
    minaudio_abuf* b = (minaudio_abuf*)p;
    return b ? b->ab.ref.channels : 0;
}

ma_uint32 minaudio_audio_buffer_rate(void* p) {
    minaudio_abuf* b = (minaudio_abuf*)p;
    return b ? b->ab.ref.sampleRate : 0;
}

ma_uint64 minaudio_audio_buffer_frames(void* p) {
    minaudio_abuf* b = (minaudio_abuf*)p;
    return b ? b->ab.ref.sizeInFrames : 0;
}

void minaudio_audio_buffer_free(void* p) {
    minaudio_abuf* b = (minaudio_abuf*)p;
    if (!b) return;
    ma_audio_buffer_uninit(&b->ab); /* no-op for non-owning data */
    free(b->data);
    free(b);
}

/* ---- Ring capture helpers (0.2.0) ---------------------------------------
 * The pull-model capture (MinAudio::Capture): the device runs with a data
 * callback appending f32 frames to a FIXED-SIZE ring of `ring_frames`
 * frames — it never grows unbounded: when the app reads slower than the
 * mic delivers, incoming frames that no longer fit are dropped (the
 * buffered timeline keeps its order). The read below never blocks — call
 * it from the UI frame loop. Stop every sound using the buffer data
 * before minaudio_ring_free (the callback thread stops with the device).
 */
typedef struct {
    ma_device dev;
    ma_context* ctx;   /* backend-pinned context (NULL = device-internal) */
    ma_mutex lock;     /* guards buf/len_frames */
    float* buf;        /* interleaved f32, cap_frames * channels */
    size_t cap_frames; /* ring capacity in frames */
    size_t len_frames; /* frames buffered right now */
    ma_uint32 sample_rate, channels;
} minaudio_ring;

static void minaudio_ring_cb(ma_device* pDevice, void* pOutput,
                             const void* pInput, ma_uint32 frameCount) {
    (void)pOutput;
    minaudio_ring* c = (minaudio_ring*)pDevice->pUserData;
    if (!c || !pInput || frameCount == 0) return;
    size_t n = (size_t)frameCount;
    size_t fit;
    ma_mutex_lock(&c->lock);
    fit = c->cap_frames - c->len_frames;
    if (n < fit) fit = n;
    if (fit > 0) {
        memcpy(c->buf + c->len_frames * c->channels, pInput,
               fit * c->channels * sizeof(float));
        c->len_frames += fit;
    } /* the rest is dropped — the ring is full (slow reader) */
    ma_mutex_unlock(&c->lock);
}

/* backends NULL/count 0 = miniaudio's default priority order. *out_result
 * gets the ma_result. Init leaves the device STOPPED — call
 * minaudio_ring_start explicitly.
 */
void* minaudio_ring_new(int rate, int channels, int ring_frames,
                        const int* backends, int count, int* out_result) {
    if (ring_frames <= 0 || channels <= 0) {
        *out_result = MA_INVALID_ARGS;
        return NULL;
    }
    minaudio_ring* c = (minaudio_ring*)calloc(1, sizeof(minaudio_ring));
    if (!c) { *out_result = MA_OUT_OF_MEMORY; return NULL; }
    c->buf = (float*)malloc((size_t)ring_frames * channels * sizeof(float));
    if (!c->buf) { free(c); *out_result = MA_OUT_OF_MEMORY; return NULL; }
    c->cap_frames = (size_t)ring_frames;
    ma_mutex_init(&c->lock);

    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.sampleRate = (ma_uint32)rate;
    cfg.capture.format = ma_format_f32;
    cfg.capture.channels = (ma_uint32)channels;
    cfg.capture.shareMode = ma_share_mode_shared;
    cfg.dataCallback = minaudio_ring_cb;
    cfg.pUserData = c;

    ma_result r;
    if (backends && count > 0) {
        r = minaudio_context_create(backends, count, 0, &c->ctx);
        if (r == MA_SUCCESS)
            r = ma_device_init(c->ctx, &cfg, &c->dev);
    } else {
        r = ma_device_init(NULL, &cfg, &c->dev);
    }
    if (r != MA_SUCCESS) {
        if (c->ctx) minaudio_context_free(c->ctx);
        ma_mutex_uninit(&c->lock);
        free(c->buf);
        free(c);
        *out_result = r;
        return NULL;
    }
    /* The data converter guarantees the configured format/channels/rate
     * in the callback; report what the device actually settled on. */
    c->sample_rate = c->dev.sampleRate > 0 ? c->dev.sampleRate : (ma_uint32)rate;
    c->channels = c->dev.capture.channels > 0 ? c->dev.capture.channels
                                              : (ma_uint32)channels;
    *out_result = MA_SUCCESS;
    return c;
}

int minaudio_ring_start(void* p) {
    minaudio_ring* c = (minaudio_ring*)p;
    return c ? ma_device_start(&c->dev) : MA_INVALID_ARGS;
}

int minaudio_ring_stop(void* p) {
    minaudio_ring* c = (minaudio_ring*)p;
    return c ? ma_device_stop(&c->dev) : MA_INVALID_ARGS;
}

/* Copy out (and drop) up to max_frames frames into `out` (interleaved
 * f32); returns the frame count actually read — 0 means nothing new.
 * Never blocks. */
ma_uint64 minaudio_ring_read(void* p, float* out, ma_uint64 max_frames) {
    minaudio_ring* c = (minaudio_ring*)p;
    if (!c || !out) return 0;
    ma_mutex_lock(&c->lock);
    ma_uint64 n = c->len_frames < max_frames ? c->len_frames : max_frames;
    if (n > 0) {
        memcpy(out, c->buf, (size_t)n * c->channels * sizeof(float));
        memmove(c->buf, c->buf + n * c->channels,
                (c->len_frames - n) * c->channels * sizeof(float));
        c->len_frames -= n;
    }
    ma_mutex_unlock(&c->lock);
    return n;
}

/* Frames waiting right now (meters/tests; never blocks). */
ma_uint64 minaudio_ring_available(void* p) {
    minaudio_ring* c = (minaudio_ring*)p;
    if (!c) return 0;
    ma_mutex_lock(&c->lock);
    ma_uint64 n = c->len_frames;
    ma_mutex_unlock(&c->lock);
    return n;
}

int minaudio_ring_rate(void* p) {
    minaudio_ring* c = (minaudio_ring*)p;
    return c ? (int)c->sample_rate : 0;
}

int minaudio_ring_channels(void* p) {
    minaudio_ring* c = (minaudio_ring*)p;
    return c ? (int)c->channels : 0;
}

void minaudio_ring_free(void* p) {
    minaudio_ring* c = (minaudio_ring*)p;
    if (!c) return;
    ma_device_uninit(&c->dev); /* stops the device if still running */
    if (c->ctx) minaudio_context_free(c->ctx); /* AFTER device uninit */
    ma_mutex_uninit(&c->lock);
    free(c->buf);
    free(c);
}

/* ---- Ring playback helpers (video-player sync path) ---------------------
 * The playback mirror of the ring capture: an ma_device in PLAYBACK mode
 * whose data callback PULLS interleaved f32 frames from a fixed ring the
 * app thread fills ahead of time. The audio-thread callback never enters
 * Crystal — it only touches this C object.
 *
 *   minaudio_pring_new(rate, ch, ring_frames)   stopped; start explicitly
 *   minaudio_pring_write(p, src, frames)        app side, non-blocking,
 *                                              returns frames accepted
 *   minaudio_pring_consumed(p)                  frames the callback has
 *                                              output INCLUDING silence
 *                                              played on underrun — the
 *                                              A/V master clock source
 *   minaudio_pring_buffered(p) / _free_space(p) ring fill state
 *   minaudio_pring_clear(p)                     drop buffered frames (seek)
 *
 * Underruns output silence and still bump `consumed`: the device timeline
 * never stalls, so a clock derived from consumed stays contiguous and the
 * feeder simply drops frames that became stale.
 */
typedef struct {
    ma_device dev;
    ma_context* ctx;   /* backend-pinned context (NULL = device-internal) */
    ma_mutex lock;     /* guards buf/len_frames/consumed */
    float* buf;        /* interleaved f32, cap_frames * channels */
    size_t cap_frames; /* ring capacity in frames */
    size_t len_frames; /* frames buffered right now */
    ma_uint64 consumed; /* frames output by the callback (silence incl.) */
    ma_uint32 sample_rate, channels;
} minaudio_pring;

static void minaudio_pring_cb(ma_device* pDevice, void* pOutput,
                              const void* pInput, ma_uint32 frameCount) {
    (void)pInput;
    minaudio_pring* c = (minaudio_pring*)pDevice->pUserData;
    if (!c || !pOutput || frameCount == 0) return;
    ma_mutex_lock(&c->lock);
    size_t n = c->len_frames < (size_t)frameCount ? c->len_frames
                                                  : (size_t)frameCount;
    if (n > 0) {
        memcpy(pOutput, c->buf, n * c->channels * sizeof(float));
        memmove(c->buf, c->buf + n * c->channels,
                (c->len_frames - n) * c->channels * sizeof(float));
        c->len_frames -= n;
    }
    if (n < frameCount) /* underrun: silence, timeline keeps running */
        memset((unsigned char*)pOutput + n * c->channels * sizeof(float), 0,
               (size_t)(frameCount - n) * c->channels * sizeof(float));
    c->consumed += frameCount;
    ma_mutex_unlock(&c->lock);
}

/* backends NULL/count 0 = miniaudio's default priority order. *out_result
 * gets the ma_result. Init leaves the device STOPPED — call
 * minaudio_pring_start explicitly. */
void* minaudio_pring_new(int rate, int channels, int ring_frames,
                         const int* backends, int count, int* out_result) {
    if (ring_frames <= 0 || channels <= 0 || rate <= 0) {
        *out_result = MA_INVALID_ARGS;
        return NULL;
    }
    minaudio_pring* c = (minaudio_pring*)calloc(1, sizeof(minaudio_pring));
    if (!c) { *out_result = MA_OUT_OF_MEMORY; return NULL; }
    c->buf = (float*)malloc((size_t)ring_frames * channels * sizeof(float));
    if (!c->buf) { free(c); *out_result = MA_OUT_OF_MEMORY; return NULL; }
    c->cap_frames = (size_t)ring_frames;
    ma_mutex_init(&c->lock);

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.sampleRate = (ma_uint32)rate;
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = (ma_uint32)channels;
    cfg.playback.shareMode = ma_share_mode_shared;
    cfg.dataCallback = minaudio_pring_cb;
    cfg.pUserData = c;

    ma_result r;
    if (backends && count > 0) {
        r = minaudio_context_create(backends, count, 0, &c->ctx);
        if (r == MA_SUCCESS)
            r = ma_device_init(c->ctx, &cfg, &c->dev);
    } else {
        r = ma_device_init(NULL, &cfg, &c->dev);
    }
    if (r != MA_SUCCESS) {
        if (c->ctx) minaudio_context_free(c->ctx);
        ma_mutex_uninit(&c->lock);
        free(c->buf);
        free(c);
        *out_result = r;
        return NULL;
    }
    /* The data converter guarantees the configured format/channels/rate
     * in the callback; report what the device actually settled on. */
    c->sample_rate = c->dev.sampleRate > 0 ? c->dev.sampleRate : (ma_uint32)rate;
    c->channels = c->dev.playback.channels > 0 ? c->dev.playback.channels
                                               : (ma_uint32)channels;
    *out_result = MA_SUCCESS;
    return c;
}

int minaudio_pring_start(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    return c ? ma_device_start(&c->dev) : MA_INVALID_ARGS;
}

/* Device master volume (0..1) — the player bar's volume slider. */
int minaudio_pring_set_volume(void* p, float v) {
    minaudio_pring* c = (minaudio_pring*)p;
    return c ? ma_device_set_master_volume(&c->dev, v) : MA_INVALID_ARGS;
}

int minaudio_pring_stop(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    return c ? ma_device_stop(&c->dev) : MA_INVALID_ARGS;
}

/* Append up to `frames` interleaved-f32 frames from `src`; returns the
 * count actually accepted (the ring may be nearly full — the caller keeps
 * the remainder and retries). Never blocks. */
ma_uint64 minaudio_pring_write(void* p, const float* src, ma_uint64 frames) {
    minaudio_pring* c = (minaudio_pring*)p;
    if (!c || !src) return 0;
    ma_mutex_lock(&c->lock);
    size_t fit = c->cap_frames - c->len_frames;
    if (fit > frames) fit = (size_t)frames;
    if (fit > 0) {
        memcpy(c->buf + c->len_frames * c->channels, src,
               fit * c->channels * sizeof(float));
        c->len_frames += fit;
    }
    ma_mutex_unlock(&c->lock);
    return fit;
}

/* Drop everything buffered (seek re-positioning). Timeline counters keep
 * running — consumed keeps counting whatever the callback plays next. */
void minaudio_pring_clear(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    if (!c) return;
    ma_mutex_lock(&c->lock);
    c->len_frames = 0;
    ma_mutex_unlock(&c->lock);
}

/* Frames output by the callback so far, INCLUDING underrun silence — the
 * device-accurate A/V clock source. */
ma_uint64 minaudio_pring_consumed(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    if (!c) return 0;
    ma_mutex_lock(&c->lock);
    ma_uint64 n = c->consumed;
    ma_mutex_unlock(&c->lock);
    return n;
}

/* Frames sitting in the ring right now (feed pacing). */
ma_uint64 minaudio_pring_buffered(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    if (!c) return 0;
    ma_mutex_lock(&c->lock);
    ma_uint64 n = c->len_frames;
    ma_mutex_unlock(&c->lock);
    return n;
}

int minaudio_pring_rate(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    return c ? (int)c->sample_rate : 0;
}

int minaudio_pring_channels(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    return c ? (int)c->channels : 0;
}

void minaudio_pring_free(void* p) {
    minaudio_pring* c = (minaudio_pring*)p;
    if (!c) return;
    ma_device_uninit(&c->dev); /* stops the device if still running */
    if (c->ctx) minaudio_context_free(c->ctx); /* AFTER device uninit */
    ma_mutex_uninit(&c->lock);
    free(c->buf);
    free(c);
}

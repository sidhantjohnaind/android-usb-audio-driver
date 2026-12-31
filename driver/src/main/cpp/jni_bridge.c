#include <jni.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <math.h>
#include <stdatomic.h>

#if defined(__ANDROID__)
  #include <android/log.h>
  #define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "BitPerfectDriver", __VA_ARGS__)
  #define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "BitPerfectDriver", __VA_ARGS__)
  #define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "BitPerfectDriver", __VA_ARGS__)
#else
  #define LOGI(...) do {} while (0)
  #define LOGW(...) do {} while (0)
  #define LOGE(...) do {} while (0)
#endif

#include "uac_defs.h"
#include "uac_parser.h"
#include "uac_control.h"
#include "uac_streamer.h"
#include "flac_engine.h"
#include "wav_engine.h"
#include "aiff_engine.h"
#include "dsd_engine.h"
#include "resampler.h"
#include "crossfeed.h"
#include "equalizer.h"
#include "convolver.h"
#include "audio_ring_buffer.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static _Atomic float g_spectrum_bands[24];

static jstring safe_new_string_utf(JNIEnv *env, const char *src) {
    if (!env) return NULL;
    const jchar empty = 0;
    if (!src) return (*env)->NewString(env, &empty, 0);
    size_t len = strlen(src);
    if (len == 0) return (*env)->NewString(env, &empty, 0);
    if (len > (size_t)INT32_MAX || len > SIZE_MAX / sizeof(jchar)) {
        return (*env)->NewString(env, &empty, 0);
    }

    jchar *utf16 = (jchar*)malloc(len * sizeof(jchar));
    if (!utf16) return (*env)->NewString(env, &empty, 0);

    size_t i = 0;
    size_t out = 0;
    const unsigned char *s = (const unsigned char*)src;
    while (i < len) {
        unsigned char c = s[i];
        if (c == 0) break;
        if (c < 0x80) {
            utf16[out++] = (jchar)c;
            i++;
        } else if ((c & 0xE0) == 0xC0 && c >= 0xC2 && i + 1 < len &&
                   (s[i + 1] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(c & 0x1F) << 6) |
                          (uint32_t)(s[i + 1] & 0x3F);
            utf16[out++] = (jchar)cp;
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len &&
                   (s[i + 1] & 0xC0) == 0x80 &&
                   (s[i + 2] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                          ((uint32_t)(s[i + 1] & 0x3F) << 6) |
                          (uint32_t)(s[i + 2] & 0x3F);
            if (cp >= 0x800U && !(cp >= 0xD800U && cp <= 0xDFFFU)) {
                utf16[out++] = (jchar)cp;
                i += 3;
            } else {
                utf16[out++] = (jchar)0xFFFDU;
                i++;
            }
        } else if ((c & 0xF8) == 0xF0 && c <= 0xF4 && i + 3 < len &&
                   (s[i + 1] & 0xC0) == 0x80 &&
                   (s[i + 2] & 0xC0) == 0x80 &&
                   (s[i + 3] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                          ((uint32_t)(s[i + 1] & 0x3F) << 12) |
                          ((uint32_t)(s[i + 2] & 0x3F) << 6) |
                          (uint32_t)(s[i + 3] & 0x3F);
            if (cp >= 0x10000U && cp <= 0x10FFFFU) {
                cp -= 0x10000U;
                utf16[out++] = (jchar)(0xD800U + (cp >> 10));
                utf16[out++] = (jchar)(0xDC00U + (cp & 0x3FFU));
                i += 4;
            } else {
                utf16[out++] = (jchar)0xFFFDU;
                i++;
            }
        } else {
            utf16[out++] = (jchar)0xFFFDU;
            i++;
        }
    }

    jstring jstr = (*env)->NewString(env, utf16, (jsize)out);
    free(utf16);
    if (!jstr || (*env)->ExceptionCheck(env)) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return (*env)->NewString(env, &empty, 0);
    }
    return jstr;
}

static void update_spectrum_from_pcm(const uint8_t *buf, size_t frames, uint8_t subslot, uint32_t sample_rate) {
    if (!buf || frames < 64 || sample_rate == 0) return;
    static const float freqs[24] = {
        32.f, 45.f, 63.f, 90.f, 125.f, 175.f, 250.f, 350.f,
        500.f, 700.f, 1000.f, 1400.f, 2000.f, 2800.f, 4000.f, 5200.f,
        6600.f, 8000.f, 9600.f, 11200.f, 13000.f, 14800.f, 16500.f, 18500.f
    };
    size_t n = frames > 256 ? 256 : frames;
    float mono[256];
    for (size_t i = 0; i < n; i++) {
        float l = 0.f, r = 0.f;
        if (subslot == 2) {
            const int16_t *p = (const int16_t*)buf + i * 2;
            l = p[0] / 32768.f;
            r = p[1] / 32768.f;
        } else if (subslot == 3) {
            const uint8_t *p = buf + i * 6;
            uint32_t ul = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
            uint32_t ur = (uint32_t)p[3] | ((uint32_t)p[4] << 8) | ((uint32_t)p[5] << 16);
            if (ul & 0x800000U) ul |= 0xFF000000U;
            if (ur & 0x800000U) ur |= 0xFF000000U;
            l = (int32_t)ul / 8388608.f;
            r = (int32_t)ur / 8388608.f;
        } else {
            const int32_t *p = (const int32_t*)buf + i * 2;
            l = p[0] / 2147483648.f;
            r = p[1] / 2147483648.f;
        }
        mono[i] = 0.5f * (l + r);
    }
    for (int b = 0; b < 24; b++) {
        float f = freqs[b];
        if (f >= (float)sample_rate * 0.45f) {
            float prev = atomic_load(&g_spectrum_bands[b]);
            atomic_store(&g_spectrum_bands[b], prev * 0.7f);
            continue;
        }
        float omega = 2.0f * (float)M_PI * f / (float)sample_rate;
        float coeff = 2.0f * cosf(omega);
        float q0 = 0.f, q1 = 0.f, q2 = 0.f;
        for (size_t i = 0; i < n; i++) {
            q0 = coeff * q1 - q2 + mono[i];
            q2 = q1;
            q1 = q0;
        }
        float mag2 = q1 * q1 + q2 * q2 - q1 * q2 * coeff;
        float mag = sqrtf(mag2 > 0.f ? mag2 : 0.f) / ((float)n * 0.25f);
        float frac = (float)b / 23.0f;
        float tilt = 1.0f + 12.0f * powf(frac, 1.45f);
        float db = 20.0f * log10f(fmaxf(mag * tilt, 1e-5f));
        float norm = (db + 54.0f) / 52.0f;
        if (norm < 0.f) norm = 0.f;
        if (norm > 1.f) norm = 1.f;
        float prev = atomic_load(&g_spectrum_bands[b]);
        atomic_store(&g_spectrum_bands[b], prev * 0.40f + norm * 0.60f);
    }
}

typedef enum {
    FORMAT_NONE = 0,
    FORMAT_FLAC = 1,
    FORMAT_WAV  = 2,
    FORMAT_DSD  = 3,
    FORMAT_AIFF = 4
} audio_format_t;

typedef struct {
    int                     usb_fd;
    bool                    owns_usb_fd;
    uac_device_info_t       dev_info;
    const uac_alt_setting_t *active_alt;
    flac_engine_t          *flac_engine;
    wav_engine_t           *wav_engine;
    aiff_engine_t          *aiff_engine;
    dsd_engine_t           *dsd_engine;
    audio_format_t          active_format;
    uac_streamer_t          streamer;
    bool                    is_device_open;
    bool                    is_flac_loaded;
    bool                    is_streaming;
    bool                    format_dirty;
    bool                    is_ac_claimed;
    bool                    is_as_claimed;
    uint8_t                 claimed_as_iface;

    /* Lock ordering: ALWAYS acquire ctx->mutex BEFORE ctx->dsp_mutex when both are needed. */
    pthread_mutex_t         mutex;
    pthread_mutex_t         dsp_mutex;

    /* Serializes prebuffer + uac_streamer_init/start against pause/stop/close/open/release */
    pthread_cond_t          start_cond;
    bool                    is_starting;
    bool                    start_cancelled;
    _Atomic uint64_t        start_generation;

    /* Serializes stop/join/destroy and fadeout waits against concurrent callers */
    pthread_cond_t          stop_cond;
    bool                    is_stopping_streamer;
    bool                    is_stopping_decoder;
    bool                    is_fading_out;

    /* Pre-decoded Ring Buffer & Background Decoder Thread */
    audio_ring_buffer_t     ring_buffer;
    pthread_t               decoder_thread;
    _Atomic bool            decoder_running;
    bool                    decoder_thread_alive;
    size_t                  frame_bytes;
    uint64_t                playback_start_frame;
    uint64_t                streamer_frame_baseline;
    int                     gapless_transitions_count;
#define MAX_PENDING_GAPLESS 8
    uint64_t                pending_gapless_thresholds[MAX_PENDING_GAPLESS];
    int                     pending_gapless_count;

    /* Lock-free callback snapshot (safe for RT pcm_stream_callback) */
    _Atomic size_t          cb_frame_bytes;
    _Atomic uint8_t         cb_subslot_size;
    _Atomic uint8_t         cb_channels;
    _Atomic bool            cb_is_dop;

    /* Resampler Fallback for unsupported DAC sample rates & playback speed */
    resampler_t             resampler;
    _Atomic bool            is_resampling;
    uint32_t                file_sample_rate;
    uint32_t                stream_sample_rate;
    float                   playback_speed;

    /* Bauer Stereophonic Crossfeed (BS2B) for Headphones (protected by dsp_mutex) */
    crossfeed_filter_t      crossfeed;
    bool                    crossfeed_enabled;

    /* 10-Band EQ, 16-Band Parametric EQ, ReplayGain & Channel Balance (protected by dsp_mutex) */
    equalizer_t             equalizer;

    /* Partitioned FFT Stereo Convolver (IR .wav) (protected by dsp_mutex) */
    convolver_t             convolver;

    /* True Two-Stream Equal-Power Overlap Crossfade & Gapless Queue (protected by ctx->mutex) */
    int                     next_track_fd;
    int                     next_codec_type;
    bool                    has_next_track;
    int                     crossfade_ms;

    /* Configurable USB Buffer Preset */
    buffer_preset_t         buffer_preset;

    /* Volume control (65536 = 1.0 / 100% bit-perfect direct) */
    _Atomic int32_t         software_gain;
    float                   hw_volume;
    bool                    has_hw_volume_set;
    bool                    persist_hw_vol_on_release;

    /* Seamless repeat mode */
    bool                    repeat_enabled;

    /* Keep DAC on (continuous digital silence streaming when idle/paused) */
    bool                    keep_dac_on;

    /* Host native sample rate (e.g. 192,000 Hz on Samsung, 48,000 Hz on standard Android) */
    uint32_t                host_native_sample_rate;
} driver_context_t;

static void close_owned_usb_fd_locked(driver_context_t *ctx) {
    if (!ctx) return;
    if (ctx->owns_usb_fd && ctx->usb_fd >= 0) {
        close(ctx->usb_fd);
    }
    ctx->usb_fd = -1;
    ctx->owns_usb_fd = false;
    ctx->is_device_open = false;
    ctx->active_alt = NULL;
    ctx->format_dirty = true;
}

static uint8_t active_as_iface_locked(const driver_context_t *ctx) {
    if (!ctx) return 0;
    if (ctx->is_as_claimed) return ctx->claimed_as_iface;
    if (ctx->active_alt) return ctx->active_alt->interface_num;
    return ctx->dev_info.as_interface_num;
}

static void update_cb_snapshot_locked(driver_context_t *ctx, uint8_t subslot, uint8_t channels, bool is_dop) {
    size_t fb = (size_t)subslot * (size_t)channels;
    atomic_store(&ctx->cb_subslot_size, subslot);
    atomic_store(&ctx->cb_channels, channels);
    atomic_store(&ctx->cb_frame_bytes, fb);
    atomic_store(&ctx->cb_is_dop, is_dop);
}

static bool is_hw_muted_by_volume_locked(const driver_context_t *ctx) {
    return ctx->has_hw_volume_set && ctx->hw_volume <= 0.001f;
}

/* Must be called with ctx->mutex held. Waits until any concurrent start/stop/fadeout sequence finishes without cancelling start. */
static void wait_while_starting_or_stopping_locked(driver_context_t *ctx) {
    if (!ctx) return;
    while (ctx->is_starting || ctx->is_stopping_streamer || ctx->is_stopping_decoder || ctx->is_fading_out) {
        if (ctx->is_starting) {
            pthread_cond_wait(&ctx->start_cond, &ctx->mutex);
        } else {
            pthread_cond_wait(&ctx->stop_cond, &ctx->mutex);
        }
    }
}

/* Must be called with ctx->mutex held. Waits until any concurrent stop/fadeout sequence finishes. */
static void wait_while_stopping_locked(driver_context_t *ctx) {
    if (!ctx) return;
    while (ctx->is_stopping_streamer || ctx->is_stopping_decoder || ctx->is_fading_out) {
        pthread_cond_wait(&ctx->stop_cond, &ctx->mutex);
    }
}

/* Must be called with ctx->mutex held. Cancels any concurrent start and waits until start/stop/fadeout sequences finish. */
static void cancel_and_wait_start_locked(driver_context_t *ctx) {
    if (!ctx) return;
    while (ctx->is_starting || ctx->is_stopping_streamer || ctx->is_stopping_decoder || ctx->is_fading_out) {
        if (ctx->is_starting) {
            ctx->start_cancelled = true;
            atomic_fetch_add(&ctx->start_generation, 1);
            atomic_store(&ctx->decoder_running, false);
            audio_ring_buffer_set_stopped(&ctx->ring_buffer, true);
            pthread_cond_wait(&ctx->start_cond, &ctx->mutex);
        } else {
            pthread_cond_wait(&ctx->stop_cond, &ctx->mutex);
        }
    }
}

/* Must be called with ctx->mutex held. Promotes gapless transitions whose frames have reached the DAC. */
static void drain_pending_gapless_locked(driver_context_t *ctx) {
    if (!ctx || ctx->pending_gapless_count <= 0 || !ctx->is_streaming) return;
    uint64_t streamed = atomic_load(&ctx->streamer.total_frames_streamed);
    int remaining = 0;
    for (int i = 0; i < ctx->pending_gapless_count; ++i) {
        if (streamed >= ctx->pending_gapless_thresholds[i]) {
            ctx->gapless_transitions_count++;
        } else {
            ctx->pending_gapless_thresholds[remaining++] = ctx->pending_gapless_thresholds[i];
        }
    }
    ctx->pending_gapless_count = remaining;
}

/* Must be called with ctx->mutex held. Records a gapless transition to count once threshold_frame reaches the DAC. */
static void record_pending_gapless_locked(driver_context_t *ctx, uint64_t threshold_frame) {
    if (!ctx) return;
    drain_pending_gapless_locked(ctx);
    if (!ctx->is_streaming) {
        ctx->gapless_transitions_count++;
        return;
    }
    uint64_t streamed = atomic_load(&ctx->streamer.total_frames_streamed);
    if (streamed >= threshold_frame) {
        ctx->gapless_transitions_count++;
        return;
    }
    if (ctx->pending_gapless_count < MAX_PENDING_GAPLESS) {
        ctx->pending_gapless_thresholds[ctx->pending_gapless_count++] = threshold_frame;
    } else {
        ctx->gapless_transitions_count++;
        for (int i = 1; i < MAX_PENDING_GAPLESS; ++i) {
            ctx->pending_gapless_thresholds[i - 1] = ctx->pending_gapless_thresholds[i];
        }
        ctx->pending_gapless_thresholds[MAX_PENDING_GAPLESS - 1] = threshold_frame;
    }
}

/* Must be called with ctx->mutex held. Closes and clears any queued gapless next track fd. */
static void clear_queued_next_track_locked(driver_context_t *ctx) {
    if (!ctx) return;
    if (ctx->next_track_fd >= 0) {
        close(ctx->next_track_fd);
        ctx->next_track_fd = -1;
    }
    ctx->has_next_track = false;
}

/* Must be called with ctx->mutex held. Signals the decoder to stop and returns the pthread_t to join (or 0 if none). */
static pthread_t stop_decoder_thread_locked(driver_context_t *ctx) {
    if (!ctx || !ctx->decoder_thread_alive) return 0;
    atomic_store(&ctx->decoder_running, false);
    audio_ring_buffer_set_stopped(&ctx->ring_buffer, true);
    pthread_t t = ctx->decoder_thread;
    ctx->decoder_thread = 0;
    ctx->decoder_thread_alive = false;
    return t;
}

/* Must be called with ctx->mutex held. Stops & joins decoder thread (unlocking while joining). */
static void stop_and_join_decoder_locked(driver_context_t *ctx) {
    if (!ctx) return;
    while (ctx->is_stopping_decoder) {
        pthread_cond_wait(&ctx->stop_cond, &ctx->mutex);
    }
    pthread_t t = stop_decoder_thread_locked(ctx);
    if (t != 0) {
        ctx->is_stopping_decoder = true;
        pthread_mutex_unlock(&ctx->mutex);
        pthread_join(t, NULL);
        pthread_mutex_lock(&ctx->mutex);
        ctx->is_stopping_decoder = false;
        pthread_cond_broadcast(&ctx->stop_cond);
    }
}

/* Must be called with ctx->mutex held. Stops & destroys streamer safely (unlocking during stop/join). */
static void stop_and_destroy_streamer_locked(driver_context_t *ctx, bool switch_to_alt0) {
    if (!ctx) return;
    while (ctx->is_stopping_streamer || ctx->is_fading_out) {
        pthread_cond_wait(&ctx->stop_cond, &ctx->mutex);
    }
    if (!ctx->is_streaming) return;
    ctx->is_streaming = false;
    ctx->is_stopping_streamer = true;
    pthread_mutex_unlock(&ctx->mutex);
    uac_streamer_stop_custom(&ctx->streamer, switch_to_alt0);
    uac_streamer_destroy(&ctx->streamer);
    pthread_mutex_lock(&ctx->mutex);
    ctx->is_stopping_streamer = false;
    pthread_cond_broadcast(&ctx->stop_cond);
}

static uint64_t compute_streamed_file_frames_locked(const driver_context_t *ctx) {
    if (!ctx || !ctx->is_streaming) return 0;
    uint64_t total_streamed = atomic_load(&ctx->streamer.total_frames_streamed);
    uint64_t base = ctx->streamer_frame_baseline;
    uint64_t streamed = (total_streamed >= base) ? (total_streamed - base) : 0;
    if (atomic_load(&ctx->is_resampling) && ctx->stream_sample_rate > 0) {
        streamed = (uint64_t)((double)streamed * (double)ctx->file_sample_rate * (double)ctx->playback_speed / (double)ctx->stream_sample_rate);
    }
    return streamed;
}

static int seek_active_engine_locked(driver_context_t *ctx, uint64_t frame_index) {
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        return flac_engine_seek(ctx->flac_engine, frame_index);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        return wav_engine_seek(ctx->wav_engine, frame_index);
    } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
        return aiff_engine_seek(ctx->aiff_engine, frame_index);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        return dsd_engine_seek(ctx->dsd_engine, frame_index);
    }
    return -1;
}

static uint64_t active_engine_total_frames_locked(const driver_context_t *ctx) {
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_file_info_t info;
        if (flac_engine_get_info(ctx->flac_engine, &info) == 0) return info.total_frames;
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_file_info_t info;
        if (wav_engine_get_info(ctx->wav_engine, &info) == 0) return info.total_frames;
    } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
        aiff_file_info_t info;
        if (aiff_engine_get_info(ctx->aiff_engine, &info) == 0) return info.total_frames;
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_file_info_t info;
        if (dsd_engine_get_info(ctx->dsd_engine, &info) == 0) return info.total_dop_frames;
    }
    return 0;
}

static void close_all_engines_locked(driver_context_t *ctx) {
    if (ctx->flac_engine) flac_engine_close(ctx->flac_engine);
    if (ctx->wav_engine) wav_engine_close(ctx->wav_engine);
    if (ctx->aiff_engine) aiff_engine_close(ctx->aiff_engine);
    if (ctx->dsd_engine) dsd_engine_close(ctx->dsd_engine);
    ctx->active_format = FORMAT_NONE;
    ctx->is_flac_loaded = false;
    ctx->format_dirty = true;
}

static void ensure_engines_created_locked(driver_context_t *ctx) {
    if (!ctx->flac_engine) ctx->flac_engine = flac_engine_create();
    if (!ctx->wav_engine) ctx->wav_engine = wav_engine_create();
    if (!ctx->aiff_engine) ctx->aiff_engine = aiff_engine_create();
    if (!ctx->dsd_engine) ctx->dsd_engine = dsd_engine_create();
}

static size_t read_engine_frames(
    audio_format_t fmt,
    flac_engine_t *fe,
    wav_engine_t *we,
    aiff_engine_t *ae,
    dsd_engine_t *de,
    uint8_t *buf,
    size_t frames
) {
    if (fmt == FORMAT_FLAC && fe) return flac_engine_read_frames(fe, buf, frames);
    if (fmt == FORMAT_WAV && we) return wav_engine_read_frames(we, buf, frames);
    if (fmt == FORMAT_AIFF && ae) return aiff_engine_read_frames(ae, buf, frames);
    if (fmt == FORMAT_DSD && de) return dsd_engine_read_dop_frames(de, buf, frames);
    return 0;
}

static void mix_crossfade_buffers(
    uint8_t *dst_cur,
    const uint8_t *src_next,
    size_t cur_frames,
    size_t next_frames,
    uint8_t channels,
    uint8_t subslot,
    uint64_t xfade_done,
    uint64_t xfade_total
) {
    if (!dst_cur || !src_next || cur_frames == 0 || xfade_total == 0) return;
    for (size_t f = 0; f < cur_frames; f++) {
        double t = (double)(xfade_done + f) / (double)xfade_total;
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        double w_out = cos(t * (M_PI * 0.5));
        double w_in  = sin(t * (M_PI * 0.5));
        bool has_in = (f < next_frames);

        for (uint8_t ch = 0; ch < channels; ch++) {
            size_t idx = (f * channels + ch) * subslot;
            if (subslot == 2) {
                uint16_t ua = (uint16_t)((uint16_t)dst_cur[idx] | ((uint16_t)dst_cur[idx + 1] << 8));
                uint16_t ub = has_in ? (uint16_t)((uint16_t)src_next[idx] | ((uint16_t)src_next[idx + 1] << 8)) : (uint16_t)0U;
                int16_t a = (int16_t)ua;
                int16_t b = (int16_t)ub;
                double m = (double)a * w_out + (double)b * w_in;
                if (m > 32767.0) m = 32767.0; else if (m < -32768.0) m = -32768.0;
                uint16_t uo = (uint16_t)(int16_t)m;
                dst_cur[idx] = (uint8_t)(uo & 0xFFU);
                dst_cur[idx + 1] = (uint8_t)((uo >> 8) & 0xFFU);
            } else if (subslot == 3) {
                uint32_t ua = (uint32_t)dst_cur[idx] | ((uint32_t)dst_cur[idx + 1] << 8) | ((uint32_t)dst_cur[idx + 2] << 16);
                if (ua & 0x800000U) ua |= 0xFF000000U;
                uint32_t ub = 0U;
                if (has_in) {
                    ub = (uint32_t)src_next[idx] | ((uint32_t)src_next[idx + 1] << 8) | ((uint32_t)src_next[idx + 2] << 16);
                    if (ub & 0x800000U) ub |= 0xFF000000U;
                }
                int32_t a = (int32_t)ua;
                int32_t b = (int32_t)ub;
                double m = (double)a * w_out + (double)b * w_in;
                if (m > 8388607.0) m = 8388607.0; else if (m < -8388608.0) m = -8388608.0;
                uint32_t uo = (uint32_t)(int32_t)m;
                dst_cur[idx] = (uint8_t)(uo & 0xFFU);
                dst_cur[idx + 1] = (uint8_t)((uo >> 8) & 0xFFU);
                dst_cur[idx + 2] = (uint8_t)((uo >> 16) & 0xFFU);
            } else if (subslot == 4) {
                uint32_t ua = (uint32_t)dst_cur[idx] | ((uint32_t)dst_cur[idx + 1] << 8) | ((uint32_t)dst_cur[idx + 2] << 16) | ((uint32_t)dst_cur[idx + 3] << 24);
                uint32_t ub = has_in ? ((uint32_t)src_next[idx] | ((uint32_t)src_next[idx + 1] << 8) | ((uint32_t)src_next[idx + 2] << 16) | ((uint32_t)src_next[idx + 3] << 24)) : 0U;
                int32_t a = (int32_t)ua;
                int32_t b = (int32_t)ub;
                double m = (double)a * w_out + (double)b * w_in;
                if (m > 2147483647.0) m = 2147483647.0; else if (m < -2147483648.0) m = -2147483648.0;
                uint32_t uo = (uint32_t)(int32_t)m;
                dst_cur[idx] = (uint8_t)(uo & 0xFFU);
                dst_cur[idx + 1] = (uint8_t)((uo >> 8) & 0xFFU);
                dst_cur[idx + 2] = (uint8_t)((uo >> 16) & 0xFFU);
                dst_cur[idx + 3] = (uint8_t)((uo >> 24) & 0xFFU);
            }
        }
    }
}

static bool is_next_pcm_format_compat(
    const driver_context_t *ctx,
    uint32_t nsr,
    uint8_t nbits,
    uint8_t nch,
    audio_format_t nfmt
) {
    if (!ctx || !ctx->active_alt || ctx->active_format == FORMAT_NONE) return false;
    /* Block in-place gapless DSD <-> PCM transitions (prevents DoP noise blasts & volume jumps) */
    if ((nfmt == FORMAT_DSD) != (ctx->active_format == FORMAT_DSD)) return false;
    if (atomic_load(&ctx->is_resampling)) return false;
    if (nsr != ctx->stream_sample_rate) return false;
    uint8_t cur_ch = atomic_load(&ctx->cb_channels);
    if (cur_ch == 0 || nch != cur_ch) return false;
    if (nfmt == FORMAT_DSD) {
        return ctx->active_alt->subslot_size >= 3 && ctx->active_alt->bit_resolution >= 24;
    }
    uint8_t cur_bits = ctx->is_streaming ? ctx->streamer.bit_depth : ctx->active_alt->bit_resolution;
    return nbits <= ctx->active_alt->bit_resolution &&
           (nbits == cur_bits ||
            (nbits == 16 && ctx->active_alt->subslot_size == 2) ||
            (nbits >= 24 && ctx->active_alt->subslot_size >= 3));
}

static void* decode_worker_thread(void *arg) {
    driver_context_t *ctx = (driver_context_t*)arg;
    if (!ctx) return NULL;

    pthread_mutex_lock(&ctx->mutex);
    size_t local_frame_bytes = ctx->frame_bytes;
    bool init_rs = atomic_load(&ctx->is_resampling);
    pthread_mutex_unlock(&ctx->mutex);

    if (local_frame_bytes == 0) {
        LOGE("decode_worker_thread: invalid frame_bytes == 0");
        return NULL;
    }

    LOGI("decode_worker_thread: started (is_resampling=%d, frame_bytes=%zu)", init_rs, local_frame_bytes);

    /* Always allocate resample_chunk so dynamic playback speed changes work safely without restart */
    size_t chunk_frames = 4096;
    size_t chunk_bytes = chunk_frames * local_frame_bytes;
    uint8_t *temp_chunk = (uint8_t*)malloc(chunk_bytes);
    uint8_t *ov_chunk = (uint8_t*)malloc(chunk_bytes);
    size_t resample_chunk_max_frames = chunk_frames * 4;
    uint8_t *resample_chunk = (uint8_t*)malloc(resample_chunk_max_frames * local_frame_bytes);

    if (!temp_chunk) {
        LOGE("decode_worker_thread: failed to allocate temp_chunk");
        if (ov_chunk) free(ov_chunk);
        if (resample_chunk) free(resample_chunk);
        return NULL;
    }

    /* Two-stream overlap crossfade decoder state (local to worker thread until swap) */
    bool ov_active = false;
    audio_format_t ov_fmt = FORMAT_NONE;
    flac_engine_t *ov_flac = NULL;
    wav_engine_t *ov_wav = NULL;
    aiff_engine_t *ov_aiff = NULL;
    uint64_t ov_done_frames = 0;
    uint64_t ov_total_frames = 0;

    while (atomic_load(&ctx->decoder_running)) {
        pthread_mutex_lock(&ctx->mutex);
        if (!atomic_load(&ctx->decoder_running)) {
            pthread_mutex_unlock(&ctx->mutex);
            break;
        }
        if (!ctx->is_flac_loaded || ctx->active_format == FORMAT_NONE || ctx->frame_bytes == 0) {
            pthread_mutex_unlock(&ctx->mutex);
            usleep(10000);
            continue;
        }

        /* Snapshot stream parameters under ctx->mutex */
        audio_format_t cur_fmt = ctx->active_format;
        uint8_t cur_subslot = ctx->active_alt ? ctx->active_alt->subslot_size : 3;
        uint8_t cur_ch = atomic_load(&ctx->cb_channels);
        uint32_t cur_file_sr = ctx->file_sample_rate > 0 ? ctx->file_sample_rate : 48000;
        size_t cur_frame_bytes = ctx->frame_bytes;
        if (cur_frame_bytes > local_frame_bytes) {
            pthread_mutex_unlock(&ctx->mutex);
            LOGE("decode_worker_thread: frame_bytes grew unexpectedly (%zu > %zu)", cur_frame_bytes, local_frame_bytes);
            break;
        }

        /* Check if we should start true two-stream overlap crossfade into queued next track */
        int xfade_ms = ctx->crossfade_ms;
        if (!ov_active && xfade_ms > 0 && ctx->has_next_track && ctx->next_track_fd >= 0 &&
            !atomic_load(&ctx->is_resampling) && cur_fmt != FORMAT_DSD && !ctx->repeat_enabled && ov_chunk != NULL) {
            uint64_t cur_pos = 0, cur_total = 0;
            if (cur_fmt == FORMAT_FLAC && ctx->flac_engine) {
                flac_file_info_t ci;
                if (flac_engine_get_info(ctx->flac_engine, &ci) == 0) { cur_pos = ci.current_frame; cur_total = ci.total_frames; }
            } else if (cur_fmt == FORMAT_WAV && ctx->wav_engine) {
                wav_file_info_t ci;
                if (wav_engine_get_info(ctx->wav_engine, &ci) == 0) { cur_pos = ci.current_frame; cur_total = ci.total_frames; }
            } else if (cur_fmt == FORMAT_AIFF && ctx->aiff_engine) {
                aiff_file_info_t ci;
                if (aiff_engine_get_info(ctx->aiff_engine, &ci) == 0) { cur_pos = ci.current_frame; cur_total = ci.total_frames; }
            }
            uint64_t xfade_target = (uint64_t)((double)cur_file_sr * (double)xfade_ms / 1000.0);
            if (xfade_target > 0 && cur_total > xfade_target && cur_pos + xfade_target >= cur_total) {
                int nfd = ctx->next_track_fd;
                int ncodec = ctx->next_codec_type;
                ctx->next_track_fd = -1;
                ctx->has_next_track = false;

                uint32_t nsr = 0;
                uint8_t nbits = 0, nch = 0;
                bool ov_ok = false;
                audio_format_t nfmt = FORMAT_NONE;
                if (ncodec == FORMAT_FLAC) {
                    ov_flac = flac_engine_create();
                    if (ov_flac) {
                        if (flac_engine_open_fd(ov_flac, nfd) == 0) {
                            flac_file_info_t ni;
                            if (flac_engine_get_info(ov_flac, &ni) == 0) {
                                nsr = ni.sample_rate; nbits = ni.bits_per_sample; nch = ni.channels;
                                nfmt = FORMAT_FLAC; ov_ok = true;
                            }
                        }
                        if (!ov_ok) { flac_engine_destroy(ov_flac); ov_flac = NULL; }
                    } else {
                        close(nfd);
                    }
                } else if (ncodec == FORMAT_WAV) {
                    ov_wav = wav_engine_create();
                    if (ov_wav) {
                        if (wav_engine_open_fd(ov_wav, nfd) == 0) {
                            wav_file_info_t ni;
                            if (wav_engine_get_info(ov_wav, &ni) == 0) {
                                nsr = ni.sample_rate; nbits = ni.bits_per_sample; nch = ni.channels;
                                nfmt = FORMAT_WAV; ov_ok = true;
                            }
                        }
                        if (!ov_ok) { wav_engine_destroy(ov_wav); ov_wav = NULL; }
                    } else {
                        close(nfd);
                    }
                } else if (ncodec == FORMAT_AIFF) {
                    ov_aiff = aiff_engine_create();
                    if (ov_aiff) {
                        if (aiff_engine_open_fd(ov_aiff, nfd) == 0) {
                            aiff_file_info_t ni;
                            if (aiff_engine_get_info(ov_aiff, &ni) == 0) {
                                nsr = ni.sample_rate; nbits = ni.bits_per_sample; nch = ni.channels;
                                nfmt = FORMAT_AIFF; ov_ok = true;
                            }
                        }
                        if (!ov_ok) { aiff_engine_destroy(ov_aiff); ov_aiff = NULL; }
                    } else {
                        close(nfd);
                    }
                } else {
                    /* Unrecognized codec: never passed to *_open_fd, so close here */
                    close(nfd);
                }

                if (ov_ok && is_next_pcm_format_compat(ctx, nsr, nbits, nch, nfmt)) {
                    if (nfmt == FORMAT_FLAC) flac_engine_set_dac_format(ov_flac, cur_subslot, ctx->active_alt->bit_resolution);
                    else if (nfmt == FORMAT_WAV) wav_engine_set_dac_format(ov_wav, cur_subslot, ctx->active_alt->bit_resolution);
                    else if (nfmt == FORMAT_AIFF) aiff_engine_set_dac_format(ov_aiff, cur_subslot, ctx->active_alt->bit_resolution);
                    ov_fmt = nfmt;
                    ov_done_frames = 0;
                    ov_total_frames = (cur_total > cur_pos) ? (cur_total - cur_pos) : xfade_target;
                    if (ov_total_frames < 1) ov_total_frames = xfade_target;
                    ov_active = true;
                    LOGI("decode_worker_thread: started equal-power overlap crossfade (%llu frames)", (unsigned long long)ov_total_frames);
                } else if (ov_ok) {
                    LOGI("decode_worker_thread: next track incompatible for overlap crossfade (%u Hz, %u-bit, %u ch, fmt=%d); keeping track 1 intact",
                         nsr, nbits, nch, (int)nfmt);
                    if (ov_flac) { flac_engine_destroy(ov_flac); ov_flac = NULL; }
                    if (ov_wav) { wav_engine_destroy(ov_wav); ov_wav = NULL; }
                    if (ov_aiff) { aiff_engine_destroy(ov_aiff); ov_aiff = NULL; }
                }
            }
        }

        size_t req_frames = chunk_frames;
        if (ov_active && (ov_total_frames > ov_done_frames)) {
            uint64_t ov_rem = ov_total_frames - ov_done_frames;
            if (ov_rem < req_frames) req_frames = (size_t)ov_rem;
            if (req_frames == 0) req_frames = 1;
        }
        uint64_t frames_read = read_engine_frames(
            cur_fmt, ctx->flac_engine, ctx->wav_engine, ctx->aiff_engine, ctx->dsd_engine,
            temp_chunk, req_frames
        );
        uint64_t ov_read = 0;
        if (ov_active && frames_read > 0) {
            ov_read = read_engine_frames(ov_fmt, ov_flac, ov_wav, ov_aiff, NULL, ov_chunk, (size_t)frames_read);
        }
        pthread_mutex_unlock(&ctx->mutex);

        if (frames_read > 0) {
            if (ov_active) {
                mix_crossfade_buffers(
                    temp_chunk, ov_chunk, (size_t)frames_read, (size_t)ov_read,
                    cur_ch, cur_subslot, ov_done_frames, ov_total_frames
                );
                ov_done_frames += frames_read;
            }

            static _Atomic int s_decoded_chunks = 0;
            size_t decoded_bytes = (size_t)frames_read * cur_frame_bytes;
            if (decoded_bytes >= 6 && atomic_load(&s_decoded_chunks) < 3) {
                int cnum = atomic_fetch_add(&s_decoded_chunks, 1) + 1;
                LOGI("decode_worker_thread: chunk %d decoded %llu frames (bytes: %02X %02X %02X %02X %02X %02X)",
                     cnum, (unsigned long long)frames_read,
                     temp_chunk[0], temp_chunk[1], temp_chunk[2],
                     temp_chunk[3], temp_chunk[4], temp_chunk[5]);
            }

            bool do_resample = false;
            pthread_mutex_lock(&ctx->dsp_mutex);
            bool dsp_locked = true;

            /* DSP chain (EQ, Convolver, Crossfeed) bypassed for DSD/DoP or non-stereo */
            if (cur_fmt != FORMAT_DSD && cur_ch == 2) {
                if (cur_subslot == 2) {
                    equalizer_process_16bit(&ctx->equalizer, (int16_t*)temp_chunk, (size_t)frames_read);
                } else if (cur_subslot == 3) {
                    equalizer_process_24bit(&ctx->equalizer, temp_chunk, (size_t)frames_read);
                } else if (cur_subslot == 4) {
                    equalizer_process_32bit(&ctx->equalizer, (int32_t*)temp_chunk, (size_t)frames_read);
                }

                if (ctx->convolver.enabled && ctx->convolver.has_ir) {
                    if (cur_subslot == 2) {
                        convolver_process_16bit(&ctx->convolver, (int16_t*)temp_chunk, (size_t)frames_read);
                    } else if (cur_subslot == 3) {
                        convolver_process_24bit(&ctx->convolver, temp_chunk, (size_t)frames_read);
                    } else if (cur_subslot == 4) {
                        convolver_process_32bit(&ctx->convolver, (int32_t*)temp_chunk, (size_t)frames_read);
                    }
                }

                if (cur_subslot == 2) {
                    crossfeed_process_16bit(&ctx->crossfeed, (int16_t*)temp_chunk, (size_t)frames_read);
                } else if (cur_subslot == 3) {
                    crossfeed_process_24bit(&ctx->crossfeed, temp_chunk, (size_t)frames_read);
                } else if (cur_subslot == 4) {
                    crossfeed_process_32bit(&ctx->crossfeed, (int32_t*)temp_chunk, (size_t)frames_read);
                }

                update_spectrum_from_pcm(temp_chunk, (size_t)frames_read, cur_subslot, cur_file_sr);
            }

            do_resample = (cur_fmt != FORMAT_DSD) && atomic_load(&ctx->is_resampling) && (resample_chunk != NULL);
            if (!do_resample) {
                pthread_mutex_unlock(&ctx->dsp_mutex);
                dsp_locked = false;
                size_t bytes_to_write = (size_t)frames_read * cur_frame_bytes;
                size_t written = audio_ring_buffer_write_blocking(&ctx->ring_buffer, temp_chunk, bytes_to_write);
                if (written == 0 && !atomic_load(&ctx->decoder_running)) {
                    break;
                }
            } else {
                size_t total_in = (size_t)frames_read;
                size_t in_offset = 0;
                while (in_offset < total_in && atomic_load(&ctx->decoder_running)) {
                    size_t in_avail = total_in - in_offset;
                    size_t in_cons = 0;
                    size_t out_wr = 0;
                    resampler_process(&ctx->resampler,
                                      temp_chunk + in_offset * cur_frame_bytes,
                                      in_avail,
                                      &in_cons,
                                      resample_chunk,
                                      resample_chunk_max_frames,
                                      &out_wr);
                    pthread_mutex_unlock(&ctx->dsp_mutex);
                    dsp_locked = false;

                    if (out_wr > 0) {
                        size_t bytes_to_write = out_wr * cur_frame_bytes;
                        size_t written = audio_ring_buffer_write_blocking(&ctx->ring_buffer, resample_chunk, bytes_to_write);
                        if (written == 0 && !atomic_load(&ctx->decoder_running)) {
                            goto worker_exit;
                        }
                    }
                    if (in_cons == 0 && out_wr == 0) {
                        break;
                    }
                    in_offset += in_cons;

                    if (in_offset < total_in && atomic_load(&ctx->decoder_running)) {
                        pthread_mutex_lock(&ctx->dsp_mutex);
                        dsp_locked = true;
                        if (!atomic_load(&ctx->is_resampling)) {
                            pthread_mutex_unlock(&ctx->dsp_mutex);
                            dsp_locked = false;
                            /* Speed returned to 1.0x mid-chunk: write remainder directly */
                            size_t rem_bytes = (total_in - in_offset) * cur_frame_bytes;
                            if (rem_bytes > 0) {
                                audio_ring_buffer_write_blocking(&ctx->ring_buffer, temp_chunk + in_offset * cur_frame_bytes, rem_bytes);
                            }
                            break;
                        }
                    } else {
                        break;
                    }
                }
                if (dsp_locked) {
                    pthread_mutex_unlock(&ctx->dsp_mutex);
                    dsp_locked = false;
                }
            }

            /* Promote overlap next track seamlessly once crossfade completes */
            if (ov_active && ov_done_frames >= ov_total_frames) {
                pthread_mutex_lock(&ctx->mutex);
                if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
                    flac_engine_destroy(ctx->flac_engine);
                    ctx->flac_engine = NULL;
                } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
                    wav_engine_destroy(ctx->wav_engine);
                    ctx->wav_engine = NULL;
                } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
                    aiff_engine_destroy(ctx->aiff_engine);
                    ctx->aiff_engine = NULL;
                }
                if (ov_fmt == FORMAT_FLAC) {
                    if (ctx->flac_engine) flac_engine_destroy(ctx->flac_engine);
                    ctx->flac_engine = ov_flac; ov_flac = NULL;
                } else if (ov_fmt == FORMAT_WAV) {
                    if (ctx->wav_engine) wav_engine_destroy(ctx->wav_engine);
                    ctx->wav_engine = ov_wav; ov_wav = NULL;
                } else if (ov_fmt == FORMAT_AIFF) {
                    if (ctx->aiff_engine) aiff_engine_destroy(ctx->aiff_engine);
                    ctx->aiff_engine = ov_aiff; ov_aiff = NULL;
                }
                ctx->active_format = ov_fmt;
                ctx->playback_start_frame = ov_done_frames;
                size_t buf_frames = (ctx->frame_bytes > 0) ? (audio_ring_buffer_available_read(&ctx->ring_buffer) / ctx->frame_bytes) : 0;
                uint64_t threshold = atomic_load(&ctx->streamer.total_frames_streamed) + buf_frames;
                ctx->streamer_frame_baseline = threshold;
                record_pending_gapless_locked(ctx, threshold);
                ov_active = false;
                ov_fmt = FORMAT_NONE;
                pthread_mutex_unlock(&ctx->mutex);
                LOGI("decode_worker_thread: promoted crossfaded track cleanly (start_frame=%llu)",
                     (unsigned long long)ov_done_frames);
            }
        } else {
            /* Promote overlap next track if primary ended slightly early */
            if (ov_active) {
                pthread_mutex_lock(&ctx->mutex);
                if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
                    flac_engine_destroy(ctx->flac_engine); ctx->flac_engine = NULL;
                } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
                    wav_engine_destroy(ctx->wav_engine); ctx->wav_engine = NULL;
                } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
                    aiff_engine_destroy(ctx->aiff_engine); ctx->aiff_engine = NULL;
                }
                if (ov_fmt == FORMAT_FLAC) {
                    if (ctx->flac_engine) flac_engine_destroy(ctx->flac_engine);
                    ctx->flac_engine = ov_flac; ov_flac = NULL;
                } else if (ov_fmt == FORMAT_WAV) {
                    if (ctx->wav_engine) wav_engine_destroy(ctx->wav_engine);
                    ctx->wav_engine = ov_wav; ov_wav = NULL;
                } else if (ov_fmt == FORMAT_AIFF) {
                    if (ctx->aiff_engine) aiff_engine_destroy(ctx->aiff_engine);
                    ctx->aiff_engine = ov_aiff; ov_aiff = NULL;
                }
                ctx->active_format = ov_fmt;
                ctx->playback_start_frame = ov_done_frames;
                size_t buf_frames = (ctx->frame_bytes > 0) ? (audio_ring_buffer_available_read(&ctx->ring_buffer) / ctx->frame_bytes) : 0;
                uint64_t threshold = atomic_load(&ctx->streamer.total_frames_streamed) + buf_frames;
                ctx->streamer_frame_baseline = threshold;
                record_pending_gapless_locked(ctx, threshold);
                ov_active = false;
                ov_fmt = FORMAT_NONE;
                pthread_mutex_unlock(&ctx->mutex);
                continue;
            }

            /* Genuine EOF of track */
            LOGI("decode_worker_thread: reached genuine EOF of current track");

            /* Atomically check & dequeue next track inside ctx->mutex, keeping track 1 intact until verified compatible */
            bool transitioned = false;
            pthread_mutex_lock(&ctx->mutex);
            if (ctx->has_next_track && ctx->next_track_fd >= 0) {
                int next_fd = ctx->next_track_fd;
                int next_codec = ctx->next_codec_type;
                ctx->next_track_fd = -1;
                ctx->has_next_track = false;
                LOGI("decode_worker_thread: evaluating queued next track (fd=%d, codec=%d)", next_fd, next_codec);

                flac_engine_t *tmp_flac = NULL;
                wav_engine_t *tmp_wav = NULL;
                aiff_engine_t *tmp_aiff = NULL;
                dsd_engine_t *tmp_dsd = NULL;
                audio_format_t next_fmt = FORMAT_NONE;
                bool open_ok = false;
                uint32_t next_sr = 0;
                uint8_t next_bits = 0;
                uint8_t next_ch = 0;

                if (next_codec == FORMAT_FLAC) {
                    tmp_flac = flac_engine_create();
                    if (tmp_flac && flac_engine_open_fd(tmp_flac, next_fd) == 0) {
                        flac_file_info_t info;
                        if (flac_engine_get_info(tmp_flac, &info) == 0) {
                            next_sr = info.sample_rate; next_bits = info.bits_per_sample; next_ch = info.channels;
                            next_fmt = FORMAT_FLAC; open_ok = true;
                        }
                    } else if (!tmp_flac) {
                        close(next_fd);
                    }
                } else if (next_codec == FORMAT_WAV) {
                    tmp_wav = wav_engine_create();
                    if (tmp_wav && wav_engine_open_fd(tmp_wav, next_fd) == 0) {
                        wav_file_info_t info;
                        if (wav_engine_get_info(tmp_wav, &info) == 0) {
                            next_sr = info.sample_rate; next_bits = info.bits_per_sample; next_ch = info.channels;
                            next_fmt = FORMAT_WAV; open_ok = true;
                        }
                    } else if (!tmp_wav) {
                        close(next_fd);
                    }
                } else if (next_codec == FORMAT_AIFF) {
                    tmp_aiff = aiff_engine_create();
                    if (tmp_aiff && aiff_engine_open_fd(tmp_aiff, next_fd) == 0) {
                        aiff_file_info_t info;
                        if (aiff_engine_get_info(tmp_aiff, &info) == 0) {
                            next_sr = info.sample_rate; next_bits = info.bits_per_sample; next_ch = info.channels;
                            next_fmt = FORMAT_AIFF; open_ok = true;
                        }
                    } else if (!tmp_aiff) {
                        close(next_fd);
                    }
                } else if (next_codec == FORMAT_DSD) {
                    tmp_dsd = dsd_engine_create();
                    if (tmp_dsd && dsd_engine_open_fd(tmp_dsd, next_fd) == 0) {
                        dsd_file_info_t info;
                        if (dsd_engine_get_info(tmp_dsd, &info) == 0) {
                            next_sr = info.pcm_target_rate; next_bits = 24; next_ch = info.channels;
                            next_fmt = FORMAT_DSD; open_ok = true;
                        }
                    } else if (!tmp_dsd) {
                        close(next_fd);
                    }
                } else {
                    /* Unknown codec: never handed to *_open_fd, so close here */
                    close(next_fd);
                }

                if (open_ok && is_next_pcm_format_compat(ctx, next_sr, next_bits, next_ch, next_fmt)) {
                    if (next_fmt == FORMAT_FLAC) flac_engine_set_dac_format(tmp_flac, ctx->active_alt->subslot_size, ctx->active_alt->bit_resolution);
                    else if (next_fmt == FORMAT_WAV) wav_engine_set_dac_format(tmp_wav, ctx->active_alt->subslot_size, ctx->active_alt->bit_resolution);
                    else if (next_fmt == FORMAT_AIFF) aiff_engine_set_dac_format(tmp_aiff, ctx->active_alt->subslot_size, ctx->active_alt->bit_resolution);
                    else if (next_fmt == FORMAT_DSD) dsd_engine_set_dac_format(tmp_dsd, ctx->active_alt->subslot_size, ctx->active_alt->bit_resolution);

                    /* Destroy previous active engine ONLY after verifying track 2 is ready and compatible */
                    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
                        flac_engine_destroy(ctx->flac_engine); ctx->flac_engine = NULL;
                    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
                        wav_engine_destroy(ctx->wav_engine); ctx->wav_engine = NULL;
                    } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
                        aiff_engine_destroy(ctx->aiff_engine); ctx->aiff_engine = NULL;
                    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
                        dsd_engine_destroy(ctx->dsd_engine); ctx->dsd_engine = NULL;
                    }

                    if (next_fmt == FORMAT_FLAC) {
                        if (ctx->flac_engine) flac_engine_destroy(ctx->flac_engine);
                        ctx->flac_engine = tmp_flac; tmp_flac = NULL;
                    } else if (next_fmt == FORMAT_WAV) {
                        if (ctx->wav_engine) wav_engine_destroy(ctx->wav_engine);
                        ctx->wav_engine = tmp_wav; tmp_wav = NULL;
                    } else if (next_fmt == FORMAT_AIFF) {
                        if (ctx->aiff_engine) aiff_engine_destroy(ctx->aiff_engine);
                        ctx->aiff_engine = tmp_aiff; tmp_aiff = NULL;
                    } else if (next_fmt == FORMAT_DSD) {
                        if (ctx->dsd_engine) dsd_engine_destroy(ctx->dsd_engine);
                        ctx->dsd_engine = tmp_dsd; tmp_dsd = NULL;
                    }

                    ctx->active_format = next_fmt;
                    ctx->playback_start_frame = 0;
                    size_t buf_frames = (ctx->frame_bytes > 0) ? (audio_ring_buffer_available_read(&ctx->ring_buffer) / ctx->frame_bytes) : 0;
                    uint64_t threshold = atomic_load(&ctx->streamer.total_frames_streamed) + buf_frames;
                    ctx->streamer_frame_baseline = threshold;
                    record_pending_gapless_locked(ctx, threshold);
                    transitioned = true;
                    LOGI("decode_worker_thread: seamless gapless transition succeeded (%u Hz, %u-bit, %u ch)!",
                         next_sr, next_bits, next_ch);
                } else {
                    if (open_ok) {
                        LOGI("decode_worker_thread: queued track differs in format/domain/rate (%u Hz, %u-bit, %u ch, fmt=%d); keeping track 1 intact & deferring to player switch",
                             next_sr, next_bits, next_ch, (int)next_fmt);
                    }
                    /* Do NOT close next_fd here: all 4 *_open_fd already closed it on failure,
                     * and destroy() closes it on success. */
                    if (tmp_flac) flac_engine_destroy(tmp_flac);
                    if (tmp_wav) wav_engine_destroy(tmp_wav);
                    if (tmp_aiff) aiff_engine_destroy(tmp_aiff);
                    if (tmp_dsd) dsd_engine_destroy(tmp_dsd);
                }
            }
            if (transitioned) {
                pthread_mutex_unlock(&ctx->mutex);
                continue;
            }

            if (ctx->repeat_enabled) {
                LOGI("decode_worker_thread: repeat enabled, seeking back to frame 0 for gapless loop");
                if (seek_active_engine_locked(ctx, 0) != 0) {
                    LOGE("decode_worker_thread: repeat seek to frame 0 failed; aborting repeat loop");
                    pthread_mutex_unlock(&ctx->mutex);
                    audio_ring_buffer_set_eof(&ctx->ring_buffer, true);
                    break;
                }
                pthread_mutex_lock(&ctx->dsp_mutex);
                if (atomic_load(&ctx->is_resampling)) {
                    resampler_reset(&ctx->resampler);
                }
                pthread_mutex_unlock(&ctx->dsp_mutex);
                pthread_mutex_unlock(&ctx->mutex);
                continue;
            }
            pthread_mutex_unlock(&ctx->mutex);

            audio_ring_buffer_set_eof(&ctx->ring_buffer, true);
            while (atomic_load(&ctx->decoder_running) && !audio_ring_buffer_is_eof(&ctx->ring_buffer)) {
                usleep(20000);
            }
            break;
        }
    }

worker_exit:
    if (ov_flac) flac_engine_destroy(ov_flac);
    if (ov_wav) wav_engine_destroy(ov_wav);
    if (ov_aiff) aiff_engine_destroy(ov_aiff);
    free(temp_chunk);
    if (ov_chunk) free(ov_chunk);
    if (resample_chunk) free(resample_chunk);
    LOGI("decode_worker_thread: exited");
    return NULL;
}

static size_t pcm_stream_callback(void *user_data, uint8_t *out_buffer, size_t num_frames) {
    driver_context_t *ctx = (driver_context_t*)user_data;
    if (!ctx || !out_buffer || num_frames == 0) return 0;

    size_t frame_bytes = atomic_load(&ctx->cb_frame_bytes);
    if (frame_bytes == 0) return 0;

    size_t req_bytes = num_frames * frame_bytes;
    size_t bytes_read = audio_ring_buffer_read_nonblocking(&ctx->ring_buffer, out_buffer, req_bytes);
    size_t frames_read = bytes_read / frame_bytes;
    int32_t gain = atomic_load(&ctx->software_gain);

    static _Atomic int s_pcm_calls = 0;
    if (bytes_read >= 6 && frames_read > 0 && atomic_load(&s_pcm_calls) < 3) {
        int cnum = atomic_fetch_add(&s_pcm_calls, 1) + 1;
        LOGI("pcm_stream_callback: call %d read %zu frames (bytes: %02X %02X %02X %02X %02X %02X)",
             cnum, frames_read,
             out_buffer[0], out_buffer[1], out_buffer[2],
             out_buffer[3], out_buffer[4], out_buffer[5]);
    }

    /* In DSD/DoP mode, software gain MUST be locked to unity (bit-perfect direct passthrough)
     * to avoid corrupting 0x05/0xFA markers and DSD bitstream */
    bool is_dop = atomic_load(&ctx->cb_is_dop);
    if (!is_dop && gain < 65536 && frames_read > 0) {
        uint8_t subslot = atomic_load(&ctx->cb_subslot_size);
        uint8_t ch = atomic_load(&ctx->cb_channels);
        if (ch == 0 || (size_t)subslot * (size_t)ch != frame_bytes) {
            return frames_read;
        }
        size_t total_samples = frames_read * (size_t)ch;

        if (subslot == 2) {
            int16_t *samples = (int16_t*)out_buffer;
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = (int32_t)samples[i];
                samples[i] = (int16_t)(((int64_t)s * gain) >> 16);
            }
        } else if (subslot == 3) {
            uint8_t *p = out_buffer;
            for (size_t i = 0; i < total_samples; ++i) {
                uint32_t us = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
                if (us & 0x800000U) {
                    us |= 0xFF000000U;
                }
                int32_t s = (int32_t)(((int64_t)(int32_t)us * gain) >> 16);
                uint32_t uo = (uint32_t)s;
                p[0] = (uint8_t)(uo & 0xFFU);
                p[1] = (uint8_t)((uo >> 8) & 0xFFU);
                p[2] = (uint8_t)((uo >> 16) & 0xFFU);
                p += 3;
            }
        } else if (subslot == 4) {
            int32_t *samples = (int32_t*)out_buffer;
            for (size_t i = 0; i < total_samples; ++i) {
                int64_t s = samples[i];
                samples[i] = (int32_t)((s * gain) >> 16);
            }
        }
    }

    return frames_read;
}

/* Must be called with ctx->mutex held. Releases claimed interfaces cleanly. */
static void release_and_reconnect_interfaces_locked(driver_context_t *ctx) {
    if (!ctx || ctx->usb_fd < 0) return;

    if (!ctx->is_as_claimed && !ctx->is_ac_claimed) {
        return;
    }

    uint8_t as_if = active_as_iface_locked(ctx);

    /* 1. Set streaming interface to Alt 0 (zero bandwidth) */
    if (ctx->is_as_claimed) {
        uac_set_interface_alt(ctx->usb_fd, as_if, 0);
    }

    /* 2. Restore DAC hardware volume (or keep persisted level) and unmute for Android OS */
    if (ctx->is_ac_claimed) {
        if (ctx->host_native_sample_rate > 0) {
            uac_reset_clock_to_rate(ctx->usb_fd, &ctx->dev_info, ctx->host_native_sample_rate);
        }
        if (ctx->persist_hw_vol_on_release && ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
            uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
            LOGI("release_and_reconnect: keeping persistent HW volume %.2f on release to Android OS", ctx->hw_volume);
        } else {
            uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, 1.0f);
            LOGI("release_and_reconnect: restored DAC hardware volume to 1.0f (0 dBFS Unity Gain)");
        }
        uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
    }

    /* 3. Release BOTH interfaces from usbfs BEFORE reconnecting either to kernel driver */
    if (ctx->is_as_claimed) {
        uac_release_interface(ctx->usb_fd, as_if);
        ctx->is_as_claimed = false;
        LOGI("release_and_reconnect: AS interface %u released from usbfs", as_if);
    }
    if (ctx->is_ac_claimed) {
        uac_release_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = false;
        LOGI("release_and_reconnect: AC interface %u released from usbfs", ctx->dev_info.ac_interface_num);
    }

    /* 4. Reconnect kernel driver (snd-usb-audio) to AudioControl FIRST, then AudioStreaming */
    uac_connect_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
    LOGI("release_and_reconnect: AC interface %u reconnected to kernel snd-usb-audio", ctx->dev_info.ac_interface_num);

    uac_connect_interface(ctx->usb_fd, as_if);
    LOGI("release_and_reconnect: AS interface %u reconnected to kernel snd-usb-audio", as_if);
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeResetDeviceFd(
    JNIEnv *env, jclass clazz, jint fd) {

    (void)env; (void)clazz;
    if (fd < 0) return JNI_FALSE;
    int ret1 = uac_connect_interface(fd, 1);
    int ret0 = uac_connect_interface(fd, 0);
    LOGI("nativeResetDeviceFd: reconnected kernel driver on fd=%d (if1=%d, if0=%d)", fd, ret1, ret0);
    return (ret1 == 0 || ret0 == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeResetBus(
    JNIEnv *env, jclass clazz, jint fd) {

    (void)env; (void)clazz;
    if (fd < 0) return JNI_FALSE;
    int ret1 = uac_connect_interface(fd, 1);
    int ret0 = uac_connect_interface(fd, 0);
    LOGI("nativeResetBus: reconnected kernel drivers on fd=%d (if1=%d, if0=%d)", fd, ret1, ret0);
    return (ret1 == 0 || ret0 == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeResetDevice(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    if (!ctx->is_device_open || ctx->usb_fd < 0) {
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);
    stop_and_destroy_streamer_locked(ctx, true);
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    if (ctx->is_as_claimed || ctx->is_ac_claimed) {
        release_and_reconnect_interfaces_locked(ctx);
    }
    int ret = uac_reset_device_for_dev(ctx->usb_fd, &ctx->dev_info);
    LOGI("nativeResetDevice: reconnected kernel driver on fd=%d (as=%u, ac=%u, ret=%d)",
         ctx->usb_fd, ctx->dev_info.as_interface_num, ctx->dev_info.ac_interface_num, ret);
    pthread_mutex_unlock(&ctx->mutex);
    return (ret == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeFastReleaseToKernel(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    if (!ctx->is_device_open || ctx->usb_fd < 0) {
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);
    stop_and_destroy_streamer_locked(ctx, true);
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;
    release_and_reconnect_interfaces_locked(ctx);
    close_owned_usb_fd_locked(ctx);
    LOGI("nativeFastReleaseToKernel: USB interfaces released and reconnected to kernel cleanly");
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jlong JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeInit(JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)calloc(1, sizeof(driver_context_t));
    if (!ctx) return 0;

    if (pthread_mutex_init(&ctx->mutex, NULL) != 0) {
        free(ctx);
        return 0;
    }
    if (pthread_mutex_init(&ctx->dsp_mutex, NULL) != 0) {
        pthread_mutex_destroy(&ctx->mutex);
        free(ctx);
        return 0;
    }
    if (pthread_cond_init(&ctx->start_cond, NULL) != 0) {
        pthread_mutex_destroy(&ctx->dsp_mutex);
        pthread_mutex_destroy(&ctx->mutex);
        free(ctx);
        return 0;
    }
    if (pthread_cond_init(&ctx->stop_cond, NULL) != 0) {
        pthread_cond_destroy(&ctx->start_cond);
        pthread_mutex_destroy(&ctx->dsp_mutex);
        pthread_mutex_destroy(&ctx->mutex);
        free(ctx);
        return 0;
    }

    ctx->usb_fd = -1;
    ctx->owns_usb_fd = false;
    ctx->format_dirty = true;
    atomic_init(&ctx->software_gain, 65536); /* Default to 100% bit-perfect direct passthrough */
    ctx->hw_volume = 1.0f;
    ctx->has_hw_volume_set = false;
    ctx->host_native_sample_rate = 192000;
    ctx->decoder_thread = 0;
    atomic_init(&ctx->decoder_running, false);
    ctx->decoder_thread_alive = false;
    ctx->is_starting = false;
    ctx->start_cancelled = false;
    atomic_init(&ctx->start_generation, 0);
    ctx->is_stopping_streamer = false;
    ctx->is_stopping_decoder = false;
    ctx->is_fading_out = false;
    ctx->pending_gapless_count = 0;
    atomic_init(&ctx->cb_frame_bytes, 0);
    atomic_init(&ctx->cb_subslot_size, 0);
    atomic_init(&ctx->cb_channels, 0);
    atomic_init(&ctx->cb_is_dop, false);
    atomic_init(&ctx->is_resampling, false);

    ctx->flac_engine = flac_engine_create();
    ctx->wav_engine = wav_engine_create();
    ctx->aiff_engine = aiff_engine_create();
    ctx->dsd_engine = dsd_engine_create();
    ctx->active_format = FORMAT_NONE;
    ctx->buffer_preset = BUFFER_PRESET_BALANCED;
    ctx->playback_speed = 1.0f;
    ctx->crossfade_ms = 0;
    ctx->next_track_fd = -1;
    ctx->streamer_frame_baseline = 0;
    ctx->gapless_transitions_count = 0;

    crossfeed_init(&ctx->crossfeed, 48000, 700.0, 4.5);
    ctx->crossfeed_enabled = false;
    equalizer_init(&ctx->equalizer, 48000);
    convolver_init(&ctx->convolver, 48000);

    return (jlong)(intptr_t)ctx;
}

JNIEXPORT void JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeRelease(JNIEnv *env, jobject thiz, jlong ptr) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return;

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);

    /* 1. Stop streamer FIRST (unlocked) while decoder/ring_buffer are still alive */
    stop_and_destroy_streamer_locked(ctx, true);

    /* 2. Stop & join decoder thread (unlocked) */
    stop_and_join_decoder_locked(ctx);

    /* 3. Destroy ring buffer after all threads referencing it are stopped */
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    /* 4. Release USB interfaces */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
    }
    close_owned_usb_fd_locked(ctx);

    if (ctx->flac_engine) { flac_engine_destroy(ctx->flac_engine); ctx->flac_engine = NULL; }
    if (ctx->wav_engine) { wav_engine_destroy(ctx->wav_engine); ctx->wav_engine = NULL; }
    if (ctx->aiff_engine) { aiff_engine_destroy(ctx->aiff_engine); ctx->aiff_engine = NULL; }
    if (ctx->dsd_engine) { dsd_engine_destroy(ctx->dsd_engine); ctx->dsd_engine = NULL; }

    pthread_mutex_lock(&ctx->dsp_mutex);
    convolver_destroy(&ctx->convolver);
    pthread_mutex_unlock(&ctx->dsp_mutex);

    ctx->active_format = FORMAT_NONE;
    ctx->is_flac_loaded = false;
    pthread_mutex_unlock(&ctx->mutex);

    pthread_cond_destroy(&ctx->stop_cond);
    pthread_cond_destroy(&ctx->start_cond);
    pthread_mutex_destroy(&ctx->dsp_mutex);
    pthread_mutex_destroy(&ctx->mutex);

    free(ctx);
}

JNIEXPORT void JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeCloseDevice(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return;

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);

    /* 1. Stop streamer FIRST (fades out, Hardware Mutes, Alt 0) while decoder is alive */
    if (ctx->is_streaming) {
        ctx->playback_start_frame += compute_streamed_file_frames_locked(ctx);
        ctx->streamer_frame_baseline = 0;
        stop_and_destroy_streamer_locked(ctx, true);
    }

    /* 2. Now stop decoder worker thread */
    stop_and_join_decoder_locked(ctx);

    /* 3. Destroy ring buffer */
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    /* 4. Release interfaces back to kernel snd-usb-audio */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        close_owned_usb_fd_locked(ctx);
        LOGI("nativeCloseDevice: USB exclusive control released back to Android OS (snd-usb-audio reconnected)");
    }
    pthread_mutex_unlock(&ctx->mutex);
}

JNIEXPORT jint JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeOpenDevice(
    JNIEnv *env, jobject thiz, jlong ptr, jint fd, jbyteArray raw_desc, jint vendor_id, jint product_id) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || fd < 0 || !raw_desc) return -1;

    jsize desc_len = (*env)->GetArrayLength(env, raw_desc);
    if (desc_len < 9) return -1;

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);

    /* Always stop streamer/decoder before re-opening a device */
    if (ctx->is_streaming) {
        ctx->playback_start_frame += compute_streamed_file_frames_locked(ctx);
        ctx->streamer_frame_baseline = 0;
        stop_and_destroy_streamer_locked(ctx, true);
    }
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
    }
    close_owned_usb_fd_locked(ctx);

    jbyte *desc_bytes = (*env)->GetByteArrayElements(env, raw_desc, NULL);
    if (!desc_bytes) {
        LOGE("nativeOpenDevice: GetByteArrayElements returned NULL");
        pthread_mutex_unlock(&ctx->mutex);
        return -1;
    }

    LOGI("nativeOpenDevice: fd=%d, raw_desc_len=%d, vid=0x%04x, pid=0x%04x",
         fd, (int)desc_len, (uint16_t)vendor_id, (uint16_t)product_id);
    int parse_ret = uac_parse_descriptors((const uint8_t*)desc_bytes, (size_t)desc_len, &ctx->dev_info);
    (*env)->ReleaseByteArrayElements(env, raw_desc, desc_bytes, JNI_ABORT);

    if (parse_ret < 0) {
        LOGE("nativeOpenDevice: uac_parse_descriptors failed: %d", parse_ret);
        pthread_mutex_unlock(&ctx->mutex);
        return parse_ret;
    }

    int dup_fd = dup(fd);
    if (dup_fd < 0) {
        LOGE("nativeOpenDevice: dup(fd=%d) failed", fd);
        pthread_mutex_unlock(&ctx->mutex);
        return -1;
    }

    ctx->dev_info.vendor_id = (uint16_t)vendor_id;
    ctx->dev_info.product_id = (uint16_t)product_id;
    ctx->usb_fd = dup_fd;
    ctx->owns_usb_fd = true;
    ctx->is_device_open = true;
    ctx->format_dirty = true;
    ctx->is_as_claimed = false;
    ctx->claimed_as_iface = ctx->dev_info.as_interface_num;
    ctx->active_alt = NULL;

    /* Claim AudioControl interface so class control transfers (clock, volume) do not return EBUSY */
    int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
    ctx->is_ac_claimed = (ac_claim == 0);
    LOGI("nativeOpenDevice: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);

    /* If UAC 2.0, dynamically discover actual hardware supported sample rates from Clock Source */
    if (ctx->dev_info.uac_version == UAC_VERSION_2) {
        uint8_t clk_id = ctx->dev_info.primary_clock_id;
        if (clk_id == 0 && ctx->dev_info.num_clock_sources > 0) {
            clk_id = ctx->dev_info.clock_sources[0].clock_id;
        }
        if (clk_id != 0) {
            uint32_t disc_rates[MAX_SAMPLE_RATES] = {0};
            uint8_t num_disc = 0;
            bool is_cont = false;
            uint32_t min_r = 0;
            uint32_t max_r = 0;
            int qret = uac2_query_sample_rate_ranges(
                ctx->usb_fd,
                &ctx->dev_info,
                clk_id,
                disc_rates,
                MAX_SAMPLE_RATES,
                &num_disc,
                &is_cont,
                &min_r,
                &max_r
            );
            if (qret == 0 && (num_disc > 0 || is_cont)) {
                uac_update_device_sample_rates(&ctx->dev_info, disc_rates, num_disc, is_cont, min_r, max_r);
                LOGI("nativeOpenDevice: hardware clock range discovered: %u rates (min=%u, max=%u, cont=%d)",
                     num_disc, min_r, max_r, is_cont);
            }
        }
    }

    if (ctx->is_ac_claimed) {
        if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
            uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
            LOGI("nativeOpenDevice: smoothly ramped DAC hardware volume to %.2f", ctx->hw_volume);
        }
        uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, is_hw_muted_by_volume_locked(ctx));
    }

    ctx->host_native_sample_rate = 192000;

    pthread_mutex_unlock(&ctx->mutex);
    return 0;
}

JNIEXPORT jstring JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetDeviceDump(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return safe_new_string_utf(env, "No USB DAC connected");

    pthread_mutex_lock(&ctx->mutex);
    if (!ctx->is_device_open) {
        pthread_mutex_unlock(&ctx->mutex);
        return safe_new_string_utf(env, "No USB DAC connected");
    }
    char dump_buf[2048];
    uac_dump_info(&ctx->dev_info, dump_buf, sizeof(dump_buf));
    pthread_mutex_unlock(&ctx->mutex);
    return safe_new_string_utf(env, dump_buf);
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeLoadFlacPath(
    JNIEnv *env, jobject thiz, jlong ptr, jstring path_str) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !path_str) return JNI_FALSE;

    const char *path = (*env)->GetStringUTFChars(env, path_str, NULL);
    if (!path) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);
    if (ctx->is_streaming) {
        uac_streamer_set_silent_mode(&ctx->streamer, true);
    }
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_flush(&ctx->ring_buffer);

    ctx->playback_start_frame = 0;
    ctx->streamer_frame_baseline = ctx->is_streaming ? atomic_load(&ctx->streamer.total_frames_streamed) : 0;
    ctx->gapless_transitions_count = 0;
    ctx->pending_gapless_count = 0;

    ensure_engines_created_locked(ctx);
    close_all_engines_locked(ctx);

    int ret = -1;
    size_t path_len = strlen(path);
    if (path_len > 4 && (strcasecmp(path + path_len - 4, ".wav") == 0 || (path_len > 5 && strcasecmp(path + path_len - 5, ".wave") == 0))) {
        if (ctx->wav_engine) ret = wav_engine_open_file(ctx->wav_engine, path);
        if (ret == 0) ctx->active_format = FORMAT_WAV;
    } else if ((path_len > 5 && strcasecmp(path + path_len - 5, ".aiff") == 0) ||
               (path_len > 4 && strcasecmp(path + path_len - 4, ".aif") == 0) ||
               (path_len > 5 && strcasecmp(path + path_len - 5, ".aifc") == 0)) {
        if (ctx->aiff_engine) ret = aiff_engine_open_file(ctx->aiff_engine, path);
        if (ret == 0) ctx->active_format = FORMAT_AIFF;
    } else if (path_len > 4 && (strcasecmp(path + path_len - 4, ".dsf") == 0 || strcasecmp(path + path_len - 4, ".dff") == 0)) {
        if (ctx->dsd_engine) ret = dsd_engine_open_file(ctx->dsd_engine, path);
        if (ret == 0) ctx->active_format = FORMAT_DSD;
    } else {
        if (ctx->flac_engine) ret = flac_engine_open_file(ctx->flac_engine, path);
        if (ret == 0) {
            ctx->active_format = FORMAT_FLAC;
        } else {
            if (ctx->wav_engine) ret = wav_engine_open_file(ctx->wav_engine, path);
            if (ret == 0) {
                ctx->active_format = FORMAT_WAV;
            } else {
                if (ctx->aiff_engine) ret = aiff_engine_open_file(ctx->aiff_engine, path);
                if (ret == 0) {
                    ctx->active_format = FORMAT_AIFF;
                } else {
                    if (ctx->dsd_engine) ret = dsd_engine_open_file(ctx->dsd_engine, path);
                    if (ret == 0) ctx->active_format = FORMAT_DSD;
                }
            }
        }
    }

    ctx->is_flac_loaded = (ret == 0);
    bool loaded = ctx->is_flac_loaded;
    pthread_mutex_unlock(&ctx->mutex);

    (*env)->ReleaseStringUTFChars(env, path_str, path);
    return loaded ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeLoadFlacFd(
    JNIEnv *env, jobject thiz, jlong ptr, jint fd) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || fd < 0) {
        if (fd >= 0) close(fd);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);
    if (ctx->is_streaming) {
        uac_streamer_set_silent_mode(&ctx->streamer, true);
    }
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_flush(&ctx->ring_buffer);

    ctx->playback_start_frame = 0;
    ctx->streamer_frame_baseline = ctx->is_streaming ? atomic_load(&ctx->streamer.total_frames_streamed) : 0;
    ctx->gapless_transitions_count = 0;
    ctx->pending_gapless_count = 0;

    ensure_engines_created_locked(ctx);
    close_all_engines_locked(ctx);

    /* Detect file format from header magic bytes */
    uint8_t magic[12];
    memset(magic, 0, sizeof(magic));
    if (lseek(fd, 0, SEEK_SET) < 0) {
        LOGE("nativeLoadFlacFd: lseek failed on fd=%d", fd);
        close(fd);
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    ssize_t nread = read(fd, magic, sizeof(magic));
    if (nread < 0) {
        LOGE("nativeLoadFlacFd: read failed on fd=%d", fd);
        close(fd);
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    lseek(fd, 0, SEEK_SET);

    if (nread >= 4 && memcmp(magic, "fLaC", 4) == 0) {
        LOGI("nativeLoadFlacFd: detected FLAC container");
        if (!ctx->flac_engine) {
            close(fd);
        } else {
            if (flac_engine_open_fd(ctx->flac_engine, fd) == 0) {
                ctx->active_format = FORMAT_FLAC;
                ctx->is_flac_loaded = true;
                flac_file_info_t info;
                if (flac_engine_get_info(ctx->flac_engine, &info) == 0) {
                    LOGI("nativeLoadFlacFd [FLAC]: fd=%d, rate=%u, bits=%u, ch=%u, total_frames=%llu",
                         fd, info.sample_rate, info.bits_per_sample, info.channels, (unsigned long long)info.total_frames);
                }
            }
        }
    } else if (nread >= 4 && (memcmp(magic, "RIFF", 4) == 0 || memcmp(magic, "RIFX", 4) == 0 || memcmp(magic, "RF64", 4) == 0)) {
        LOGI("nativeLoadFlacFd: detected WAV/RIFF container");
        if (!ctx->wav_engine) {
            close(fd);
        } else {
            if (wav_engine_open_fd(ctx->wav_engine, fd) == 0) {
                ctx->active_format = FORMAT_WAV;
                ctx->is_flac_loaded = true;
                wav_file_info_t info;
                if (wav_engine_get_info(ctx->wav_engine, &info) == 0) {
                    LOGI("nativeLoadFlacFd [WAV]: fd=%d, rate=%u, bits=%u, ch=%u, total_frames=%llu",
                         fd, info.sample_rate, info.bits_per_sample, info.channels, (unsigned long long)info.total_frames);
                }
            }
        }
    } else if (nread >= 12 && memcmp(magic, "FORM", 4) == 0 && (memcmp(magic + 8, "AIFF", 4) == 0 || memcmp(magic + 8, "AIFC", 4) == 0)) {
        LOGI("nativeLoadFlacFd: detected AIFF/AIFC container");
        if (!ctx->aiff_engine) {
            close(fd);
        } else {
            if (aiff_engine_open_fd(ctx->aiff_engine, fd) == 0) {
                ctx->active_format = FORMAT_AIFF;
                ctx->is_flac_loaded = true;
                aiff_file_info_t info;
                if (aiff_engine_get_info(ctx->aiff_engine, &info) == 0) {
                    LOGI("nativeLoadFlacFd [AIFF]: fd=%d, rate=%u, bits=%u, ch=%u, total_frames=%llu",
                         fd, info.sample_rate, info.bits_per_sample, info.channels, (unsigned long long)info.total_frames);
                }
            }
        }
    } else if (nread >= 4 && (memcmp(magic, "DSD ", 4) == 0 || memcmp(magic, "FRM8", 4) == 0)) {
        LOGI("nativeLoadFlacFd: detected DSD container (DSF/DFF DoP)");
        if (!ctx->dsd_engine) {
            close(fd);
        } else {
            if (dsd_engine_open_fd(ctx->dsd_engine, fd) == 0) {
                ctx->active_format = FORMAT_DSD;
                ctx->is_flac_loaded = true;
                dsd_file_info_t info;
                if (dsd_engine_get_info(ctx->dsd_engine, &info) == 0) {
                    LOGI("nativeLoadFlacFd [DSD/%s]: fd=%d, dsd_rate=%u, pcm_target=%u, ch=%u, total_dop_frames=%llu",
                         (info.format_type == DSD_TYPE_DFF) ? "DFF" : "DSF",
                         fd, info.dsd_sample_rate, info.pcm_target_rate, info.channels, (unsigned long long)info.total_dop_frames);
                }
            }
        }
    } else {
        /* Fallback attempt: FLAC -> WAV -> AIFF -> DSD.
         * All 4 *_open_fd take ownership of the fd passed to them (closing it on failure). */
        LOGI("nativeLoadFlacFd: unknown magic, trying FLAC -> WAV -> AIFF -> DSD fallback");
        if (ctx->flac_engine) {
            int dup_fd = dup(fd);
            if (dup_fd >= 0) {
                lseek(dup_fd, 0, SEEK_SET);
                if (flac_engine_open_fd(ctx->flac_engine, dup_fd) == 0) {
                    ctx->active_format = FORMAT_FLAC;
                    ctx->is_flac_loaded = true;
                    close(fd);
                }
            }
        }
        if (!ctx->is_flac_loaded && ctx->wav_engine) {
            int dup_fd = dup(fd);
            if (dup_fd >= 0) {
                lseek(dup_fd, 0, SEEK_SET);
                if (wav_engine_open_fd(ctx->wav_engine, dup_fd) == 0) {
                    ctx->active_format = FORMAT_WAV;
                    ctx->is_flac_loaded = true;
                    close(fd);
                }
            }
        }
        if (!ctx->is_flac_loaded && ctx->aiff_engine) {
            int dup_fd = dup(fd);
            if (dup_fd >= 0) {
                lseek(dup_fd, 0, SEEK_SET);
                if (aiff_engine_open_fd(ctx->aiff_engine, dup_fd) == 0) {
                    ctx->active_format = FORMAT_AIFF;
                    ctx->is_flac_loaded = true;
                    close(fd);
                }
            }
        }
        if (!ctx->is_flac_loaded) {
            if (!ctx->dsd_engine) {
                close(fd);
            } else {
                lseek(fd, 0, SEEK_SET);
                if (dsd_engine_open_fd(ctx->dsd_engine, fd) == 0) {
                    ctx->active_format = FORMAT_DSD;
                    ctx->is_flac_loaded = true;
                }
            }
        }
    }

    bool loaded = ctx->is_flac_loaded;
    pthread_mutex_unlock(&ctx->mutex);
    return loaded ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jobject JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetFlacMetadata(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return NULL;

    uint32_t sample_rate = 0;
    uint8_t bits_per_sample = 0;
    uint8_t channels = 0;
    uint64_t total_frames = 0;
    uint64_t current_frame = 0;
    char title[256] = {0};
    char artist[256] = {0};
    char album[256] = {0};
    const char *format_str = "";
    bool ok = false;

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->is_flac_loaded && ctx->active_format != FORMAT_NONE) {
        if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
            flac_file_info_t info;
            if (flac_engine_get_info(ctx->flac_engine, &info) == 0) {
                sample_rate = info.sample_rate;
                bits_per_sample = info.bits_per_sample;
                channels = info.channels;
                total_frames = info.total_frames;
                current_frame = info.current_frame;
                strncpy(title, info.title, sizeof(title) - 1);
                strncpy(artist, info.artist, sizeof(artist) - 1);
                strncpy(album, info.album, sizeof(album) - 1);
                format_str = "FLAC";
                ok = true;
            }
        } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
            wav_file_info_t info;
            if (wav_engine_get_info(ctx->wav_engine, &info) == 0) {
                sample_rate = info.sample_rate;
                bits_per_sample = info.bits_per_sample;
                channels = info.channels;
                total_frames = info.total_frames;
                current_frame = info.current_frame;
                strncpy(title, info.title, sizeof(title) - 1);
                strncpy(artist, info.artist, sizeof(artist) - 1);
                strncpy(album, info.album, sizeof(album) - 1);
                format_str = "WAV";
                ok = true;
            }
        } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
            aiff_file_info_t info;
            if (aiff_engine_get_info(ctx->aiff_engine, &info) == 0) {
                sample_rate = info.sample_rate;
                bits_per_sample = info.bits_per_sample;
                channels = info.channels;
                total_frames = info.total_frames;
                current_frame = info.current_frame;
                strncpy(title, info.title, sizeof(title) - 1);
                strncpy(artist, info.artist, sizeof(artist) - 1);
                strncpy(album, info.album, sizeof(album) - 1);
                format_str = "AIFF";
                ok = true;
            }
        } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
            dsd_file_info_t info;
            if (dsd_engine_get_info(ctx->dsd_engine, &info) == 0) {
                sample_rate = info.pcm_target_rate;
                bits_per_sample = 24; /* DoP is 24-bit PCM */
                channels = info.channels;
                total_frames = info.total_dop_frames;
                current_frame = info.current_dop_frame;
                strncpy(title, info.title, sizeof(title) - 1);
                strncpy(artist, info.artist, sizeof(artist) - 1);
                strncpy(album, info.album, sizeof(album) - 1);
                format_str = "DSD";
                ok = true;
            }
        }
    }
    pthread_mutex_unlock(&ctx->mutex);

    if (!ok) return NULL;

    jclass cls = (*env)->FindClass(env, "com/audiophile/bitperfect/player/FlacMetadata");
    if (!cls) return NULL;

    jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>",
        "(IIIJJLjava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
    if (!ctor) return NULL;

    jstring jtitle = safe_new_string_utf(env, title);
    jstring jartist = safe_new_string_utf(env, artist);
    jstring jalbum = safe_new_string_utf(env, album);
    jstring jformat = safe_new_string_utf(env, format_str);
    if (!jtitle || !jartist || !jalbum || !jformat) {
        if (jtitle) (*env)->DeleteLocalRef(env, jtitle);
        if (jartist) (*env)->DeleteLocalRef(env, jartist);
        if (jalbum) (*env)->DeleteLocalRef(env, jalbum);
        if (jformat) (*env)->DeleteLocalRef(env, jformat);
        return NULL;
    }

    jobject obj = (*env)->NewObject(env, cls, ctor,
        (jint)sample_rate,
        (jint)bits_per_sample,
        (jint)channels,
        (jlong)total_frames,
        (jlong)current_frame,
        jtitle, jartist, jalbum, jformat);

    (*env)->DeleteLocalRef(env, jtitle);
    (*env)->DeleteLocalRef(env, jartist);
    (*env)->DeleteLocalRef(env, jalbum);
    (*env)->DeleteLocalRef(env, jformat);
    return obj;
}

static bool get_active_track_format_locked(
    const driver_context_t *ctx,
    uint32_t *out_sr,
    uint8_t *out_bits,
    uint8_t *out_ch
) {
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_file_info_t info;
        if (flac_engine_get_info(ctx->flac_engine, &info) != 0) return false;
        *out_sr = info.sample_rate; *out_bits = info.bits_per_sample; *out_ch = info.channels;
        return true;
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_file_info_t info;
        if (wav_engine_get_info(ctx->wav_engine, &info) != 0) return false;
        *out_sr = info.sample_rate; *out_bits = info.bits_per_sample; *out_ch = info.channels;
        return true;
    } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
        aiff_file_info_t info;
        if (aiff_engine_get_info(ctx->aiff_engine, &info) != 0) return false;
        *out_sr = info.sample_rate; *out_bits = info.bits_per_sample; *out_ch = info.channels;
        return true;
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_file_info_t info;
        if (dsd_engine_get_info(ctx->dsd_engine, &info) != 0) return false;
        *out_sr = info.pcm_target_rate; *out_bits = 24; *out_ch = info.channels;
        return true;
    }
    return false;
}

static void set_active_engine_dac_format_locked(driver_context_t *ctx, uint8_t subslot, uint8_t bit_res) {
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_engine_set_dac_format(ctx->flac_engine, subslot, bit_res);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_engine_set_dac_format(ctx->wav_engine, subslot, bit_res);
    } else if (ctx->active_format == FORMAT_AIFF && ctx->aiff_engine) {
        aiff_engine_set_dac_format(ctx->aiff_engine, subslot, bit_res);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_engine_set_dac_format(ctx->dsd_engine, subslot, bit_res);
    }
}

static void reinit_dsp_for_rate_locked(driver_context_t *ctx, uint32_t stream_rate) {
    pthread_mutex_lock(&ctx->dsp_mutex);
    crossfeed_init(&ctx->crossfeed, stream_rate, 700.0, 4.5);
    crossfeed_set_enabled(&ctx->crossfeed, ctx->crossfeed_enabled);
    equalizer_set_sample_rate(&ctx->equalizer, stream_rate);
    equalizer_reset(&ctx->equalizer);
    convolver_set_sample_rate(&ctx->convolver, stream_rate);
    convolver_reset(&ctx->convolver);
    pthread_mutex_unlock(&ctx->dsp_mutex);
}

static int configure_resampler_locked(
    driver_context_t *ctx,
    uint32_t sample_rate,
    uint32_t stream_sample_rate,
    uint8_t channels,
    uint8_t subslot_size
) {
    bool speed_active = (fabsf(ctx->playback_speed - 1.0f) > 0.005f) && (ctx->active_format != FORMAT_DSD);
    ctx->file_sample_rate = sample_rate;
    ctx->stream_sample_rate = stream_sample_rate;
    pthread_mutex_lock(&ctx->dsp_mutex);
    int ret = 0;
    if ((stream_sample_rate != sample_rate || speed_active) && ctx->active_format != FORMAT_DSD) {
        uint32_t eff_in_rate = (uint32_t)((double)sample_rate * (double)ctx->playback_speed);
        if (eff_in_rate < 4000) eff_in_rate = 4000;
        ret = resampler_init(&ctx->resampler, eff_in_rate, stream_sample_rate, channels, subslot_size);
        atomic_store(&ctx->is_resampling, (ret == 0));
        LOGI("configure_resampler: %u Hz (speed=%.2fx -> %u) -> %u Hz (ret=%d)",
             sample_rate, ctx->playback_speed, eff_in_rate, stream_sample_rate, ret);
    } else {
        atomic_store(&ctx->is_resampling, false);
    }
    pthread_mutex_unlock(&ctx->dsp_mutex);
    return ret;
}

static bool start_playback_internal(driver_context_t *ctx, bool is_resume) {
    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);

    if (!ctx->is_device_open || !ctx->is_flac_loaded || ctx->usb_fd < 0 || ctx->active_format == FORMAT_NONE) {
        LOGE("start_playback_internal: cannot start (open=%d, loaded=%d, fd=%d, fmt=%d)",
             ctx->is_device_open, ctx->is_flac_loaded, ctx->usb_fd, (int)ctx->active_format);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    /* Fast path for resume when streamer is already active in silent mode AND format matches exactly */
    if (is_resume && ctx->is_streaming && atomic_load(&ctx->streamer.silent_mode)) {
        uint32_t fr_sr = 0;
        uint8_t fr_bits = 0;
        uint8_t fr_ch = 0;
        bool is_dop = (ctx->active_format == FORMAT_DSD);
        bool speed_active = (fabsf(ctx->playback_speed - 1.0f) > 0.005f) && !is_dop;
        bool format_matches = !ctx->format_dirty &&
                              ctx->active_alt != NULL &&
                              ctx->active_alt == ctx->streamer.alt_setting &&
                              get_active_track_format_locked(ctx, &fr_sr, &fr_bits, &fr_ch) &&
                              fr_sr > 0 && fr_ch > 0 &&
                              ctx->stream_sample_rate > 0 &&
                              ctx->stream_sample_rate == ctx->streamer.sample_rate &&
                              ctx->file_sample_rate == fr_sr &&
                              fr_ch == ctx->streamer.channels &&
                              ctx->frame_bytes == (size_t)ctx->active_alt->subslot_size * (size_t)fr_ch &&
                              is_dop == atomic_load(&ctx->streamer.is_dop) &&
                              !(speed_active && !atomic_load(&ctx->is_resampling)) &&
                              (!is_dop || (ctx->active_alt->subslot_size >= 3 &&
                                           ctx->active_alt->bit_resolution >= 24 &&
                                           ctx->stream_sample_rate == fr_sr));

        if (!format_matches) {
            LOGI("nativeResumePlayback: format dirty or mismatched (dirty=%d, sr=%u, stream=%u, ch=%u, dop=%d); using full reconfigure",
                 ctx->format_dirty, fr_sr, ctx->stream_sample_rate, fr_ch, is_dop);
        } else {
            LOGI("nativeResumePlayback: silent stream active, restarting decoder from frame %llu",
                 (unsigned long long)ctx->playback_start_frame);
            stop_and_join_decoder_locked(ctx);
            if (!ctx->is_streaming || !ctx->is_device_open || !atomic_load(&ctx->ring_buffer.initialized)) {
                pthread_mutex_unlock(&ctx->mutex);
                return false;
            }
            set_active_engine_dac_format_locked(ctx, ctx->active_alt->subslot_size, ctx->active_alt->bit_resolution);
            audio_ring_buffer_flush(&ctx->ring_buffer);
            audio_ring_buffer_reset_stopped(&ctx->ring_buffer);
            ctx->pending_gapless_count = 0;

            atomic_store(&ctx->cb_is_dop, is_dop);
            atomic_store(&ctx->streamer.is_dop, is_dop);
            atomic_store(&ctx->streamer.suppress_hw_unmute, is_hw_muted_by_volume_locked(ctx));

            ctx->streamer_frame_baseline = atomic_load(&ctx->streamer.total_frames_streamed);
            reinit_dsp_for_rate_locked(ctx, ctx->stream_sample_rate);
            pthread_mutex_lock(&ctx->dsp_mutex);
            if (atomic_load(&ctx->is_resampling)) resampler_reset(&ctx->resampler);
            pthread_mutex_unlock(&ctx->dsp_mutex);

            seek_active_engine_locked(ctx, ctx->playback_start_frame);

            ctx->is_starting = true;
            ctx->start_cancelled = false;
            uint64_t my_gen = atomic_fetch_add(&ctx->start_generation, 1) + 1;
            size_t prebuffer_bytes = (size_t)ctx->stream_sample_rate / 6 * ctx->frame_bytes;

            atomic_store(&ctx->decoder_running, true);
            if (pthread_create(&ctx->decoder_thread, NULL, decode_worker_thread, ctx) != 0) {
                atomic_store(&ctx->decoder_running, false);
                ctx->decoder_thread_alive = false;
                ctx->decoder_thread = 0;
                ctx->is_starting = false;
                pthread_cond_broadcast(&ctx->start_cond);
                pthread_mutex_unlock(&ctx->mutex);
                return false;
            }
            ctx->decoder_thread_alive = true;
            pthread_mutex_unlock(&ctx->mutex);

            int wait_attempts = 0;
            while (wait_attempts++ < 30 &&
                   audio_ring_buffer_available_read(&ctx->ring_buffer) < prebuffer_bytes &&
                   atomic_load(&ctx->decoder_running) &&
                   atomic_load(&ctx->start_generation) == my_gen) {
                usleep(5000);
            }

            pthread_mutex_lock(&ctx->mutex);
            bool ok = !ctx->start_cancelled && atomic_load(&ctx->start_generation) == my_gen &&
                      ctx->is_streaming && ctx->is_device_open && atomic_load(&ctx->decoder_running);
            if (ok) {
                uac_streamer_set_silent_mode(&ctx->streamer, false);
                if (!is_hw_muted_by_volume_locked(ctx)) {
                    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
                }
            } else {
                stop_and_join_decoder_locked(ctx);
            }
            ctx->is_starting = false;
            pthread_cond_broadcast(&ctx->start_cond);
            pthread_mutex_unlock(&ctx->mutex);
            return ok;
        }
    }

    if (is_resume && ctx->is_streaming && !ctx->format_dirty) {
        pthread_mutex_unlock(&ctx->mutex);
        return true;
    }

    uint32_t sample_rate = 0;
    uint8_t bits_per_sample = 0;
    uint8_t channels = 0;
    if (!get_active_track_format_locked(ctx, &sample_rate, &bits_per_sample, &channels) ||
        sample_rate == 0 || channels == 0) {
        LOGE("start_playback_internal: invalid track format");
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    uint32_t stream_sample_rate = sample_rate;
    const uac_alt_setting_t *alt = uac_find_best_alt_setting(
        &ctx->dev_info,
        sample_rate,
        bits_per_sample,
        channels,
        &stream_sample_rate
    );

    if (!alt || alt->ep_out_addr == 0 || (alt->subslot_size != 2 && alt->subslot_size != 3 && alt->subslot_size != 4)) {
        LOGE("start_playback_internal: no valid playback alt setting found!");
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    bool is_dop = (ctx->active_format == FORMAT_DSD);
    if (is_dop && (alt->subslot_size < 3 || alt->bit_resolution < 24 || stream_sample_rate != sample_rate)) {
        LOGE("start_playback_internal: DSD/DoP requires native %u Hz with >=3-byte subslot and >=24-bit resolution "
             "(got %u Hz, subslot=%u, bit_res=%u)",
             sample_rate, stream_sample_rate, alt->subslot_size, alt->bit_resolution);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }
    const uac_alt_setting_t *prev_alt = ctx->active_alt;
    size_t target_frame_bytes = (size_t)alt->subslot_size * (size_t)channels;
    if (target_frame_bytes == 0) {
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    int cur_st = ctx->is_streaming ? atomic_load(&ctx->streamer.state) : STREAMER_STATE_STOPPED;
    bool can_reuse_streamer = (!is_resume &&
                               ctx->is_streaming &&
                               cur_st == STREAMER_STATE_PLAYING &&
                               ctx->streamer.sample_rate == stream_sample_rate &&
                               ctx->streamer.alt_setting == alt &&
                               ctx->streamer.channels == channels &&
                               ctx->streamer.bit_depth == alt->bit_resolution &&
                               atomic_load(&ctx->streamer.is_dop) == is_dop &&
                               ctx->frame_bytes == target_frame_bytes &&
                               atomic_load(&ctx->ring_buffer.initialized));

    if (can_reuse_streamer) {
        LOGI("nativeStartPlayback: SEAMLESS REUSE! Streamer already running at %u Hz (alt=%u, %u-bit, %u ch, dop=%d)",
             stream_sample_rate, alt->alt_setting_idx, alt->bit_resolution, channels, is_dop);
        uac_streamer_set_silent_mode(&ctx->streamer, true);
        stop_and_join_decoder_locked(ctx);

        if (!ctx->is_streaming || !ctx->is_device_open || !atomic_load(&ctx->ring_buffer.initialized)) {
            pthread_mutex_unlock(&ctx->mutex);
            return false;
        }

        ctx->active_alt = alt;
        if (configure_resampler_locked(ctx, sample_rate, stream_sample_rate, channels, alt->subslot_size) != 0) {
            LOGE("nativeStartPlayback: resampler_init failed in reuse path");
            pthread_mutex_unlock(&ctx->mutex);
            return false;
        }
        set_active_engine_dac_format_locked(ctx, alt->subslot_size, alt->bit_resolution);

        audio_ring_buffer_flush(&ctx->ring_buffer);
        audio_ring_buffer_reset_stopped(&ctx->ring_buffer);
        ctx->pending_gapless_count = 0;

        update_cb_snapshot_locked(ctx, alt->subslot_size, channels, is_dop);
        atomic_store(&ctx->streamer.is_dop, is_dop);
        atomic_store(&ctx->streamer.suppress_hw_unmute, is_hw_muted_by_volume_locked(ctx));
        ctx->format_dirty = false;

        reinit_dsp_for_rate_locked(ctx, ctx->stream_sample_rate);
        seek_active_engine_locked(ctx, ctx->playback_start_frame);

        ctx->streamer_frame_baseline = atomic_load(&ctx->streamer.total_frames_streamed);
        atomic_store(&ctx->streamer.fade_in_remaining_frames, is_dop ? 0 : ctx->streamer.fade_in_total_frames);
        atomic_store(&ctx->streamer.fade_out_remaining_frames, ctx->streamer.fade_out_total_frames);
        atomic_store(&ctx->streamer.request_fadeout, false);
        atomic_store(&ctx->streamer.fadeout_complete, false);

        ctx->is_starting = true;
        ctx->start_cancelled = false;
        uint64_t my_gen = atomic_fetch_add(&ctx->start_generation, 1) + 1;
        size_t prebuffer_bytes = (size_t)ctx->stream_sample_rate / 6 * ctx->frame_bytes;

        atomic_store(&ctx->decoder_running, true);
        if (pthread_create(&ctx->decoder_thread, NULL, decode_worker_thread, ctx) == 0) {
            ctx->decoder_thread_alive = true;
            pthread_mutex_unlock(&ctx->mutex);

            int wait_attempts = 0;
            while (wait_attempts++ < 30 &&
                   audio_ring_buffer_available_read(&ctx->ring_buffer) < prebuffer_bytes &&
                   atomic_load(&ctx->decoder_running) &&
                   atomic_load(&ctx->start_generation) == my_gen) {
                usleep(5000);
            }

            pthread_mutex_lock(&ctx->mutex);
            bool ok = !ctx->start_cancelled && atomic_load(&ctx->start_generation) == my_gen &&
                      ctx->is_streaming && ctx->is_device_open && atomic_load(&ctx->decoder_running);
            if (ok) {
                uac_streamer_set_silent_mode(&ctx->streamer, false);
                if (!is_hw_muted_by_volume_locked(ctx)) {
                    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
                }
                LOGI("nativeStartPlayback: seamless reuse started cleanly!");
            } else {
                stop_and_join_decoder_locked(ctx);
            }
            ctx->is_starting = false;
            pthread_cond_broadcast(&ctx->start_cond);
            pthread_mutex_unlock(&ctx->mutex);
            return ok;
        } else {
            atomic_store(&ctx->decoder_running, false);
            ctx->decoder_thread_alive = false;
            ctx->decoder_thread = 0;
            ctx->is_starting = false;
            pthread_cond_broadcast(&ctx->start_cond);
            pthread_mutex_unlock(&ctx->mutex);
            return false;
        }
    }

    /* Full reconfigure path: stop streamer & decoder FIRST before mutating active_alt/resampler/engine format */
    if (ctx->is_streaming) {
        LOGI("start_playback_internal: reconfiguring USB streamer (prev_rate=%u -> %u Hz, prev_alt=%d -> %u)",
             ctx->streamer.sample_rate, stream_sample_rate,
             prev_alt ? (int)prev_alt->alt_setting_idx : -1, alt->alt_setting_idx);
        bool keep_alt = (prev_alt != NULL && alt->alt_setting_idx == prev_alt->alt_setting_idx &&
                         alt->interface_num == prev_alt->interface_num);
        stop_and_destroy_streamer_locked(ctx, !keep_alt);
    }
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    if (!ctx->is_device_open || !ctx->is_flac_loaded || ctx->usb_fd < 0) {
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    /* NOW safe to update active_alt, resampler, engine format, and callback atomics */
    ctx->active_alt = alt;
    if (configure_resampler_locked(ctx, sample_rate, stream_sample_rate, channels, alt->subslot_size) != 0) {
        LOGE("start_playback_internal: resampler_init failed");
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }
    set_active_engine_dac_format_locked(ctx, alt->subslot_size, alt->bit_resolution);
    update_cb_snapshot_locked(ctx, alt->subslot_size, channels, is_dop);

    /* Claim AudioControl interface */
    if (!ctx->is_ac_claimed) {
        int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = (ac_claim == 0);
        LOGI("start_playback_internal: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
    }

    /* 1. Hardware MUTE the DAC first to prevent clock-switch pops */
    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, true);
    usleep(15000);

    /* 2. Pre-set DAC hardware volume to user's setting */
    if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
        uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
    }

    uint8_t as_if = alt->interface_num;
    if (ctx->is_as_claimed && ctx->claimed_as_iface != as_if) {
        uac_release_interface(ctx->usb_fd, ctx->claimed_as_iface);
        ctx->is_as_claimed = false;
    }
    if (!ctx->is_as_claimed) {
        int as_claim = uac_claim_interface(ctx->usb_fd, as_if);
        if (as_claim != 0) {
            LOGE("start_playback_internal: failed to claim AS interface %u: %d", as_if, as_claim);
            if (!is_hw_muted_by_volume_locked(ctx)) uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
            pthread_mutex_unlock(&ctx->mutex);
            return false;
        }
        ctx->is_as_claimed = true;
        ctx->claimed_as_iface = as_if;
    }

    /* Configure hardware DAC clock rate while muted */
    int sr_ret = uac_set_sample_rate(ctx->usb_fd, &ctx->dev_info, alt, ctx->stream_sample_rate);
    if (sr_ret != 0) {
        uint32_t cur_hw_rate = 0;
        if (uac_get_cur_sample_rate(ctx->usb_fd, &ctx->dev_info, alt, &cur_hw_rate) != 0 ||
            cur_hw_rate != ctx->stream_sample_rate) {
            LOGE("start_playback_internal: failed to set DAC sample rate to %u Hz (ret=%d, cur=%u Hz)",
                 ctx->stream_sample_rate, sr_ret, cur_hw_rate);
            release_and_reconnect_interfaces_locked(ctx);
            pthread_mutex_unlock(&ctx->mutex);
            return false;
        }
    }
    usleep(20000);

    reinit_dsp_for_rate_locked(ctx, ctx->stream_sample_rate);

    ctx->frame_bytes = target_frame_bytes;
    ctx->streamer_frame_baseline = 0;
    ctx->format_dirty = false;

    /* Allocate ~2 seconds of ring buffer */
    size_t rb_capacity = (size_t)ctx->stream_sample_rate * 2 * ctx->frame_bytes;
    if (rb_capacity < 512 * 1024) rb_capacity = 512 * 1024;
    if (audio_ring_buffer_init(&ctx->ring_buffer, rb_capacity, ctx->frame_bytes) != 0) {
        LOGE("start_playback_internal: audio_ring_buffer_init failed (cap=%zu)", rb_capacity);
        release_and_reconnect_interfaces_locked(ctx);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    seek_active_engine_locked(ctx, ctx->playback_start_frame);

    /* Mark start in-progress BEFORE releasing ctx->mutex for prebuffer + streamer init/start */
    ctx->is_starting = true;
    ctx->start_cancelled = false;
    uint64_t my_gen = atomic_fetch_add(&ctx->start_generation, 1) + 1;
    int local_fd = ctx->usb_fd;
    uint32_t local_stream_rate = ctx->stream_sample_rate;
    buffer_preset_t local_preset = ctx->buffer_preset;
    uint32_t local_host_native = (ctx->host_native_sample_rate > 0) ? ctx->host_native_sample_rate : 192000;
    bool suppress_unmute = is_hw_muted_by_volume_locked(ctx);
    size_t prebuffer_bytes = (size_t)local_stream_rate / 4 * ctx->frame_bytes;

    atomic_store(&ctx->decoder_running, true);
    if (pthread_create(&ctx->decoder_thread, NULL, decode_worker_thread, ctx) != 0) {
        LOGE("start_playback_internal: pthread_create decode worker failed");
        atomic_store(&ctx->decoder_running, false);
        ctx->decoder_thread_alive = false;
        ctx->decoder_thread = 0;
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        release_and_reconnect_interfaces_locked(ctx);
        ctx->is_starting = false;
        pthread_cond_broadcast(&ctx->start_cond);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }
    ctx->decoder_thread_alive = true;
    pthread_mutex_unlock(&ctx->mutex);

    /* Pre-buffer ~250ms before starting USB transfers */
    int wait_attempts = 0;
    while (wait_attempts++ < 60 &&
           audio_ring_buffer_available_read(&ctx->ring_buffer) < prebuffer_bytes &&
           atomic_load(&ctx->decoder_running) &&
           atomic_load(&ctx->start_generation) == my_gen) {
        usleep(5000);
    }

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->start_cancelled || atomic_load(&ctx->start_generation) != my_gen ||
        !atomic_load(&ctx->decoder_running) || !ctx->is_device_open || ctx->usb_fd < 0) {
        LOGI("start_playback_internal: cancelled during prebuffering");
        stop_and_join_decoder_locked(ctx);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        if (ctx->is_device_open && ctx->usb_fd >= 0 && (ctx->is_ac_claimed || ctx->is_as_claimed)) {
            release_and_reconnect_interfaces_locked(ctx);
        }
        ctx->is_starting = false;
        pthread_cond_broadcast(&ctx->start_cond);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }
    pthread_mutex_unlock(&ctx->mutex);

    /* While is_starting == true, no other thread may modify usb_fd, dev_info, active_alt, streamer, or ring_buffer */
    int init_ret = uac_streamer_init(
        &ctx->streamer,
        local_fd,
        &ctx->dev_info,
        alt,
        local_stream_rate,
        alt->bit_resolution,
        channels,
        local_preset,
        pcm_stream_callback,
        ctx
    );
    if (init_ret != 0) {
        LOGE("start_playback_internal: uac_streamer_init failed: %d", init_ret);
        pthread_mutex_lock(&ctx->mutex);
        stop_and_join_decoder_locked(ctx);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        release_and_reconnect_interfaces_locked(ctx);
        ctx->is_starting = false;
        pthread_cond_broadcast(&ctx->start_cond);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    ctx->streamer.native_sample_rate = local_host_native;
    atomic_store(&ctx->streamer.is_dop, is_dop);
    atomic_store(&ctx->streamer.suppress_hw_unmute, suppress_unmute);

    int start_ret = uac_streamer_start(&ctx->streamer);
    if (start_ret != 0) {
        LOGE("start_playback_internal: uac_streamer_start failed: %d", start_ret);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        stop_and_join_decoder_locked(ctx);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        release_and_reconnect_interfaces_locked(ctx);
        ctx->is_starting = false;
        pthread_cond_broadcast(&ctx->start_cond);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }

    pthread_mutex_lock(&ctx->mutex);
    /* Sync active_alt in case uac_streamer_start fell back to a different compatible alt setting */
    if (ctx->streamer.alt_setting && ctx->streamer.alt_setting != ctx->active_alt) {
        LOGI("start_playback_internal: updating active_alt from %u to fallback alt %u",
             ctx->active_alt ? ctx->active_alt->alt_setting_idx : 0,
             ctx->streamer.alt_setting->alt_setting_idx);
        ctx->active_alt = ctx->streamer.alt_setting;
    }
    /* Re-sync suppress_hw_unmute in case nativeSetVolume updated hw_volume during start */
    atomic_store(&ctx->streamer.suppress_hw_unmute, is_hw_muted_by_volume_locked(ctx));
    ctx->is_streaming = true;
    ctx->streamer_frame_baseline = 0;
    bool cancelled_after = ctx->start_cancelled || (atomic_load(&ctx->start_generation) != my_gen);
    if (cancelled_after) {
        stop_and_destroy_streamer_locked(ctx, true);
        stop_and_join_decoder_locked(ctx);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        ctx->is_starting = false;
        pthread_cond_broadcast(&ctx->start_cond);
        pthread_mutex_unlock(&ctx->mutex);
        return false;
    }
    LOGI("start_playback_internal: streaming started cleanly (vol=%.2f, frame=%llu, dop=%d)",
         ctx->hw_volume, (unsigned long long)ctx->playback_start_frame, is_dop);
    ctx->is_starting = false;
    pthread_cond_broadcast(&ctx->start_cond);
    pthread_mutex_unlock(&ctx->mutex);
    return true;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeStartPlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;
    return start_playback_internal(ctx, false) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativePausePlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);

    uint64_t current_frame = ctx->playback_start_frame;
    if (ctx->is_streaming) {
        current_frame += compute_streamed_file_frames_locked(ctx);
        ctx->playback_start_frame = current_frame;
        ctx->streamer_frame_baseline = atomic_load(&ctx->streamer.total_frames_streamed);
    }

    if (ctx->keep_dac_on && ctx->is_device_open && ctx->is_streaming) {
        LOGI("nativePausePlayback: keep_dac_on=true -> pausing into continuous digital silence at frame %llu",
             (unsigned long long)current_frame);
        if (!atomic_load(&ctx->cb_is_dop) && !atomic_load(&ctx->streamer.silent_mode)) {
            atomic_store(&ctx->streamer.request_fadeout, true);
            ctx->is_fading_out = true;
            pthread_mutex_unlock(&ctx->mutex);
            int waits = 0;
            while (!atomic_load(&ctx->streamer.fadeout_complete) && waits++ < 35 &&
                   atomic_load(&ctx->streamer.state) == STREAMER_STATE_PLAYING) {
                usleep(1000);
            }
            pthread_mutex_lock(&ctx->mutex);
            ctx->is_fading_out = false;
            pthread_cond_broadcast(&ctx->stop_cond);
        }
        if (ctx->is_streaming) {
            uac_streamer_set_silent_mode(&ctx->streamer, true);
        }
        stop_and_join_decoder_locked(ctx);
        audio_ring_buffer_flush(&ctx->ring_buffer);
        ctx->pending_gapless_count = 0;
        seek_active_engine_locked(ctx, current_frame);
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_TRUE;
    }

    /* 1. Stop streamer FIRST (soft fade-out, zero postroll, Hardware Mute, Alt 0) while decoder is alive */
    stop_and_destroy_streamer_locked(ctx, true);
    ctx->streamer_frame_baseline = 0;

    /* 2. Stop decoder worker thread */
    stop_and_join_decoder_locked(ctx);

    /* 3. Destroy ring buffer ONLY after all threads accessing it have stopped */
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    /* 4. Release interfaces to Alt 0 and re-attach kernel snd-usb-audio */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        LOGI("nativePausePlayback: Interfaces released and reconnected to kernel at frame %llu",
             (unsigned long long)current_frame);
    }

    /* 5. Seek active engine (including AIFF) so it is primed for resume */
    seek_active_engine_locked(ctx, current_frame);

    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeResumePlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;
    return start_playback_internal(ctx, true) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSeek(
    JNIEnv *env, jobject thiz, jlong ptr, jlong frame_index) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || frame_index < 0) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    wait_while_starting_or_stopping_locked(ctx);
    if (!ctx->is_flac_loaded || ctx->active_format == FORMAT_NONE) {
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }

    bool was_streaming = ctx->is_streaming;
    bool was_silent = was_streaming && atomic_load(&ctx->streamer.silent_mode);
    bool was_decoder_alive = ctx->decoder_thread_alive;
    bool was_playing = was_streaming && !(was_silent && !was_decoder_alive);

    /* Pause worker before seeking so no pre-seek decoded chunk is written after flush */
    if (was_streaming && !was_silent) {
        uac_streamer_set_silent_mode(&ctx->streamer, true);
    }
    if (was_decoder_alive) {
        stop_and_join_decoder_locked(ctx);
    }

    /* Seek FIRST; do NOT flush ring buffer if seek fails */
    int ret = seek_active_engine_locked(ctx, (uint64_t)frame_index);
    if (ret == 0) {
        audio_ring_buffer_flush(&ctx->ring_buffer);
        ctx->pending_gapless_count = 0;
        ctx->playback_start_frame = (uint64_t)frame_index;
        ctx->streamer_frame_baseline = ctx->is_streaming ? atomic_load(&ctx->streamer.total_frames_streamed) : 0;

        pthread_mutex_lock(&ctx->dsp_mutex);
        equalizer_reset(&ctx->equalizer);
        convolver_reset(&ctx->convolver);
        crossfeed_reset(&ctx->crossfeed);
        if (atomic_load(&ctx->is_resampling)) {
            resampler_reset(&ctx->resampler);
        }
        pthread_mutex_unlock(&ctx->dsp_mutex);

        if (ctx->is_streaming) {
            bool is_dop = atomic_load(&ctx->cb_is_dop);
            atomic_store(&ctx->streamer.fade_in_remaining_frames, is_dop ? 0 : ctx->streamer.fade_in_total_frames);
            atomic_store(&ctx->streamer.fade_out_remaining_frames, ctx->streamer.fade_out_total_frames);
            atomic_store(&ctx->streamer.request_fadeout, false);
            atomic_store(&ctx->streamer.fadeout_complete, false);
        }
    }

    /* Restart decoder worker if playback was active (also handles restart after EOF!) */
    if (was_playing && ctx->is_streaming && atomic_load(&ctx->ring_buffer.initialized)) {
        audio_ring_buffer_reset_stopped(&ctx->ring_buffer);
        atomic_store(&ctx->decoder_running, true);
        if (pthread_create(&ctx->decoder_thread, NULL, decode_worker_thread, ctx) == 0) {
            ctx->decoder_thread_alive = true;
            if (!was_silent) {
                uac_streamer_set_silent_mode(&ctx->streamer, false);
            }
        } else {
            atomic_store(&ctx->decoder_running, false);
            ctx->decoder_thread_alive = false;
            ctx->decoder_thread = 0;
            LOGE("nativeSeek: failed to restart decode worker");
        }
    }

    LOGI("nativeSeek: seek to frame %llu ret=%d (streaming=%d, restarted=%d)",
         (unsigned long long)frame_index, ret, ctx->is_streaming, ctx->decoder_thread_alive);
    pthread_mutex_unlock(&ctx->mutex);
    return (ret == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeStopPlaybackCustom(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean keep_streamer_for_switch) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    cancel_and_wait_start_locked(ctx);
    clear_queued_next_track_locked(ctx);

    bool keep_silent = (keep_streamer_for_switch || ctx->keep_dac_on);
    if (keep_silent && ctx->is_device_open && ctx->is_streaming) {
        LOGI("nativeStopPlaybackCustom: keeping streamer alive in digital silence (switch=%d, keep_dac_on=%d)",
             keep_streamer_for_switch, ctx->keep_dac_on);
        if (!atomic_load(&ctx->cb_is_dop) && !atomic_load(&ctx->streamer.silent_mode)) {
            atomic_store(&ctx->streamer.request_fadeout, true);
            ctx->is_fading_out = true;
            pthread_mutex_unlock(&ctx->mutex);
            int waits = 0;
            while (!atomic_load(&ctx->streamer.fadeout_complete) && waits++ < 35 &&
                   atomic_load(&ctx->streamer.state) == STREAMER_STATE_PLAYING) {
                usleep(1000);
            }
            pthread_mutex_lock(&ctx->mutex);
            ctx->is_fading_out = false;
            pthread_cond_broadcast(&ctx->stop_cond);
        }
        if (ctx->is_streaming) {
            uac_streamer_set_silent_mode(&ctx->streamer, true);
        }
        stop_and_join_decoder_locked(ctx);
        audio_ring_buffer_flush(&ctx->ring_buffer);
        ctx->pending_gapless_count = 0;
        seek_active_engine_locked(ctx, 0);
        ctx->playback_start_frame = 0;
        ctx->streamer_frame_baseline = ctx->is_streaming ? atomic_load(&ctx->streamer.total_frames_streamed) : 0;
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_TRUE;
    }

    /* 1. Stop streamer FIRST (soft fade-out, Hardware Mute, Alt 0) while decoder is alive */
    stop_and_destroy_streamer_locked(ctx, true);

    /* 2. Stop decoder worker thread */
    stop_and_join_decoder_locked(ctx);
    audio_ring_buffer_destroy(&ctx->ring_buffer);
    ctx->pending_gapless_count = 0;

    /* Keep interfaces claimed by usbfs at Alt 0 (idle, muted) to avoid kernel re-probe pops */
    if (ctx->is_as_claimed && ctx->usb_fd >= 0) {
        uint8_t as_if = active_as_iface_locked(ctx);
        uac_set_interface_alt(ctx->usb_fd, as_if, 0);
        LOGI("nativeStopPlayback: streaming iface %u placed at Alt 0 (idle & muted)", as_if);
    }
    seek_active_engine_locked(ctx, 0);
    ctx->playback_start_frame = 0;
    ctx->streamer_frame_baseline = 0;
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeStopPlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {
    return Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeStopPlaybackCustom(env, thiz, ptr, JNI_FALSE);
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetKeepDacOn(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    ctx->keep_dac_on = (enabled == JNI_TRUE);
    LOGI("nativeSetKeepDacOn: keep_dac_on=%d (is_streaming=%d, is_device_open=%d)",
         ctx->keep_dac_on, ctx->is_streaming, ctx->is_device_open);

    wait_while_stopping_locked(ctx);

    if (ctx->keep_dac_on && ctx->is_device_open && !ctx->is_streaming && !ctx->is_starting && ctx->usb_fd >= 0) {
        uint32_t wake_rate = 48000;
        uint8_t wake_ch = 2;
        const uac_alt_setting_t *alt = uac_find_best_alt_setting(
            &ctx->dev_info, 48000, 16, wake_ch, &wake_rate
        );
        if (alt && alt->ep_out_addr != 0 &&
            (alt->subslot_size == 2 || alt->subslot_size == 3 || alt->subslot_size == 4)) {
            int local_fd = ctx->usb_fd;
            bool local_ac_claimed = ctx->is_ac_claimed;
            bool local_as_claimed = ctx->is_as_claimed;
            uint8_t local_claimed_as_iface = ctx->claimed_as_iface;
            uint8_t local_ac_iface = ctx->dev_info.ac_interface_num;
            bool local_has_hw_vol = ctx->has_hw_volume_set && ctx->dev_info.has_volume_control;
            float local_hw_vol = ctx->hw_volume;
            buffer_preset_t local_preset = ctx->buffer_preset;
            uint32_t local_host_native = (ctx->host_native_sample_rate > 0) ? ctx->host_native_sample_rate : 192000;
            bool suppress_unmute = is_hw_muted_by_volume_locked(ctx);
            uint8_t as_if = alt->interface_num;

            /* Hold is_starting across all blocking USB ops so ctx->mutex is never held during I/O/sleeps */
            ctx->is_starting = true;
            ctx->start_cancelled = false;
            uint64_t my_gen = atomic_fetch_add(&ctx->start_generation, 1) + 1;
            pthread_mutex_unlock(&ctx->mutex);

            if (!local_ac_claimed) {
                int ac_claim = uac_claim_interface(local_fd, local_ac_iface);
                local_ac_claimed = (ac_claim == 0);
            }
            uac_set_hardware_mute(local_fd, &ctx->dev_info, true);
            usleep(15000);
            if (local_has_hw_vol) {
                uac_set_hardware_volume(local_fd, &ctx->dev_info, local_hw_vol);
            }
            if (local_as_claimed && local_claimed_as_iface != as_if) {
                uac_release_interface(local_fd, local_claimed_as_iface);
                local_as_claimed = false;
            }
            if (!local_as_claimed) {
                int as_claim = uac_claim_interface(local_fd, as_if);
                if (as_claim != 0) {
                    pthread_mutex_lock(&ctx->mutex);
                    ctx->is_ac_claimed = local_ac_claimed;
                    ctx->is_as_claimed = local_as_claimed;
                    ctx->claimed_as_iface = local_claimed_as_iface;
                    if (ctx->is_device_open && ctx->usb_fd >= 0 && !is_hw_muted_by_volume_locked(ctx)) {
                        uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
                    }
                    ctx->is_starting = false;
                    pthread_cond_broadcast(&ctx->start_cond);
                    pthread_mutex_unlock(&ctx->mutex);
                    return JNI_FALSE;
                }
                local_as_claimed = true;
                local_claimed_as_iface = as_if;
            }
            int sr_ret = uac_set_sample_rate(local_fd, &ctx->dev_info, alt, wake_rate);
            if (sr_ret != 0) {
                uint32_t cur_hw_rate = 0;
                if (uac_get_cur_sample_rate(local_fd, &ctx->dev_info, alt, &cur_hw_rate) != 0 ||
                    cur_hw_rate != wake_rate) {
                    LOGE("nativeSetKeepDacOn: failed to set DAC sample rate to %u Hz (ret=%d, cur=%u Hz)",
                         wake_rate, sr_ret, cur_hw_rate);
                    pthread_mutex_lock(&ctx->mutex);
                    ctx->is_ac_claimed = local_ac_claimed;
                    ctx->is_as_claimed = local_as_claimed;
                    ctx->claimed_as_iface = local_claimed_as_iface;
                    if (ctx->is_device_open && ctx->usb_fd >= 0) {
                        release_and_reconnect_interfaces_locked(ctx);
                    }
                    ctx->is_starting = false;
                    pthread_cond_broadcast(&ctx->start_cond);
                    pthread_mutex_unlock(&ctx->mutex);
                    return JNI_FALSE;
                }
            }
            usleep(20000);

            bool started = false;
            if (atomic_load(&ctx->start_generation) == my_gen) {
                int init_ret = uac_streamer_init(
                    &ctx->streamer,
                    local_fd,
                    &ctx->dev_info,
                    alt,
                    wake_rate,
                    alt->bit_resolution,
                    wake_ch,
                    local_preset,
                    pcm_stream_callback,
                    ctx
                );
                if (init_ret == 0) {
                    ctx->streamer.native_sample_rate = local_host_native;
                    atomic_store(&ctx->streamer.silent_mode, true);
                    atomic_store(&ctx->streamer.suppress_hw_unmute, suppress_unmute);
                    if (uac_streamer_start(&ctx->streamer) == 0) {
                        started = true;
                    } else {
                        uac_streamer_destroy(&ctx->streamer);
                    }
                }
            }

            pthread_mutex_lock(&ctx->mutex);
            ctx->is_ac_claimed = local_ac_claimed;
            ctx->is_as_claimed = local_as_claimed;
            ctx->claimed_as_iface = local_claimed_as_iface;
            if (started && !ctx->start_cancelled && ctx->keep_dac_on &&
                atomic_load(&ctx->start_generation) == my_gen) {
                atomic_store(&ctx->streamer.suppress_hw_unmute, is_hw_muted_by_volume_locked(ctx));
                ctx->active_alt = ctx->streamer.alt_setting ? ctx->streamer.alt_setting : alt;
                ctx->stream_sample_rate = wake_rate;
                ctx->frame_bytes = (size_t)ctx->active_alt->subslot_size * (size_t)wake_ch;
                ctx->format_dirty = true;
                update_cb_snapshot_locked(ctx, ctx->active_alt->subslot_size, wake_ch, false);
                ctx->is_streaming = true;
                LOGI("nativeSetKeepDacOn: DAC woken with 0-PCM digital silence (%u Hz, alt=%u)",
                     wake_rate, ctx->active_alt->alt_setting_idx);
            } else {
                if (started) {
                    ctx->is_streaming = true;
                    stop_and_destroy_streamer_locked(ctx, true);
                }
                if (ctx->is_device_open && ctx->usb_fd >= 0 && !is_hw_muted_by_volume_locked(ctx)) {
                    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
                }
            }
            ctx->is_starting = false;
            pthread_cond_broadcast(&ctx->start_cond);
        }
    } else if (!ctx->keep_dac_on && ctx->is_streaming && atomic_load(&ctx->streamer.silent_mode) && !ctx->decoder_thread_alive) {
        stop_and_destroy_streamer_locked(ctx, true);
    }
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetVolume(
    JNIEnv *env, jobject thiz, jlong ptr, jfloat vol, jboolean is_hardware) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !isfinite(vol)) return JNI_FALSE;

    float clamped_vol = (vol < 0.0f) ? 0.0f : ((vol > 1.0f) ? 1.0f : vol);

    pthread_mutex_lock(&ctx->mutex);
    if (is_hardware) {
        ctx->hw_volume = clamped_vol;
        ctx->has_hw_volume_set = true;
        if (ctx->is_streaming) {
            atomic_store(&ctx->streamer.suppress_hw_unmute, (clamped_vol <= 0.001f));
        }
        if (!ctx->is_starting && ctx->is_device_open && ctx->usb_fd >= 0 && ctx->dev_info.has_volume_control) {
            if (!ctx->is_ac_claimed) {
                int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
                ctx->is_ac_claimed = (ac_claim == 0);
                LOGI("nativeSetVolume: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
            }
            uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, clamped_vol);
            uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, (clamped_vol <= 0.001f));
        }
        LOGI("nativeSetVolume [HARDWARE]: vol=%.2f (streaming=%d)", clamped_vol, ctx->is_streaming);
    } else {
        int32_t g = (int32_t)(clamped_vol * 65536.0f);
        atomic_store(&ctx->software_gain, g);
        LOGI("nativeSetVolume [SOFTWARE]: vol=%.2f (software_gain=%d / 65536)", clamped_vol, g);
    }

    if (ctx->flac_engine) flac_engine_set_volume(ctx->flac_engine, 1.0f);
    if (ctx->wav_engine) wav_engine_set_volume(ctx->wav_engine, 1.0f);
    pthread_mutex_unlock(&ctx->mutex);

    return JNI_TRUE;
}

JNIEXPORT jlong JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetCurrentFrame(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return 0;

    pthread_mutex_lock(&ctx->mutex);
    drain_pending_gapless_locked(ctx);
    uint64_t frame = ctx->playback_start_frame;
    if (ctx->is_streaming) {
        frame += compute_streamed_file_frames_locked(ctx);
        if (ctx->repeat_enabled) {
            uint64_t total = active_engine_total_frames_locked(ctx);
            if (total > 0) {
                frame = frame % total;
            }
        }
    }
    pthread_mutex_unlock(&ctx->mutex);
    return (jlong)frame;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetRepeat(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    ctx->repeat_enabled = (enabled == JNI_TRUE);
    LOGI("nativeSetRepeat: repeat_enabled=%d", ctx->repeat_enabled);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeIsDeviceOpen(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    bool open = (ctx->is_device_open && ctx->usb_fd >= 0);
    pthread_mutex_unlock(&ctx->mutex);
    return open ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetPersistHwVolOnRelease(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean persist) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    ctx->persist_hw_vol_on_release = (persist == JNI_TRUE);
    LOGI("nativeSetPersistHwVolOnRelease: persist_hw_vol_on_release=%d", ctx->persist_hw_vol_on_release);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeTakeExclusiveControl(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    wait_while_starting_or_stopping_locked(ctx);
    if (!ctx->is_device_open || ctx->usb_fd < 0) {
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    if (!ctx->is_ac_claimed) {
        int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = (ac_claim == 0);
        LOGI("nativeTakeExclusiveControl: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
        if (!ctx->is_ac_claimed) {
            pthread_mutex_unlock(&ctx->mutex);
            return JNI_FALSE;
        }
    }
    if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
        uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
    }
    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, is_hw_muted_by_volume_locked(ctx));
    LOGI("nativeTakeExclusiveControl: DAC claimed, volume smoothly ramped to %.2f", ctx->hw_volume);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetBufferPreset(
    JNIEnv *env, jobject thiz, jlong ptr, jint preset) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    if (preset < 0 || preset > 2) preset = 1;
    pthread_mutex_lock(&ctx->mutex);
    ctx->buffer_preset = (buffer_preset_t)preset;
    pthread_mutex_unlock(&ctx->mutex);
    LOGI("nativeSetBufferPreset: set to %d (0=LowLatency, 1=Balanced, 2=HighStability)", preset);
    return JNI_TRUE;
}

JNIEXPORT jdoubleArray JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetDriverTelemetry(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return NULL;

    uac_telemetry_t telem;
    memset(&telem, 0, sizeof(telem));

    pthread_mutex_lock(&ctx->mutex);
    drain_pending_gapless_locked(ctx);
    if (ctx->is_streaming) {
        uac_streamer_get_telemetry(&ctx->streamer, &telem);
    }
    pthread_mutex_unlock(&ctx->mutex);

    jdoubleArray arr = (*env)->NewDoubleArray(env, 8);
    if (!arr) return NULL;

    jdouble data[8];
    data[0] = (jdouble)telem.nominal_rate_hz;
    data[1] = (jdouble)telem.actual_frequency_hz;
    data[2] = (jdouble)telem.drift_ppm;
    data[3] = (jdouble)telem.total_frames_streamed;
    data[4] = (jdouble)telem.underrun_count;
    data[5] = (jdouble)telem.feedback_updates;
    data[6] = (jdouble)telem.active_urbs;
    data[7] = (jdouble)telem.has_feedback;

    (*env)->SetDoubleArrayRegion(env, arr, 0, 8, data);
    return arr;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetCrossfeedEnabled(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    ctx->crossfeed_enabled = (enabled == JNI_TRUE);
    uint32_t rate = (ctx->stream_sample_rate > 0) ? ctx->stream_sample_rate : 48000;
    pthread_mutex_lock(&ctx->dsp_mutex);
    crossfeed_init(&ctx->crossfeed, rate, 700.0, 4.5);
    crossfeed_set_enabled(&ctx->crossfeed, ctx->crossfeed_enabled);
    double a0_d = ctx->crossfeed.a0_d;
    pthread_mutex_unlock(&ctx->dsp_mutex);
    LOGI("nativeSetCrossfeedEnabled: set to %d (rate=%u Hz, a0_d=%.4f)",
         ctx->crossfeed_enabled, rate, a0_d);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetEqualizerEnabled(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    equalizer_set_enabled(&ctx->equalizer, enabled == JNI_TRUE);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    LOGI("nativeSetEqualizerEnabled: enabled=%d", enabled == JNI_TRUE);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetEqualizerBands(
    JNIEnv *env, jobject thiz, jlong ptr, jfloat preamp_db, jfloatArray band_gains) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !band_gains) return JNI_FALSE;

    jsize len = (*env)->GetArrayLength(env, band_gains);
    if (len < EQ_NUM_BANDS) return JNI_FALSE;

    jfloat gains[EQ_NUM_BANDS];
    (*env)->GetFloatArrayRegion(env, band_gains, 0, EQ_NUM_BANDS, gains);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    equalizer_set_all_bands(&ctx->equalizer, (float)preamp_db, (const float*)gains);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetChannelBalance(
    JNIEnv *env, jobject thiz, jlong ptr, jfloat balance) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    equalizer_set_channel_balance(&ctx->equalizer, (float)balance);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetCutoffFilter(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled,
    jfloat hp_freq_hz, jfloat hp_gain_db, jfloat lp_freq_hz, jfloat lp_gain_db) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    equalizer_set_cutoff_filter(
        &ctx->equalizer,
        enabled == JNI_TRUE,
        (float)hp_freq_hz,
        (float)hp_gain_db,
        (float)lp_freq_hz,
        (float)lp_gain_db
    );
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeQueueNextTrack(
    JNIEnv *env, jobject thiz, jlong ptr, jint next_fd, jint codec_type) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || next_fd < 0) {
        if (next_fd >= 0) close(next_fd);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);
    clear_queued_next_track_locked(ctx);
    ctx->next_track_fd = next_fd;
    ctx->next_codec_type = codec_type;
    ctx->has_next_track = true;
    LOGI("nativeQueueNextTrack: queued next fd=%d codec=%d for seamless gapless streaming", next_fd, codec_type);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jobject JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetDacCapabilities(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return NULL;

    pthread_mutex_lock(&ctx->mutex);
    if (!ctx->is_device_open) {
        pthread_mutex_unlock(&ctx->mutex);
        return NULL;
    }
    uac_device_info_t info_copy = ctx->dev_info;
    pthread_mutex_unlock(&ctx->mutex);

    static const uint32_t std_rates[] = {
        8000, 11025, 16000, 22050, 24000, 32000,
        44100, 48000, 88200, 96000, 176400, 192000,
        352800, 384000, 705600, 768000
    };
    uint32_t collected[MAX_SAMPLE_RATES * 2];
    int num_collected = 0;
    int max_bit_res = 0;
    int max_subslot = 0;

    for (uint8_t a = 0; a < info_copy.num_alt_settings; ++a) {
        const uac_alt_setting_t *alt = &info_copy.alt_settings[a];
        if (alt->ep_out_addr == 0) continue;
        if (alt->format_tag != 0 && alt->format_tag != UAC_FORMAT_TYPE_I) continue;
        if (info_copy.uac_version == UAC_VERSION_2) {
            if (alt->pcm_format != 0 && (alt->pcm_format & UAC2_FORMAT_TYPE_I_PCM) == 0) continue;
        } else {
            if (alt->pcm_format != 0 && alt->pcm_format != UAC1_FORMAT_TYPE_I_PCM) continue;
        }

        if (alt->bit_resolution > max_bit_res) max_bit_res = alt->bit_resolution;
        if (alt->subslot_size > max_subslot) max_subslot = alt->subslot_size;

        if (alt->is_continuous) {
            if (alt->max_rate >= alt->min_rate) {
                for (size_t s = 0; s < sizeof(std_rates)/sizeof(std_rates[0]); ++s) {
                    uint32_t rate = std_rates[s];
                    if (rate >= alt->min_rate && rate <= alt->max_rate) {
                        bool found = false;
                        for (int c = 0; c < num_collected; ++c) {
                            if (collected[c] == rate) { found = true; break; }
                        }
                        if (!found && num_collected < (int)(sizeof(collected)/sizeof(collected[0]))) {
                            collected[num_collected++] = rate;
                        }
                    }
                }
            }
        } else {
            for (uint8_t r = 0; r < alt->num_sample_rates; ++r) {
                uint32_t rate = alt->sample_rates[r];
                bool found = false;
                for (int c = 0; c < num_collected; ++c) {
                    if (collected[c] == rate) { found = true; break; }
                }
                if (!found && num_collected < (int)(sizeof(collected)/sizeof(collected[0]))) {
                    collected[num_collected++] = rate;
                }
            }
        }
    }

    for (int i = 0; i < num_collected - 1; ++i) {
        for (int j = i + 1; j < num_collected; ++j) {
            if (collected[j] < collected[i]) {
                uint32_t tmp = collected[i];
                collected[i] = collected[j];
                collected[j] = tmp;
            }
        }
    }

    jclass cls = (*env)->FindClass(env, "com/audiophile/bitperfect/usb/DacCapabilities");
    if (!cls) return NULL;
    jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>",
        "(IZZLjava/util/List;IILjava/lang/String;)V");
    if (!ctor) return NULL;

    jclass list_cls = (*env)->FindClass(env, "java/util/ArrayList");
    if (!list_cls) return NULL;
    jmethodID list_ctor = (*env)->GetMethodID(env, list_cls, "<init>", "()V");
    jmethodID list_add = (*env)->GetMethodID(env, list_cls, "add", "(Ljava/lang/Object;)Z");
    jclass int_cls = (*env)->FindClass(env, "java/lang/Integer");
    if (!list_ctor || !list_add || !int_cls) return NULL;
    jmethodID int_valueOf = (*env)->GetStaticMethodID(env, int_cls, "valueOf", "(I)Ljava/lang/Integer;");
    if (!int_valueOf) return NULL;

    jobject rate_list = (*env)->NewObject(env, list_cls, list_ctor);
    if (!rate_list) return NULL;

    for (int i = 0; i < num_collected; ++i) {
        jobject jint_obj = (*env)->CallStaticObjectMethod(env, int_cls, int_valueOf, (jint)collected[i]);
        if ((*env)->ExceptionCheck(env) || !jint_obj) {
            (*env)->ExceptionClear(env);
            return NULL;
        }
        (*env)->CallBooleanMethod(env, rate_list, list_add, jint_obj);
        (*env)->DeleteLocalRef(env, jint_obj);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            return NULL;
        }
    }

    char dump_buf[2048] = {0};
    uac_dump_info(&info_copy, dump_buf, sizeof(dump_buf));
    jstring jdump = safe_new_string_utf(env, dump_buf);
    if (!jdump) return NULL;

    jobject result = (*env)->NewObject(env, cls, ctor,
        (jint)info_copy.uac_version,
        (jboolean)(info_copy.is_high_speed ? JNI_TRUE : JNI_FALSE),
        (jboolean)(info_copy.has_volume_control ? JNI_TRUE : JNI_FALSE),
        rate_list,
        (jint)max_subslot,
        (jint)max_bit_res,
        jdump
    );
    (*env)->DeleteLocalRef(env, jdump);
    (*env)->DeleteLocalRef(env, rate_list);
    return result;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetReplayGain(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled, jfloat gain_db) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;
    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    equalizer_set_replay_gain(&ctx->equalizer, enabled == JNI_TRUE, (float)gain_db);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetParametricEq(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled, jfloat preamp_db,
    jintArray types_arr, jfloatArray freqs_arr, jfloatArray gains_arr, jfloatArray q_arr) {
    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    jint types[PEQ_MAX_BANDS] = {0};
    jfloat freqs[PEQ_MAX_BANDS] = {0};
    jfloat gains[PEQ_MAX_BANDS] = {0};
    jfloat qs[PEQ_MAX_BANDS] = {0};
    int count = 0;

    if (types_arr && freqs_arr && gains_arr && q_arr) {
        jsize nt = (*env)->GetArrayLength(env, types_arr);
        jsize nf = (*env)->GetArrayLength(env, freqs_arr);
        jsize ng = (*env)->GetArrayLength(env, gains_arr);
        jsize nq = (*env)->GetArrayLength(env, q_arr);
        jsize n = nt;
        if (nf < n) n = nf;
        if (ng < n) n = ng;
        if (nq < n) n = nq;
        if (n < 0) n = 0;
        if (n > PEQ_MAX_BANDS) n = PEQ_MAX_BANDS;
        count = (int)n;
        if (count > 0) {
            (*env)->GetIntArrayRegion(env, types_arr, 0, count, types);
            (*env)->GetFloatArrayRegion(env, freqs_arr, 0, count, freqs);
            (*env)->GetFloatArrayRegion(env, gains_arr, 0, count, gains);
            (*env)->GetFloatArrayRegion(env, q_arr, 0, count, qs);
            if ((*env)->ExceptionCheck(env)) {
                (*env)->ExceptionClear(env);
                return JNI_FALSE;
            }
        }
    }

    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    equalizer_set_parametric_eq(&ctx->equalizer, enabled == JNI_TRUE, (float)preamp_db, count, types, freqs, gains, qs);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeLoadConvolverIrFd(
    JNIEnv *env, jobject thiz, jlong ptr, jint fd) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || fd < 0) {
        if (fd >= 0) close(fd);
        return JNI_FALSE;
    }
    pthread_mutex_lock(&ctx->mutex);
    uint32_t rate = ctx->stream_sample_rate > 0 ? ctx->stream_sample_rate : 48000;
    pthread_mutex_lock(&ctx->dsp_mutex);
    int res = convolver_load_wav_fd(&ctx->convolver, fd, rate);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    close(fd);
    return (res == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetConvolverEnabled(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled, jfloat gain_db) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;
    pthread_mutex_lock(&ctx->mutex);
    pthread_mutex_lock(&ctx->dsp_mutex);
    convolver_set_enabled(&ctx->convolver, enabled == JNI_TRUE);
    convolver_set_gain(&ctx->convolver, (float)gain_db);
    pthread_mutex_unlock(&ctx->dsp_mutex);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetPlaybackSpeed(
    JNIEnv *env, jobject thiz, jlong ptr, jfloat speed) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !isfinite(speed)) return JNI_FALSE;
    float s = speed;
    if (s < 0.25f) s = 0.25f;
    if (s > 3.0f) s = 3.0f;

    pthread_mutex_lock(&ctx->mutex);
    /* Preserve current playback frame offset when speed changes dynamically */
    if (ctx->is_streaming) {
        ctx->playback_start_frame += compute_streamed_file_frames_locked(ctx);
        ctx->streamer_frame_baseline = atomic_load(&ctx->streamer.total_frames_streamed);
    }
    ctx->playback_speed = s;
    if (ctx->active_format != FORMAT_DSD && ctx->active_alt != NULL && ctx->file_sample_rate > 0 && ctx->stream_sample_rate > 0) {
        bool need_rs = (ctx->stream_sample_rate != ctx->file_sample_rate) || (fabsf(s - 1.0f) > 0.005f);
        uint8_t ch = atomic_load(&ctx->cb_channels);
        if (ch == 0) ch = 2;
        pthread_mutex_lock(&ctx->dsp_mutex);
        if (need_rs) {
            uint32_t eff_in = (uint32_t)((double)ctx->file_sample_rate * (double)s);
            if (eff_in < 4000) eff_in = 4000;
            int rret = resampler_init(&ctx->resampler, eff_in, ctx->stream_sample_rate, ch, ctx->active_alt->subslot_size);
            atomic_store(&ctx->is_resampling, (rret == 0));
        } else {
            resampler_reset(&ctx->resampler);
            atomic_store(&ctx->is_resampling, false);
        }
        pthread_mutex_unlock(&ctx->dsp_mutex);
    }
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetCrossfadeMs(
    JNIEnv *env, jobject thiz, jlong ptr, jint crossfade_ms) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;
    pthread_mutex_lock(&ctx->mutex);
    ctx->crossfade_ms = crossfade_ms > 0 ? crossfade_ms : 0;
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jint JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeConsumeGaplessAdvance(
    JNIEnv *env, jobject thiz, jlong ptr) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return 0;
    pthread_mutex_lock(&ctx->mutex);
    drain_pending_gapless_locked(ctx);
    int c = ctx->gapless_transitions_count;
    ctx->gapless_transitions_count = 0;
    pthread_mutex_unlock(&ctx->mutex);
    return (jint)c;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetSpectrumBands(
    JNIEnv *env, jobject thiz, jlong ptr, jfloatArray out_bands) {
    (void)thiz; (void)ptr;
    if (!out_bands) return JNI_FALSE;
    jsize len = (*env)->GetArrayLength(env, out_bands);
    if (len < 24) return JNI_FALSE;
    jfloat tmp[24];
    for (int i = 0; i < 24; i++) tmp[i] = atomic_load(&g_spectrum_bands[i]);
    (*env)->SetFloatArrayRegion(env, out_bands, 0, 24, tmp);
    return JNI_TRUE;
}

/* ============================================================================
 * Standalone Shared-Mode Native PCM Decoder (FLAC/WAV/AIFF -> AudioTrack)
 * Bypasses broken OEM MediaPlayer/Extractor seek paths (e.g. Samsung SFLACExtractor)
 * without touching USB DAC driver_context_t state.
 * ============================================================================ */

typedef struct {
    int format;
    flac_engine_t *flac;
    wav_engine_t *wav;
    aiff_engine_t *aiff;
    uint32_t sample_rate;
    uint32_t bits_per_sample;
    uint32_t channels;
    uint64_t total_frames;
    pthread_mutex_t lock;
} shared_pcm_decoder_t;

JNIEXPORT jlong JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSharedPcmOpenFd(
    JNIEnv *env, jobject thiz, jint fd) {
    (void)env; (void)thiz;
    if (fd < 0) return 0;

    uint8_t magic[12];
    memset(magic, 0, sizeof(magic));
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return 0;
    }
    ssize_t nread = read(fd, magic, sizeof(magic));
    if (nread < 4 || lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return 0;
    }

    shared_pcm_decoder_t *dec = (shared_pcm_decoder_t *)calloc(1, sizeof(shared_pcm_decoder_t));
    if (!dec) {
        close(fd);
        return 0;
    }
    if (pthread_mutex_init(&dec->lock, NULL) != 0) {
        free(dec);
        close(fd);
        return 0;
    }

    int open_ok = -1;
    if (memcmp(magic, "fLaC", 4) == 0) {
        dec->flac = flac_engine_create();
        if (dec->flac) {
            open_ok = flac_engine_open_fd(dec->flac, fd);
            fd = -1; /* flac_engine_open_fd always takes ownership of fd */
            if (open_ok == 0) {
                flac_file_info_t info;
                if (flac_engine_get_info(dec->flac, &info) == 0) {
                    dec->format = FORMAT_FLAC;
                    dec->sample_rate = info.sample_rate;
                    dec->bits_per_sample = info.bits_per_sample;
                    dec->channels = info.channels;
                    dec->total_frames = info.total_frames;
                    flac_engine_set_dac_format(dec->flac, 2, 16);
                } else {
                    open_ok = -1;
                }
            }
        }
    } else if (memcmp(magic, "RIFF", 4) == 0 || memcmp(magic, "RIFX", 4) == 0 || memcmp(magic, "RF64", 4) == 0) {
        dec->wav = wav_engine_create();
        if (dec->wav) {
            open_ok = wav_engine_open_fd(dec->wav, fd);
            fd = -1; /* wav_engine_open_fd always takes ownership of fd */
            if (open_ok == 0) {
                wav_file_info_t info;
                if (wav_engine_get_info(dec->wav, &info) == 0) {
                    dec->format = FORMAT_WAV;
                    dec->sample_rate = info.sample_rate;
                    dec->bits_per_sample = info.bits_per_sample;
                    dec->channels = info.channels;
                    dec->total_frames = info.total_frames;
                    wav_engine_set_dac_format(dec->wav, 2, 16);
                } else {
                    open_ok = -1;
                }
            }
        }
    } else if (nread >= 12 && memcmp(magic, "FORM", 4) == 0 &&
               (memcmp(magic + 8, "AIFF", 4) == 0 || memcmp(magic + 8, "AIFC", 4) == 0)) {
        dec->aiff = aiff_engine_create();
        if (dec->aiff) {
            open_ok = aiff_engine_open_fd(dec->aiff, fd);
            fd = -1; /* aiff_engine_open_fd always takes ownership of fd */
            if (open_ok == 0) {
                aiff_file_info_t info;
                if (aiff_engine_get_info(dec->aiff, &info) == 0) {
                    dec->format = FORMAT_AIFF;
                    dec->sample_rate = info.sample_rate;
                    dec->bits_per_sample = info.bits_per_sample;
                    dec->channels = info.channels;
                    dec->total_frames = info.total_frames;
                    aiff_engine_set_dac_format(dec->aiff, 2, 16);
                } else {
                    open_ok = -1;
                }
            }
        }
    }

    if (open_ok != 0 || dec->sample_rate == 0 || dec->sample_rate > 192000 ||
        (dec->channels != 1 && dec->channels != 2)) {
        if (dec->flac) flac_engine_destroy(dec->flac);
        if (dec->wav) wav_engine_destroy(dec->wav);
        if (dec->aiff) aiff_engine_destroy(dec->aiff);
        if (open_ok != 0 && fd >= 0) close(fd);
        pthread_mutex_destroy(&dec->lock);
        free(dec);
        return 0;
    }

    LOGI("nativeSharedPcmOpenFd: fmt=%d sr=%u bps=%u ch=%u total=%llu",
         dec->format, dec->sample_rate, dec->bits_per_sample, dec->channels,
         (unsigned long long)dec->total_frames);
    return (jlong)(intptr_t)dec;
}

JNIEXPORT jlongArray JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSharedPcmGetInfo(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)thiz;
    shared_pcm_decoder_t *dec = (shared_pcm_decoder_t *)(intptr_t)handle;
    if (!dec) return NULL;
    jlongArray arr = (*env)->NewLongArray(env, 4);
    if (!arr) return NULL;
    pthread_mutex_lock(&dec->lock);
    jlong info[4] = {
        (jlong)dec->sample_rate,
        (jlong)dec->bits_per_sample,
        (jlong)dec->channels,
        (jlong)dec->total_frames
    };
    pthread_mutex_unlock(&dec->lock);
    (*env)->SetLongArrayRegion(env, arr, 0, 4, info);
    return arr;
}

JNIEXPORT jint JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSharedPcmSeek(
    JNIEnv *env, jobject thiz, jlong handle, jlong frame_index) {
    (void)env; (void)thiz;
    shared_pcm_decoder_t *dec = (shared_pcm_decoder_t *)(intptr_t)handle;
    if (!dec) return -1;
    uint64_t target = (frame_index < 0) ? 0ULL : (uint64_t)frame_index;
    pthread_mutex_lock(&dec->lock);
    int r = -1;
    if (dec->format == FORMAT_FLAC && dec->flac) {
        r = flac_engine_seek(dec->flac, target);
    } else if (dec->format == FORMAT_WAV && dec->wav) {
        r = wav_engine_seek(dec->wav, target);
    } else if (dec->format == FORMAT_AIFF && dec->aiff) {
        r = aiff_engine_seek(dec->aiff, target);
    }
    pthread_mutex_unlock(&dec->lock);
    return (jint)r;
}

JNIEXPORT jint JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSharedPcmReadPcm16(
    JNIEnv *env, jobject thiz, jlong handle, jbyteArray out_buf, jint max_frames) {
    (void)thiz;
    shared_pcm_decoder_t *dec = (shared_pcm_decoder_t *)(intptr_t)handle;
    if (!dec || !out_buf || max_frames <= 0) return -1;
    jsize buf_len = (*env)->GetArrayLength(env, out_buf);
    uint32_t frame_bytes = dec->channels * 2u;
    if (frame_bytes == 0 || buf_len < (jsize)frame_bytes) return -1;
    size_t max_fit = (size_t)buf_len / (size_t)frame_bytes;
    size_t to_read = ((size_t)max_frames < max_fit) ? (size_t)max_frames : max_fit;

    jbyte *ptr = (*env)->GetByteArrayElements(env, out_buf, NULL);
    if (!ptr) return -1;

    pthread_mutex_lock(&dec->lock);
    size_t read_frames = 0;
    if (dec->format == FORMAT_FLAC && dec->flac) {
        read_frames = flac_engine_read_frames(dec->flac, (uint8_t *)ptr, to_read);
    } else if (dec->format == FORMAT_WAV && dec->wav) {
        read_frames = wav_engine_read_frames(dec->wav, (uint8_t *)ptr, to_read);
    } else if (dec->format == FORMAT_AIFF && dec->aiff) {
        read_frames = aiff_engine_read_frames(dec->aiff, (uint8_t *)ptr, to_read);
    }
    pthread_mutex_unlock(&dec->lock);

    (*env)->ReleaseByteArrayElements(env, out_buf, ptr, 0);
    return (jint)read_frames;
}

JNIEXPORT void JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSharedPcmClose(
    JNIEnv *env, jobject thiz, jlong handle) {
    (void)env; (void)thiz;
    shared_pcm_decoder_t *dec = (shared_pcm_decoder_t *)(intptr_t)handle;
    if (!dec) return;
    pthread_mutex_lock(&dec->lock);
    if (dec->flac) { flac_engine_destroy(dec->flac); dec->flac = NULL; }
    if (dec->wav) { wav_engine_destroy(dec->wav); dec->wav = NULL; }
    if (dec->aiff) { aiff_engine_destroy(dec->aiff); dec->aiff = NULL; }
    pthread_mutex_unlock(&dec->lock);
    pthread_mutex_destroy(&dec->lock);
    free(dec);
}

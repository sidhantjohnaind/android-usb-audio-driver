#include <jni.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>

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
#include "dsd_engine.h"
#include "resampler.h"
#include "crossfeed.h"
#include "audio_ring_buffer.h"

typedef enum {
    FORMAT_NONE = 0,
    FORMAT_FLAC = 1,
    FORMAT_WAV  = 2,
    FORMAT_DSD  = 3
} audio_format_t;

typedef struct {
    int                     usb_fd;
    uac_device_info_t       dev_info;
    const uac_alt_setting_t *active_alt;
    flac_engine_t          *flac_engine;
    wav_engine_t           *wav_engine;
    dsd_engine_t           *dsd_engine;
    audio_format_t          active_format;
    uac_streamer_t          streamer;
    bool                    is_device_open;
    bool                    is_flac_loaded;
    bool                    is_streaming;
    bool                    is_ac_claimed;
    bool                    is_as_claimed;
    pthread_mutex_t         mutex;

    /* Pre-decoded Ring Buffer & Background Decoder Thread */
    audio_ring_buffer_t     ring_buffer;
    pthread_t               decoder_thread;
    volatile bool           decoder_running;
    bool                    decoder_thread_alive;
    size_t                  frame_bytes;
    uint64_t                playback_start_frame;

    /* Resampler Fallback for unsupported DAC sample rates */
    resampler_t             resampler;
    bool                    is_resampling;
    uint32_t                file_sample_rate;
    uint32_t                stream_sample_rate;

    /* Bauer Stereophonic Crossfeed (BS2B) for Headphones */
    crossfeed_filter_t      crossfeed;
    volatile bool           crossfeed_enabled;

    /* True Gapless Isochronous Queue */
    volatile int            next_track_fd;
    volatile int            next_codec_type;
    volatile bool           has_next_track;

    /* Configurable USB Buffer Preset */
    volatile buffer_preset_t buffer_preset;

    /* Volume control (65536 = 1.0 / 100% bit-perfect direct) */
    volatile int32_t        software_gain;
    volatile float          hw_volume;
    volatile bool           has_hw_volume_set;
    volatile bool           persist_hw_vol_on_release;

    /* Seamless repeat mode */
    volatile bool           repeat_enabled;

    /* Host native sample rate (e.g. 192,000 Hz on Samsung, 48,000 Hz on standard Android) */
    uint32_t                host_native_sample_rate;
} driver_context_t;

/* Must be called with ctx->mutex held. Signals the decoder to stop and returns the pthread_t to join (or 0 if none). */
static pthread_t stop_decoder_thread_locked(driver_context_t *ctx) {
    if (!ctx || !ctx->decoder_thread_alive) return 0;
    ctx->decoder_running = false;
    audio_ring_buffer_set_stopped(&ctx->ring_buffer, true);
    pthread_t t = ctx->decoder_thread;
    ctx->decoder_thread = 0;
    ctx->decoder_thread_alive = false;
    return t;
}

static void* decode_worker_thread(void *arg) {
    driver_context_t *ctx = (driver_context_t*)arg;
    if (!ctx) return NULL;

    LOGI("decode_worker_thread: started (is_resampling=%d)", ctx->is_resampling);

    /* Allocate temporary decode chunk buffer: 4096 frames */
    size_t chunk_frames = 4096;
    size_t chunk_bytes = chunk_frames * ctx->frame_bytes;
    uint8_t *temp_chunk = (uint8_t*)malloc(chunk_bytes);
    uint8_t *resample_chunk = NULL;
    size_t resample_chunk_max_frames = chunk_frames * 4;
    if (ctx->is_resampling) {
        resample_chunk = (uint8_t*)malloc(resample_chunk_max_frames * ctx->frame_bytes);
    }

    if (!temp_chunk || (ctx->is_resampling && !resample_chunk)) {
        LOGE("decode_worker_thread: failed to allocate chunks");
        if (temp_chunk) free(temp_chunk);
        if (resample_chunk) free(resample_chunk);
        return NULL;
    }

    while (ctx->decoder_running) {
        pthread_mutex_lock(&ctx->mutex);
        if (!ctx->is_flac_loaded || ctx->active_format == FORMAT_NONE) {
            pthread_mutex_unlock(&ctx->mutex);
            usleep(10000);
            continue;
        }

        uint64_t frames_read = 0;
        if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
            frames_read = flac_engine_read_frames(ctx->flac_engine, temp_chunk, chunk_frames);
        } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
            frames_read = wav_engine_read_frames(ctx->wav_engine, temp_chunk, chunk_frames);
        } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
            frames_read = dsd_engine_read_dop_frames(ctx->dsd_engine, temp_chunk, chunk_frames);
        }
        pthread_mutex_unlock(&ctx->mutex);

        if (frames_read > 0) {
            static int s_decoded_chunks = 0;
            if (s_decoded_chunks < 3) {
                s_decoded_chunks++;
                LOGI("decode_worker_thread: chunk %d decoded %llu frames (bytes: %02X %02X %02X %02X %02X %02X)",
                     s_decoded_chunks, (unsigned long long)frames_read,
                     temp_chunk[0], temp_chunk[1], temp_chunk[2],
                     temp_chunk[3], temp_chunk[4], temp_chunk[5]);
            }

            /* Bauer Stereophonic Crossfeed (BS2B) for headphone listening (bypassed for DSD/DoP to preserve bit markers) */
            if (ctx->crossfeed_enabled && ctx->active_format != FORMAT_DSD) {
                uint8_t subslot = ctx->active_alt ? ctx->active_alt->subslot_size : 3;
                if (subslot == 2) {
                    crossfeed_process_16bit(&ctx->crossfeed, (int16_t*)temp_chunk, (size_t)frames_read);
                } else if (subslot == 3) {
                    crossfeed_process_24bit(&ctx->crossfeed, temp_chunk, (size_t)frames_read);
                } else if (subslot == 4) {
                    crossfeed_process_32bit(&ctx->crossfeed, (int32_t*)temp_chunk, (size_t)frames_read);
                }
            }

            if (ctx->is_resampling && resample_chunk) {
                size_t total_in = (size_t)frames_read;
                size_t in_offset = 0;

                while (in_offset < total_in && ctx->decoder_running) {
                    size_t in_avail = total_in - in_offset;
                    size_t in_cons = 0;
                    size_t out_wr = 0;
                    resampler_process(&ctx->resampler,
                                      temp_chunk + in_offset * ctx->frame_bytes,
                                      in_avail,
                                      &in_cons,
                                      resample_chunk,
                                      resample_chunk_max_frames,
                                      &out_wr);

                    if (out_wr > 0) {
                        size_t bytes_to_write = out_wr * ctx->frame_bytes;
                        size_t written = audio_ring_buffer_write_blocking(&ctx->ring_buffer, resample_chunk, bytes_to_write);
                        if (written == 0 && !ctx->decoder_running) {
                            break;
                        }
                    }
                    if (in_cons == 0) {
                        break;
                    }
                    in_offset += in_cons;
                }
            } else {
                size_t bytes_to_write = (size_t)frames_read * ctx->frame_bytes;
                size_t written = audio_ring_buffer_write_blocking(&ctx->ring_buffer, temp_chunk, bytes_to_write);
                if (written == 0 && !ctx->decoder_running) {
                    break;
                }
            }
        } else {
            /* Genuine EOF of track */
            LOGI("decode_worker_thread: reached genuine EOF of current track");

            /* Check if a next track is queued for seamless gapless playback */
            if (ctx->has_next_track && ctx->next_track_fd >= 0) {
                LOGI("decode_worker_thread: transitioning to queued next track (fd=%d, codec=%d)",
                     ctx->next_track_fd, ctx->next_codec_type);
                pthread_mutex_lock(&ctx->mutex);
                int next_fd = ctx->next_track_fd;
                int next_codec = ctx->next_codec_type;
                ctx->next_track_fd = -1;
                ctx->has_next_track = false;

                if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
                    flac_engine_destroy(ctx->flac_engine);
                    ctx->flac_engine = NULL;
                } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
                    wav_engine_destroy(ctx->wav_engine);
                    ctx->wav_engine = NULL;
                } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
                    dsd_engine_destroy(ctx->dsd_engine);
                    ctx->dsd_engine = NULL;
                }

                bool open_ok = false;
                if (next_codec == FORMAT_FLAC) {
                    ctx->flac_engine = flac_engine_create();
                    if (ctx->flac_engine && flac_engine_open_fd(ctx->flac_engine, next_fd) == 0) {
                        ctx->active_format = FORMAT_FLAC;
                        open_ok = true;
                    }
                } else if (next_codec == FORMAT_WAV) {
                    ctx->wav_engine = wav_engine_create();
                    if (ctx->wav_engine && wav_engine_open_fd(ctx->wav_engine, next_fd) == 0) {
                        ctx->active_format = FORMAT_WAV;
                        open_ok = true;
                    }
                } else if (next_codec == FORMAT_DSD) {
                    ctx->dsd_engine = dsd_engine_create();
                    if (ctx->dsd_engine && dsd_engine_open_fd(ctx->dsd_engine, next_fd) == 0) {
                        ctx->active_format = FORMAT_DSD;
                        open_ok = true;
                    }
                }

                if (open_ok) {
                    ctx->playback_start_frame = 0;
                    if (ctx->is_resampling) {
                        resampler_reset(&ctx->resampler);
                    }
                    pthread_mutex_unlock(&ctx->mutex);
                    LOGI("decode_worker_thread: seamless gapless transition succeeded, continuing stream!");
                    continue;
                }
                pthread_mutex_unlock(&ctx->mutex);
            }

            if (ctx->repeat_enabled) {
                LOGI("decode_worker_thread: repeat enabled, seeking back to frame 0 for gapless loop");
                pthread_mutex_lock(&ctx->mutex);
                if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
                    flac_engine_seek(ctx->flac_engine, 0);
                } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
                    wav_engine_seek(ctx->wav_engine, 0);
                } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
                    dsd_engine_seek(ctx->dsd_engine, 0);
                }
                if (ctx->is_resampling) {
                    resampler_reset(&ctx->resampler);
                }
                pthread_mutex_unlock(&ctx->mutex);
                continue;
            }
            audio_ring_buffer_set_eof(&ctx->ring_buffer, true);
            while (ctx->decoder_running && !audio_ring_buffer_is_eof(&ctx->ring_buffer)) {
                usleep(20000);
            }
            break;
        }
    }

    free(temp_chunk);
    if (resample_chunk) free(resample_chunk);
    LOGI("decode_worker_thread: exited");
    return NULL;
}

static size_t pcm_stream_callback(void *user_data, uint8_t *out_buffer, size_t num_frames) {
    driver_context_t *ctx = (driver_context_t*)user_data;
    if (!ctx || ctx->frame_bytes == 0 || !out_buffer || num_frames == 0) return 0;

    size_t req_bytes = num_frames * ctx->frame_bytes;
    size_t bytes_read = audio_ring_buffer_read_nonblocking(&ctx->ring_buffer, out_buffer, req_bytes);
    size_t frames_read = bytes_read / ctx->frame_bytes;
    int32_t gain = ctx->software_gain;

    static int s_pcm_calls = 0;
    if (s_pcm_calls < 3 && frames_read > 0) {
        s_pcm_calls++;
        LOGI("pcm_stream_callback: call %d read %zu frames (bytes: %02X %02X %02X %02X %02X %02X)",
             s_pcm_calls, frames_read,
             out_buffer[0], out_buffer[1], out_buffer[2],
             out_buffer[3], out_buffer[4], out_buffer[5]);
    }

    /* In DSD/DoP mode, software gain MUST be locked to unity (bit-perfect direct passthrough)
     * to avoid corrupting 0x05/0xFA markers and DSD bitstream */
    if (ctx->active_format != FORMAT_DSD && gain < 65536 && frames_read > 0) {
        /* Real-time 64-bit integer software scaling applied directly at URB generation (0ms latency) */
        uint8_t subslot = ctx->active_alt ? ctx->active_alt->subslot_size : 3;
        size_t total_samples = frames_read * (ctx->active_alt ? ctx->active_alt->num_channels : 2);

        if (subslot == 2) {
            /* 16-bit PCM: 2 bytes per sample */
            int16_t *samples = (int16_t*)out_buffer;
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = (int32_t)samples[i];
                samples[i] = (int16_t)(((int64_t)s * gain) >> 16);
            }
        } else if (subslot == 3) {
            /* 24-bit packed PCM: 3 bytes per sample, Little-Endian */
            uint8_t *p = out_buffer;
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
                if (s & 0x800000) {
                    s |= 0xFF000000;
                }
                s = (int32_t)(((int64_t)s * gain) >> 16);
                p[0] = (uint8_t)(s & 0xFF);
                p[1] = (uint8_t)((s >> 8) & 0xFF);
                p[2] = (uint8_t)((s >> 16) & 0xFF);
                p += 3;
            }
        } else if (subslot == 4) {
            /* 32-bit PCM: 4 bytes per sample */
            int32_t *samples = (int32_t*)out_buffer;
            for (size_t i = 0; i < total_samples; ++i) {
                int64_t s = samples[i];
                samples[i] = (int32_t)(((int64_t)s * gain) >> 16);
            }
        }
    }

    return frames_read;
}

/* Must be called with ctx->mutex held. Releases claimed interfaces cleanly. */
static void release_and_reconnect_interfaces_locked(driver_context_t *ctx) {
    if (!ctx || ctx->usb_fd < 0) return;

    /* If neither interface is currently claimed by usbfs, nothing to release */
    if (!ctx->is_as_claimed && !ctx->is_ac_claimed) {
        return;
    }

    /* 1. Set streaming interface to Alt 0 (zero bandwidth) */
    if (ctx->is_as_claimed) {
        uac_set_interface_alt(ctx->usb_fd, ctx->dev_info.as_interface_num, 0);
    }

    /* 2. Before releasing to Android OS:
     * If persist_hw_vol_on_release is enabled, maintain the current HW volume level.
     * Otherwise, restore DAC hardware volume to Unity Gain (1.0 = 0.0 dBFS).
     * Then UNMUTE so YouTube, Spotify, and system audio play clearly! */
    if (ctx->usb_fd >= 0) {
        if (ctx->is_ac_claimed) {
            if (ctx->persist_hw_vol_on_release && ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
                uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
                LOGI("release_and_reconnect: keeping persistent HW volume %.2f on release to Android OS", ctx->hw_volume);
            } else {
                uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, 1.0f);
                LOGI("release_and_reconnect: restored DAC hardware volume to 1.0f (0 dBFS Unity Gain)");
            }
        }
        uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
    }

    /* 3. Release BOTH interfaces from usbfs BEFORE reconnecting either to kernel driver */
    if (ctx->is_as_claimed) {
        uac_release_interface(ctx->usb_fd, ctx->dev_info.as_interface_num);
        ctx->is_as_claimed = false;
        LOGI("release_and_reconnect: AS interface %u released from usbfs", ctx->dev_info.as_interface_num);
    }
    if (ctx->is_ac_claimed) {
        uac_release_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = false;
        LOGI("release_and_reconnect: AC interface %u released from usbfs", ctx->dev_info.ac_interface_num);
    }

    /* 4. Reconnect kernel driver (snd-usb-audio) to AudioControl FIRST, then AudioStreaming */
    uac_connect_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
    LOGI("release_and_reconnect: AC interface %u reconnected to kernel snd-usb-audio", ctx->dev_info.ac_interface_num);

    uac_connect_interface(ctx->usb_fd, ctx->dev_info.as_interface_num);
    LOGI("release_and_reconnect: AS interface %u reconnected to kernel snd-usb-audio", ctx->dev_info.as_interface_num);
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
    if (!ctx || ctx->usb_fd < 0) return JNI_FALSE;
    uac_connect_interface(ctx->usb_fd, ctx->dev_info.as_interface_num);
    uac_connect_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
    LOGI("nativeResetDevice: reconnected kernel driver on fd=%d (as=%u, ac=%u)",
         ctx->usb_fd, ctx->dev_info.as_interface_num, ctx->dev_info.ac_interface_num);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeFastReleaseToKernel(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !ctx->is_device_open || ctx->usb_fd < 0) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    /* 1. Stop streamer cleanly with micro-fadeout and hardware mute */
    if (ctx->is_streaming) {
        pthread_mutex_unlock(&ctx->mutex);
        uac_streamer_stop(&ctx->streamer);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        ctx->is_streaming = false;
    }
    /* 2. Release interfaces and re-connect kernel snd-usb-audio */
    release_and_reconnect_interfaces_locked(ctx);
    LOGI("nativeFastReleaseToKernel: USB interfaces released and reconnected to kernel cleanly");
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jlong JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeInit(JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)calloc(1, sizeof(driver_context_t));
    if (!ctx) return 0;

    ctx->usb_fd = -1;
    ctx->software_gain = 65536; /* Default to 100% bit-perfect direct passthrough */
    ctx->hw_volume = 1.0f;
    ctx->has_hw_volume_set = false;
    ctx->host_native_sample_rate = 192000; /* Standard high-res default for Samsung / modern Android */
    ctx->decoder_thread = 0;
    ctx->decoder_thread_alive = false;
    pthread_mutex_init(&ctx->mutex, NULL);
    ctx->flac_engine = flac_engine_create();
    ctx->wav_engine = wav_engine_create();
    ctx->dsd_engine = dsd_engine_create();
    ctx->active_format = FORMAT_NONE;
    ctx->buffer_preset = BUFFER_PRESET_BALANCED;
    ctx->is_resampling = false;
    crossfeed_init(&ctx->crossfeed, 48000, 700.0, 4.5);
    ctx->crossfeed_enabled = false;

    return (jlong)(intptr_t)ctx;
}

JNIEXPORT void JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeRelease(JNIEnv *env, jobject thiz, jlong ptr) {
    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return;

    pthread_mutex_lock(&ctx->mutex);
    pthread_t t = stop_decoder_thread_locked(ctx);
    if (t != 0) {
        pthread_mutex_unlock(&ctx->mutex);
        pthread_join(t, NULL);
        pthread_mutex_lock(&ctx->mutex);
    }

    if (ctx->is_streaming) {
        uac_streamer_stop(&ctx->streamer);
        uac_streamer_destroy(&ctx->streamer);
        ctx->is_streaming = false;
    }
    audio_ring_buffer_destroy(&ctx->ring_buffer);

    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        ctx->is_device_open = false;
        ctx->usb_fd = -1;
    }

    if (ctx->flac_engine) {
        flac_engine_destroy(ctx->flac_engine);
        ctx->flac_engine = NULL;
    }
    if (ctx->wav_engine) {
        wav_engine_destroy(ctx->wav_engine);
        ctx->wav_engine = NULL;
    }
    if (ctx->dsd_engine) {
        dsd_engine_destroy(ctx->dsd_engine);
        ctx->dsd_engine = NULL;
    }
    ctx->active_format = FORMAT_NONE;
    pthread_mutex_unlock(&ctx->mutex);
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
    /* 1. Stop streamer FIRST (fades out, Hardware Mutes, Alt 0) while decoder is alive */
    if (ctx->is_streaming) {
        pthread_mutex_unlock(&ctx->mutex);
        uac_streamer_stop(&ctx->streamer);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        ctx->is_streaming = false;
    }

    /* 2. Now stop decoder worker thread */
    pthread_t t = stop_decoder_thread_locked(ctx);
    if (t != 0) {
        pthread_mutex_unlock(&ctx->mutex);
        pthread_join(t, NULL);
        pthread_mutex_lock(&ctx->mutex);
    }

    /* 3. Destroy ring buffer */
    audio_ring_buffer_destroy(&ctx->ring_buffer);

    /* 4. Release interfaces back to kernel snd-usb-audio */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        ctx->is_device_open = false;
        ctx->usb_fd = -1;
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

    pthread_mutex_lock(&ctx->mutex);

    /* If already open, release previous first */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        ctx->is_device_open = false;
        ctx->usb_fd = -1;
    }

    jsize desc_len = (*env)->GetArrayLength(env, raw_desc);
    jbyte *desc_bytes = (*env)->GetByteArrayElements(env, raw_desc, NULL);

    LOGI("nativeOpenDevice: fd=%d, raw_desc_len=%d, vid=0x%04x, pid=0x%04x",
         fd, (int)desc_len, (uint16_t)vendor_id, (uint16_t)product_id);
    int parse_ret = uac_parse_descriptors((const uint8_t*)desc_bytes, (size_t)desc_len, &ctx->dev_info);
    (*env)->ReleaseByteArrayElements(env, raw_desc, desc_bytes, JNI_ABORT);

    if (parse_ret < 0) {
        LOGE("nativeOpenDevice: uac_parse_descriptors failed: %d", parse_ret);
        pthread_mutex_unlock(&ctx->mutex);
        return parse_ret;
    }

    ctx->dev_info.vendor_id = (uint16_t)vendor_id;
    ctx->dev_info.product_id = (uint16_t)product_id;
    ctx->usb_fd = fd;
    ctx->is_device_open = true;
    ctx->is_as_claimed = false;
    ctx->decoder_thread = 0;
    ctx->decoder_thread_alive = false;

    /* Claim AudioControl interface 0 so class control transfers (clock, volume) do not return EBUSY */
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
                LOGI("nativeOpenDevice: hardware clock range discovered: %u rates (min=%u, max=%u)",
                     num_disc, min_r, max_r);
            }
        }
    }

    /* When reclaiming from Android OS / YouTube, smoothly ramp DAC hardware volume to user's setting */
    if (ctx->is_ac_claimed) {
        if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
            uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
            LOGI("nativeOpenDevice: smoothly ramped DAC hardware volume to %.2f", ctx->hw_volume);
        }
        if (ctx->has_hw_volume_set && ctx->hw_volume <= 0.001f) {
            uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, true);
        } else {
            uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
        }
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
    if (!ctx || !ctx->is_device_open) {
        return (*env)->NewStringUTF(env, "No USB DAC connected");
    }

    char dump_buf[2048];
    uac_dump_info(&ctx->dev_info, dump_buf, sizeof(dump_buf));
    return (*env)->NewStringUTF(env, dump_buf);
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeLoadFlacPath(
    JNIEnv *env, jobject thiz, jlong ptr, jstring path_str) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !path_str) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->flac_engine) flac_engine_close(ctx->flac_engine);
    if (ctx->wav_engine) wav_engine_close(ctx->wav_engine);
    if (ctx->dsd_engine) dsd_engine_close(ctx->dsd_engine);
    ctx->active_format = FORMAT_NONE;
    ctx->is_flac_loaded = false;

    const char *path = (*env)->GetStringUTFChars(env, path_str, NULL);
    int ret = -1;

    /* Detect by file extension first */
    size_t path_len = strlen(path);
    if (path_len > 4 && (strcasecmp(path + path_len - 4, ".wav") == 0 || strcasecmp(path + path_len - 5, ".wave") == 0)) {
        ret = wav_engine_open_file(ctx->wav_engine, path);
        if (ret == 0) ctx->active_format = FORMAT_WAV;
    } else if (path_len > 4 && (strcasecmp(path + path_len - 4, ".dsf") == 0 || strcasecmp(path + path_len - 4, ".dff") == 0)) {
        ret = dsd_engine_open_file(ctx->dsd_engine, path);
        if (ret == 0) ctx->active_format = FORMAT_DSD;
    } else {
        ret = flac_engine_open_file(ctx->flac_engine, path);
        if (ret == 0) {
            ctx->active_format = FORMAT_FLAC;
        } else {
            ret = wav_engine_open_file(ctx->wav_engine, path);
            if (ret == 0) {
                ctx->active_format = FORMAT_WAV;
            } else {
                ret = dsd_engine_open_file(ctx->dsd_engine, path);
                if (ret == 0) ctx->active_format = FORMAT_DSD;
            }
        }
    }

    (*env)->ReleaseStringUTFChars(env, path_str, path);
    ctx->is_flac_loaded = (ret == 0);
    pthread_mutex_unlock(&ctx->mutex);
    return (ret == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeLoadFlacFd(
    JNIEnv *env, jobject thiz, jlong ptr, jint fd) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || fd < 0) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->flac_engine) flac_engine_close(ctx->flac_engine);
    if (ctx->wav_engine) wav_engine_close(ctx->wav_engine);
    if (ctx->dsd_engine) dsd_engine_close(ctx->dsd_engine);
    ctx->active_format = FORMAT_NONE;
    ctx->is_flac_loaded = false;

    /* Detect file format from header magic bytes */
    uint8_t magic[12];
    memset(magic, 0, sizeof(magic));
    lseek(fd, 0, SEEK_SET);
    ssize_t nread = read(fd, magic, sizeof(magic));
    lseek(fd, 0, SEEK_SET);

    int ret = -1;
    if (nread >= 4 && memcmp(magic, "fLaC", 4) == 0) {
        LOGI("nativeLoadFlacFd: detected FLAC container");
        ret = flac_engine_open_fd(ctx->flac_engine, fd);
        if (ret == 0) {
            ctx->active_format = FORMAT_FLAC;
            ctx->is_flac_loaded = true;
            flac_file_info_t info;
            flac_engine_get_info(ctx->flac_engine, &info);
            LOGI("nativeLoadFlacFd [FLAC]: fd=%d, rate=%u, bits=%u, ch=%u, total_frames=%llu",
                 fd, info.sample_rate, info.bits_per_sample, info.channels, (unsigned long long)info.total_frames);
        }
    } else if (nread >= 4 && (memcmp(magic, "RIFF", 4) == 0 || memcmp(magic, "RIFX", 4) == 0 || memcmp(magic, "RF64", 4) == 0)) {
        LOGI("nativeLoadFlacFd: detected WAV/RIFF container");
        ret = wav_engine_open_fd(ctx->wav_engine, fd);
        if (ret == 0) {
            ctx->active_format = FORMAT_WAV;
            ctx->is_flac_loaded = true;
            wav_file_info_t info;
            wav_engine_get_info(ctx->wav_engine, &info);
            LOGI("nativeLoadFlacFd [WAV]: fd=%d, rate=%u, bits=%u, ch=%u, total_frames=%llu",
                 fd, info.sample_rate, info.bits_per_sample, info.channels, (unsigned long long)info.total_frames);
        }
    } else if (nread >= 4 && (memcmp(magic, "DSD ", 4) == 0 || memcmp(magic, "FRM8", 4) == 0)) {
        LOGI("nativeLoadFlacFd: detected DSD container (DSF/DFF DoP)");
        ret = dsd_engine_open_fd(ctx->dsd_engine, fd);
        if (ret == 0) {
            ctx->active_format = FORMAT_DSD;
            ctx->is_flac_loaded = true;
            dsd_file_info_t info;
            dsd_engine_get_info(ctx->dsd_engine, &info);
            LOGI("nativeLoadFlacFd [DSD/%s]: fd=%d, dsd_rate=%u, pcm_target=%u, ch=%u, total_dop_frames=%llu",
                 (info.format_type == DSD_TYPE_DFF) ? "DFF" : "DSF",
                 fd, info.dsd_sample_rate, info.pcm_target_rate, info.channels, (unsigned long long)info.total_dop_frames);
        }
    } else {
        /* Fallback attempt: try FLAC, then WAV, then DSD using dup(fd) */
        LOGI("nativeLoadFlacFd: unknown magic, trying FLAC -> WAV -> DSD fallback");
        int dup_fd = dup(fd);
        ret = flac_engine_open_fd(ctx->flac_engine, dup_fd);
        if (ret == 0) {
            ctx->active_format = FORMAT_FLAC;
            ctx->is_flac_loaded = true;
            close(fd);
        } else {
            dup_fd = dup(fd);
            ret = wav_engine_open_fd(ctx->wav_engine, dup_fd);
            if (ret == 0) {
                ctx->active_format = FORMAT_WAV;
                ctx->is_flac_loaded = true;
                close(fd);
            } else {
                ret = dsd_engine_open_fd(ctx->dsd_engine, fd);
                if (ret == 0) {
                    ctx->active_format = FORMAT_DSD;
                    ctx->is_flac_loaded = true;
                }
            }
        }
    }

    pthread_mutex_unlock(&ctx->mutex);
    return (ctx->is_flac_loaded) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jobject JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetFlacMetadata(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !ctx->is_flac_loaded || ctx->active_format == FORMAT_NONE) return NULL;

    uint32_t sample_rate = 0;
    uint8_t bits_per_sample = 0;
    uint8_t channels = 0;
    uint64_t total_frames = 0;
    uint64_t current_frame = 0;
    const char *title = "";
    const char *artist = "";
    const char *album = "";

    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_file_info_t info;
        if (flac_engine_get_info(ctx->flac_engine, &info) != 0) return NULL;
        sample_rate = info.sample_rate;
        bits_per_sample = info.bits_per_sample;
        channels = info.channels;
        total_frames = info.total_frames;
        current_frame = info.current_frame;
        title = info.title;
        artist = info.artist;
        album = info.album;
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_file_info_t info;
        if (wav_engine_get_info(ctx->wav_engine, &info) != 0) return NULL;
        sample_rate = info.sample_rate;
        bits_per_sample = info.bits_per_sample;
        channels = info.channels;
        total_frames = info.total_frames;
        current_frame = info.current_frame;
        title = info.title;
        artist = info.artist;
        album = info.album;
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_file_info_t info;
        if (dsd_engine_get_info(ctx->dsd_engine, &info) != 0) return NULL;
        sample_rate = info.pcm_target_rate;
        bits_per_sample = 24; /* DoP is 24-bit PCM */
        channels = info.channels;
        total_frames = info.total_dop_frames;
        current_frame = info.current_dop_frame;
        title = info.title;
        artist = info.artist;
        album = info.album;
    } else {
        return NULL;
    }

    jclass cls = (*env)->FindClass(env, "com/audiophile/bitperfect/player/FlacMetadata");
    if (!cls) return NULL;

    jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>",
        "(IIIJJLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
    if (!ctor) return NULL;

    jstring jtitle = (*env)->NewStringUTF(env, title);
    jstring jartist = (*env)->NewStringUTF(env, artist);
    jstring jalbum = (*env)->NewStringUTF(env, album);

    jobject obj = (*env)->NewObject(env, cls, ctor,
        (jint)sample_rate,
        (jint)bits_per_sample,
        (jint)channels,
        (jlong)total_frames,
        (jlong)current_frame,
        jtitle, jartist, jalbum);

    return obj;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeStartPlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    LOGI("nativeStartPlayback: CALLED ctx=%p, is_device_open=%d, is_flac_loaded=%d, usb_fd=%d",
         ctx, ctx ? ctx->is_device_open : 0, ctx ? ctx->is_flac_loaded : 0, ctx ? ctx->usb_fd : -1);
    if (!ctx || !ctx->is_device_open || !ctx->is_flac_loaded) {
        LOGE("nativeStartPlayback: cannot start, is_device_open=%d, is_flac_loaded=%d",
             ctx ? ctx->is_device_open : 0, ctx ? ctx->is_flac_loaded : 0);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);

    uint32_t sample_rate = 0;
    uint8_t bits_per_sample = 0;
    uint8_t channels = 0;

    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_file_info_t info;
        flac_engine_get_info(ctx->flac_engine, &info);
        sample_rate = info.sample_rate;
        bits_per_sample = info.bits_per_sample;
        channels = info.channels;
        LOGI("nativeStartPlayback: requesting FLAC %u Hz, %d-bit, %d ch", sample_rate, bits_per_sample, channels);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_file_info_t info;
        wav_engine_get_info(ctx->wav_engine, &info);
        sample_rate = info.sample_rate;
        bits_per_sample = info.bits_per_sample;
        channels = info.channels;
        LOGI("nativeStartPlayback: requesting WAV %u Hz, %d-bit, %d ch", sample_rate, bits_per_sample, channels);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_file_info_t info;
        dsd_engine_get_info(ctx->dsd_engine, &info);
        sample_rate = info.pcm_target_rate;
        bits_per_sample = 24; /* DoP is 24-bit PCM word */
        channels = info.channels;
        LOGI("nativeStartPlayback: requesting DSD over PCM (DoP) at %u Hz, 24-bit, %d ch (dsd_clock=%.3f MHz)",
             sample_rate, channels, info.dsd_sample_rate / 1000000.0);
    } else {
        LOGE("nativeStartPlayback: no active audio format loaded");
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }

    /* Find best matching DAC alternate setting (native bit-perfect or audiophile resampler fallback) */
    uint32_t stream_sample_rate = sample_rate;
    const uac_alt_setting_t *alt = uac_find_best_alt_setting(
        &ctx->dev_info,
        sample_rate,
        bits_per_sample,
        channels,
        &stream_sample_rate
    );

    if (!alt) {
        LOGE("nativeStartPlayback: uac_find_best_alt_setting returned NULL!");
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }

    ctx->active_alt = alt;

    /* If hardware DAC rate differs from source audio rate, initialize audiophile resampler */
    if (stream_sample_rate != sample_rate && ctx->active_format != FORMAT_DSD) {
        ctx->is_resampling = true;
        ctx->file_sample_rate = sample_rate;
        ctx->stream_sample_rate = stream_sample_rate;
        resampler_init(&ctx->resampler, sample_rate, stream_sample_rate, channels, alt->subslot_size);
        LOGI("nativeStartPlayback: audiophile resampler engaged: %u Hz -> %u Hz", sample_rate, stream_sample_rate);
    } else {
        ctx->is_resampling = false;
        ctx->file_sample_rate = sample_rate;
        ctx->stream_sample_rate = sample_rate;
    }

    /* Claim both AudioControl (0) and AudioStreaming (1) interfaces for exclusive direct bit-perfect playback.
     * Claiming Interface 0 ensures usbfs allows class control requests without EBUSY, and prevents snd-usb-audio
     * runtime PM from conflicting or suspending the DAC during bit-perfect streaming.
     */
    if (!ctx->is_ac_claimed) {
        int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = (ac_claim == 0);
        LOGI("nativeStartPlayback: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
    }

    /* 1. Hardware MUTE the DAC first to prevent clock-switch pops */
    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, true);
    usleep(5000);

    /* 2. Pre-set DAC hardware volume to user's setting so audio never blasts at 1.0 */
    if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
        uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
        LOGI("nativeStartPlayback: pre-applied DAC hardware volume to %.2f", ctx->hw_volume);
    }

    uint8_t as_if = (alt && alt->interface_num != 0) ? alt->interface_num : ctx->dev_info.as_interface_num;
    if (!ctx->is_as_claimed) {
        int as_claim = uac_claim_interface(ctx->usb_fd, as_if);
        ctx->is_as_claimed = (as_claim == 0);
        LOGI("nativeStartPlayback: claimed AS interface %u, ret=%d", as_if, as_claim);
    }

    /* Configure hardware DAC clock rate directly while muted (Clock Source 6 on Interface 0) */
    uac_set_sample_rate(ctx->usb_fd, &ctx->dev_info, alt, ctx->stream_sample_rate);

    /* Initialize crossfeed filter with exact stream sample rate */
    crossfeed_init(&ctx->crossfeed, ctx->stream_sample_rate, 700.0, 4.5);
    crossfeed_set_enabled(&ctx->crossfeed, ctx->crossfeed_enabled);
    LOGI("nativeStartPlayback: crossfeed initialized for %u Hz, enabled=%d (a0_d=%.4f)",
         ctx->stream_sample_rate, ctx->crossfeed_enabled, ctx->crossfeed.a0_d);

    /* Configure engine to pack samples to DAC subslot specification */
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_engine_set_dac_format(ctx->flac_engine, alt->subslot_size, alt->bit_resolution);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_engine_set_dac_format(ctx->wav_engine, alt->subslot_size, alt->bit_resolution);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_engine_set_dac_format(ctx->dsd_engine, alt->subslot_size, alt->bit_resolution);
    }

    /* Stop any previous streaming or decoder thread cleanly (streamer stops first) */
    if (ctx->is_streaming) {
        pthread_mutex_unlock(&ctx->mutex);
        uac_streamer_stop(&ctx->streamer);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        ctx->is_streaming = false;
    }
    pthread_t prev_t = stop_decoder_thread_locked(ctx);
    if (prev_t != 0) {
        pthread_mutex_unlock(&ctx->mutex);
        pthread_join(prev_t, NULL);
        pthread_mutex_lock(&ctx->mutex);
    }
    audio_ring_buffer_destroy(&ctx->ring_buffer);

    ctx->frame_bytes = (size_t)alt->subslot_size * (size_t)channels;

    /* Allocate ~2 seconds of ring buffer for smooth, pop-free streaming */
    size_t rb_capacity = (size_t)ctx->stream_sample_rate * 2 * ctx->frame_bytes;
    if (rb_capacity < 512 * 1024) rb_capacity = 512 * 1024;
    audio_ring_buffer_init(&ctx->ring_buffer, rb_capacity, ctx->frame_bytes);

    /* Prime engine at the intended start/resume frame BEFORE starting decode worker */
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_engine_seek(ctx->flac_engine, ctx->playback_start_frame);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_engine_seek(ctx->wav_engine, ctx->playback_start_frame);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_engine_seek(ctx->dsd_engine, ctx->playback_start_frame);
    }
    LOGI("nativeStartPlayback: audio engine primed at frame %llu",
         (unsigned long long)ctx->playback_start_frame);

    /* Start background decode worker thread */
    ctx->decoder_running = true;
    if (pthread_create(&ctx->decoder_thread, NULL, decode_worker_thread, ctx) != 0) {
        LOGE("nativeStartPlayback: pthread_create decode worker failed");
        ctx->decoder_running = false;
        ctx->decoder_thread_alive = false;
        ctx->decoder_thread = 0;
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    ctx->decoder_thread_alive = true;

    /* Unlock mutex so decode worker can decode frames and other threads (UI) are not blocked */
    pthread_mutex_unlock(&ctx->mutex);

    /* Pre-buffer at least 250ms of audio before starting USB transfers */
    size_t prebuffer_bytes = (size_t)ctx->stream_sample_rate / 4 * ctx->frame_bytes;
    int wait_attempts = 0;
    while (wait_attempts++ < 60 && audio_ring_buffer_available_read(&ctx->ring_buffer) < prebuffer_bytes && ctx->decoder_running) {
        usleep(5000);
    }

    if (!ctx->decoder_running || !ctx->is_device_open) {
        LOGI("nativeStartPlayback: cancelled during prebuffering");
        return JNI_FALSE;
    }

    int init_ret = uac_streamer_init(
        &ctx->streamer,
        ctx->usb_fd,
        &ctx->dev_info,
        alt,
        ctx->stream_sample_rate,
        alt->bit_resolution,
        channels,
        ctx->buffer_preset,
        pcm_stream_callback,
        ctx
    );
    /* Tell the streamer what clock rate to restore on stop (192kHz = Samsung HAL native) */
    ctx->streamer.native_sample_rate = (ctx->host_native_sample_rate > 0) ? ctx->host_native_sample_rate : 192000;

    if (init_ret != 0) {

        LOGE("nativeStartPlayback: uac_streamer_init failed: %d", init_ret);
        pthread_mutex_lock(&ctx->mutex);
        release_and_reconnect_interfaces_locked(ctx);
        pthread_t t = stop_decoder_thread_locked(ctx);
        pthread_mutex_unlock(&ctx->mutex);
        if (t != 0) pthread_join(t, NULL);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        return JNI_FALSE;
    }

    int start_ret = uac_streamer_start(&ctx->streamer);
    if (start_ret != 0) {
        LOGE("nativeStartPlayback: uac_streamer_start failed: %d", start_ret);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        release_and_reconnect_interfaces_locked(ctx);
        pthread_t t = stop_decoder_thread_locked(ctx);
        pthread_mutex_unlock(&ctx->mutex);
        if (t != 0) pthread_join(t, NULL);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);
    ctx->is_streaming = true;
    LOGI("nativeStartPlayback: streaming started smoothly with silent preroll and fade-in (vol=%.2f, frame=%llu)",
         ctx->hw_volume, (unsigned long long)ctx->playback_start_frame);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativePausePlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    uint64_t current_frame = ctx->playback_start_frame;
    if (ctx->is_streaming) {
        current_frame += ctx->streamer.total_frames_streamed;
        ctx->playback_start_frame = current_frame;
    }

    /* 1. Stop streamer FIRST (soft fade-out, zero postroll, Hardware Mute, Alt 0) while decoder is alive */
    if (ctx->is_streaming) {
        pthread_mutex_unlock(&ctx->mutex);
        uac_streamer_stop(&ctx->streamer);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        ctx->is_streaming = false;
    }

    /* 2. Stop decoder worker thread */
    pthread_t t = stop_decoder_thread_locked(ctx);
    if (t != 0) {
        pthread_mutex_unlock(&ctx->mutex);
        pthread_join(t, NULL);
        pthread_mutex_lock(&ctx->mutex);
    }

    /* 3. Destroy ring buffer ONLY after all threads accessing it have stopped */
    audio_ring_buffer_destroy(&ctx->ring_buffer);

    /* 4. Release interfaces to Alt 0 and re-attach kernel snd-usb-audio */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        LOGI("nativePausePlayback: Interfaces released and reconnected to kernel at frame %llu",
             (unsigned long long)current_frame);
    }

    /* 7. Seek audio engine so it is primed for resume */
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_engine_seek(ctx->flac_engine, current_frame);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_engine_seek(ctx->wav_engine, current_frame);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_engine_seek(ctx->dsd_engine, current_frame);
    }

    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeResumePlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || !ctx->is_device_open || !ctx->is_flac_loaded || ctx->active_format == FORMAT_NONE) {
        LOGE("nativeResumePlayback: cannot resume, is_device_open=%d, is_flac_loaded=%d",
             ctx ? ctx->is_device_open : 0, ctx ? ctx->is_flac_loaded : 0);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);
    if (ctx->is_streaming) {
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_TRUE;
    }

    uint32_t sample_rate = 0;
    uint8_t bits_per_sample = 0;
    uint8_t channels = 0;

    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_file_info_t info;
        flac_engine_get_info(ctx->flac_engine, &info);
        sample_rate = info.sample_rate;
        bits_per_sample = info.bits_per_sample;
        channels = info.channels;
        LOGI("nativeResumePlayback: resuming FLAC %u Hz, %d-bit, %d ch from frame %llu",
             sample_rate, bits_per_sample, channels, (unsigned long long)ctx->playback_start_frame);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_file_info_t info;
        wav_engine_get_info(ctx->wav_engine, &info);
        sample_rate = info.sample_rate;
        bits_per_sample = info.bits_per_sample;
        channels = info.channels;
        LOGI("nativeResumePlayback: resuming WAV %u Hz, %d-bit, %d ch from frame %llu",
             sample_rate, bits_per_sample, channels, (unsigned long long)ctx->playback_start_frame);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_file_info_t info;
        dsd_engine_get_info(ctx->dsd_engine, &info);
        sample_rate = info.pcm_target_rate;
        bits_per_sample = 24;
        channels = info.channels;
        LOGI("nativeResumePlayback: resuming DSD (DoP) %u Hz, 24-bit, %d ch from frame %llu",
             sample_rate, channels, (unsigned long long)ctx->playback_start_frame);
    } else {
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }

    uint32_t stream_sample_rate = sample_rate;
    const uac_alt_setting_t *alt = ctx->active_alt;
    if (!alt) {
        alt = uac_find_best_alt_setting(
            &ctx->dev_info,
            sample_rate,
            bits_per_sample,
            channels,
            &stream_sample_rate
        );
        ctx->active_alt = alt;
    } else {
        stream_sample_rate = ctx->is_resampling ? ctx->stream_sample_rate : sample_rate;
    }

    if (!alt) {
        LOGE("nativeResumePlayback: active_alt is NULL!");
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }

    /* If hardware DAC rate differs from source audio rate, ensure resampler is ready */
    if (stream_sample_rate != sample_rate && ctx->active_format != FORMAT_DSD) {
        ctx->is_resampling = true;
        ctx->file_sample_rate = sample_rate;
        ctx->stream_sample_rate = stream_sample_rate;
        resampler_init(&ctx->resampler, sample_rate, stream_sample_rate, channels, alt->subslot_size);
        LOGI("nativeResumePlayback: audiophile resampler engaged: %u Hz -> %u Hz", sample_rate, stream_sample_rate);
    } else {
        ctx->is_resampling = false;
        ctx->file_sample_rate = sample_rate;
        ctx->stream_sample_rate = sample_rate;
    }

    /* Re-claim both AudioControl (0) and AudioStreaming (1) interfaces */
    if (!ctx->is_ac_claimed) {
        int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = (ac_claim == 0);
        LOGI("nativeResumePlayback: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
    }

    /* 1. Hardware MUTE the DAC first to prevent clock-switch pops */
    uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, true);
    usleep(5000);

    /* 2. Pre-apply DAC hardware volume down to target level */
    if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
        uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
        LOGI("nativeResumePlayback: pre-applied DAC hardware volume to %.2f", ctx->hw_volume);
    }

    uint8_t as_if = (alt && alt->interface_num != 0) ? alt->interface_num : ctx->dev_info.as_interface_num;
    if (!ctx->is_as_claimed) {
        int as_claim = uac_claim_interface(ctx->usb_fd, as_if);
        ctx->is_as_claimed = (as_claim == 0);
        LOGI("nativeResumePlayback: claimed AS interface %u, ret=%d", as_if, as_claim);
    }

    /* 3. Configure sample rate while muted */
    uac_set_sample_rate(ctx->usb_fd, &ctx->dev_info, alt, ctx->stream_sample_rate);

    /* Initialize crossfeed filter with exact stream sample rate */
    crossfeed_init(&ctx->crossfeed, ctx->stream_sample_rate, 700.0, 4.5);
    crossfeed_set_enabled(&ctx->crossfeed, ctx->crossfeed_enabled);

    /* 4. Configure DAC format */
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_engine_set_dac_format(ctx->flac_engine, alt->subslot_size, alt->bit_resolution);
        flac_engine_seek(ctx->flac_engine, ctx->playback_start_frame);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_engine_set_dac_format(ctx->wav_engine, alt->subslot_size, alt->bit_resolution);
        wav_engine_seek(ctx->wav_engine, ctx->playback_start_frame);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_engine_set_dac_format(ctx->dsd_engine, alt->subslot_size, alt->bit_resolution);
        dsd_engine_seek(ctx->dsd_engine, ctx->playback_start_frame);
    }

    /* 6. Initialize ring buffer (~2s) */
    ctx->frame_bytes = (size_t)alt->subslot_size * (size_t)channels;
    size_t rb_capacity = (size_t)ctx->stream_sample_rate * 2 * ctx->frame_bytes;
    if (rb_capacity < 512 * 1024) rb_capacity = 512 * 1024;
    audio_ring_buffer_init(&ctx->ring_buffer, rb_capacity, ctx->frame_bytes);

    /* 7. Start decode worker */
    ctx->decoder_running = true;
    if (pthread_create(&ctx->decoder_thread, NULL, decode_worker_thread, ctx) != 0) {
        LOGE("nativeResumePlayback: pthread_create decode worker failed");
        ctx->decoder_running = false;
        ctx->decoder_thread_alive = false;
        ctx->decoder_thread = 0;
        pthread_mutex_unlock(&ctx->mutex);
        return JNI_FALSE;
    }
    ctx->decoder_thread_alive = true;

    /* Unlock mutex so decode worker can decode frames and other threads (UI) are not blocked */
    pthread_mutex_unlock(&ctx->mutex);

    /* 8. Prebuffer ~250ms */
    size_t prebuffer_bytes = (size_t)ctx->stream_sample_rate / 4 * ctx->frame_bytes;
    int wait_attempts = 0;
    while (wait_attempts++ < 60 && audio_ring_buffer_available_read(&ctx->ring_buffer) < prebuffer_bytes && ctx->decoder_running) {
        usleep(5000);
    }

    if (!ctx->decoder_running || !ctx->is_device_open) {
        LOGI("nativeResumePlayback: playback cancelled during prebuffering");
        return JNI_FALSE;
    }

    /* 9. Initialize and start streamer */
    int init_ret = uac_streamer_init(
        &ctx->streamer,
        ctx->usb_fd,
        &ctx->dev_info,
        alt,
        ctx->stream_sample_rate,
        alt->bit_resolution,
        channels,
        ctx->buffer_preset,
        pcm_stream_callback,
        ctx
    );
    /* Tell the streamer what clock rate to restore on stop (192kHz = Samsung HAL native) */
    ctx->streamer.native_sample_rate = (ctx->host_native_sample_rate > 0) ? ctx->host_native_sample_rate : 192000;

    if (init_ret != 0) {
        LOGE("nativeResumePlayback: uac_streamer_init failed: %d", init_ret);

        pthread_mutex_lock(&ctx->mutex);
        release_and_reconnect_interfaces_locked(ctx);
        pthread_t t = stop_decoder_thread_locked(ctx);
        pthread_mutex_unlock(&ctx->mutex);
        if (t != 0) pthread_join(t, NULL);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        return JNI_FALSE;
    }

    int start_ret = uac_streamer_start(&ctx->streamer);
    if (start_ret != 0) {
        LOGE("nativeResumePlayback: uac_streamer_start failed: %d", start_ret);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        release_and_reconnect_interfaces_locked(ctx);
        pthread_t t = stop_decoder_thread_locked(ctx);
        pthread_mutex_unlock(&ctx->mutex);
        if (t != 0) pthread_join(t, NULL);
        audio_ring_buffer_destroy(&ctx->ring_buffer);
        return JNI_FALSE;
    }

    pthread_mutex_lock(&ctx->mutex);
    ctx->is_streaming = true;
    LOGI("nativeResumePlayback: streaming resumed smoothly with silent preroll and fade-in (vol=%.2f, frame %llu)",
         ctx->hw_volume, (unsigned long long)ctx->playback_start_frame);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSeek(
    JNIEnv *env, jobject thiz, jlong ptr, jlong frame_index) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    audio_ring_buffer_flush(&ctx->ring_buffer);
    int ret = -1;
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        ret = flac_engine_seek(ctx->flac_engine, (uint64_t)frame_index);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        ret = wav_engine_seek(ctx->wav_engine, (uint64_t)frame_index);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        ret = dsd_engine_seek(ctx->dsd_engine, (uint64_t)frame_index);
    }

    if (ret == 0) {
        ctx->playback_start_frame = (uint64_t)frame_index;
        if (ctx->is_streaming) {
            ctx->streamer.total_frames_streamed = 0;
            ctx->streamer.fade_in_remaining_frames = ctx->streamer.fade_in_total_frames;
        }
    }
    LOGI("nativeSeek: seek to frame %llu ret=%d (streaming=%d)",
         (unsigned long long)frame_index, ret, ctx->is_streaming);
    pthread_mutex_unlock(&ctx->mutex);
    return (ret == 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeStopPlayback(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    /* 1. Stop streamer FIRST (soft fade-out, Hardware Mute, Alt 0) while decoder is alive */
    if (ctx->is_streaming) {
        pthread_mutex_unlock(&ctx->mutex);
        uac_streamer_stop(&ctx->streamer);
        uac_streamer_destroy(&ctx->streamer);
        pthread_mutex_lock(&ctx->mutex);
        ctx->is_streaming = false;
    }
    /* 2. Stop decoder worker thread */
    pthread_t t = stop_decoder_thread_locked(ctx);
    if (t != 0) {
        pthread_mutex_unlock(&ctx->mutex);
        pthread_join(t, NULL);
        pthread_mutex_lock(&ctx->mutex);
    }
    audio_ring_buffer_destroy(&ctx->ring_buffer);

    /* Release interfaces and reconnect kernel snd-usb-audio driver */
    if (ctx->is_device_open && ctx->usb_fd >= 0) {
        release_and_reconnect_interfaces_locked(ctx);
        LOGI("nativeStopPlayback: Interfaces released and reconnected to kernel snd-usb-audio");
    }
    if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
        flac_engine_seek(ctx->flac_engine, 0);
    } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
        wav_engine_seek(ctx->wav_engine, 0);
    } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
        dsd_engine_seek(ctx->dsd_engine, 0);
    }
    ctx->playback_start_frame = 0;
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetVolume(
    JNIEnv *env, jobject thiz, jlong ptr, jfloat vol, jboolean is_hardware) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    float clamped_vol = (vol < 0.0f) ? 0.0f : ((vol > 1.0f) ? 1.0f : vol);

    if (is_hardware) {
        /* Hardware Volume Mode:
         * Direct hardware attenuation via USB Feature Unit (Ch 0, Ch 1, Ch 2).
         * Does not overwrite software_gain so software attenuation is preserved if locked HW is enabled.
         */
        ctx->hw_volume = clamped_vol;
        ctx->has_hw_volume_set = true;
        if (ctx->is_device_open && ctx->usb_fd >= 0 && ctx->dev_info.has_volume_control) {
            if (!ctx->is_ac_claimed) {
                int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
                ctx->is_ac_claimed = (ac_claim == 0);
                LOGI("nativeSetVolume: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
            }
            /* Set volume with smooth hardware ramping */
            uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, clamped_vol);
            if (clamped_vol <= 0.001f) {
                uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, true);
            } else {
                uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
            }
        }
        LOGI("nativeSetVolume [HARDWARE]: vol=%.2f (streaming=%d) -> DAC hardware registers updated",
             clamped_vol, ctx->is_streaming);
    } else {
        /* Software Volume Mode (100 levels):
         * 1. Real-time 64-bit digital attenuation in pcm_stream_callback.
         * 2. Hardware DAC volume is LOCKED at its current level (never reset or overwritten).
         */
        ctx->software_gain = (int32_t)(clamped_vol * 65536.0f);
        LOGI("nativeSetVolume [SOFTWARE]: vol=%.2f (software_gain=%d / 65536, %s, HW DAC volume LOCKED)",
             clamped_vol, ctx->software_gain,
             (ctx->software_gain == 65536) ? "100% Bit-Perfect Passthrough" : "64-bit Scaled");
    }

    /* Keep engines at unity 1.0 so ring buffer always stores pristine bit-perfect PCM */
    if (ctx->flac_engine) {
        flac_engine_set_volume(ctx->flac_engine, 1.0f);
    }
    if (ctx->wav_engine) {
        wav_engine_set_volume(ctx->wav_engine, 1.0f);
    }

    return JNI_TRUE;
}

JNIEXPORT jlong JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeGetCurrentFrame(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return 0;

    if (ctx->is_streaming) {
        uint64_t streamed_frames = ctx->streamer.total_frames_streamed;
        if (ctx->is_resampling && ctx->stream_sample_rate > 0) {
            streamed_frames = (uint64_t)((double)streamed_frames * ctx->file_sample_rate / ctx->stream_sample_rate);
        }
        uint64_t frame = ctx->playback_start_frame + streamed_frames;
        if (ctx->repeat_enabled) {
            uint64_t total = 0;
            if (ctx->active_format == FORMAT_FLAC && ctx->flac_engine) {
                flac_file_info_t info;
                if (flac_engine_get_info(ctx->flac_engine, &info) == 0) total = info.total_frames;
            } else if (ctx->active_format == FORMAT_WAV && ctx->wav_engine) {
                wav_file_info_t info;
                if (wav_engine_get_info(ctx->wav_engine, &info) == 0) total = info.total_frames;
            } else if (ctx->active_format == FORMAT_DSD && ctx->dsd_engine) {
                dsd_file_info_t info;
                if (dsd_engine_get_info(ctx->dsd_engine, &info) == 0) total = info.total_dop_frames;
            }
            if (total > 0) {
                frame = frame % total;
            }
        }
        return (jlong)frame;
    } else {
        return (jlong)ctx->playback_start_frame;
    }
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeSetRepeat(
    JNIEnv *env, jobject thiz, jlong ptr, jboolean enabled) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx) return JNI_FALSE;

    ctx->repeat_enabled = (enabled == JNI_TRUE);
    LOGI("nativeSetRepeat: repeat_enabled=%d", ctx->repeat_enabled);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeIsDeviceOpen(
    JNIEnv *env, jobject thiz, jlong ptr) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    return (ctx && ctx->is_device_open && ctx->usb_fd >= 0) ? JNI_TRUE : JNI_FALSE;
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
    if (!ctx || ctx->usb_fd < 0) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
    if (!ctx->is_ac_claimed) {
        int ac_claim = uac_claim_interface(ctx->usb_fd, ctx->dev_info.ac_interface_num);
        ctx->is_ac_claimed = (ac_claim == 0);
        LOGI("nativeTakeExclusiveControl: claimed AC interface %u, ret=%d", ctx->dev_info.ac_interface_num, ac_claim);
    }
    /* Smoothly ramp volume to user's setting */
    if (ctx->has_hw_volume_set && ctx->dev_info.has_volume_control) {
        uac_set_hardware_volume(ctx->usb_fd, &ctx->dev_info, ctx->hw_volume);
    }
    if (ctx->has_hw_volume_set && ctx->hw_volume <= 0.001f) {
        uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, true);
    } else {
        uac_set_hardware_mute(ctx->usb_fd, &ctx->dev_info, false);
    }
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
    ctx->buffer_preset = (buffer_preset_t)preset;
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
    crossfeed_init(&ctx->crossfeed, rate, 700.0, 4.5);
    crossfeed_set_enabled(&ctx->crossfeed, ctx->crossfeed_enabled);
    LOGI("nativeSetCrossfeedEnabled: set to %d (rate=%u Hz, a0_d=%.4f)",
         ctx->crossfeed_enabled, rate, ctx->crossfeed.a0_d);
    pthread_mutex_unlock(&ctx->mutex);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_com_audiophile_bitperfect_usb_UsbAudioDriver_nativeQueueNextTrack(
    JNIEnv *env, jobject thiz, jlong ptr, jint next_fd, jint codec_type) {

    (void)env; (void)thiz;
    driver_context_t *ctx = (driver_context_t*)(intptr_t)ptr;
    if (!ctx || next_fd < 0) return JNI_FALSE;

    pthread_mutex_lock(&ctx->mutex);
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
    if (!ctx || !ctx->is_device_open) return NULL;

    pthread_mutex_lock(&ctx->mutex);

    jclass cls = (*env)->FindClass(env, "com/audiophile/bitperfect/usb/DacCapabilities");
    if (!cls) {
        pthread_mutex_unlock(&ctx->mutex);
        return NULL;
    }

    jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>",
        "(IZZLjava/util/List;IILjava/lang/String;)V");
    if (!ctor) {
        pthread_mutex_unlock(&ctx->mutex);
        return NULL;
    }

    /* Build List<Int> of supported rates */
    jclass list_cls = (*env)->FindClass(env, "java/util/ArrayList");
    jmethodID list_ctor = (*env)->GetMethodID(env, list_cls, "<init>", "()V");
    jmethodID list_add = (*env)->GetMethodID(env, list_cls, "add", "(Ljava/lang/Object;)Z");
    jclass int_cls = (*env)->FindClass(env, "java/lang/Integer");
    jmethodID int_valueOf = (*env)->GetStaticMethodID(env, int_cls, "valueOf", "(I)Ljava/lang/Integer;");

    jobject rate_list = (*env)->NewObject(env, list_cls, list_ctor);

    /* Collect unique rates across all alternate settings */
    uint32_t collected[MAX_SAMPLE_RATES * 2];
    int num_collected = 0;

    int max_bit_res = 0;
    int max_subslot = 0;

    for (uint8_t a = 0; a < ctx->dev_info.num_alt_settings; ++a) {
        const uac_alt_setting_t *alt = &ctx->dev_info.alt_settings[a];
        if (alt->bit_resolution > max_bit_res) max_bit_res = alt->bit_resolution;
        if (alt->subslot_size > max_subslot) max_subslot = alt->subslot_size;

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

    /* Simple insertion sort for ascending order */
    for (int i = 0; i < num_collected - 1; ++i) {
        for (int j = i + 1; j < num_collected; ++j) {
            if (collected[j] < collected[i]) {
                uint32_t tmp = collected[i];
                collected[i] = collected[j];
                collected[j] = tmp;
            }
        }
    }

    for (int i = 0; i < num_collected; ++i) {
        jobject jint_obj = (*env)->CallStaticObjectMethod(env, int_cls, int_valueOf, (jint)collected[i]);
        (*env)->CallBooleanMethod(env, rate_list, list_add, jint_obj);
        (*env)->DeleteLocalRef(env, jint_obj);
    }

    char dump_buf[2048] = {0};
    uac_dump_info(&ctx->dev_info, dump_buf, sizeof(dump_buf));
    jstring jdump = (*env)->NewStringUTF(env, dump_buf);

    jobject result = (*env)->NewObject(env, cls, ctor,
        (jint)ctx->dev_info.uac_version,
        (jboolean)(ctx->dev_info.is_high_speed ? JNI_TRUE : JNI_FALSE),
        (jboolean)(ctx->dev_info.has_volume_control ? JNI_TRUE : JNI_FALSE),
        rate_list,
        (jint)max_subslot,
        (jint)max_bit_res,
        jdump
    );

    pthread_mutex_unlock(&ctx->mutex);
    return result;
}


#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
#include "wav_engine.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>

#if defined(_WIN32)
  #include <io.h>
  #define strncasecmp _strnicmp
  #define close _close
#else
  #include <unistd.h>
  #include <strings.h>
#endif

#define DECODE_SCRATCH_FRAMES 2048

struct wav_engine_t {
    drwav               wav;
    bool                is_initialized;
    wav_file_info_t     info;
    uint8_t             dac_subslot_size;
    uint8_t             dac_bit_depth;
    drwav_int32        *scratch_buffer;
    size_t              scratch_capacity;

    int                 file_descriptor;
    int64_t             file_size;
    _Atomic int32_t     volume_gain_fixed;
};

static int64_t seek_fd_64(int fd, int64_t offset, int whence) {
#if defined(_WIN32)
    return (int64_t)_lseeki64(fd, offset, whence);
#else
    return (int64_t)lseek(fd, (off_t)offset, whence);
#endif
}

static size_t fd_read_proc(void* pUserData, void* pBufferOut, size_t bytesToRead) {
    wav_engine_t *engine = (wav_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0 || !pBufferOut || bytesToRead == 0) return 0;

    int fd = engine->file_descriptor;
    uint8_t *dst = (uint8_t*)pBufferOut;
    size_t total = 0;

    while (total < bytesToRead) {
        size_t rem = bytesToRead - total;
#if defined(_WIN32)
        unsigned int chunk = (rem > (size_t)INT_MAX) ? (unsigned int)INT_MAX : (unsigned int)rem;
        int bytes = _read(fd, dst + total, chunk);
#else
        ssize_t bytes = read(fd, dst + total, rem);
#endif
        if (bytes > 0) {
            total += (size_t)bytes;
        } else if (bytes == 0) {
            break; /* EOF */
        } else {
#if !defined(_WIN32)
            if (errno == EINTR) continue;
#endif
            break;
        }
    }
    return total;
}

static drwav_bool32 fd_seek_proc(void* pUserData, int offset, drwav_seek_origin origin) {
    wav_engine_t *engine = (wav_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return DRWAV_FALSE;

    int fd = engine->file_descriptor;
    int64_t target = 0;
    int64_t off64 = (int64_t)offset;

    if (origin == DRWAV_SEEK_SET) {
        target = off64;
    } else if (origin == DRWAV_SEEK_CUR) {
        int64_t cur = seek_fd_64(fd, 0, SEEK_CUR);
        if (cur < 0) return DRWAV_FALSE;
        if ((off64 > 0 && cur > INT64_MAX - off64) ||
            (off64 < 0 && cur < INT64_MIN - off64)) {
            return DRWAV_FALSE;
        }
        target = cur + off64;
    } else if (origin == DRWAV_SEEK_END) {
        int64_t end = (engine->file_size >= 0) ? engine->file_size : seek_fd_64(fd, 0, SEEK_END);
        if (end < 0) return DRWAV_FALSE;
        if ((off64 > 0 && end > INT64_MAX - off64) ||
            (off64 < 0 && end < INT64_MIN - off64)) {
            return DRWAV_FALSE;
        }
        target = end + off64;
    } else {
        return DRWAV_FALSE;
    }

    if (target < 0) return DRWAV_FALSE;
    if (engine->file_size >= 0 && target > engine->file_size) return DRWAV_FALSE;

    int64_t res = seek_fd_64(fd, target, SEEK_SET);
    return (res >= 0) ? DRWAV_TRUE : DRWAV_FALSE;
}

static drwav_bool32 fd_tell_proc(void* pUserData, drwav_int64* pCursor) {
    wav_engine_t *engine = (wav_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0 || !pCursor) return DRWAV_FALSE;

    int64_t pos = seek_fd_64(engine->file_descriptor, 0, SEEK_CUR);
    if (pos < 0) return DRWAV_FALSE;
    *pCursor = (drwav_int64)pos;
    return DRWAV_TRUE;
}

static bool is_supported_wav_format(uint16_t format_tag, uint16_t bits_per_sample) {
    switch (format_tag) {
        case DR_WAVE_FORMAT_PCM:
            return bits_per_sample == 8 || bits_per_sample == 16 ||
                   bits_per_sample == 24 || bits_per_sample == 32;
        case DR_WAVE_FORMAT_IEEE_FLOAT:
            return bits_per_sample == 32 || bits_per_sample == 64;
        case DR_WAVE_FORMAT_ALAW:
        case DR_WAVE_FORMAT_MULAW:
            return bits_per_sample == 8;
        case DR_WAVE_FORMAT_ADPCM:
        case DR_WAVE_FORMAT_DVI_ADPCM:
            return bits_per_sample == 4;
        default:
            return false;
    }
}

static int validate_and_extract_wav_info(wav_engine_t *engine) {
    if (!engine || !engine->is_initialized) return -1;

    uint16_t ch = engine->wav.channels;
    uint32_t rate = engine->wav.sampleRate;
    uint16_t bits = engine->wav.bitsPerSample;

    if (ch < 1 || ch > 8 || rate == 0 || !is_supported_wav_format(engine->wav.translatedFormatTag, bits)) {
        return -1;
    }

    size_t needed_samples = (size_t)DECODE_SCRATCH_FRAMES * (size_t)ch;
    if (needed_samples > engine->scratch_capacity) {
        if (needed_samples > SIZE_MAX / sizeof(drwav_int32)) {
            return -1;
        }
        drwav_int32 *new_buf = (drwav_int32*)malloc(needed_samples * sizeof(drwav_int32));
        if (!new_buf) {
            return -1;
        }
        free(engine->scratch_buffer);
        engine->scratch_buffer = new_buf;
        engine->scratch_capacity = needed_samples;
    }

    engine->info.sample_rate = rate;
    engine->info.bits_per_sample = (uint8_t)bits;
    engine->info.channels = (uint8_t)ch;
    engine->info.total_frames = engine->wav.totalPCMFrameCount;
    engine->info.current_frame = 0;

    strncpy(engine->info.title, "WAV Audio Stream", sizeof(engine->info.title) - 1);
    engine->info.title[sizeof(engine->info.title) - 1] = '\0';
    strncpy(engine->info.artist, "Bit-Perfect PCM", sizeof(engine->info.artist) - 1);
    engine->info.artist[sizeof(engine->info.artist) - 1] = '\0';
    snprintf(engine->info.album, sizeof(engine->info.album), "WAV %.1f kHz / %u-bit",
             (double)rate / 1000.0, (unsigned int)bits);

    return 0;
}

wav_engine_t* wav_engine_create(void) {
    wav_engine_t *engine = (wav_engine_t*)calloc(1, sizeof(wav_engine_t));
    if (!engine) return NULL;

    engine->dac_subslot_size = 4;
    engine->dac_bit_depth = 24;
    engine->file_descriptor = -1;
    engine->file_size = -1;
    atomic_init(&engine->volume_gain_fixed, 65536);

    size_t initial_samples = DECODE_SCRATCH_FRAMES * 2;
    engine->scratch_buffer = (drwav_int32*)malloc(initial_samples * sizeof(drwav_int32));
    if (!engine->scratch_buffer) {
        free(engine);
        return NULL;
    }
    engine->scratch_capacity = initial_samples;

    return engine;
}

void wav_engine_close(wav_engine_t *engine) {
    if (!engine) return;

    if (engine->is_initialized) {
        drwav_uninit(&engine->wav);
        engine->is_initialized = false;
    }

    if (engine->file_descriptor >= 0) {
#if defined(_WIN32)
        _close(engine->file_descriptor);
#else
        close(engine->file_descriptor);
#endif
        engine->file_descriptor = -1;
    }

    engine->file_size = -1;
    memset(&engine->info, 0, sizeof(engine->info));
}

void wav_engine_destroy(wav_engine_t *engine) {
    if (!engine) return;
    wav_engine_close(engine);
    if (engine->scratch_buffer) {
        free(engine->scratch_buffer);
        engine->scratch_buffer = NULL;
    }
    free(engine);
}

int wav_engine_open_file(wav_engine_t *engine, const char *path) {
    if (!engine || !path) return -1;
    wav_engine_close(engine);

    if (!drwav_init_file(&engine->wav, path, NULL)) {
        return -1;
    }
    engine->is_initialized = true;
    if (validate_and_extract_wav_info(engine) != 0) {
        wav_engine_close(engine);
        return -1;
    }
    return 0;
}

int wav_engine_open_fd(wav_engine_t *engine, int fd) {
    if (!engine || fd < 0) {
        if (fd >= 0) {
#if defined(_WIN32)
            _close(fd);
#else
            close(fd);
#endif
        }
        return -1;
    }
    wav_engine_close(engine);

    int64_t end = seek_fd_64(fd, 0, SEEK_END);
    if (end < 0 || seek_fd_64(fd, 0, SEEK_SET) < 0) {
#if defined(_WIN32)
        _close(fd);
#else
        close(fd);
#endif
        return -1;
    }

    engine->file_descriptor = fd;
    engine->file_size = end;

    if (!drwav_init(&engine->wav, fd_read_proc, fd_seek_proc, fd_tell_proc, (void*)engine, NULL)) {
        wav_engine_close(engine);
        return -1;
    }
    engine->is_initialized = true;
    if (validate_and_extract_wav_info(engine) != 0) {
        wav_engine_close(engine);
        return -1;
    }
    return 0;
}

int wav_engine_get_info(const wav_engine_t *engine, wav_file_info_t *out_info) {
    if (!engine || !engine->is_initialized || !out_info) return -1;
    *out_info = engine->info;
    out_info->current_frame = engine->wav.readCursorInPCMFrames;
    return 0;
}

void wav_engine_set_dac_format(wav_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth) {
    if (!engine) return;
    if (dac_subslot_size == 2 || dac_subslot_size == 3 || dac_subslot_size == 4) {
        engine->dac_subslot_size = dac_subslot_size;
    } else {
        engine->dac_subslot_size = 4;
    }
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

size_t wav_engine_read_frames(wav_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || !engine->is_initialized || !engine->scratch_buffer || !out_buffer || num_frames == 0) {
        return 0;
    }

    uint8_t channels = engine->info.channels;
    if (channels == 0 || channels > 8) {
        return 0;
    }

    uint8_t subslot = engine->dac_subslot_size;
    if (subslot != 2 && subslot != 3 && subslot != 4) {
        subslot = 4;
    }

    int32_t gain = atomic_load_explicit(&engine->volume_gain_fixed, memory_order_relaxed);
    size_t frames_left = num_frames;
    size_t total_read = 0;
    size_t out_byte_pos = 0;

    while (frames_left > 0) {
        size_t chunk = (frames_left < DECODE_SCRATCH_FRAMES) ? frames_left : DECODE_SCRATCH_FRAMES;
        drwav_uint64 read_count = drwav_read_pcm_frames_s32(&engine->wav, chunk, engine->scratch_buffer);

        if (read_count == 0) {
            break; /* EOF */
        }

        size_t total_samples = (size_t)read_count * channels;

        if (subslot == 2) {
            /* 16-bit PCM Subslot (2 bytes per sample, little-endian: extract top 16 bits of 32-bit sample) */
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = engine->scratch_buffer[i];
                if (gain != 65536) {
                    if (gain <= 0) {
                        s = 0;
                    } else {
                        int64_t scaled = ((int64_t)s * (int64_t)gain) >> 16;
                        if (scaled > INT32_MAX) scaled = INT32_MAX;
                        else if (scaled < INT32_MIN) scaled = INT32_MIN;
                        s = (int32_t)scaled;
                    }
                }
                uint16_t s16 = (uint16_t)((uint32_t)s >> 16);
                out_buffer[out_byte_pos++] = (uint8_t)(s16 & 0xFFu);
                out_buffer[out_byte_pos++] = (uint8_t)((s16 >> 8) & 0xFFu);
            }
        } else if (subslot == 3) {
            /* 24-bit 3-byte packed subslot (little-endian: extract top 24 bits of 32-bit sample) */
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = engine->scratch_buffer[i];
                if (gain != 65536) {
                    if (gain <= 0) {
                        s = 0;
                    } else {
                        int64_t scaled = ((int64_t)s * (int64_t)gain) >> 16;
                        if (scaled > INT32_MAX) scaled = INT32_MAX;
                        else if (scaled < INT32_MIN) scaled = INT32_MIN;
                        s = (int32_t)scaled;
                    }
                }
                uint32_t u = (uint32_t)s;
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 8) & 0xFFu);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 16) & 0xFFu);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 24) & 0xFFu);
            }
        } else {
            /* 32-bit subslot (4 bytes per sample, little-endian: left-justified per UAC2 spec) */
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = engine->scratch_buffer[i];
                if (gain != 65536) {
                    if (gain <= 0) {
                        s = 0;
                    } else {
                        int64_t scaled = ((int64_t)s * (int64_t)gain) >> 16;
                        if (scaled > INT32_MAX) scaled = INT32_MAX;
                        else if (scaled < INT32_MIN) scaled = INT32_MIN;
                        s = (int32_t)scaled;
                    }
                }
                uint32_t u = (uint32_t)s;
                out_buffer[out_byte_pos++] = (uint8_t)(u & 0xFFu);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 8) & 0xFFu);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 16) & 0xFFu);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 24) & 0xFFu);
            }
        }

        total_read += (size_t)read_count;
        frames_left -= (size_t)read_count;
    }

    engine->info.current_frame = engine->wav.readCursorInPCMFrames;
    return total_read;
}

void wav_engine_set_volume(wav_engine_t *engine, float volume_0_to_1) {
    if (!engine || !isfinite(volume_0_to_1)) return;
    int32_t gain;
    if (volume_0_to_1 >= 0.999f) {
        gain = 65536; /* 100% bit-perfect direct bypass */
    } else if (volume_0_to_1 <= 0.001f) {
        gain = 0;
    } else {
        gain = (int32_t)(volume_0_to_1 * 65536.0f + 0.5f);
    }
    atomic_store_explicit(&engine->volume_gain_fixed, gain, memory_order_relaxed);
}

int wav_engine_seek(wav_engine_t *engine, uint64_t frame_index) {
    if (!engine || !engine->is_initialized) return -1;
    if (engine->info.total_frames > 0 && frame_index > engine->info.total_frames) {
        frame_index = engine->info.total_frames;
    }
    if (!drwav_seek_to_pcm_frame(&engine->wav, frame_index)) {
        return -1;
    }
    engine->info.current_frame = engine->wav.readCursorInPCMFrames;
    return 0;
}

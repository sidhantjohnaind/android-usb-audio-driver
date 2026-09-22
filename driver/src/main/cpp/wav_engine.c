#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
#include "wav_engine.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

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
    int32_t             volume_gain_fixed;
};

static size_t fd_read_proc(void* pUserData, void* pBufferOut, size_t bytesToRead) {
    wav_engine_t *engine = (wav_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return 0;
    int fd = engine->file_descriptor;
#if defined(_WIN32)
    int bytes = _read(fd, pBufferOut, (unsigned int)bytesToRead);
#else
    ssize_t bytes = read(fd, pBufferOut, bytesToRead);
#endif
    return (bytes > 0) ? (size_t)bytes : 0;
}

static drwav_bool32 fd_seek_proc(void* pUserData, int offset, drwav_seek_origin origin) {
    wav_engine_t *engine = (wav_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return DRWAV_FALSE;
    int fd = engine->file_descriptor;
    int whence = SEEK_SET;
    if (origin == DRWAV_SEEK_CUR) {
        whence = SEEK_CUR;
    } else if (origin == DRWAV_SEEK_END) {
        whence = SEEK_END;
    }
#if defined(_WIN32)
    long res = _lseek(fd, offset, whence);
#else
    off_t res = lseek(fd, offset, whence);
#endif
    return (res >= 0) ? DRWAV_TRUE : DRWAV_FALSE;
}

static drwav_bool32 fd_tell_proc(void* pUserData, drwav_int64* pCursor) {
    wav_engine_t *engine = (wav_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0 || !pCursor) return DRWAV_FALSE;
    int fd = engine->file_descriptor;
#if defined(_WIN32)
    long pos = _lseek(fd, 0, SEEK_CUR);
#else
    off_t pos = lseek(fd, 0, SEEK_CUR);
#endif
    if (pos < 0) return DRWAV_FALSE;
    *pCursor = (drwav_int64)pos;
    return DRWAV_TRUE;
}

static void extract_wav_info(wav_engine_t *engine) {
    if (!engine || !engine->is_initialized) return;

    engine->info.sample_rate = engine->wav.sampleRate;
    engine->info.bits_per_sample = (uint8_t)engine->wav.bitsPerSample;
    engine->info.channels = (uint8_t)engine->wav.channels;
    engine->info.total_frames = engine->wav.totalPCMFrameCount;
    engine->info.current_frame = 0;

    strncpy(engine->info.title, "WAV Audio Stream", sizeof(engine->info.title) - 1);
    strncpy(engine->info.artist, "Bit-Perfect PCM", sizeof(engine->info.artist) - 1);
    snprintf(engine->info.album, sizeof(engine->info.album) - 1, "WAV %u kHz / %u-bit", 
             engine->wav.sampleRate / 1000, engine->wav.bitsPerSample);

    size_t needed_samples = DECODE_SCRATCH_FRAMES * (engine->wav.channels > 0 ? engine->wav.channels : 2);
    if (needed_samples > engine->scratch_capacity) {
        free(engine->scratch_buffer);
        engine->scratch_buffer = (drwav_int32*)malloc(needed_samples * sizeof(drwav_int32));
        engine->scratch_capacity = needed_samples;
    }
}

wav_engine_t* wav_engine_create(void) {
    wav_engine_t *engine = (wav_engine_t*)calloc(1, sizeof(wav_engine_t));
    if (!engine) return NULL;

    engine->dac_subslot_size = 4;
    engine->dac_bit_depth = 24;
    engine->file_descriptor = -1;
    engine->volume_gain_fixed = 65536;

    size_t initial_samples = DECODE_SCRATCH_FRAMES * 2;
    engine->scratch_buffer = (drwav_int32*)malloc(initial_samples * sizeof(drwav_int32));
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
    extract_wav_info(engine);
    return 0;
}

int wav_engine_open_fd(wav_engine_t *engine, int fd) {
    if (!engine || fd < 0) return -1;
    wav_engine_close(engine);

    engine->file_descriptor = fd;
#if defined(_WIN32)
    _lseek(fd, 0, SEEK_SET);
#else
    lseek(fd, 0, SEEK_SET);
#endif

    if (!drwav_init(&engine->wav, fd_read_proc, fd_seek_proc, fd_tell_proc, (void*)engine, NULL)) {
#if defined(_WIN32)
        _close(fd);
#else
        close(fd);
#endif
        engine->file_descriptor = -1;
        return -1;
    }
    engine->is_initialized = true;
    extract_wav_info(engine);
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
    engine->dac_subslot_size = dac_subslot_size ? dac_subslot_size : 4;
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

size_t wav_engine_read_frames(wav_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || !engine->is_initialized || !out_buffer || num_frames == 0) {
        return 0;
    }

    size_t frames_left = num_frames;
    size_t total_read = 0;
    uint8_t channels = engine->info.channels;
    uint8_t subslot = engine->dac_subslot_size;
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
                int16_t s16 = (int16_t)(s >> 16);
                out_buffer[out_byte_pos++] = (uint8_t)(s16 & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((s16 >> 8) & 0xFF);
            }
        } else if (subslot == 3) {
            /* 24-bit 3-byte packed subslot (little-endian: extract top 24 bits of 32-bit sample) */
            for (size_t i = 0; i < total_samples; ++i) {
                uint32_t u = (uint32_t)engine->scratch_buffer[i];
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 8) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 16) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 24) & 0xFF);
            }
        } else if (subslot == 4) {
            /* 32-bit subslot (4 bytes per sample, little-endian: left-justified per UAC2 spec) */
            for (size_t i = 0; i < total_samples; ++i) {
                uint32_t u = (uint32_t)engine->scratch_buffer[i];
                out_buffer[out_byte_pos++] = (uint8_t)(u & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 8) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 16) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((u >> 24) & 0xFF);
            }
        }

        total_read += (size_t)read_count;
        frames_left -= (size_t)read_count;
    }

    engine->info.current_frame = engine->wav.readCursorInPCMFrames;
    return total_read;
}

void wav_engine_set_volume(wav_engine_t *engine, float volume_0_to_1) {
    if (!engine) return;
    if (volume_0_to_1 <= 0.0f) {
        engine->volume_gain_fixed = 0;
    } else if (volume_0_to_1 >= 1.0f) {
        engine->volume_gain_fixed = 65536;
    } else {
        engine->volume_gain_fixed = (int32_t)(volume_0_to_1 * 65536.0f);
    }
}

int wav_engine_seek(wav_engine_t *engine, uint64_t frame_index) {
    if (!engine || !engine->is_initialized) return -1;
    if (!drwav_seek_to_pcm_frame(&engine->wav, frame_index)) {
        return -1;
    }
    engine->info.current_frame = engine->wav.readCursorInPCMFrames;
    return 0;
}

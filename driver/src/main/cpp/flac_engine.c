#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_OGG
#include "dr_flac.h"
#include "flac_engine.h"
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

struct flac_engine_t {
    drflac             *pFlac;
    flac_file_info_t    info;
    uint8_t             dac_subslot_size;
    uint8_t             dac_bit_depth;
    int32_t            *scratch_buffer;
    size_t              scratch_capacity;

    /* For fd-based reading */
    int                 file_descriptor;

    /* Fixed-point volume gain (65536 = 1.0 = bit-perfect passthrough) */
    int32_t             volume_gain_fixed;
};

static size_t fd_read_proc(void* pUserData, void* pBufferOut, size_t bytesToRead) {
    flac_engine_t *engine = (flac_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return 0;
    int fd = engine->file_descriptor;
#if defined(_WIN32)
    int bytes = _read(fd, pBufferOut, (unsigned int)bytesToRead);
#else
    ssize_t bytes = read(fd, pBufferOut, bytesToRead);
#endif
    return (bytes > 0) ? (size_t)bytes : 0;
}

static drflac_bool32 fd_seek_proc(void* pUserData, int offset, drflac_seek_origin origin) {
    flac_engine_t *engine = (flac_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return DRFLAC_FALSE;
    int fd = engine->file_descriptor;
    int whence = SEEK_SET;
    if (origin == DRFLAC_SEEK_CUR) {
        whence = SEEK_CUR;
    } else if (origin == DRFLAC_SEEK_END) {
        whence = SEEK_END;
    }
#if defined(_WIN32)
    long res = _lseek(fd, offset, whence);
#else
    off_t res = lseek(fd, offset, whence);
#endif
    return (res >= 0) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 fd_tell_proc(void* pUserData, drflac_int64* pCursor) {
    flac_engine_t *engine = (flac_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return DRFLAC_FALSE;
    int fd = engine->file_descriptor;
#if defined(_WIN32)
    long pos = _lseek(fd, 0, SEEK_CUR);
#else
    off_t pos = lseek(fd, 0, SEEK_CUR);
#endif
    if (pos < 0) return DRFLAC_FALSE;
    if (pCursor) *pCursor = (drflac_int64)pos;
    return DRFLAC_TRUE;
}

static void metadata_proc(void* pUserData, drflac_metadata* pMetadata) {
    flac_engine_t *engine = (flac_engine_t*)pUserData;
    if (!engine || !pMetadata) return;

    if (pMetadata->type == DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) {
        drflac_vorbis_comment_iterator it;
        drflac_init_vorbis_comment_iterator(&it,
            pMetadata->data.vorbis_comment.commentCount,
            pMetadata->data.vorbis_comment.pComments);
        drflac_uint32 len = 0;
        const char *comment = NULL;

        while ((comment = drflac_next_vorbis_comment(&it, &len)) != NULL) {
            if (len > 6 && strncasecmp(comment, "TITLE=", 6) == 0) {
                size_t copylen = (len - 6 < sizeof(engine->info.title) - 1) ? (len - 6) : (sizeof(engine->info.title) - 1);
                memcpy(engine->info.title, comment + 6, copylen);
                engine->info.title[copylen] = '\0';
            } else if (len > 7 && strncasecmp(comment, "ARTIST=", 7) == 0) {
                size_t copylen = (len - 7 < sizeof(engine->info.artist) - 1) ? (len - 7) : (sizeof(engine->info.artist) - 1);
                memcpy(engine->info.artist, comment + 7, copylen);
                engine->info.artist[copylen] = '\0';
            } else if (len > 6 && strncasecmp(comment, "ALBUM=", 6) == 0) {
                size_t copylen = (len - 6 < sizeof(engine->info.album) - 1) ? (len - 6) : (sizeof(engine->info.album) - 1);
                memcpy(engine->info.album, comment + 6, copylen);
                engine->info.album[copylen] = '\0';
            }
        }
    }
}

static void extract_streaminfo(flac_engine_t *engine) {
    if (!engine || !engine->pFlac) return;

    drflac *flac = engine->pFlac;
    engine->info.sample_rate = flac->sampleRate;
    engine->info.bits_per_sample = (uint8_t)flac->bitsPerSample;
    engine->info.channels = (uint8_t)flac->channels;
    engine->info.total_frames = flac->totalPCMFrameCount;
    engine->info.current_frame = flac->currentPCMFrame;
}

flac_engine_t* flac_engine_create(void) {
    flac_engine_t *engine = (flac_engine_t*)calloc(1, sizeof(flac_engine_t));
    if (!engine) return NULL;

    engine->dac_subslot_size = 4; /* Default to 32-bit subslot */
    engine->dac_bit_depth = 24;
    engine->file_descriptor = -1;
    engine->scratch_capacity = DECODE_SCRATCH_FRAMES * 8; /* up to 8 channels */
    engine->scratch_buffer = (int32_t*)malloc(engine->scratch_capacity * sizeof(int32_t));
    engine->volume_gain_fixed = 65536; /* 100% volume = 1.0 = bit-perfect passthrough */

    return engine;
}

int flac_engine_open_file(flac_engine_t *engine, const char *path) {
    if (!engine || !path) return -1;
    flac_engine_close(engine);

    engine->pFlac = drflac_open_file_with_metadata(path, metadata_proc, engine, NULL);
    if (!engine->pFlac) {
        return -1;
    }

    extract_streaminfo(engine);
    return 0;
}

int flac_engine_open_fd(flac_engine_t *engine, int fd) {
    if (!engine || fd < 0) return -1;
    flac_engine_close(engine);

    engine->file_descriptor = fd;
    engine->pFlac = drflac_open_with_metadata(fd_read_proc, fd_seek_proc, fd_tell_proc, metadata_proc, (void*)engine, NULL);
    if (!engine->pFlac) {
#if defined(_WIN32)
        _close(fd);
#else
        close(fd);
#endif
        engine->file_descriptor = -1;
        return -1;
    }

    extract_streaminfo(engine);
    return 0;
}

int flac_engine_open_memory(flac_engine_t *engine, const void *data, size_t size) {
    if (!engine || !data || size == 0) return -1;
    flac_engine_close(engine);

    engine->pFlac = drflac_open_memory_with_metadata(data, size, metadata_proc, engine, NULL);
    if (!engine->pFlac) {
        return -1;
    }

    extract_streaminfo(engine);
    return 0;
}

int flac_engine_get_info(const flac_engine_t *engine, flac_file_info_t *out_info) {
    if (!engine || !engine->pFlac || !out_info) return -1;
    *out_info = engine->info;
    out_info->current_frame = engine->pFlac->currentPCMFrame;
    return 0;
}

void flac_engine_set_dac_format(flac_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth) {
    if (!engine) return;
    engine->dac_subslot_size = dac_subslot_size ? dac_subslot_size : 4;
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

size_t flac_engine_read_frames(flac_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || !engine->pFlac || !out_buffer || num_frames == 0) {
        return 0;
    }

    size_t frames_left = num_frames;
    size_t total_read = 0;
    uint8_t channels = engine->info.channels;
    uint8_t subslot = engine->dac_subslot_size;
    uint8_t flac_bits = engine->info.bits_per_sample;
    size_t out_byte_pos = 0;

    while (frames_left > 0) {
        size_t chunk = (frames_left < DECODE_SCRATCH_FRAMES) ? frames_left : DECODE_SCRATCH_FRAMES;
        drflac_uint64 read_count = drflac_read_pcm_frames_s32(engine->pFlac, chunk, engine->scratch_buffer);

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
            /* 32-bit subslot (4 bytes per sample, little-endian: samples are already left-justified per UAC2 spec) */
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

    engine->info.current_frame = engine->pFlac->currentPCMFrame;
    return total_read;
}

void flac_engine_set_volume(flac_engine_t *engine, float volume_0_to_1) {
    if (!engine) return;
    if (volume_0_to_1 >= 0.999f) {
        engine->volume_gain_fixed = 65536; /* 100% bit-perfect direct bypass */
    } else if (volume_0_to_1 <= 0.001f) {
        engine->volume_gain_fixed = 0;
    } else {
        engine->volume_gain_fixed = (int32_t)(volume_0_to_1 * 65536.0f);
    }
}

int flac_engine_seek(flac_engine_t *engine, uint64_t frame_index) {
    if (!engine || !engine->pFlac) return -1;
    if (frame_index > engine->info.total_frames) {
        frame_index = engine->info.total_frames;
    }
    drflac_bool32 ok = drflac_seek_to_pcm_frame(engine->pFlac, frame_index);
    if (ok) {
        engine->info.current_frame = engine->pFlac->currentPCMFrame;
        return 0;
    }
    return -1;
}

void flac_engine_close(flac_engine_t *engine) {
    if (!engine) return;
    if (engine->pFlac) {
        drflac_close(engine->pFlac);
        engine->pFlac = NULL;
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
    engine->file_descriptor = -1;
}

void flac_engine_destroy(flac_engine_t *engine) {
    if (!engine) return;
    flac_engine_close(engine);
    if (engine->scratch_buffer) {
        free(engine->scratch_buffer);
        engine->scratch_buffer = NULL;
    }
    free(engine);
}

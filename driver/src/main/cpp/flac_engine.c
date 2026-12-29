#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_OGG
#include "dr_flac.h"
#include "flac_engine.h"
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

struct flac_engine_t {
    drflac             *pFlac;
    flac_file_info_t    info;
    uint8_t             dac_subslot_size;
    uint8_t             dac_bit_depth;
    int32_t            *scratch_buffer;
    size_t              scratch_capacity;

    /* For fd-based reading */
    int                 file_descriptor;
    int64_t             file_size;

    /* Fixed-point volume gain (65536 = 1.0 = bit-perfect passthrough) */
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
    flac_engine_t *engine = (flac_engine_t*)pUserData;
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

static drflac_bool32 fd_seek_proc(void* pUserData, int offset, drflac_seek_origin origin) {
    flac_engine_t *engine = (flac_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0) return DRFLAC_FALSE;

    int fd = engine->file_descriptor;
    int64_t target = 0;
    int64_t off64 = (int64_t)offset;

    if (origin == DRFLAC_SEEK_SET) {
        target = off64;
    } else if (origin == DRFLAC_SEEK_CUR) {
        int64_t cur = seek_fd_64(fd, 0, SEEK_CUR);
        if (cur < 0) return DRFLAC_FALSE;
        if ((off64 > 0 && cur > INT64_MAX - off64) ||
            (off64 < 0 && cur < INT64_MIN - off64)) {
            return DRFLAC_FALSE;
        }
        target = cur + off64;
    } else if (origin == DRFLAC_SEEK_END) {
        int64_t end = (engine->file_size >= 0) ? engine->file_size : seek_fd_64(fd, 0, SEEK_END);
        if (end < 0) return DRFLAC_FALSE;
        if ((off64 > 0 && end > INT64_MAX - off64) ||
            (off64 < 0 && end < INT64_MIN - off64)) {
            return DRFLAC_FALSE;
        }
        target = end + off64;
    } else {
        return DRFLAC_FALSE;
    }

    if (target < 0) return DRFLAC_FALSE;
    if (engine->file_size >= 0 && target > engine->file_size) return DRFLAC_FALSE;

    int64_t res = seek_fd_64(fd, target, SEEK_SET);
    return (res >= 0) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 fd_tell_proc(void* pUserData, drflac_int64* pCursor) {
    flac_engine_t *engine = (flac_engine_t*)pUserData;
    if (!engine || engine->file_descriptor < 0 || !pCursor) return DRFLAC_FALSE;

    int64_t pos = seek_fd_64(engine->file_descriptor, 0, SEEK_CUR);
    if (pos < 0) return DRFLAC_FALSE;
    *pCursor = (drflac_int64)pos;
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

static int validate_and_extract_streaminfo(flac_engine_t *engine) {
    if (!engine || !engine->pFlac) return -1;

    drflac *flac = engine->pFlac;
    if (flac->channels == 0 || flac->channels > 8 || flac->sampleRate == 0) {
        return -1;
    }

    engine->info.sample_rate = flac->sampleRate;
    engine->info.bits_per_sample = (uint8_t)flac->bitsPerSample;
    engine->info.channels = (uint8_t)flac->channels;
    engine->info.total_frames = flac->totalPCMFrameCount;
    engine->info.current_frame = flac->currentPCMFrame;
    return 0;
}

flac_engine_t* flac_engine_create(void) {
    flac_engine_t *engine = (flac_engine_t*)calloc(1, sizeof(flac_engine_t));
    if (!engine) return NULL;

    engine->dac_subslot_size = 4; /* Default to 32-bit subslot */
    engine->dac_bit_depth = 24;
    engine->file_descriptor = -1;
    engine->file_size = -1;
    engine->scratch_capacity = DECODE_SCRATCH_FRAMES * 8; /* up to 8 channels */
    engine->scratch_buffer = (int32_t*)malloc(engine->scratch_capacity * sizeof(int32_t));
    if (!engine->scratch_buffer) {
        free(engine);
        return NULL;
    }
    atomic_init(&engine->volume_gain_fixed, 65536); /* 100% volume = 1.0 = bit-perfect passthrough */

    return engine;
}

int flac_engine_open_file(flac_engine_t *engine, const char *path) {
    if (!engine || !path) return -1;
    flac_engine_close(engine);

    engine->pFlac = drflac_open_file_with_metadata(path, metadata_proc, engine, NULL);
    if (!engine->pFlac) {
        return -1;
    }

    if (validate_and_extract_streaminfo(engine) != 0) {
        flac_engine_close(engine);
        return -1;
    }
    return 0;
}

int flac_engine_open_fd(flac_engine_t *engine, int fd) {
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
    flac_engine_close(engine);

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
    engine->pFlac = drflac_open_with_metadata(fd_read_proc, fd_seek_proc, fd_tell_proc, metadata_proc, (void*)engine, NULL);
    if (!engine->pFlac) {
        flac_engine_close(engine);
        return -1;
    }

    if (validate_and_extract_streaminfo(engine) != 0) {
        flac_engine_close(engine);
        return -1;
    }
    return 0;
}

int flac_engine_open_memory(flac_engine_t *engine, const void *data, size_t size) {
    if (!engine || !data || size == 0) return -1;
    flac_engine_close(engine);

    engine->pFlac = drflac_open_memory_with_metadata(data, size, metadata_proc, engine, NULL);
    if (!engine->pFlac) {
        return -1;
    }

    if (validate_and_extract_streaminfo(engine) != 0) {
        flac_engine_close(engine);
        return -1;
    }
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
    if (dac_subslot_size == 2 || dac_subslot_size == 3 || dac_subslot_size == 4) {
        engine->dac_subslot_size = dac_subslot_size;
    } else {
        engine->dac_subslot_size = 4;
    }
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

size_t flac_engine_read_frames(flac_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || !engine->pFlac || !engine->scratch_buffer || !out_buffer || num_frames == 0) {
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
        drflac_uint64 read_count = drflac_read_pcm_frames_s32(engine->pFlac, chunk, engine->scratch_buffer);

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

    engine->info.current_frame = engine->pFlac->currentPCMFrame;
    return total_read;
}

void flac_engine_set_volume(flac_engine_t *engine, float volume_0_to_1) {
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

int flac_engine_seek(flac_engine_t *engine, uint64_t frame_index) {
    if (!engine || !engine->pFlac) return -1;
    if (engine->info.total_frames > 0 && frame_index > engine->info.total_frames) {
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
    engine->file_size = -1;
    memset(&engine->info, 0, sizeof(engine->info));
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

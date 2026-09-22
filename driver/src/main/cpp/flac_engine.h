#ifndef FLAC_ENGINE_H
#define FLAC_ENGINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t sample_rate;
    uint8_t  bits_per_sample;
    uint8_t  channels;
    uint64_t total_frames;
    uint64_t current_frame;
    char     title[256];
    char     artist[256];
    char     album[256];
} flac_file_info_t;

typedef struct flac_engine_t flac_engine_t;

/**
 * Creates a new FLAC engine instance.
 */
flac_engine_t* flac_engine_create(void);

/**
 * Opens a FLAC file by filesystem path.
 */
int flac_engine_open_file(flac_engine_t *engine, const char *path);

/**
 * Opens a FLAC file by Linux/Android file descriptor (for Content URIs).
 */
int flac_engine_open_fd(flac_engine_t *engine, int fd);

/**
 * Opens a FLAC file from memory buffer.
 */
int flac_engine_open_memory(flac_engine_t *engine, const void *data, size_t size);

/**
 * Retrieves metadata for the currently loaded FLAC file.
 */
int flac_engine_get_info(const flac_engine_t *engine, flac_file_info_t *out_info);

/**
 * Configures the target DAC packing format for bit-perfect output.
 * @param dac_subslot_size  Bytes per sample expected by DAC (2, 3, or 4).
 * @param dac_bit_depth     DAC bit resolution (16, 24, or 32).
 */
void flac_engine_set_dac_format(flac_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth);

/**
 * Decodes FLAC audio and packs samples into the DAC's exact subslot format.
 * At volume 1.0 (100%), performs zero resampling, zero dithering, and zero volume scaling (100% bit-perfect).
 * Below 1.0, applies 64-bit bit-accurate integer scaling.
 * @return Number of frames decoded and written to out_buffer.
 */
size_t flac_engine_read_frames(flac_engine_t *engine, uint8_t *out_buffer, size_t num_frames);

/**
 * Sets software volume attenuation (0.0f = mute, 1.0f = unity gain / bit-perfect).
 */
void flac_engine_set_volume(flac_engine_t *engine, float volume_0_to_1);

/**
 * Seeks to a specific PCM frame index.
 */
int flac_engine_seek(flac_engine_t *engine, uint64_t frame_index);

/**
 * Closes the currently loaded FLAC file and resets state.
 */
void flac_engine_close(flac_engine_t *engine);

/**
 * Frees the FLAC engine instance.
 */
void flac_engine_destroy(flac_engine_t *engine);

#ifdef __cplusplus
}
#endif

#endif /* FLAC_ENGINE_H */

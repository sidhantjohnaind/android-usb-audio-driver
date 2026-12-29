#ifndef DSD_ENGINE_H
#define DSD_ENGINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DSD_TYPE_NONE = 0,
    DSD_TYPE_DSF  = 1,
    DSD_TYPE_DFF  = 2
} dsd_format_type_t;

typedef struct {
    dsd_format_type_t format_type;
    uint32_t          dsd_sample_rate;    /* 2822400 (DSD64), 5644800 (DSD128), 11289600 (DSD256) */
    uint32_t          pcm_target_rate;    /* dsd_sample_rate / 16 (176400 / 352800 / 705600) */
    uint8_t           channels;           /* 2 (Stereo) */
    uint64_t          total_dop_frames;   /* Total PCM/DoP frames (16 DSD bits per frame) */
    uint64_t          current_dop_frame;  /* Current frame position */
    char              title[256];
    char              artist[256];
    char              album[256];
} dsd_file_info_t;

typedef struct dsd_engine_t dsd_engine_t;

dsd_engine_t* dsd_engine_create(void);
int dsd_engine_open_file(dsd_engine_t *engine, const char *path);
int dsd_engine_open_fd(dsd_engine_t *engine, int fd);
int dsd_engine_get_info(const dsd_engine_t *engine, dsd_file_info_t *out_info);
/**
 * Configures the target DAC subslot width and bit resolution for DSD output.
 * - dac_subslot_size == 0 defaults to 4 bytes (32-bit left-justified subslot).
 * - dac_subslot_size == 3 or 4 selects 24-bit packed or 32-bit left-justified output.
 * - Other values (e.g., 2-byte 16-bit) are rejected and cause reads to return 0 frames.
 */
void dsd_engine_set_dac_format(dsd_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth);

typedef enum {
    DSD_OUTPUT_DOP = 0, /* Bit-perfect DoP 1.1 framing (176.4/352.8/705.6 kHz 24-bit) */
    DSD_OUTPUT_PCM = 1  /* Overlapping 256-tap Blackman-FIR 16:1 decimation to 24-bit PCM (dsd_rate / 16) */
} dsd_output_mode_t;

void dsd_engine_set_output_mode(dsd_engine_t *engine, dsd_output_mode_t mode);

/**
 * Reads DoP 1.1 framed PCM audio or decimated linear PCM from the DSD stream.
 * @return Number of audio frames decoded and written to out_buffer.
 */
size_t dsd_engine_read_dop_frames(dsd_engine_t *engine, uint8_t *out_buffer, size_t num_frames);

int dsd_engine_seek(dsd_engine_t *engine, uint64_t dop_frame_index);
void dsd_engine_close(dsd_engine_t *engine);
void dsd_engine_destroy(dsd_engine_t *engine);

#ifdef __cplusplus
}
#endif

#endif /* DSD_ENGINE_H */

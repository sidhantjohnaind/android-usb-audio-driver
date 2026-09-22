#ifndef RESAMPLER_H
#define RESAMPLER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t in_rate;
    uint32_t out_rate;
    uint8_t  channels;
    uint8_t  subslot_size; /* 2, 3, or 4 bytes per sample */

    /* 32.32 fixed-point phase accumulator */
    uint64_t phase_step;  /* ((uint64_t)in_rate << 32) / out_rate */
    uint64_t phase_accum; /* sub-sample position */

    /* Frame history for smooth boundary interpolation (supports up to 8 channels) */
    int32_t  last_frame[8];
    bool     has_history;
} resampler_t;

int resampler_init(resampler_t *r, uint32_t in_rate, uint32_t out_rate, uint8_t channels, uint8_t subslot_size);
void resampler_reset(resampler_t *r);

/**
 * Resamples input frames to output frames with 64-bit precision linear interpolation.
 * @param r Resampler state.
 * @param in_buf Input packed PCM buffer.
 * @param in_frames Total frames available in in_buf.
 * @param in_frames_consumed Output: actual frames consumed from in_buf.
 * @param out_buf Output packed PCM buffer.
 * @param max_out_frames Max frames capacity of out_buf.
 * @param out_frames_written Output: actual frames written to out_buf.
 * @return 0 on success, negative error code on failure.
 */
int resampler_process(
    resampler_t *r,
    const uint8_t *in_buf,
    size_t in_frames,
    size_t *in_frames_consumed,
    uint8_t *out_buf,
    size_t max_out_frames,
    size_t *out_frames_written);

#ifdef __cplusplus
}
#endif

#endif /* RESAMPLER_H */

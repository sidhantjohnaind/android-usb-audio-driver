#ifndef CROSSFEED_H
#define CROSSFEED_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double a0_d, a1_d; /* Direct channel numerator coefficients */
    double a0_x, a1_x; /* Cross channel numerator coefficients */
    double b1;         /* Common denominator pole */

    /* State memory for Left */
    double prev_in_l;
    double prev_yd_l;
    double prev_yx_l;

    /* State memory for Right */
    double prev_in_r;
    double prev_yd_r;
    double prev_yx_r;

    uint32_t sample_rate;
    bool enabled;
    bool initialized;
} crossfeed_filter_t;

/**
 * Initializes the crossfeed filter for a given sample rate.
 * @param filter Pointer to filter instance.
 * @param sample_rate Audio sampling rate in Hz (e.g. 44100, 48000, 96000, etc.).
 * @param cutoff_hz Acoustic head-shadow cutoff (typically 700.0 Hz).
 * @param feed_db Crossfeed level in dB (typically 4.5 dB).
 */
void crossfeed_init(crossfeed_filter_t *filter, uint32_t sample_rate, double cutoff_hz, double feed_db);

/**
 * Resets the filter state history (clears delays).
 */
void crossfeed_reset(crossfeed_filter_t *filter);

/**
 * Enables or disables the crossfeed processing.
 */
void crossfeed_set_enabled(crossfeed_filter_t *filter, bool enabled);

/**
 * Processes packed interleaved 16-bit PCM stereo audio in-place.
 */
void crossfeed_process_16bit(crossfeed_filter_t *filter, int16_t *buffer, size_t num_frames);

/**
 * Processes packed interleaved 24-bit PCM stereo audio (3 bytes per sample) in-place.
 */
void crossfeed_process_24bit(crossfeed_filter_t *filter, uint8_t *buffer, size_t num_frames);

/**
 * Processes packed interleaved 32-bit PCM stereo audio in-place.
 */
void crossfeed_process_32bit(crossfeed_filter_t *filter, int32_t *buffer, size_t num_frames);

#ifdef __cplusplus
}
#endif

#endif /* CROSSFEED_H */

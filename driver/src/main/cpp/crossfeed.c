#include "crossfeed.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static inline double flush_denormal(double x) {
    return (fabs(x) < 1e-24) ? 0.0 : x;
}

void crossfeed_init(crossfeed_filter_t *filter, uint32_t sample_rate, double cutoff_hz, double feed_db) {
    if (!filter) return;
    memset(filter, 0, sizeof(crossfeed_filter_t));

    if (sample_rate == 0) sample_rate = 44100;
    if (!isfinite(cutoff_hz)) cutoff_hz = 700.0;
    double max_cutoff = (double)sample_rate * 0.45;
    if (cutoff_hz < 10.0) cutoff_hz = 10.0;
    if (cutoff_hz > max_cutoff) cutoff_hz = max_cutoff;

    if (!isfinite(feed_db)) feed_db = 4.5;
    if (feed_db < 0.5) feed_db = 0.5;
    if (feed_db > 24.0) feed_db = 24.0;

    filter->sample_rate = sample_rate;
    filter->enabled = false;

    /* Bilinear transform design of Bauer stereophonic network.
     * Guarantees H_d(z) + H_x(z) == 1.0 (flat mono sum at DC, midband, and Nyquist). */
    double g = pow(10.0, -feed_db / 20.0);
    double K = tan(M_PI * cutoff_hz / (double)sample_rate);
    double denom = 1.0 + K;

    filter->b1   = (K - 1.0) / denom;
    filter->a0_d = (1.0 + K * (1.0 - g)) / denom;
    filter->a1_d = (K * (1.0 - g) - 1.0) / denom;
    filter->a0_x = (g * K) / denom;
    filter->a1_x = filter->a0_x;
    filter->initialized = true;

    crossfeed_reset(filter);
}

void crossfeed_reset(crossfeed_filter_t *filter) {
    if (!filter) return;
    filter->prev_in_l = 0.0;
    filter->prev_yd_l = 0.0;
    filter->prev_yx_l = 0.0;
    filter->prev_in_r = 0.0;
    filter->prev_yd_r = 0.0;
    filter->prev_yx_r = 0.0;
}

void crossfeed_set_enabled(crossfeed_filter_t *filter, bool enabled) {
    if (!filter) return;
    if (enabled && !filter->initialized) {
        uint32_t rate = filter->sample_rate ? filter->sample_rate : 48000;
        crossfeed_init(filter, rate, 700.0, 4.5);
    }
    if (filter->enabled != enabled) {
        crossfeed_reset(filter);
        filter->enabled = enabled;
    }
}

static inline void process_stereo_sample(crossfeed_filter_t *f, double in_l, double in_r, double *out_l, double *out_r) {
    /* If filter was not initialized, pass direct input through untouched */
    if (!f->initialized) {
        *out_l = in_l;
        *out_r = in_r;
        return;
    }

    /* Left channel: direct left + cross right */
    double yd_l = f->a0_d * in_l + f->a1_d * f->prev_in_l - f->b1 * f->prev_yd_l;
    double yx_l = f->a0_x * in_r + f->a1_x * f->prev_in_r - f->b1 * f->prev_yx_l;

    /* Right channel: direct right + cross left */
    double yd_r = f->a0_d * in_r + f->a1_d * f->prev_in_r - f->b1 * f->prev_yd_r;
    double yx_r = f->a0_x * in_l + f->a1_x * f->prev_in_l - f->b1 * f->prev_yx_r;

    if (!isfinite(yd_l) || !isfinite(yx_l) || !isfinite(yd_r) || !isfinite(yx_r)) {
        crossfeed_reset(f);
        *out_l = isfinite(in_l) ? in_l : 0.0;
        *out_r = isfinite(in_r) ? in_r : 0.0;
        return;
    }

    yd_l = flush_denormal(yd_l);
    yx_l = flush_denormal(yx_l);
    yd_r = flush_denormal(yd_r);
    yx_r = flush_denormal(yx_r);

    /* Update filter memory */
    f->prev_in_l = flush_denormal(in_l);
    f->prev_yd_l = yd_l;
    f->prev_yx_l = yx_l;

    f->prev_in_r = flush_denormal(in_r);
    f->prev_yd_r = yd_r;
    f->prev_yx_r = yx_r;

    *out_l = yd_l + yx_l;
    *out_r = yd_r + yx_r;
}

static inline int64_t clip_round(double x, double min_val, double max_val) {
    if (!isfinite(x)) return 0;
    if (x > max_val) x = max_val;
    else if (x < min_val) x = min_val;
    int64_t r = (int64_t)llround(x);
    int64_t imin = (int64_t)min_val;
    int64_t imax = (int64_t)max_val;
    if (r > imax) return imax;
    if (r < imin) return imin;
    return r;
}

void crossfeed_process_16bit(crossfeed_filter_t *filter, int16_t *buffer, size_t num_frames) {
    if (!filter || !filter->enabled || !filter->initialized || !buffer) return;

    for (size_t i = 0; i < num_frames; ++i) {
        double in_l = (double)buffer[i * 2];
        double in_r = (double)buffer[i * 2 + 1];
        double out_l, out_r;

        process_stereo_sample(filter, in_l, in_r, &out_l, &out_r);

        buffer[i * 2]     = (int16_t)clip_round(out_l, -32768.0, 32767.0);
        buffer[i * 2 + 1] = (int16_t)clip_round(out_r, -32768.0, 32767.0);
    }
}

void crossfeed_process_24bit(crossfeed_filter_t *filter, uint8_t *buffer, size_t num_frames) {
    if (!filter || !filter->enabled || !filter->initialized || !buffer) return;

    for (size_t i = 0; i < num_frames; ++i) {
        uint8_t *p_l = buffer + (i * 2) * 3;
        uint8_t *p_r = buffer + (i * 2 + 1) * 3;

        uint32_t ul = ((uint32_t)p_l[0]) | ((uint32_t)p_l[1] << 8) | ((uint32_t)p_l[2] << 16);
        if (ul & 0x800000u) ul |= 0xFF000000u;
        int32_t val_l = (int32_t)ul;

        uint32_t ur = ((uint32_t)p_r[0]) | ((uint32_t)p_r[1] << 8) | ((uint32_t)p_r[2] << 16);
        if (ur & 0x800000u) ur |= 0xFF000000u;
        int32_t val_r = (int32_t)ur;

        double out_l, out_r;
        process_stereo_sample(filter, (double)val_l, (double)val_r, &out_l, &out_r);

        uint32_t res_l = (uint32_t)(int32_t)clip_round(out_l, -8388608.0, 8388607.0);
        uint32_t res_r = (uint32_t)(int32_t)clip_round(out_r, -8388608.0, 8388607.0);

        p_l[0] = (uint8_t)(res_l & 0xFFu);
        p_l[1] = (uint8_t)((res_l >> 8) & 0xFFu);
        p_l[2] = (uint8_t)((res_l >> 16) & 0xFFu);

        p_r[0] = (uint8_t)(res_r & 0xFFu);
        p_r[1] = (uint8_t)((res_r >> 8) & 0xFFu);
        p_r[2] = (uint8_t)((res_r >> 16) & 0xFFu);
    }
}

void crossfeed_process_32bit(crossfeed_filter_t *filter, int32_t *buffer, size_t num_frames) {
    if (!filter || !filter->enabled || !filter->initialized || !buffer) return;

    for (size_t i = 0; i < num_frames; ++i) {
        double in_l = (double)buffer[i * 2];
        double in_r = (double)buffer[i * 2 + 1];
        double out_l, out_r;

        process_stereo_sample(filter, in_l, in_r, &out_l, &out_r);

        buffer[i * 2]     = (int32_t)clip_round(out_l, -2147483648.0, 2147483647.0);
        buffer[i * 2 + 1] = (int32_t)clip_round(out_r, -2147483648.0, 2147483647.0);
    }
}

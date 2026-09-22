#include "crossfeed.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

void crossfeed_init(crossfeed_filter_t *filter, uint32_t sample_rate, double cutoff_hz, double feed_db) {
    if (!filter) return;
    memset(filter, 0, sizeof(crossfeed_filter_t));

    if (sample_rate == 0) sample_rate = 44100;
    if (cutoff_hz <= 0.0) cutoff_hz = 700.0;
    if (feed_db <= 0.0) feed_db = 4.5;

    filter->sample_rate = sample_rate;
    filter->enabled = false;

    /* Bilinear transform design of Bauer stereophonic network */
    double g = pow(10.0, -feed_db / 20.0);
    double K = tan(M_PI * cutoff_hz / (double)sample_rate);

    filter->b1   = (K - 1.0) / (1.0 + K);
    filter->a0_d = (K + 1.0 - g) / (1.0 + K);
    filter->a1_d = (K - 1.0 + g) / (1.0 + K);
    filter->a0_x = (g * K) / (1.0 + K);
    filter->a1_x = filter->a0_x;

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
    if (enabled && filter->a0_d == 0.0) {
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
    if (f->a0_d == 0.0) {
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

    /* Update filter memory */
    f->prev_in_l = in_l;
    f->prev_yd_l = yd_l;
    f->prev_yx_l = yx_l;

    f->prev_in_r = in_r;
    f->prev_yd_r = yd_r;
    f->prev_yx_r = yx_r;

    *out_l = yd_l + yx_l;
    *out_r = yd_r + yx_r;
}

void crossfeed_process_16bit(crossfeed_filter_t *filter, int16_t *buffer, size_t num_frames) {
    if (!filter || !filter->enabled || !buffer || filter->a0_d == 0.0) return;

    for (size_t i = 0; i < num_frames; ++i) {
        double in_l = (double)buffer[i * 2];
        double in_r = (double)buffer[i * 2 + 1];
        double out_l, out_r;

        process_stereo_sample(filter, in_l, in_r, &out_l, &out_r);

        /* Clamp to 16-bit signed range */
        if (out_l > 32767.0) out_l = 32767.0;
        else if (out_l < -32768.0) out_l = -32768.0;

        if (out_r > 32767.0) out_r = 32767.0;
        else if (out_r < -32768.0) out_r = -32768.0;

        buffer[i * 2]     = (int16_t)out_l;
        buffer[i * 2 + 1] = (int16_t)out_r;
    }
}

void crossfeed_process_24bit(crossfeed_filter_t *filter, uint8_t *buffer, size_t num_frames) {
    if (!filter || !filter->enabled || !buffer || filter->a0_d == 0.0) return;

    for (size_t i = 0; i < num_frames; ++i) {
        uint8_t *p_l = buffer + (i * 2) * 3;
        uint8_t *p_r = buffer + (i * 2 + 1) * 3;

        int32_t val_l = (int32_t)(((uint32_t)p_l[0]) | ((uint32_t)p_l[1] << 8) | ((uint32_t)p_l[2] << 16));
        if (val_l & 0x800000) val_l |= 0xFF000000;

        int32_t val_r = (int32_t)(((uint32_t)p_r[0]) | ((uint32_t)p_r[1] << 8) | ((uint32_t)p_r[2] << 16));
        if (val_r & 0x800000) val_r |= 0xFF000000;

        double out_l, out_r;
        process_stereo_sample(filter, (double)val_l, (double)val_r, &out_l, &out_r);

        /* Clamp to 24-bit signed range */
        if (out_l > 8388607.0) out_l = 8388607.0;
        else if (out_l < -8388608.0) out_l = -8388608.0;

        if (out_r > 8388607.0) out_r = 8388607.0;
        else if (out_r < -8388608.0) out_r = -8388608.0;

        int32_t res_l = (int32_t)out_l;
        int32_t res_r = (int32_t)out_r;

        p_l[0] = (uint8_t)(res_l & 0xFF);
        p_l[1] = (uint8_t)((res_l >> 8) & 0xFF);
        p_l[2] = (uint8_t)((res_l >> 16) & 0xFF);

        p_r[0] = (uint8_t)(res_r & 0xFF);
        p_r[1] = (uint8_t)((res_r >> 8) & 0xFF);
        p_r[2] = (uint8_t)((res_r >> 16) & 0xFF);
    }
}

void crossfeed_process_32bit(crossfeed_filter_t *filter, int32_t *buffer, size_t num_frames) {
    if (!filter || !filter->enabled || !buffer || filter->a0_d == 0.0) return;

    for (size_t i = 0; i < num_frames; ++i) {
        double in_l = (double)buffer[i * 2];
        double in_r = (double)buffer[i * 2 + 1];
        double out_l, out_r;

        process_stereo_sample(filter, in_l, in_r, &out_l, &out_r);

        /* Clamp to 32-bit signed range */
        if (out_l > 2147483647.0) out_l = 2147483647.0;
        else if (out_l < -2147483648.0) out_l = -2147483648.0;

        if (out_r > 2147483647.0) out_r = 2147483647.0;
        else if (out_r < -2147483648.0) out_r = -2147483648.0;

        buffer[i * 2]     = (int32_t)out_l;
        buffer[i * 2 + 1] = (int32_t)out_r;
    }
}

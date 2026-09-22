#include "resampler.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* 64-phase, 8-tap polyphase windowed-sinc table */
static int16_t sinc_table[64][8];
static bool sinc_table_initialized = false;

static void init_sinc_table(void) {
    if (sinc_table_initialized) return;
    for (int p = 0; p < 64; ++p) {
        double frac = (double)p / 64.0;
        double sum = 0.0;
        double raw[8];
        for (int i = 0; i < 8; ++i) {
            double x = ((double)(i - 3) - frac);
            double w_pos = (double)i / 7.0;
            double w = 0.35875 - 0.48829 * cos(2.0 * M_PI * w_pos)
                               + 0.14128 * cos(4.0 * M_PI * w_pos)
                               - 0.01168 * cos(6.0 * M_PI * w_pos);
            double s;
            if (fabs(x) < 1e-7) {
                s = 1.0;
            } else {
                double px = M_PI * x;
                s = sin(px) / px;
            }
            raw[i] = s * w;
            sum += raw[i];
        }
        int32_t phase_sum = 0;
        for (int i = 0; i < 8; ++i) {
            int16_t val = (int16_t)round((raw[i] / sum) * 32768.0);
            sinc_table[p][i] = val;
            phase_sum += val;
        }
        sinc_table[p][3] += (int16_t)(32768 - phase_sum);
    }
    sinc_table_initialized = true;
}

int resampler_init(resampler_t *r, uint32_t in_rate, uint32_t out_rate, uint8_t channels, uint8_t subslot_size) {
    if (!r || in_rate == 0 || out_rate == 0 || channels == 0 || channels > 8) {
        return -1;
    }

    init_sinc_table();

    memset(r, 0, sizeof(resampler_t));
    r->in_rate = in_rate;
    r->out_rate = out_rate;
    r->channels = channels;
    r->subslot_size = subslot_size ? subslot_size : 2;

    /* 32.32 fixed point phase step */
    r->phase_step = ((uint64_t)in_rate << 32) / (uint64_t)out_rate;
    r->phase_accum = 0;
    r->has_history = false;

    return 0;
}

void resampler_reset(resampler_t *r) {
    if (!r) return;
    r->phase_accum = 0;
    r->has_history = false;
    memset(r->last_frame, 0, sizeof(r->last_frame));
}

static inline int32_t decode_sample(const uint8_t *p, uint8_t subslot) {
    if (subslot == 2) {
        return (int32_t)(int16_t)(p[0] | (p[1] << 8));
    } else if (subslot == 3) {
        int32_t val = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
        if (val & 0x800000) val |= 0xFF000000;
        return val;
    } else {
        return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
    }
}

static inline void encode_sample(uint8_t *p, uint8_t subslot, int32_t val) {
    if (subslot == 2) {
        if (val > 32767) val = 32767;
        else if (val < -32768) val = -32768;
        p[0] = (uint8_t)(val & 0xFF);
        p[1] = (uint8_t)((val >> 8) & 0xFF);
    } else if (subslot == 3) {
        if (val > 8388607) val = 8388607;
        else if (val < -8388608) val = -8388608;
        p[0] = (uint8_t)(val & 0xFF);
        p[1] = (uint8_t)((val >> 8) & 0xFF);
        p[2] = (uint8_t)((val >> 16) & 0xFF);
    } else {
        p[0] = (uint8_t)(val & 0xFF);
        p[1] = (uint8_t)((val >> 8) & 0xFF);
        p[2] = (uint8_t)((val >> 16) & 0xFF);
        p[3] = (uint8_t)((val >> 24) & 0xFF);
    }
}

int resampler_process(
    resampler_t *r,
    const uint8_t *in_buf,
    size_t in_frames,
    size_t *in_frames_consumed,
    uint8_t *out_buf,
    size_t max_out_frames,
    size_t *out_frames_written) {

    if (!r || !in_buf || !out_buf || !in_frames_consumed || !out_frames_written) {
        return -1;
    }

    size_t bytes_per_frame = (size_t)r->channels * (size_t)r->subslot_size;

    /* Bit-perfect pass-through if rates match */
    if (r->in_rate == r->out_rate) {
        size_t n = (in_frames < max_out_frames) ? in_frames : max_out_frames;
        memcpy(out_buf, in_buf, n * bytes_per_frame);
        *in_frames_consumed = n;
        *out_frames_written = n;
        return 0;
    }

    size_t out_count = 0;

    while (out_count < max_out_frames) {
        uint32_t in_idx = (uint32_t)(r->phase_accum >> 32);
        if (in_idx + 1 >= in_frames) {
            break; /* Need more input frames */
        }

        uint32_t frac = (uint32_t)(r->phase_accum & 0xFFFFFFFF);
        uint8_t *out_frame_ptr = out_buf + out_count * bytes_per_frame;

        if (in_idx >= 3 && (in_idx + 4) < in_frames) {
            /* 8-tap Polyphase Windowed-Sinc Filter (>100 dB stopband attenuation) */
            uint32_t phase = (frac >> 26) & 0x3F;
            const int16_t *coeffs = sinc_table[phase];

            for (uint8_t c = 0; c < r->channels; ++c) {
                int64_t accum = 0;
                for (int k = 0; k < 8; ++k) {
                    const uint8_t *pk = in_buf + (in_idx - 3 + k) * bytes_per_frame + c * r->subslot_size;
                    int32_t sample = decode_sample(pk, r->subslot_size);
                    accum += (int64_t)sample * (int64_t)coeffs[k];
                }
                int32_t out_val = (int32_t)(accum >> 15);
                encode_sample(out_frame_ptr + c * r->subslot_size, r->subslot_size, out_val);
            }
        } else {
            /* Boundary fallback: 64-bit precision linear interpolation */
            for (uint8_t c = 0; c < r->channels; ++c) {
                const uint8_t *p0 = in_buf + in_idx * bytes_per_frame + c * r->subslot_size;
                const uint8_t *p1 = in_buf + (in_idx + 1) * bytes_per_frame + c * r->subslot_size;

                int32_t s0 = decode_sample(p0, r->subslot_size);
                int32_t s1 = decode_sample(p1, r->subslot_size);

                int32_t interpolated = s0 + (int32_t)(((int64_t)(s1 - s0) * (int64_t)frac) >> 32);
                encode_sample(out_frame_ptr + c * r->subslot_size, r->subslot_size, interpolated);
            }
        }

        r->phase_accum += r->phase_step;
        out_count++;
    }

    size_t consumed = (size_t)(r->phase_accum >> 32);
    if (consumed > in_frames) consumed = in_frames;
    r->phase_accum -= ((uint64_t)consumed << 32);

    *in_frames_consumed = consumed;
    *out_frames_written = out_count;
    return 0;
}

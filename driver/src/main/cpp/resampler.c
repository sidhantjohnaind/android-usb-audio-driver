#include "resampler.h"
#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include <math.h>

#if defined(_WIN32)
  #include <windows.h>
#else
  #include <pthread.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double blackman_harris_window[RESAMPLER_TAPS];

static void init_window_lut_impl(void) {
    const double denom = (double)(RESAMPLER_TAPS - 1);
    for (int i = 0; i < RESAMPLER_TAPS; ++i) {
        double w_pos = (double)i / denom;
        blackman_harris_window[i] =
            0.35875 - 0.48829 * cos(2.0 * M_PI * w_pos)
                    + 0.14128 * cos(4.0 * M_PI * w_pos)
                    - 0.01168 * cos(6.0 * M_PI * w_pos);
    }
}

#if defined(_WIN32)
static INIT_ONCE window_lut_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_window_lut_win32(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    init_window_lut_impl();
    return TRUE;
}
static void ensure_window_lut(void) {
    InitOnceExecuteOnce(&window_lut_once, init_window_lut_win32, NULL, NULL);
}
#else
static pthread_once_t window_lut_once = PTHREAD_ONCE_INIT;
static void ensure_window_lut(void) {
    pthread_once(&window_lut_once, init_window_lut_impl);
}
#endif

static void build_sinc_table(resampler_t *r) {
    ensure_window_lut();

    /* Anti-aliasing cutoff: for downsampling, limit passband to 90% of output Nyquist */
    double fc = 0.95;
    if (r->in_rate > r->out_rate) {
        fc = ((double)r->out_rate / (double)r->in_rate) * 0.90;
    }

    const int center = RESAMPLER_HALF_TAPS - 1;
    for (int p = 0; p <= RESAMPLER_PHASES; ++p) {
        double frac = (double)p / (double)RESAMPLER_PHASES;
        double raw[RESAMPLER_TAPS];
        double sum = 0.0;

        for (int k = 0; k < RESAMPLER_TAPS; ++k) {
            double x = (double)(k - center) - frac;
            double s;
            if (fabs(x) < 1e-9) {
                s = fc;
            } else {
                s = sin(M_PI * fc * x) / (M_PI * x);
            }
            raw[k] = s * blackman_harris_window[k];
            sum += raw[k];
        }

        double inv_sum = (fabs(sum) > 1e-12) ? (1.0 / sum) : 1.0;
        for (int k = 0; k < RESAMPLER_TAPS; ++k) {
            r->sinc_table[p][k] = (float)(raw[k] * inv_sum);
        }
    }
}

int resampler_init(resampler_t *r, uint32_t in_rate, uint32_t out_rate, uint8_t channels, uint8_t subslot_size) {
    if (!r || in_rate == 0 || out_rate == 0 || channels == 0 || channels > 8) {
        return -1;
    }
    if (subslot_size != 2 && subslot_size != 3 && subslot_size != 4) {
        return -1;
    }
    /* Reject absurd sample-rate ratios that risk phase_accum wrap or zero phase_step */
    if ((uint64_t)in_rate > (uint64_t)out_rate * 1024ULL ||
        (uint64_t)out_rate > (uint64_t)in_rate * 1024ULL) {
        return -1;
    }

    uint64_t phase_step = ((uint64_t)in_rate << 32) / (uint64_t)out_rate;
    if (phase_step == 0 || phase_step > (UINT64_MAX - 0xFFFFFFFFULL)) {
        return -1;
    }

    memset(r, 0, sizeof(resampler_t));
    r->in_rate = in_rate;
    r->out_rate = out_rate;
    r->channels = channels;
    r->subslot_size = subslot_size;

    /* 32.32 fixed-point phase step */
    r->phase_step = phase_step;
    /* Start at 1.0 so the first input frame is shifted into history before emitting output */
    r->phase_accum = (1ULL << 32);
    r->hist_pos = 0;

    build_sinc_table(r);
    return 0;
}

void resampler_reset(resampler_t *r) {
    if (!r) return;
    r->phase_accum = (1ULL << 32);
    r->hist_pos = 0;
    memset(r->history, 0, sizeof(r->history));
}

static inline int32_t decode_sample(const uint8_t *p, uint8_t subslot) {
    if (subslot == 2) {
        uint16_t u16 = (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
        return (int32_t)(int16_t)u16;
    } else if (subslot == 3) {
        uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
        if (u & 0x800000u) u |= 0xFF000000u;
        return (int32_t)u;
    } else {
        uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        return (int32_t)u;
    }
}

static inline void encode_sample(uint8_t *p, uint8_t subslot, double val_d) {
    if (!isfinite(val_d)) val_d = 0.0;

    if (subslot == 2) {
        if (val_d > 32767.0) val_d = 32767.0;
        else if (val_d < -32768.0) val_d = -32768.0;
        uint32_t u = (uint32_t)(int32_t)llround(val_d);
        p[0] = (uint8_t)(u & 0xFFu);
        p[1] = (uint8_t)((u >> 8) & 0xFFu);
    } else if (subslot == 3) {
        if (val_d > 8388607.0) val_d = 8388607.0;
        else if (val_d < -8388608.0) val_d = -8388608.0;
        uint32_t u = (uint32_t)(int32_t)llround(val_d);
        p[0] = (uint8_t)(u & 0xFFu);
        p[1] = (uint8_t)((u >> 8) & 0xFFu);
        p[2] = (uint8_t)((u >> 16) & 0xFFu);
    } else {
        if (val_d > 2147483647.0) val_d = 2147483647.0;
        else if (val_d < -2147483648.0) val_d = -2147483648.0;
        int64_t rounded = llround(val_d);
        if (rounded > INT32_MAX) rounded = INT32_MAX;
        else if (rounded < INT32_MIN) rounded = INT32_MIN;
        uint32_t u = (uint32_t)(int32_t)rounded;
        p[0] = (uint8_t)(u & 0xFFu);
        p[1] = (uint8_t)((u >> 8) & 0xFFu);
        p[2] = (uint8_t)((u >> 16) & 0xFFu);
        p[3] = (uint8_t)((u >> 24) & 0xFFu);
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

    if (!r || !out_buf || !in_frames_consumed || !out_frames_written) {
        return -1;
    }
    if (in_frames > 0 && !in_buf) {
        return -1;
    }
    if (r->channels == 0 || r->channels > 8 ||
        (r->subslot_size != 2 && r->subslot_size != 3 && r->subslot_size != 4) ||
        r->in_rate == 0 || r->out_rate == 0) {
        return -1;
    }

    size_t bytes_per_frame = (size_t)r->channels * (size_t)r->subslot_size;

    /* Bit-perfect pass-through if rates match */
    if (r->in_rate == r->out_rate) {
        size_t n = (in_frames < max_out_frames) ? in_frames : max_out_frames;
        if (n > 0) {
            memcpy(out_buf, in_buf, n * bytes_per_frame);
        }
        *in_frames_consumed = n;
        *out_frames_written = n;
        return 0;
    }

    if (r->phase_step == 0 || r->phase_step > (UINT64_MAX - 0xFFFFFFFFULL)) {
        return -1;
    }

    if (in_frames == 0 && r->phase_accum >= (1ULL << 32)) {
        *in_frames_consumed = 0;
        *out_frames_written = 0;
        return 0;
    }

    size_t consumed = 0;
    size_t out_count = 0;

    while (out_count < max_out_frames) {
        /* Advance input history buffer until phase_accum is in [0, 1) */
        while ((r->phase_accum >> 32) >= 1ULL) {
            if (consumed >= in_frames) {
                goto done;
            }
            const uint8_t *in_frame = in_buf + consumed * bytes_per_frame;
            for (uint8_t c = 0; c < r->channels; ++c) {
                int32_t s = decode_sample(in_frame + c * r->subslot_size, r->subslot_size);
                r->history[r->hist_pos][c] = s;
            }
            r->hist_pos = (r->hist_pos + 1) % RESAMPLER_TAPS;
            consumed++;
            r->phase_accum -= (1ULL << 32);
        }

        uint32_t frac = (uint32_t)(r->phase_accum & 0xFFFFFFFFULL);
        /* Round to nearest polyphase index (index 64 represents exact frac = 1.0) */
        uint32_t phase = (uint32_t)(((uint64_t)frac + (1ULL << 25)) >> 26);
        if (phase > RESAMPLER_PHASES) phase = RESAMPLER_PHASES;
        const float *coeffs = r->sinc_table[phase];

        uint8_t *out_frame_ptr = out_buf + out_count * bytes_per_frame;
        for (uint8_t c = 0; c < r->channels; ++c) {
            double accum = 0.0;
            size_t idx = r->hist_pos;
            for (int k = 0; k < RESAMPLER_TAPS; ++k) {
                accum += (double)r->history[idx][c] * (double)coeffs[k];
                if (++idx == RESAMPLER_TAPS) idx = 0;
            }
            encode_sample(out_frame_ptr + c * r->subslot_size, r->subslot_size, accum);
        }

        r->phase_accum += r->phase_step;
        out_count++;
    }

done:
    *in_frames_consumed = consumed;
    *out_frames_written = out_count;
    return 0;
}

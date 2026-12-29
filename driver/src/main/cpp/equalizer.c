#include "equalizer.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Standard Q factor for 1-octave band equalizer */
#define EQ_Q 1.41421356

static void set_passthrough_biquad(biquad_filter_t *f) {
    f->b0 = 1.0;
    f->b1 = 0.0;
    f->b2 = 0.0;
    f->a1 = 0.0;
    f->a2 = 0.0;
}

static void normalize_biquad(biquad_filter_t *f, double b0, double b1, double b2, double a0, double a1, double a2) {
    if (!isfinite(a0) || fabs(a0) < 1e-18 ||
        !isfinite(b0) || !isfinite(b1) || !isfinite(b2) ||
        !isfinite(a1) || !isfinite(a2)) {
        set_passthrough_biquad(f);
        return;
    }
    f->b0 = b0 / a0;
    f->b1 = b1 / a0;
    f->b2 = b2 / a0;
    f->a1 = a1 / a0;
    f->a2 = a2 / a0;
}

static void calculate_biquad_peaking(biquad_filter_t *f, double f0, double fs, double gain_db) {
    if (!isfinite(fs) || fs <= 0.0) fs = 48000.0;
    if (!isfinite(f0) || !isfinite(gain_db)) {
        set_passthrough_biquad(f);
        return;
    }

    /* If gain is virtually 0 dB, make filter a clean passthrough */
    if (fabs(gain_db) < 0.01) {
        set_passthrough_biquad(f);
        return;
    }

    if (f0 < 10.0) f0 = 10.0;
    if (f0 >= fs * 0.49) f0 = fs * 0.49;

    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * f0 / fs;
    double cos_w0 = cos(w0);
    double sin_w0 = sin(w0);
    double alpha = sin_w0 / (2.0 * EQ_Q);

    double b0 = 1.0 + alpha * A;
    double b1 = -2.0 * cos_w0;
    double b2 = 1.0 - alpha * A;
    double a0 = 1.0 + alpha / A;
    double a1 = -2.0 * cos_w0;
    double a2 = 1.0 - alpha / A;

    normalize_biquad(f, b0, b1, b2, a0, a1, a2);
}

/* High-pass cutoff with dB gain: <= -23.5 dB = 2nd-order Butterworth HPF, else RBJ Low-Shelf */
static void calculate_biquad_highpass_shelf(biquad_filter_t *f, double f0, double fs, double gain_db) {
    if (!isfinite(fs) || fs <= 0.0) fs = 48000.0;
    if (!isfinite(f0) || !isfinite(gain_db)) {
        set_passthrough_biquad(f);
        return;
    }
    if (f0 < 10.0) f0 = 10.0;
    if (f0 >= fs * 0.49) f0 = fs * 0.49;

    if (fabs(gain_db) < 0.01) {
        set_passthrough_biquad(f);
        return;
    }

    double w0 = 2.0 * M_PI * f0 / fs;
    double cos_w0 = cos(w0);
    double sin_w0 = sin(w0);

    if (gain_db <= -23.5) {
        double alpha = sin_w0 / (2.0 * 0.70710678);
        double b0 = (1.0 + cos_w0) * 0.5;
        double b1 = -(1.0 + cos_w0);
        double b2 = (1.0 + cos_w0) * 0.5;
        double a0 = 1.0 + alpha;
        double a1 = -2.0 * cos_w0;
        double a2 = 1.0 - alpha;
        normalize_biquad(f, b0, b1, b2, a0, a1, a2);
        return;
    }

    double A = pow(10.0, gain_db / 40.0);
    double alpha = sin_w0 * 0.5 * sqrt(2.0);
    double two_sqrt_A_alpha = 2.0 * sqrt(A) * alpha;

    double b0 = A * ((A + 1.0) - (A - 1.0) * cos_w0 + two_sqrt_A_alpha);
    double b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cos_w0);
    double b2 = A * ((A + 1.0) - (A - 1.0) * cos_w0 - two_sqrt_A_alpha);
    double a0 = (A + 1.0) + (A - 1.0) * cos_w0 + two_sqrt_A_alpha;
    double a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cos_w0);
    double a2 = (A + 1.0) + (A - 1.0) * cos_w0 - two_sqrt_A_alpha;

    normalize_biquad(f, b0, b1, b2, a0, a1, a2);
}

/* Low-pass cutoff with dB gain: <= -23.5 dB = 2nd-order Butterworth LPF, else RBJ High-Shelf */
static void calculate_biquad_lowpass_shelf(biquad_filter_t *f, double f0, double fs, double gain_db) {
    if (!isfinite(fs) || fs <= 0.0) fs = 48000.0;
    if (!isfinite(f0) || !isfinite(gain_db)) {
        set_passthrough_biquad(f);
        return;
    }
    if (f0 < 100.0) f0 = 100.0;
    if (f0 >= fs * 0.49) {
        if (gain_db <= -23.5) {
            set_passthrough_biquad(f);
            return;
        }
        f0 = fs * 0.49;
    }

    if (fabs(gain_db) < 0.01) {
        set_passthrough_biquad(f);
        return;
    }

    double w0 = 2.0 * M_PI * f0 / fs;
    double cos_w0 = cos(w0);
    double sin_w0 = sin(w0);

    if (gain_db <= -23.5) {
        double alpha = sin_w0 / (2.0 * 0.70710678);
        double b0 = (1.0 - cos_w0) * 0.5;
        double b1 = 1.0 - cos_w0;
        double b2 = (1.0 - cos_w0) * 0.5;
        double a0 = 1.0 + alpha;
        double a1 = -2.0 * cos_w0;
        double a2 = 1.0 - alpha;
        normalize_biquad(f, b0, b1, b2, a0, a1, a2);
        return;
    }

    double A = pow(10.0, gain_db / 40.0);
    double alpha = sin_w0 * 0.5 * sqrt(2.0);
    double two_sqrt_A_alpha = 2.0 * sqrt(A) * alpha;

    double b0 = A * ((A + 1.0) + (A - 1.0) * cos_w0 + two_sqrt_A_alpha);
    double b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cos_w0);
    double b2 = A * ((A + 1.0) + (A - 1.0) * cos_w0 - two_sqrt_A_alpha);
    double a0 = (A + 1.0) - (A - 1.0) * cos_w0 + two_sqrt_A_alpha;
    double a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cos_w0);
    double a2 = (A + 1.0) - (A - 1.0) * cos_w0 - two_sqrt_A_alpha;

    normalize_biquad(f, b0, b1, b2, a0, a1, a2);
}

static void calculate_peq_biquad(peq_band_t *band, double fs) {
    if (!band) return;
    if (!band->enabled || band->type < PEQ_TYPE_PEAKING || band->type > PEQ_TYPE_HIGH_PASS) {
        set_passthrough_biquad(&band->filter);
        return;
    }
    if (!isfinite(fs) || fs <= 0.0) fs = 48000.0;

    double f0 = (double)band->freq_hz;
    double q = (double)band->q_factor;
    double gain_db = (double)band->gain_db;
    if (!isfinite(f0) || !isfinite(q) || !isfinite(gain_db)) {
        set_passthrough_biquad(&band->filter);
        return;
    }

    if (f0 < 10.0) f0 = 10.0;
    if (f0 >= fs * 0.49) f0 = fs * 0.49;

    if (q < 0.1) q = 0.1;
    if (q > 24.0) q = 24.0;

    if (band->type <= PEQ_TYPE_HIGH_SHELF && fabs(gain_db) < 0.01) {
        set_passthrough_biquad(&band->filter);
        return;
    }

    double w0 = 2.0 * M_PI * f0 / fs;
    double cos_w0 = cos(w0);
    double sin_w0 = sin(w0);
    double b0 = 1.0, b1 = 0.0, b2 = 0.0, a0 = 1.0, a1 = 0.0, a2 = 0.0;

    if (band->type == PEQ_TYPE_LOW_PASS) {
        double alpha = sin_w0 / (2.0 * q);
        b0 = (1.0 - cos_w0) * 0.5;
        b1 = 1.0 - cos_w0;
        b2 = (1.0 - cos_w0) * 0.5;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cos_w0;
        a2 = 1.0 - alpha;
    } else if (band->type == PEQ_TYPE_HIGH_PASS) {
        double alpha = sin_w0 / (2.0 * q);
        b0 = (1.0 + cos_w0) * 0.5;
        b1 = -(1.0 + cos_w0);
        b2 = (1.0 + cos_w0) * 0.5;
        a0 = 1.0 + alpha;
        a1 = -2.0 * cos_w0;
        a2 = 1.0 - alpha;
    } else if (band->type == PEQ_TYPE_LOW_SHELF) {
        double A = pow(10.0, gain_db / 40.0);
        double alpha = sin_w0 / (2.0 * q);
        double two_sqrt_A_alpha = 2.0 * sqrt(A) * alpha;
        b0 = A * ((A + 1.0) - (A - 1.0) * cos_w0 + two_sqrt_A_alpha);
        b1 = 2.0 * A * ((A - 1.0) - (A + 1.0) * cos_w0);
        b2 = A * ((A + 1.0) - (A - 1.0) * cos_w0 - two_sqrt_A_alpha);
        a0 = (A + 1.0) + (A - 1.0) * cos_w0 + two_sqrt_A_alpha;
        a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cos_w0);
        a2 = (A + 1.0) + (A - 1.0) * cos_w0 - two_sqrt_A_alpha;
    } else if (band->type == PEQ_TYPE_HIGH_SHELF) {
        double A = pow(10.0, gain_db / 40.0);
        double alpha = sin_w0 / (2.0 * q);
        double two_sqrt_A_alpha = 2.0 * sqrt(A) * alpha;
        b0 = A * ((A + 1.0) + (A - 1.0) * cos_w0 + two_sqrt_A_alpha);
        b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cos_w0);
        b2 = A * ((A + 1.0) + (A - 1.0) * cos_w0 - two_sqrt_A_alpha);
        a0 = (A + 1.0) - (A - 1.0) * cos_w0 + two_sqrt_A_alpha;
        a1 = 2.0 * ((A - 1.0) - (A + 1.0) * cos_w0);
        a2 = (A + 1.0) - (A - 1.0) * cos_w0 - two_sqrt_A_alpha;
    } else {
        double A = pow(10.0, gain_db / 40.0);
        double alpha = sin_w0 / (2.0 * q);
        b0 = 1.0 + alpha * A;
        b1 = -2.0 * cos_w0;
        b2 = 1.0 - alpha * A;
        a0 = 1.0 + alpha / A;
        a1 = -2.0 * cos_w0;
        a2 = 1.0 - alpha / A;
    }

    normalize_biquad(&band->filter, b0, b1, b2, a0, a1, a2);
}

static void update_balance_gains(equalizer_t *eq) {
    float bal = eq->channel_balance;
    if (!isfinite(bal)) bal = 0.0f;
    if (bal < -1.0f) bal = -1.0f;
    if (bal > 1.0f) bal = 1.0f;
    eq->channel_balance = bal;

    /* Linear attenuation panning curve (one channel attenuated, opposite kept at unity) */
    if (bal <= 0.0f) {
        eq->balance_gain_l = 1.0;
        eq->balance_gain_r = 1.0 + (double)bal;
    } else {
        eq->balance_gain_l = 1.0 - (double)bal;
        eq->balance_gain_r = 1.0;
    }
}

void equalizer_init(equalizer_t *eq, uint32_t sample_rate) {
    if (!eq) return;
    memset(eq, 0, sizeof(equalizer_t));
    eq->enabled = false;
    eq->sample_rate = sample_rate > 0 ? sample_rate : 48000;
    eq->preamp_db = 0.0f;
    eq->preamp_gain = 1.0;
    eq->channel_balance = 0.0f;
    eq->balance_gain_l = 1.0;
    eq->balance_gain_r = 1.0;

    eq->cutoff_enabled = false;
    eq->highpass_freq_hz = 30.0f;
    eq->highpass_gain_db = 0.0f;
    eq->lowpass_freq_hz = 16000.0f;
    eq->lowpass_gain_db = 0.0f;
    set_passthrough_biquad(&eq->hp_filter);
    set_passthrough_biquad(&eq->lp_filter);

    for (int i = 0; i < EQ_NUM_BANDS; i++) {
        eq->band_gains[i] = 0.0f;
        calculate_biquad_peaking(&eq->filters[i], EQ_BAND_FREQS[i], (double)eq->sample_rate, 0.0);
    }
    eq->peq_enabled = false;
    eq->peq_preamp_db = 0.0f;
    eq->peq_preamp_gain = 1.0;
    eq->peq_count = 0;
    for (int i = 0; i < PEQ_MAX_BANDS; i++) {
        eq->peq_bands[i].enabled = false;
        eq->peq_bands[i].q_factor = 1.414f;
        set_passthrough_biquad(&eq->peq_bands[i].filter);
    }
    eq->replay_gain_enabled = false;
    eq->replay_gain_db = 0.0f;
    eq->replay_gain_linear = 1.0;
}

void equalizer_set_sample_rate(equalizer_t *eq, uint32_t sample_rate) {
    if (!eq || sample_rate == 0) return;
    if (eq->sample_rate == sample_rate) return;

    eq->sample_rate = sample_rate;
    for (int i = 0; i < EQ_NUM_BANDS; i++) {
        calculate_biquad_peaking(&eq->filters[i], EQ_BAND_FREQS[i], (double)sample_rate, (double)eq->band_gains[i]);
    }
    if (eq->peq_enabled) {
        for (int i = 0; i < eq->peq_count && i < PEQ_MAX_BANDS; i++) {
            calculate_peq_biquad(&eq->peq_bands[i], (double)sample_rate);
        }
    }
    if (eq->cutoff_enabled) {
        calculate_biquad_highpass_shelf(&eq->hp_filter, (double)eq->highpass_freq_hz, (double)sample_rate, (double)eq->highpass_gain_db);
        calculate_biquad_lowpass_shelf(&eq->lp_filter, (double)eq->lowpass_freq_hz, (double)sample_rate, (double)eq->lowpass_gain_db);
    }
    equalizer_reset(eq);
}

void equalizer_set_enabled(equalizer_t *eq, bool enabled) {
    if (!eq) return;
    if (!eq->enabled && enabled) {
        equalizer_reset(eq);
    }
    eq->enabled = enabled;
}

void equalizer_set_preamp(equalizer_t *eq, float preamp_db) {
    if (!eq || !isfinite(preamp_db)) return;
    if (preamp_db < -12.0f) preamp_db = -12.0f;
    if (preamp_db > 6.0f) preamp_db = 6.0f;
    eq->preamp_db = preamp_db;
    eq->preamp_gain = pow(10.0, (double)preamp_db / 20.0);
}

void equalizer_set_band_gain(equalizer_t *eq, int band_index, float gain_db) {
    if (!eq || band_index < 0 || band_index >= EQ_NUM_BANDS || !isfinite(gain_db)) return;
    if (gain_db < -12.0f) gain_db = -12.0f;
    if (gain_db > 12.0f) gain_db = 12.0f;

    eq->band_gains[band_index] = gain_db;
    calculate_biquad_peaking(&eq->filters[band_index], EQ_BAND_FREQS[band_index], (double)eq->sample_rate, (double)gain_db);
}

void equalizer_set_all_bands(equalizer_t *eq, float preamp_db, const float *band_gains) {
    if (!eq || !band_gains || !isfinite(preamp_db)) return;
    for (int i = 0; i < EQ_NUM_BANDS; i++) {
        if (!isfinite(band_gains[i])) return;
    }
    equalizer_set_preamp(eq, preamp_db);
    for (int i = 0; i < EQ_NUM_BANDS; i++) {
        equalizer_set_band_gain(eq, i, band_gains[i]);
    }
}

void equalizer_set_cutoff_filter(equalizer_t *eq, bool enabled, float hp_freq_hz, float hp_gain_db, float lp_freq_hz, float lp_gain_db) {
    if (!eq) return;
    if (!isfinite(hp_freq_hz) || !isfinite(hp_gain_db) ||
        !isfinite(lp_freq_hz) || !isfinite(lp_gain_db)) {
        if (!enabled) {
            eq->cutoff_enabled = false;
            set_passthrough_biquad(&eq->hp_filter);
            set_passthrough_biquad(&eq->lp_filter);
        }
        return;
    }
    if (hp_freq_hz < 10.0f) hp_freq_hz = 10.0f;
    if (hp_freq_hz > 2000.0f) hp_freq_hz = 2000.0f;
    if (hp_gain_db < -24.0f) hp_gain_db = -24.0f;
    if (hp_gain_db > 12.0f) hp_gain_db = 12.0f;
    if (lp_freq_hz < 500.0f) lp_freq_hz = 500.0f;
    if (lp_freq_hz > 22000.0f) lp_freq_hz = 22000.0f;
    if (lp_gain_db < -24.0f) lp_gain_db = -24.0f;
    if (lp_gain_db > 12.0f) lp_gain_db = 12.0f;

    bool enabling = (!eq->cutoff_enabled && enabled);
    eq->cutoff_enabled = enabled;
    eq->highpass_freq_hz = hp_freq_hz;
    eq->highpass_gain_db = hp_gain_db;
    eq->lowpass_freq_hz = lp_freq_hz;
    eq->lowpass_gain_db = lp_gain_db;

    if (enabled) {
        calculate_biquad_highpass_shelf(&eq->hp_filter, (double)hp_freq_hz, (double)eq->sample_rate, (double)hp_gain_db);
        calculate_biquad_lowpass_shelf(&eq->lp_filter, (double)lp_freq_hz, (double)eq->sample_rate, (double)lp_gain_db);
        if (enabling) {
            eq->hp_filter.s1_l = eq->hp_filter.s2_l = eq->hp_filter.s1_r = eq->hp_filter.s2_r = 0.0;
            eq->lp_filter.s1_l = eq->lp_filter.s2_l = eq->lp_filter.s1_r = eq->lp_filter.s2_r = 0.0;
        }
    } else {
        set_passthrough_biquad(&eq->hp_filter);
        set_passthrough_biquad(&eq->lp_filter);
    }
}

void equalizer_set_channel_balance(equalizer_t *eq, float balance) {
    if (!eq || !isfinite(balance)) return;
    if (balance < -1.0f) balance = -1.0f;
    if (balance > 1.0f) balance = 1.0f;
    eq->channel_balance = balance;
    update_balance_gains(eq);
}

void equalizer_set_replay_gain(equalizer_t *eq, bool enabled, float gain_db) {
    if (!eq) return;
    if (!isfinite(gain_db)) {
        if (!enabled) {
            eq->replay_gain_enabled = false;
            eq->replay_gain_linear = 1.0;
        }
        return;
    }
    if (gain_db < -24.0f) gain_db = -24.0f;
    if (gain_db > 12.0f) gain_db = 12.0f;
    eq->replay_gain_enabled = enabled;
    eq->replay_gain_db = gain_db;
    eq->replay_gain_linear = enabled ? pow(10.0, (double)gain_db / 20.0) : 1.0;
}

void equalizer_set_parametric_eq(
    equalizer_t *eq,
    bool enabled,
    float preamp_db,
    int count,
    const int *types,
    const float *freqs_hz,
    const float *gains_db,
    const float *q_factors
) {
    if (!eq) return;
    if (!isfinite(preamp_db)) {
        if (!enabled) {
            eq->peq_enabled = false;
            eq->peq_count = 0;
            for (int i = 0; i < PEQ_MAX_BANDS; i++) {
                eq->peq_bands[i].enabled = false;
                set_passthrough_biquad(&eq->peq_bands[i].filter);
            }
        }
        return;
    }
    if (preamp_db < -18.0f) preamp_db = -18.0f;
    if (preamp_db > 12.0f) preamp_db = 12.0f;

    bool enabling = (!eq->peq_enabled && enabled);
    eq->peq_enabled = enabled;
    eq->peq_preamp_db = preamp_db;
    eq->peq_preamp_gain = pow(10.0, (double)preamp_db / 20.0);
    if (count < 0) count = 0;
    if (count > PEQ_MAX_BANDS) count = PEQ_MAX_BANDS;
    eq->peq_count = count;

    for (int i = 0; i < PEQ_MAX_BANDS; i++) {
        peq_band_t *b = &eq->peq_bands[i];
        if (i < count && types && freqs_hz && gains_db && q_factors &&
            types[i] >= PEQ_TYPE_PEAKING && types[i] <= PEQ_TYPE_HIGH_PASS &&
            isfinite(freqs_hz[i]) && isfinite(gains_db[i]) && isfinite(q_factors[i])) {
            float freq = freqs_hz[i];
            if (freq < 10.0f) freq = 10.0f;
            if (freq > 192000.0f) freq = 192000.0f;
            float gdb = gains_db[i];
            if (gdb < -18.0f) gdb = -18.0f;
            if (gdb > 18.0f) gdb = 18.0f;
            float q = q_factors[i];
            if (q < 0.1f) q = 0.1f;
            if (q > 24.0f) q = 24.0f;
            b->enabled = true;
            b->type = types[i];
            b->freq_hz = freq;
            b->gain_db = gdb;
            b->q_factor = q;
            calculate_peq_biquad(b, (double)eq->sample_rate);
        } else {
            b->enabled = false;
            set_passthrough_biquad(&b->filter);
        }
        if (enabling) {
            b->filter.s1_l = b->filter.s2_l = b->filter.s1_r = b->filter.s2_r = 0.0;
        }
    }
}

void equalizer_reset(equalizer_t *eq) {
    if (!eq) return;
    for (int i = 0; i < EQ_NUM_BANDS; i++) {
        eq->filters[i].s1_l = 0.0;
        eq->filters[i].s2_l = 0.0;
        eq->filters[i].s1_r = 0.0;
        eq->filters[i].s2_r = 0.0;
    }
    for (int i = 0; i < PEQ_MAX_BANDS; i++) {
        eq->peq_bands[i].filter.s1_l = 0.0;
        eq->peq_bands[i].filter.s2_l = 0.0;
        eq->peq_bands[i].filter.s1_r = 0.0;
        eq->peq_bands[i].filter.s2_r = 0.0;
    }
    eq->hp_filter.s1_l = 0.0;
    eq->hp_filter.s2_l = 0.0;
    eq->hp_filter.s1_r = 0.0;
    eq->hp_filter.s2_r = 0.0;
    eq->lp_filter.s1_l = 0.0;
    eq->lp_filter.s2_l = 0.0;
    eq->lp_filter.s1_r = 0.0;
    eq->lp_filter.s2_r = 0.0;
}

static inline double process_biquad(biquad_filter_t *f, double in, double *s1, double *s2) {
    double out = f->b0 * in + *s1;
    double ns1 = f->b1 * in - f->a1 * out + *s2;
    double ns2 = f->b2 * in - f->a2 * out;

    if (!isfinite(out) || !isfinite(ns1) || !isfinite(ns2)) {
        *s1 = 0.0;
        *s2 = 0.0;
        return isfinite(in) ? in : 0.0;
    }

    *s1 = (fabs(ns1) < 1e-24) ? 0.0 : ns1;
    *s2 = (fabs(ns2) < 1e-24) ? 0.0 : ns2;
    return out;
}

static inline int64_t soft_clip_round(double x, double max_val) {
    if (!isfinite(x)) return 0;
    if (x > max_val) x = max_val;
    if (x < -max_val) x = -max_val;
    int64_t r = (int64_t)llround(x);
    int64_t imax = (int64_t)max_val;
    if (r > imax) return imax;
    if (r < -imax) return -imax;
    return r;
}

static inline bool eq_needs_processing(const equalizer_t *eq) {
    return eq->enabled || eq->peq_enabled || eq->cutoff_enabled ||
           eq->replay_gain_enabled || (eq->channel_balance != 0.0f);
}

static inline void eq_compute_pre_gains(const equalizer_t *eq, double *pre_l, double *pre_r) {
    double rg = eq->replay_gain_enabled ? eq->replay_gain_linear : 1.0;
    double eq_pre = eq->enabled ? eq->preamp_gain : 1.0;
    double peq_pre = eq->peq_enabled ? eq->peq_preamp_gain : 1.0;
    double base = rg * eq_pre * peq_pre;
    *pre_l = base * eq->balance_gain_l;
    *pre_r = base * eq->balance_gain_r;
}

static inline void eq_apply_filters_sample(equalizer_t *eq, double *l, double *r) {
    if (eq->enabled) {
        for (int b = 0; b < EQ_NUM_BANDS; b++) {
            biquad_filter_t *f = &eq->filters[b];
            *l = process_biquad(f, *l, &f->s1_l, &f->s2_l);
            *r = process_biquad(f, *r, &f->s1_r, &f->s2_r);
        }
    }
    if (eq->peq_enabled) {
        for (int b = 0; b < eq->peq_count && b < PEQ_MAX_BANDS; b++) {
            peq_band_t *pb = &eq->peq_bands[b];
            if (!pb->enabled) continue;
            *l = process_biquad(&pb->filter, *l, &pb->filter.s1_l, &pb->filter.s2_l);
            *r = process_biquad(&pb->filter, *r, &pb->filter.s1_r, &pb->filter.s2_r);
        }
    }
    if (eq->cutoff_enabled) {
        *l = process_biquad(&eq->hp_filter, *l, &eq->hp_filter.s1_l, &eq->hp_filter.s2_l);
        *r = process_biquad(&eq->hp_filter, *r, &eq->hp_filter.s1_r, &eq->hp_filter.s2_r);
        *l = process_biquad(&eq->lp_filter, *l, &eq->lp_filter.s1_l, &eq->lp_filter.s2_l);
        *r = process_biquad(&eq->lp_filter, *r, &eq->lp_filter.s1_r, &eq->lp_filter.s2_r);
    }
}

void equalizer_process_16bit(equalizer_t *eq, int16_t *samples, size_t num_frames) {
    if (!eq || !samples || num_frames == 0 || !eq_needs_processing(eq)) return;

    double pre_l, pre_r;
    eq_compute_pre_gains(eq, &pre_l, &pre_r);

    for (size_t i = 0; i < num_frames; i++) {
        double l = (double)samples[i * 2 + 0] * pre_l;
        double r = (double)samples[i * 2 + 1] * pre_r;
        eq_apply_filters_sample(eq, &l, &r);
        samples[i * 2 + 0] = (int16_t)soft_clip_round(l, 32767.0);
        samples[i * 2 + 1] = (int16_t)soft_clip_round(r, 32767.0);
    }
}

void equalizer_process_24bit(equalizer_t *eq, uint8_t *samples, size_t num_frames) {
    if (!eq || !samples || num_frames == 0 || !eq_needs_processing(eq)) return;

    double pre_l, pre_r;
    eq_compute_pre_gains(eq, &pre_l, &pre_r);

    for (size_t i = 0; i < num_frames; i++) {
        size_t offset_l = i * 6;
        size_t offset_r = i * 6 + 3;

        uint32_t ul = (uint32_t)samples[offset_l] |
                      ((uint32_t)samples[offset_l + 1] << 8) |
                      ((uint32_t)samples[offset_l + 2] << 16);
        if (ul & 0x800000u) ul |= 0xFF000000u;

        uint32_t ur = (uint32_t)samples[offset_r] |
                      ((uint32_t)samples[offset_r + 1] << 8) |
                      ((uint32_t)samples[offset_r + 2] << 16);
        if (ur & 0x800000u) ur |= 0xFF000000u;

        double l = (double)(int32_t)ul * pre_l;
        double r = (double)(int32_t)ur * pre_r;
        eq_apply_filters_sample(eq, &l, &r);

        uint32_t out_l = (uint32_t)(int32_t)soft_clip_round(l, 8388607.0);
        uint32_t out_r = (uint32_t)(int32_t)soft_clip_round(r, 8388607.0);

        samples[offset_l + 0] = (uint8_t)(out_l & 0xFFu);
        samples[offset_l + 1] = (uint8_t)((out_l >> 8) & 0xFFu);
        samples[offset_l + 2] = (uint8_t)((out_l >> 16) & 0xFFu);

        samples[offset_r + 0] = (uint8_t)(out_r & 0xFFu);
        samples[offset_r + 1] = (uint8_t)((out_r >> 8) & 0xFFu);
        samples[offset_r + 2] = (uint8_t)((out_r >> 16) & 0xFFu);
    }
}

void equalizer_process_32bit(equalizer_t *eq, int32_t *samples, size_t num_frames) {
    if (!eq || !samples || num_frames == 0 || !eq_needs_processing(eq)) return;

    double pre_l, pre_r;
    eq_compute_pre_gains(eq, &pre_l, &pre_r);

    for (size_t i = 0; i < num_frames; i++) {
        double l = (double)samples[i * 2 + 0] * pre_l;
        double r = (double)samples[i * 2 + 1] * pre_r;
        eq_apply_filters_sample(eq, &l, &r);
        samples[i * 2 + 0] = (int32_t)soft_clip_round(l, 2147483647.0);
        samples[i * 2 + 1] = (int32_t)soft_clip_round(r, 2147483647.0);
    }
}

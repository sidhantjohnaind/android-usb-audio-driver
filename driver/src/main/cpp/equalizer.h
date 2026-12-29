#ifndef EQUALIZER_H
#define EQUALIZER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define EQ_NUM_BANDS 10
#define PEQ_MAX_BANDS 16

typedef enum {
    PEQ_TYPE_PEAKING    = 0,
    PEQ_TYPE_LOW_SHELF  = 1,
    PEQ_TYPE_HIGH_SHELF = 2,
    PEQ_TYPE_LOW_PASS   = 3,
    PEQ_TYPE_HIGH_PASS  = 4
} peq_filter_type_t;

/* 10-band standard audiophile center frequencies (Hz) */
static const double EQ_BAND_FREQS[EQ_NUM_BANDS] = {
    31.0, 62.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0
};

/* Biquad filter state for Direct Form II Transposed */
typedef struct {
    double b0, b1, b2;
    double a1, a2;
    double s1_l, s2_l; /* State history for Left channel */
    double s1_r, s2_r; /* State history for Right channel */
} biquad_filter_t;

typedef struct {
    bool enabled;
    int type;
    float freq_hz;
    float gain_db;
    float q_factor;
    biquad_filter_t filter;
} peq_band_t;

typedef struct {
    bool enabled;
    uint32_t sample_rate;
    float preamp_db;
    double preamp_gain;
    float band_gains[EQ_NUM_BANDS];
    biquad_filter_t filters[EQ_NUM_BANDS];
    bool cutoff_enabled;
    float highpass_freq_hz;
    float highpass_gain_db;
    float lowpass_freq_hz;
    float lowpass_gain_db;
    biquad_filter_t hp_filter;
    biquad_filter_t lp_filter;
    float channel_balance; /* -1.0 (Full Left) to +1.0 (Full Right), 0.0 = Center */
    double balance_gain_l;
    double balance_gain_r;
    /* Parametric EQ (up to 16 bands, arbitrary Freq / Q / Type) */
    bool peq_enabled;
    float peq_preamp_db;
    double peq_preamp_gain;
    int peq_count;
    peq_band_t peq_bands[PEQ_MAX_BANDS];
    /* ReplayGain / loudness normalization */
    bool replay_gain_enabled;
    float replay_gain_db;
    double replay_gain_linear;
} equalizer_t;

void equalizer_init(equalizer_t *eq, uint32_t sample_rate);
void equalizer_set_sample_rate(equalizer_t *eq, uint32_t sample_rate);
void equalizer_set_enabled(equalizer_t *eq, bool enabled);
void equalizer_set_preamp(equalizer_t *eq, float preamp_db);
void equalizer_set_band_gain(equalizer_t *eq, int band_index, float gain_db);
void equalizer_set_all_bands(equalizer_t *eq, float preamp_db, const float *band_gains);
void equalizer_set_cutoff_filter(equalizer_t *eq, bool enabled, float hp_freq_hz, float hp_gain_db, float lp_freq_hz, float lp_gain_db);
void equalizer_set_channel_balance(equalizer_t *eq, float balance);
void equalizer_set_replay_gain(equalizer_t *eq, bool enabled, float gain_db);
void equalizer_set_parametric_eq(
    equalizer_t *eq,
    bool enabled,
    float preamp_db,
    int count,
    const int *types,
    const float *freqs_hz,
    const float *gains_db,
    const float *q_factors
);
void equalizer_reset(equalizer_t *eq);

/* In-place sample processing for interleaved stereo PCM */
void equalizer_process_16bit(equalizer_t *eq, int16_t *samples, size_t num_frames);
void equalizer_process_24bit(equalizer_t *eq, uint8_t *samples, size_t num_frames);
void equalizer_process_32bit(equalizer_t *eq, int32_t *samples, size_t num_frames);

#endif /* EQUALIZER_H */

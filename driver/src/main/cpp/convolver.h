#ifndef CONVOLVER_H
#define CONVOLVER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CONVOLVER_BLOCK_SIZE 512
#define CONVOLVER_FFT_N      1024
#define CONVOLVER_MAX_PARTS  32
#define CONVOLVER_MAX_TAPS   (CONVOLVER_BLOCK_SIZE * CONVOLVER_MAX_PARTS)

typedef struct {
    bool     enabled;
    bool     has_ir;
    uint32_t sample_rate;
    uint32_t ir_sample_rate;
    float    gain_db;
    double   gain_linear;

    /* Original normalized IR stored so we can resample on sample_rate change */
    float   *raw_ir_l;
    float   *raw_ir_r;
    size_t   raw_ir_len;

    /* Partitioned frequency-domain filters */
    int      num_parts;
    int      fdl_pos;
    float   *h_re_l[CONVOLVER_MAX_PARTS];
    float   *h_im_l[CONVOLVER_MAX_PARTS];
    float   *h_re_r[CONVOLVER_MAX_PARTS];
    float   *h_im_r[CONVOLVER_MAX_PARTS];

    float   *fdl_re_l[CONVOLVER_MAX_PARTS];
    float   *fdl_im_l[CONVOLVER_MAX_PARTS];
    float   *fdl_re_r[CONVOLVER_MAX_PARTS];
    float   *fdl_im_r[CONVOLVER_MAX_PARTS];

    float    overlap_l[CONVOLVER_BLOCK_SIZE];
    float    overlap_r[CONVOLVER_BLOCK_SIZE];

    /* Persistent input FIFO and cached past-block response for exact arbitrary chunk sizes */
    float    in_l[CONVOLVER_BLOCK_SIZE];
    float    in_r[CONVOLVER_BLOCK_SIZE];
    size_t   in_pos;

    float    cur_base_l[CONVOLVER_FFT_N];
    float    cur_base_r[CONVOLVER_FFT_N];
    bool     has_cur_base;
} convolver_t;

void convolver_init(convolver_t *c, uint32_t sample_rate);
void convolver_destroy(convolver_t *c);
void convolver_reset(convolver_t *c);
void convolver_set_enabled(convolver_t *c, bool enabled);
void convolver_set_gain(convolver_t *c, float gain_db);
void convolver_set_sample_rate(convolver_t *c, uint32_t sample_rate);
int convolver_load_wav_fd(convolver_t *c, int fd, uint32_t target_sample_rate);
void convolver_clear_ir(convolver_t *c);

void convolver_process_16bit(convolver_t *c, int16_t *samples, size_t num_frames);
void convolver_process_24bit(convolver_t *c, uint8_t *samples, size_t num_frames);
void convolver_process_32bit(convolver_t *c, int32_t *samples, size_t num_frames);

#ifdef __cplusplus
}
#endif

#endif /* CONVOLVER_H */

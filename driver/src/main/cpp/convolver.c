#include "convolver.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const uint8_t WAVE_BASE_GUID[14] = {
    0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
    0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
};

typedef struct {
    int    num_parts;
    float *h_re_l[CONVOLVER_MAX_PARTS];
    float *h_im_l[CONVOLVER_MAX_PARTS];
    float *h_re_r[CONVOLVER_MAX_PARTS];
    float *h_im_r[CONVOLVER_MAX_PARTS];
    float *fdl_re_l[CONVOLVER_MAX_PARTS];
    float *fdl_im_l[CONVOLVER_MAX_PARTS];
    float *fdl_re_r[CONVOLVER_MAX_PARTS];
    float *fdl_im_r[CONVOLVER_MAX_PARTS];
} partition_set_t;

static void fft_radix2(float *re, float *im, int n, bool inverse) {
    int j = 0;
    for (int i = 1; i < n; i++) {
        int bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }

    for (int len = 2; len <= n; len <<= 1) {
        double ang = (inverse ? 2.0 : -2.0) * M_PI / (double)len;
        double wlen_re = cos(ang);
        double wlen_im = sin(ang);
        int half = len >> 1;
        for (int i = 0; i < n; i += len) {
            double w_re = 1.0;
            double w_im = 0.0;
            for (int k = 0; k < half; k++) {
                int idx0 = i + k;
                int idx1 = idx0 + half;
                double u_re = (double)re[idx0];
                double u_im = (double)im[idx0];
                double x1_re = (double)re[idx1];
                double x1_im = (double)im[idx1];
                double v_re = x1_re * w_re - x1_im * w_im;
                double v_im = x1_re * w_im + x1_im * w_re;
                re[idx0] = (float)(u_re + v_re);
                im[idx0] = (float)(u_im + v_im);
                re[idx1] = (float)(u_re - v_re);
                im[idx1] = (float)(u_im - v_im);
                double next_w_re = w_re * wlen_re - w_im * wlen_im;
                w_im = w_re * wlen_im + w_im * wlen_re;
                w_re = next_w_re;
            }
        }
    }

    if (inverse) {
        double inv_n = 1.0 / (double)n;
        for (int i = 0; i < n; i++) {
            re[i] = (float)((double)re[i] * inv_n);
            im[i] = (float)((double)im[i] * inv_n);
        }
    }
}

static void free_partition_set(partition_set_t *ps) {
    for (int p = 0; p < CONVOLVER_MAX_PARTS; p++) {
        free(ps->h_re_l[p]);   ps->h_re_l[p] = NULL;
        free(ps->h_im_l[p]);   ps->h_im_l[p] = NULL;
        free(ps->h_re_r[p]);   ps->h_re_r[p] = NULL;
        free(ps->h_im_r[p]);   ps->h_im_r[p] = NULL;
        free(ps->fdl_re_l[p]); ps->fdl_re_l[p] = NULL;
        free(ps->fdl_im_l[p]); ps->fdl_im_l[p] = NULL;
        free(ps->fdl_re_r[p]); ps->fdl_re_r[p] = NULL;
        free(ps->fdl_im_r[p]); ps->fdl_im_r[p] = NULL;
    }
    ps->num_parts = 0;
}

static void free_partitions(convolver_t *c) {
    for (int p = 0; p < CONVOLVER_MAX_PARTS; p++) {
        free(c->h_re_l[p]);   c->h_re_l[p] = NULL;
        free(c->h_im_l[p]);   c->h_im_l[p] = NULL;
        free(c->h_re_r[p]);   c->h_re_r[p] = NULL;
        free(c->h_im_r[p]);   c->h_im_r[p] = NULL;
        free(c->fdl_re_l[p]); c->fdl_re_l[p] = NULL;
        free(c->fdl_im_l[p]); c->fdl_im_l[p] = NULL;
        free(c->fdl_re_r[p]); c->fdl_re_r[p] = NULL;
        free(c->fdl_im_r[p]); c->fdl_im_r[p] = NULL;
    }
    c->num_parts = 0;
    c->fdl_pos = 0;
    c->in_pos = 0;
    c->has_cur_base = false;
    memset(c->overlap_l, 0, sizeof(c->overlap_l));
    memset(c->overlap_r, 0, sizeof(c->overlap_r));
    memset(c->in_l, 0, sizeof(c->in_l));
    memset(c->in_r, 0, sizeof(c->in_r));
    memset(c->cur_base_l, 0, sizeof(c->cur_base_l));
    memset(c->cur_base_r, 0, sizeof(c->cur_base_r));
}

static void commit_partition_set(convolver_t *c, const partition_set_t *ps) {
    free_partitions(c);
    for (int p = 0; p < ps->num_parts; p++) {
        c->h_re_l[p]   = ps->h_re_l[p];
        c->h_im_l[p]   = ps->h_im_l[p];
        c->h_re_r[p]   = ps->h_re_r[p];
        c->h_im_r[p]   = ps->h_im_r[p];
        c->fdl_re_l[p] = ps->fdl_re_l[p];
        c->fdl_im_l[p] = ps->fdl_im_l[p];
        c->fdl_re_r[p] = ps->fdl_re_r[p];
        c->fdl_im_r[p] = ps->fdl_im_r[p];
    }
    c->num_parts = ps->num_parts;
    c->fdl_pos = 0;
    c->in_pos = 0;
    c->has_cur_base = false;
}

static int apply_downsample_lpf(
    const float *in_l, const float *in_r, size_t len,
    double fc_cycles_per_sample,
    float **out_l, float **out_r) {

    const int taps = 63;
    const int half = taps / 2;
    double h[63];
    double sum = 0.0;
    for (int k = 0; k < taps; k++) {
        double x = (double)(k - half);
        double sinc = (fabs(x) < 1e-9) ? 1.0 : (sin(2.0 * M_PI * fc_cycles_per_sample * x) / (2.0 * M_PI * fc_cycles_per_sample * x));
        double w_pos = (double)k / (double)(taps - 1);
        double win = 0.42 - 0.5 * cos(2.0 * M_PI * w_pos) + 0.08 * cos(4.0 * M_PI * w_pos);
        h[k] = sinc * win;
        sum += h[k];
    }
    if (fabs(sum) > 1e-12) {
        for (int k = 0; k < taps; k++) h[k] /= sum;
    }

    float *fl = (float*)calloc(len, sizeof(float));
    float *fr = (float*)calloc(len, sizeof(float));
    if (!fl || !fr) {
        free(fl);
        free(fr);
        return -1;
    }

    for (size_t i = 0; i < len; i++) {
        double accl = 0.0;
        double accr = 0.0;
        for (int k = 0; k < taps; k++) {
            ptrdiff_t idx = (ptrdiff_t)i + (ptrdiff_t)(k - half);
            if (idx >= 0 && (size_t)idx < len) {
                accl += (double)in_l[idx] * h[k];
                accr += (double)in_r[idx] * h[k];
            }
        }
        fl[i] = (float)accl;
        fr[i] = (float)accr;
    }

    *out_l = fl;
    *out_r = fr;
    return 0;
}

static int build_partition_set(
    const float *raw_ir_l,
    const float *raw_ir_r,
    size_t raw_ir_len,
    uint32_t src_rate,
    uint32_t dst_rate,
    partition_set_t *out_ps) {

    memset(out_ps, 0, sizeof(*out_ps));
    if (!raw_ir_l || !raw_ir_r || raw_ir_len == 0) return -1;

    if (src_rate == 0) src_rate = dst_rate;
    if (dst_rate == 0) dst_rate = src_rate;
    if (src_rate == 0 || dst_rate == 0) return -1;

    size_t resampled_len = raw_ir_len;
    if (src_rate != dst_rate) {
        double scaled = (double)raw_ir_len * (double)dst_rate / (double)src_rate;
        if (!isfinite(scaled) || scaled < 1.0) scaled = 1.0;
        resampled_len = (scaled > (double)CONVOLVER_MAX_TAPS) ? (size_t)CONVOLVER_MAX_TAPS : (size_t)scaled;
    }

    bool truncated = false;
    if (src_rate == dst_rate && raw_ir_len > CONVOLVER_MAX_TAPS) {
        resampled_len = CONVOLVER_MAX_TAPS;
        truncated = true;
    } else if (src_rate != dst_rate && ((double)raw_ir_len * (double)dst_rate / (double)src_rate) > (double)CONVOLVER_MAX_TAPS) {
        resampled_len = CONVOLVER_MAX_TAPS;
        truncated = true;
    }
    if (resampled_len < 1) resampled_len = 1;

    float *filt_l = NULL;
    float *filt_r = NULL;
    const float *src_l = raw_ir_l;
    const float *src_r = raw_ir_r;
    if (dst_rate < src_rate) {
        double fc = ((double)dst_rate / (double)src_rate) * 0.45;
        if (apply_downsample_lpf(raw_ir_l, raw_ir_r, raw_ir_len, fc, &filt_l, &filt_r) != 0) {
            return -1;
        }
        src_l = filt_l;
        src_r = filt_r;
    }

    float gain_comp = (src_rate == dst_rate) ? 1.0f : (float)((double)src_rate / (double)dst_rate);
    size_t fade_len = truncated ? ((resampled_len < 256) ? resampled_len : 256) : 0;

    int parts = (int)((resampled_len + CONVOLVER_BLOCK_SIZE - 1) / CONVOLVER_BLOCK_SIZE);
    if (parts < 1) parts = 1;
    if (parts > CONVOLVER_MAX_PARTS) parts = CONVOLVER_MAX_PARTS;

    for (int p = 0; p < parts; p++) {
        out_ps->h_re_l[p]   = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->h_im_l[p]   = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->h_re_r[p]   = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->h_im_r[p]   = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->fdl_re_l[p] = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->fdl_im_l[p] = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->fdl_re_r[p] = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        out_ps->fdl_im_r[p] = (float*)calloc(CONVOLVER_FFT_N, sizeof(float));
        if (!out_ps->h_re_l[p] || !out_ps->h_im_l[p] || !out_ps->h_re_r[p] || !out_ps->h_im_r[p] ||
            !out_ps->fdl_re_l[p] || !out_ps->fdl_im_l[p] || !out_ps->fdl_re_r[p] || !out_ps->fdl_im_r[p]) {
            free_partition_set(out_ps);
            free(filt_l);
            free(filt_r);
            return -1;
        }

        for (size_t k = 0; k < CONVOLVER_BLOCK_SIZE; k++) {
            size_t out_idx = (size_t)p * CONVOLVER_BLOCK_SIZE + k;
            if (out_idx >= resampled_len) break;
            float sl, sr;
            if (src_rate == dst_rate) {
                sl = src_l[out_idx];
                sr = src_r[out_idx];
            } else {
                double pos = (double)out_idx * (double)src_rate / (double)dst_rate;
                size_t i0 = (size_t)pos;
                size_t i1 = i0 + 1;
                double frac = pos - (double)i0;
                double l0 = (i0 < raw_ir_len) ? (double)src_l[i0] : 0.0;
                double l1 = (i1 < raw_ir_len) ? (double)src_l[i1] : 0.0;
                double r0 = (i0 < raw_ir_len) ? (double)src_r[i0] : 0.0;
                double r1 = (i1 < raw_ir_len) ? (double)src_r[i1] : 0.0;
                sl = (float)(((1.0 - frac) * l0 + frac * l1) * (double)gain_comp);
                sr = (float)(((1.0 - frac) * r0 + frac * r1) * (double)gain_comp);
            }
            if (fade_len > 0 && out_idx >= resampled_len - fade_len) {
                double t = (double)(out_idx - (resampled_len - fade_len));
                float fade = (float)(0.5 * (1.0 + cos(M_PI * (t + 1.0) / (double)fade_len)));
                sl *= fade;
                sr *= fade;
            }
            if (!isfinite(sl) || fabsf(sl) > 1.0e6f) sl = 0.0f;
            if (!isfinite(sr) || fabsf(sr) > 1.0e6f) sr = 0.0f;
            out_ps->h_re_l[p][k] = sl;
            out_ps->h_re_r[p][k] = sr;
        }

        fft_radix2(out_ps->h_re_l[p], out_ps->h_im_l[p], CONVOLVER_FFT_N, false);
        fft_radix2(out_ps->h_re_r[p], out_ps->h_im_r[p], CONVOLVER_FFT_N, false);
    }

    free(filt_l);
    free(filt_r);
    out_ps->num_parts = parts;
    return 0;
}

void convolver_init(convolver_t *c, uint32_t sample_rate) {
    if (!c) return;
    memset(c, 0, sizeof(convolver_t));
    c->sample_rate = sample_rate > 0 ? sample_rate : 48000;
    c->ir_sample_rate = c->sample_rate;
    c->gain_db = 0.0f;
    c->gain_linear = 1.0;
}

void convolver_clear_ir(convolver_t *c) {
    if (!c) return;
    free_partitions(c);
    free(c->raw_ir_l); c->raw_ir_l = NULL;
    free(c->raw_ir_r); c->raw_ir_r = NULL;
    c->raw_ir_len = 0;
    c->has_ir = false;
}

void convolver_destroy(convolver_t *c) {
    if (!c) return;
    convolver_clear_ir(c);
}

void convolver_reset(convolver_t *c) {
    if (!c) return;
    for (int p = 0; p < c->num_parts; p++) {
        if (c->fdl_re_l[p]) memset(c->fdl_re_l[p], 0, CONVOLVER_FFT_N * sizeof(float));
        if (c->fdl_im_l[p]) memset(c->fdl_im_l[p], 0, CONVOLVER_FFT_N * sizeof(float));
        if (c->fdl_re_r[p]) memset(c->fdl_re_r[p], 0, CONVOLVER_FFT_N * sizeof(float));
        if (c->fdl_im_r[p]) memset(c->fdl_im_r[p], 0, CONVOLVER_FFT_N * sizeof(float));
    }
    c->fdl_pos = 0;
    c->in_pos = 0;
    c->has_cur_base = false;
    memset(c->overlap_l, 0, sizeof(c->overlap_l));
    memset(c->overlap_r, 0, sizeof(c->overlap_r));
    memset(c->in_l, 0, sizeof(c->in_l));
    memset(c->in_r, 0, sizeof(c->in_r));
    memset(c->cur_base_l, 0, sizeof(c->cur_base_l));
    memset(c->cur_base_r, 0, sizeof(c->cur_base_r));
}

void convolver_set_enabled(convolver_t *c, bool enabled) {
    if (!c) return;
    if (!c->enabled && enabled) {
        convolver_reset(c);
    }
    c->enabled = enabled;
}

void convolver_set_gain(convolver_t *c, float gain_db) {
    if (!c || !isfinite(gain_db)) return;
    if (gain_db < -24.0f) gain_db = -24.0f;
    if (gain_db > 12.0f) gain_db = 12.0f;
    c->gain_db = gain_db;
    c->gain_linear = pow(10.0, (double)gain_db / 20.0);
}

void convolver_set_sample_rate(convolver_t *c, uint32_t sample_rate) {
    if (!c || sample_rate == 0) return;
    if (c->sample_rate == sample_rate) return;

    if (!c->has_ir || !c->raw_ir_l || !c->raw_ir_r || c->raw_ir_len == 0) {
        c->sample_rate = sample_rate;
        return;
    }

    uint32_t src_rate = c->ir_sample_rate > 0 ? c->ir_sample_rate : c->sample_rate;
    partition_set_t new_ps;
    if (build_partition_set(c->raw_ir_l, c->raw_ir_r, c->raw_ir_len, src_rate, sample_rate, &new_ps) != 0) {
        /* Preserve previous valid state on failure */
        return;
    }

    commit_partition_set(c, &new_ps);
    c->sample_rate = sample_rate;
}

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int convolver_load_wav_fd(convolver_t *c, int fd, uint32_t target_sample_rate) {
    if (!c || fd < 0) return -1;
    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 44 || size > 16 * 1024 * 1024) {
        return -1;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        return -1;
    }
    uint8_t *buf = (uint8_t*)malloc((size_t)size);
    if (!buf) return -1;

    size_t total_read = 0;
    while (total_read < (size_t)size) {
        ssize_t n = read(fd, buf + total_read, (size_t)size - total_read);
        if (n > 0) {
            total_read += (size_t)n;
        } else if (n == 0) {
            break;
        } else {
            if (errno == EINTR) continue;
            break;
        }
    }
    if (total_read != (size_t)size || total_read < 44 ||
        memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        return -1;
    }

    uint16_t audio_fmt = 0, channels = 0, bits_per_sample = 0;
    uint32_t ir_rate = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_size = 0;
    bool valid_fmt = true;

    size_t pos = 12;
    while (pos <= total_read && (total_read - pos) >= 8) {
        const uint8_t *hdr = buf + pos;
        uint32_t chunk_sz = rd_le32(hdr + 4);
        pos += 8;
        if ((size_t)chunk_sz > total_read - pos) {
            chunk_sz = (uint32_t)(total_read - pos);
        }
        if (memcmp(hdr, "fmt ", 4) == 0 && chunk_sz >= 16) {
            audio_fmt = rd_le16(buf + pos);
            channels = rd_le16(buf + pos + 2);
            ir_rate = rd_le32(buf + pos + 4);
            bits_per_sample = rd_le16(buf + pos + 14);
            if (audio_fmt == 0xFFFE) {
                if (chunk_sz < 40 || memcmp(buf + pos + 26, WAVE_BASE_GUID, sizeof(WAVE_BASE_GUID)) != 0) {
                    valid_fmt = false;
                    break;
                }
                audio_fmt = rd_le16(buf + pos + 24);
            }
        } else if (memcmp(hdr, "data", 4) == 0) {
            data_ptr = buf + pos;
            data_size = chunk_sz;
        }
        size_t step = (size_t)chunk_sz + (size_t)(chunk_sz & 1u);
        if (step > total_read - pos) break;
        pos += step;
    }

    if (!valid_fmt || !data_ptr || data_size == 0 || ir_rate == 0 ||
        channels == 0 || channels > 2 || (audio_fmt != 1 && audio_fmt != 3) ||
        (bits_per_sample % 8) != 0) {
        free(buf);
        return -1;
    }

    size_t bytes_per_sample = bits_per_sample / 8;
    if (bytes_per_sample != 2 && bytes_per_sample != 3 && bytes_per_sample != 4) {
        free(buf);
        return -1;
    }
    if (audio_fmt == 3 && bytes_per_sample != 4) {
        free(buf);
        return -1;
    }

    size_t frame_bytes = bytes_per_sample * channels;
    size_t frames = data_size / frame_bytes;
    if (frames == 0) {
        free(buf);
        return -1;
    }
    if (frames > CONVOLVER_MAX_TAPS * 4) {
        frames = CONVOLVER_MAX_TAPS * 4;
    }

    float *irl = (float*)calloc(frames, sizeof(float));
    float *irr = (float*)calloc(frames, sizeof(float));
    if (!irl || !irr) {
        free(irl);
        free(irr);
        free(buf);
        return -1;
    }

    for (size_t i = 0; i < frames; i++) {
        for (uint16_t ch = 0; ch < channels; ch++) {
            const uint8_t *sp = data_ptr + i * frame_bytes + ch * bytes_per_sample;
            float v = 0.0f;
            if (audio_fmt == 3 && bytes_per_sample == 4) {
                uint32_t u = rd_le32(sp);
                float fv;
                memcpy(&fv, &u, sizeof(float));
                if (!isfinite(fv) || fabsf(fv) > 1.0e6f) {
                    free(irl);
                    free(irr);
                    free(buf);
                    return -1;
                }
                v = fv;
            } else if (bytes_per_sample == 2) {
                v = (float)(int16_t)rd_le16(sp) / 32768.0f;
            } else if (bytes_per_sample == 3) {
                uint32_t u = (uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16);
                if (u & 0x800000u) u |= 0xFF000000u;
                v = (float)(int32_t)u / 8388608.0f;
            } else if (bytes_per_sample == 4) {
                int32_t s = (int32_t)rd_le32(sp);
                v = (float)((double)s / 2147483648.0);
            }
            if (ch == 0) {
                irl[i] = v;
                if (channels == 1) irr[i] = v;
            } else {
                irr[i] = v;
            }
        }
    }

    free(buf);

    uint32_t dst_rate = target_sample_rate > 0 ? target_sample_rate : (c->sample_rate > 0 ? c->sample_rate : ir_rate);
    partition_set_t new_ps;
    if (build_partition_set(irl, irr, frames, ir_rate, dst_rate, &new_ps) != 0) {
        free(irl);
        free(irr);
        return -1;
    }

    free(c->raw_ir_l);
    free(c->raw_ir_r);
    commit_partition_set(c, &new_ps);
    c->raw_ir_l = irl;
    c->raw_ir_r = irr;
    c->raw_ir_len = frames;
    c->ir_sample_rate = ir_rate;
    c->sample_rate = dst_rate;
    c->has_ir = true;
    return 0;
}

static void process_full_block(convolver_t *c, float *buf_l, float *buf_r) {
    float x_re_l[CONVOLVER_FFT_N];
    float x_im_l[CONVOLVER_FFT_N];
    float x_re_r[CONVOLVER_FFT_N];
    float x_im_r[CONVOLVER_FFT_N];
    float y_re_l[CONVOLVER_FFT_N];
    float y_im_l[CONVOLVER_FFT_N];
    float y_re_r[CONVOLVER_FFT_N];
    float y_im_r[CONVOLVER_FFT_N];

    memset(x_re_l, 0, sizeof(x_re_l));
    memset(x_im_l, 0, sizeof(x_im_l));
    memset(x_re_r, 0, sizeof(x_re_r));
    memset(x_im_r, 0, sizeof(x_im_r));
    memcpy(x_re_l, buf_l, CONVOLVER_BLOCK_SIZE * sizeof(float));
    memcpy(x_re_r, buf_r, CONVOLVER_BLOCK_SIZE * sizeof(float));

    fft_radix2(x_re_l, x_im_l, CONVOLVER_FFT_N, false);
    fft_radix2(x_re_r, x_im_r, CONVOLVER_FFT_N, false);

    memcpy(c->fdl_re_l[c->fdl_pos], x_re_l, CONVOLVER_FFT_N * sizeof(float));
    memcpy(c->fdl_im_l[c->fdl_pos], x_im_l, CONVOLVER_FFT_N * sizeof(float));
    memcpy(c->fdl_re_r[c->fdl_pos], x_re_r, CONVOLVER_FFT_N * sizeof(float));
    memcpy(c->fdl_im_r[c->fdl_pos], x_im_r, CONVOLVER_FFT_N * sizeof(float));

    memset(y_re_l, 0, sizeof(y_re_l));
    memset(y_im_l, 0, sizeof(y_im_l));
    memset(y_re_r, 0, sizeof(y_re_r));
    memset(y_im_r, 0, sizeof(y_im_r));

    int P = c->num_parts;
    for (int p = 0; p < P; p++) {
        int slot = (c->fdl_pos - p + P) % P;
        const float *xr_l = c->fdl_re_l[slot];
        const float *xi_l = c->fdl_im_l[slot];
        const float *hr_l = c->h_re_l[p];
        const float *hi_l = c->h_im_l[p];
        const float *xr_r = c->fdl_re_r[slot];
        const float *xi_r = c->fdl_im_r[slot];
        const float *hr_r = c->h_re_r[p];
        const float *hi_r = c->h_im_r[p];
        for (int k = 0; k < CONVOLVER_FFT_N; k++) {
            y_re_l[k] += xr_l[k] * hr_l[k] - xi_l[k] * hi_l[k];
            y_im_l[k] += xr_l[k] * hi_l[k] + xi_l[k] * hr_l[k];
            y_re_r[k] += xr_r[k] * hr_r[k] - xi_r[k] * hi_r[k];
            y_im_r[k] += xr_r[k] * hi_r[k] + xi_r[k] * hr_r[k];
        }
    }

    fft_radix2(y_re_l, y_im_l, CONVOLVER_FFT_N, true);
    fft_radix2(y_re_r, y_im_r, CONVOLVER_FFT_N, true);

    float g = (float)c->gain_linear;
    for (size_t i = 0; i < CONVOLVER_BLOCK_SIZE; i++) {
        buf_l[i] = (y_re_l[i] + c->overlap_l[i]) * g;
        buf_r[i] = (y_re_r[i] + c->overlap_r[i]) * g;
    }
    memcpy(c->overlap_l, y_re_l + CONVOLVER_BLOCK_SIZE, CONVOLVER_BLOCK_SIZE * sizeof(float));
    memcpy(c->overlap_r, y_re_r + CONVOLVER_BLOCK_SIZE, CONVOLVER_BLOCK_SIZE * sizeof(float));

    c->fdl_pos = (c->fdl_pos + 1) % P;
}

static void compute_cur_base(convolver_t *c) {
    int P = c->num_parts;
    if (P <= 1) {
        memcpy(c->cur_base_l, c->overlap_l, CONVOLVER_BLOCK_SIZE * sizeof(float));
        memcpy(c->cur_base_r, c->overlap_r, CONVOLVER_BLOCK_SIZE * sizeof(float));
        memset(c->cur_base_l + CONVOLVER_BLOCK_SIZE, 0, CONVOLVER_BLOCK_SIZE * sizeof(float));
        memset(c->cur_base_r + CONVOLVER_BLOCK_SIZE, 0, CONVOLVER_BLOCK_SIZE * sizeof(float));
        c->has_cur_base = true;
        return;
    }

    float y_im_l[CONVOLVER_FFT_N];
    float y_im_r[CONVOLVER_FFT_N];
    memset(c->cur_base_l, 0, sizeof(c->cur_base_l));
    memset(c->cur_base_r, 0, sizeof(c->cur_base_r));
    memset(y_im_l, 0, sizeof(y_im_l));
    memset(y_im_r, 0, sizeof(y_im_r));

    for (int p = 1; p < P; p++) {
        int slot = (c->fdl_pos - p + P) % P;
        const float *xr_l = c->fdl_re_l[slot];
        const float *xi_l = c->fdl_im_l[slot];
        const float *hr_l = c->h_re_l[p];
        const float *hi_l = c->h_im_l[p];
        const float *xr_r = c->fdl_re_r[slot];
        const float *xi_r = c->fdl_im_r[slot];
        const float *hr_r = c->h_re_r[p];
        const float *hi_r = c->h_im_r[p];
        for (int k = 0; k < CONVOLVER_FFT_N; k++) {
            c->cur_base_l[k] += xr_l[k] * hr_l[k] - xi_l[k] * hi_l[k];
            y_im_l[k]        += xr_l[k] * hi_l[k] + xi_l[k] * hr_l[k];
            c->cur_base_r[k] += xr_r[k] * hr_r[k] - xi_r[k] * hi_r[k];
            y_im_r[k]        += xr_r[k] * hi_r[k] + xi_r[k] * hr_r[k];
        }
    }

    fft_radix2(c->cur_base_l, y_im_l, CONVOLVER_FFT_N, true);
    fft_radix2(c->cur_base_r, y_im_r, CONVOLVER_FFT_N, true);

    for (size_t i = 0; i < CONVOLVER_BLOCK_SIZE; i++) {
        c->cur_base_l[i] += c->overlap_l[i];
        c->cur_base_r[i] += c->overlap_r[i];
    }
    c->has_cur_base = true;
}

static void process_partial_block(convolver_t *c, float *buf_l, float *buf_r, size_t n) {
    if (!c->has_cur_base) {
        compute_cur_base(c);
    }

    size_t start = c->in_pos;
    size_t total = start + n;
    memcpy(c->in_l + start, buf_l, n * sizeof(float));
    memcpy(c->in_r + start, buf_r, n * sizeof(float));

    float x_re_l[CONVOLVER_FFT_N];
    float x_im_l[CONVOLVER_FFT_N];
    float x_re_r[CONVOLVER_FFT_N];
    float x_im_r[CONVOLVER_FFT_N];
    float y0_re_l[CONVOLVER_FFT_N];
    float y0_im_l[CONVOLVER_FFT_N];
    float y0_re_r[CONVOLVER_FFT_N];
    float y0_im_r[CONVOLVER_FFT_N];

    memset(x_re_l, 0, sizeof(x_re_l));
    memset(x_im_l, 0, sizeof(x_im_l));
    memset(x_re_r, 0, sizeof(x_re_r));
    memset(x_im_r, 0, sizeof(x_im_r));
    memcpy(x_re_l, c->in_l, total * sizeof(float));
    memcpy(x_re_r, c->in_r, total * sizeof(float));

    fft_radix2(x_re_l, x_im_l, CONVOLVER_FFT_N, false);
    fft_radix2(x_re_r, x_im_r, CONVOLVER_FFT_N, false);

    const float *hr_l = c->h_re_l[0];
    const float *hi_l = c->h_im_l[0];
    const float *hr_r = c->h_re_r[0];
    const float *hi_r = c->h_im_r[0];
    for (int k = 0; k < CONVOLVER_FFT_N; k++) {
        y0_re_l[k] = x_re_l[k] * hr_l[k] - x_im_l[k] * hi_l[k];
        y0_im_l[k] = x_re_l[k] * hi_l[k] + x_im_l[k] * hr_l[k];
        y0_re_r[k] = x_re_r[k] * hr_r[k] - x_im_r[k] * hi_r[k];
        y0_im_r[k] = x_re_r[k] * hi_r[k] + x_im_r[k] * hr_r[k];
    }

    fft_radix2(y0_re_l, y0_im_l, CONVOLVER_FFT_N, true);
    fft_radix2(y0_re_r, y0_im_r, CONVOLVER_FFT_N, true);

    float g = (float)c->gain_linear;
    for (size_t i = 0; i < n; i++) {
        buf_l[i] = (c->cur_base_l[start + i] + y0_re_l[start + i]) * g;
        buf_r[i] = (c->cur_base_r[start + i] + y0_re_r[start + i]) * g;
    }

    c->in_pos = total;
    if (c->in_pos == CONVOLVER_BLOCK_SIZE) {
        int P = c->num_parts;
        memcpy(c->fdl_re_l[c->fdl_pos], x_re_l, CONVOLVER_FFT_N * sizeof(float));
        memcpy(c->fdl_im_l[c->fdl_pos], x_im_l, CONVOLVER_FFT_N * sizeof(float));
        memcpy(c->fdl_re_r[c->fdl_pos], x_re_r, CONVOLVER_FFT_N * sizeof(float));
        memcpy(c->fdl_im_r[c->fdl_pos], x_im_r, CONVOLVER_FFT_N * sizeof(float));
        for (size_t i = 0; i < CONVOLVER_BLOCK_SIZE; i++) {
            c->overlap_l[i] = c->cur_base_l[CONVOLVER_BLOCK_SIZE + i] + y0_re_l[CONVOLVER_BLOCK_SIZE + i];
            c->overlap_r[i] = c->cur_base_r[CONVOLVER_BLOCK_SIZE + i] + y0_re_r[CONVOLVER_BLOCK_SIZE + i];
        }
        c->fdl_pos = (c->fdl_pos + 1) % P;
        c->in_pos = 0;
        c->has_cur_base = false;
    }
}

static void process_float_chunk(convolver_t *c, float *buf_l, float *buf_r, size_t n) {
    if (c->in_pos == 0 && n == CONVOLVER_BLOCK_SIZE) {
        process_full_block(c, buf_l, buf_r);
    } else {
        process_partial_block(c, buf_l, buf_r, n);
    }
}

static inline int64_t clip_round(double x, double m) {
    if (!isfinite(x)) return 0;
    if (x > m) x = m;
    else if (x < -m) x = -m;
    int64_t r = (int64_t)llround(x);
    int64_t im = (int64_t)m;
    if (r > im) return im;
    if (r < -im) return -im;
    return r;
}

void convolver_process_16bit(convolver_t *c, int16_t *samples, size_t num_frames) {
    if (!c || !c->enabled || !c->has_ir || c->num_parts <= 0 || !samples || num_frames == 0) return;
    float bl[CONVOLVER_BLOCK_SIZE], br[CONVOLVER_BLOCK_SIZE];
    size_t offset = 0;
    while (offset < num_frames) {
        size_t space = CONVOLVER_BLOCK_SIZE - c->in_pos;
        size_t n = num_frames - offset;
        if (n > space) n = space;
        for (size_t i = 0; i < n; i++) {
            bl[i] = (float)samples[(offset + i) * 2 + 0] / 32768.0f;
            br[i] = (float)samples[(offset + i) * 2 + 1] / 32768.0f;
        }
        process_float_chunk(c, bl, br, n);
        for (size_t i = 0; i < n; i++) {
            samples[(offset + i) * 2 + 0] = (int16_t)clip_round((double)bl[i] * 32768.0, 32767.0);
            samples[(offset + i) * 2 + 1] = (int16_t)clip_round((double)br[i] * 32768.0, 32767.0);
        }
        offset += n;
    }
}

void convolver_process_24bit(convolver_t *c, uint8_t *samples, size_t num_frames) {
    if (!c || !c->enabled || !c->has_ir || c->num_parts <= 0 || !samples || num_frames == 0) return;
    float bl[CONVOLVER_BLOCK_SIZE], br[CONVOLVER_BLOCK_SIZE];
    size_t offset = 0;
    while (offset < num_frames) {
        size_t space = CONVOLVER_BLOCK_SIZE - c->in_pos;
        size_t n = num_frames - offset;
        if (n > space) n = space;
        for (size_t i = 0; i < n; i++) {
            size_t ol = (offset + i) * 6;
            size_t orr = ol + 3;
            uint32_t ul = (uint32_t)samples[ol] | ((uint32_t)samples[ol + 1] << 8) | ((uint32_t)samples[ol + 2] << 16);
            if (ul & 0x800000u) ul |= 0xFF000000u;
            uint32_t ur = (uint32_t)samples[orr] | ((uint32_t)samples[orr + 1] << 8) | ((uint32_t)samples[orr + 2] << 16);
            if (ur & 0x800000u) ur |= 0xFF000000u;
            bl[i] = (float)(int32_t)ul / 8388608.0f;
            br[i] = (float)(int32_t)ur / 8388608.0f;
        }
        process_float_chunk(c, bl, br, n);
        for (size_t i = 0; i < n; i++) {
            size_t ol = (offset + i) * 6;
            size_t orr = ol + 3;
            uint32_t out_l = (uint32_t)(int32_t)clip_round((double)bl[i] * 8388608.0, 8388607.0);
            uint32_t out_r = (uint32_t)(int32_t)clip_round((double)br[i] * 8388608.0, 8388607.0);
            samples[ol + 0] = (uint8_t)(out_l & 0xFFu);
            samples[ol + 1] = (uint8_t)((out_l >> 8) & 0xFFu);
            samples[ol + 2] = (uint8_t)((out_l >> 16) & 0xFFu);
            samples[orr + 0] = (uint8_t)(out_r & 0xFFu);
            samples[orr + 1] = (uint8_t)((out_r >> 8) & 0xFFu);
            samples[orr + 2] = (uint8_t)((out_r >> 16) & 0xFFu);
        }
        offset += n;
    }
}

void convolver_process_32bit(convolver_t *c, int32_t *samples, size_t num_frames) {
    if (!c || !c->enabled || !c->has_ir || c->num_parts <= 0 || !samples || num_frames == 0) return;
    float bl[CONVOLVER_BLOCK_SIZE], br[CONVOLVER_BLOCK_SIZE];
    size_t offset = 0;
    while (offset < num_frames) {
        size_t space = CONVOLVER_BLOCK_SIZE - c->in_pos;
        size_t n = num_frames - offset;
        if (n > space) n = space;
        for (size_t i = 0; i < n; i++) {
            bl[i] = (float)((double)samples[(offset + i) * 2 + 0] / 2147483648.0);
            br[i] = (float)((double)samples[(offset + i) * 2 + 1] / 2147483648.0);
        }
        process_float_chunk(c, bl, br, n);
        for (size_t i = 0; i < n; i++) {
            samples[(offset + i) * 2 + 0] = (int32_t)clip_round((double)bl[i] * 2147483648.0, 2147483647.0);
            samples[(offset + i) * 2 + 1] = (int32_t)clip_round((double)br[i] * 2147483648.0, 2147483647.0);
        }
        offset += n;
    }
}

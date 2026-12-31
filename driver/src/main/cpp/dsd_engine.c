#include "dsd_engine.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <math.h>
#include <errno.h>
#include <limits.h>

#if defined(_WIN32)
  #include <io.h>
  #include <windows.h>
  #define close _close
#else
  #include <unistd.h>
  #include <pthread.h>
#endif

#define DSD_MAX_BLOCK_SIZE (16u * 1024u * 1024u)
#define DSD_FIR_TAPS       256
#define DSD_FIR_BYTES      (DSD_FIR_TAPS / 8) /* 32 bytes = 256 1-bit DSD samples */

/* 256-entry lookup table for reversing 8 bits (DSF LSB-first to DoP MSB-first) */
static const uint8_t bit_reverse_table[256] = {
    0x00, 0x80, 0x40, 0xC0, 0x20, 0xA0, 0x60, 0xE0, 0x10, 0x90, 0x50, 0xD0, 0x30, 0xB0, 0x70, 0xF0,
    0x08, 0x88, 0x48, 0xC8, 0x28, 0xA8, 0x68, 0xE8, 0x18, 0x98, 0x58, 0xD8, 0x38, 0xB8, 0x78, 0xF8,
    0x04, 0x84, 0x44, 0xC4, 0x24, 0xA4, 0x64, 0xE4, 0x14, 0x94, 0x54, 0xD4, 0x34, 0xB4, 0x74, 0xF4,
    0x0C, 0x8C, 0x4C, 0xCC, 0x2C, 0xAC, 0x6C, 0xEC, 0x1C, 0x9C, 0x5C, 0xDC, 0x3C, 0xBC, 0x7C, 0xFC,
    0x02, 0x82, 0x42, 0xC2, 0x22, 0xA2, 0x62, 0xE2, 0x12, 0x92, 0x52, 0xD2, 0x32, 0xB2, 0x72, 0xF2,
    0x0A, 0x8A, 0x4A, 0xCA, 0x2A, 0xAA, 0x6A, 0xEA, 0x1A, 0x9A, 0x5A, 0xDA, 0x3A, 0xBA, 0x7A, 0xFA,
    0x06, 0x86, 0x46, 0xC6, 0x26, 0xA6, 0x66, 0xE6, 0x16, 0x96, 0x56, 0xD6, 0x36, 0xB6, 0x76, 0xF6,
    0x0E, 0x8E, 0x4E, 0xCE, 0x2E, 0xAE, 0x6E, 0xEE, 0x1E, 0x9E, 0x5E, 0xDE, 0x3E, 0xBE, 0x7E, 0xFE,
    0x01, 0x81, 0x41, 0xC1, 0x21, 0xA1, 0x61, 0xE1, 0x11, 0x91, 0x51, 0xD1, 0x31, 0xB1, 0x71, 0xF1,
    0x09, 0x89, 0x49, 0xC9, 0x29, 0xA9, 0x69, 0xE9, 0x19, 0x99, 0x59, 0xD9, 0x39, 0xB9, 0x79, 0xF9,
    0x05, 0x85, 0x45, 0xC5, 0x25, 0xA5, 0x65, 0xE5, 0x15, 0x95, 0x55, 0xD5, 0x35, 0xB5, 0x75, 0xF5,
    0x0D, 0x8D, 0x4D, 0xCD, 0x2D, 0xAD, 0x6D, 0xED, 0x1D, 0x9D, 0x5D, 0xDD, 0x3D, 0xBD, 0x7D, 0xFD,
    0x03, 0x83, 0x43, 0xC3, 0x23, 0xA3, 0x63, 0xE3, 0x13, 0x93, 0x53, 0xD3, 0x33, 0xB3, 0x73, 0xF3,
    0x0B, 0x8B, 0x4B, 0xCB, 0x2B, 0xAB, 0x6B, 0xEB, 0x1B, 0x9B, 0x5B, 0xDB, 0x3B, 0xBB, 0x7B, 0xFB,
    0x07, 0x87, 0x47, 0xC7, 0x27, 0xA7, 0x67, 0xE7, 0x17, 0x97, 0x57, 0xD7, 0x37, 0xB7, 0x77, 0xF7,
    0x0F, 0x8F, 0x4F, 0xCF, 0x2F, 0xAF, 0x6F, 0xEF, 0x1F, 0x9F, 0x5F, 0xDF, 0x3F, 0xBF, 0x7F, 0xFF
};

struct dsd_engine_t {
    int                 file_descriptor;
    dsd_file_info_t     info;
    uint8_t             dac_subslot_size;
    uint8_t             dac_bit_depth;
    dsd_output_mode_t   output_mode;

    /* Common layout */
    uint64_t            data_start_offset;
    uint64_t            data_size_bytes;

    /* DSF block layout */
    uint32_t            block_size_per_channel; /* typically 4096 */
    uint8_t            *ch_block_buffers[2];
    uint64_t            current_block_index;
    uint32_t            offset_in_block;
    bool                block_loaded;

    /* DFF stream buffer */
    uint8_t            *dff_buffer;
    size_t              dff_buf_size;
    size_t              dff_buf_pos;
    size_t              dff_buf_valid;

    /* Overlapping 256-tap FIR decimator history (MSB-first bytes, 0x69 = balanced silence) */
    uint8_t             fir_hist[2][DSD_FIR_BYTES];
};

static uint16_t read_u16_be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p) {
    return (uint64_t)read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static uint32_t read_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_u64_be(const uint8_t *p) {
    return ((uint64_t)read_u32_be(p) << 32) | (uint64_t)read_u32_be(p + 4);
}

static int64_t seek_fd_64(int fd, int64_t offset, int whence) {
#if defined(_WIN32)
    return (int64_t)_lseeki64(fd, offset, whence);
#else
    return (int64_t)lseek(fd, (off_t)offset, whence);
#endif
}

static ssize_t read_some_retry(int fd, void *buf, size_t len) {
    if (len == 0) return 0;
    for (;;) {
#if defined(_WIN32)
        unsigned int chunk = (len > (size_t)INT_MAX) ? (unsigned int)INT_MAX : (unsigned int)len;
        int n = _read(fd, buf, chunk);
        return (ssize_t)n;
#else
        ssize_t n = read(fd, buf, len);
        if (n < 0 && errno == EINTR) continue;
        return n;
#endif
    }
}

static bool read_exact_retry(int fd, void *buf, size_t len) {
    uint8_t *dst = (uint8_t*)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read_some_retry(fd, dst + done, len - done);
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

static int32_t decimate_lut[DSD_FIR_BYTES][256];

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void init_decimate_lut_impl(void) {
    /* 256-tap Blackman-windowed sinc low-pass FIR for 16:1 decimation.
     * Output Nyquist is 1/32 = 0.03125 cycles/DSD sample.
     * fc = 0.018 keeps 0..20 kHz flat while placing Nyquist deep in the stopband. */
    const double fc = 0.018;
    double taps[DSD_FIR_TAPS];
    double sum_w = 0.0;
    double center = 0.5 * (double)(DSD_FIR_TAPS - 1);

    for (int k = 0; k < DSD_FIR_TAPS; ++k) {
        double x = (double)k - center;
        double sinc = (fabs(x) < 1e-9)
            ? 1.0
            : (sin(2.0 * M_PI * fc * x) / (2.0 * M_PI * fc * x));
        double w_pos = (double)k / (double)(DSD_FIR_TAPS - 1);
        double win = 0.42 - 0.5 * cos(2.0 * M_PI * w_pos)
                          + 0.08 * cos(4.0 * M_PI * w_pos);
        taps[k] = sinc * win;
        sum_w += taps[k];
    }

    double scale = 8388000.0 / sum_w;
    for (int byte_idx = 0; byte_idx < DSD_FIR_BYTES; ++byte_idx) {
        const double *w = &taps[byte_idx * 8];
        for (int b = 0; b < 256; ++b) {
            double acc = 0.0;
            for (int bit = 0; bit < 8; ++bit) {
                double bit_val = (b & (1 << (7 - bit))) ? 1.0 : -1.0;
                acc += bit_val * w[bit];
            }
            decimate_lut[byte_idx][b] = (int32_t)llround(acc * scale);
        }
    }
}

#if defined(_WIN32)
static INIT_ONCE decimate_lut_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_decimate_lut_win32(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    init_decimate_lut_impl();
    return TRUE;
}
static void ensure_decimate_lut(void) {
    InitOnceExecuteOnce(&decimate_lut_once, init_decimate_lut_win32, NULL, NULL);
}
#else
static pthread_once_t decimate_lut_once = PTHREAD_ONCE_INIT;
static void ensure_decimate_lut(void) {
    pthread_once(&decimate_lut_once, init_decimate_lut_impl);
}
#endif

static void reset_fir_history(dsd_engine_t *engine) {
    memset(engine->fir_hist, 0x69, sizeof(engine->fir_hist));
}

static inline int32_t dsd_decimate_push_and_filter(uint8_t hist[DSD_FIR_BYTES], uint8_t b0, uint8_t b1) {
    memmove(hist, hist + 2, DSD_FIR_BYTES - 2);
    hist[DSD_FIR_BYTES - 2] = b0;
    hist[DSD_FIR_BYTES - 1] = b1;

    int64_t acc = 0;
    for (int k = 0; k < DSD_FIR_BYTES; ++k) {
        acc += (int64_t)decimate_lut[k][hist[k]];
    }
    if (acc > 8388607) acc = 8388607;
    else if (acc < -8388608) acc = -8388608;
    return (int32_t)acc;
}

static const char *dsd_version_string(uint32_t sample_rate) {
    if (sample_rate >= 22579200u) return "DSD512";
    if (sample_rate >= 11289600u) return "DSD256";
    if (sample_rate >= 5644800u)  return "DSD128";
    return "DSD64";
}

static void update_album_label(dsd_engine_t *engine) {
    if (!engine) return;
    if (engine->info.format_type == DSD_TYPE_DSF) {
        const char *title = (engine->output_mode == DSD_OUTPUT_PCM)
            ? "Native DSD Stream (PCM)"
            : "Native DSD Stream (DoP)";
        strncpy(engine->info.title, title, sizeof(engine->info.title) - 1);
        engine->info.title[sizeof(engine->info.title) - 1] = '\0';
    } else if (engine->info.format_type == DSD_TYPE_DFF) {
        const char *title = (engine->output_mode == DSD_OUTPUT_PCM)
            ? "Native DSD Stream (DSDIFF PCM)"
            : "Native DSD Stream (DSDIFF DoP)";
        strncpy(engine->info.title, title, sizeof(engine->info.title) - 1);
        engine->info.title[sizeof(engine->info.title) - 1] = '\0';
    }
    double khz = (double)engine->info.pcm_target_rate / 1000.0;
    if (engine->output_mode == DSD_OUTPUT_PCM) {
        snprintf(engine->info.album, sizeof(engine->info.album),
                 "PCM Decimated @ %.1f kHz", khz);
    } else {
        snprintf(engine->info.album, sizeof(engine->info.album),
                 "DoP Bitstream @ %.1f kHz", khz);
    }
}

static void free_stream_buffers(dsd_engine_t *engine) {
    for (int i = 0; i < 2; ++i) {
        if (engine->ch_block_buffers[i]) {
            free(engine->ch_block_buffers[i]);
            engine->ch_block_buffers[i] = NULL;
        }
    }
    if (engine->dff_buffer) {
        free(engine->dff_buffer);
        engine->dff_buffer = NULL;
    }
    engine->dff_buf_size = 0;
    engine->dff_buf_pos = 0;
    engine->dff_buf_valid = 0;
    engine->block_size_per_channel = 0;
    engine->current_block_index = 0;
    engine->offset_in_block = 0;
    engine->block_loaded = false;
    engine->data_start_offset = 0;
    engine->data_size_bytes = 0;
}

dsd_engine_t* dsd_engine_create(void) {
    ensure_decimate_lut();
    dsd_engine_t *engine = (dsd_engine_t*)calloc(1, sizeof(dsd_engine_t));
    if (!engine) return NULL;
    engine->file_descriptor = -1;
    engine->dac_subslot_size = 4;
    engine->dac_bit_depth = 24;
    engine->output_mode = DSD_OUTPUT_DOP;
    reset_fir_history(engine);
    return engine;
}

void dsd_engine_set_output_mode(dsd_engine_t *engine, dsd_output_mode_t mode) {
    if (!engine || (mode != DSD_OUTPUT_DOP && mode != DSD_OUTPUT_PCM)) return;
    if (engine->output_mode != mode) {
        engine->output_mode = mode;
        reset_fir_history(engine);
    }
    engine->info.pcm_target_rate = engine->info.dsd_sample_rate / 16u;
    if (engine->info.format_type != DSD_TYPE_NONE) {
        update_album_label(engine);
    }
}

void dsd_engine_close(dsd_engine_t *engine) {
    if (!engine) return;
    if (engine->file_descriptor >= 0) {
#if defined(_WIN32)
        _close(engine->file_descriptor);
#else
        close(engine->file_descriptor);
#endif
        engine->file_descriptor = -1;
    }
    free_stream_buffers(engine);
    memset(&engine->info, 0, sizeof(engine->info));
    reset_fir_history(engine);
}

void dsd_engine_destroy(dsd_engine_t *engine) {
    if (!engine) return;
    dsd_engine_close(engine);
    free(engine);
}

static int parse_dsf_header(dsd_engine_t *engine) {
    int fd = engine->file_descriptor;
    int64_t file_len = seek_fd_64(fd, 0, SEEK_END);
    if (file_len < 92 || seek_fd_64(fd, 0, SEEK_SET) < 0) return -1;

    uint8_t dsd_chunk[28];
    if (!read_exact_retry(fd, dsd_chunk, 28)) return -1;
    if (memcmp(dsd_chunk, "DSD ", 4) != 0) return -1;

    uint8_t fmt_chunk[52];
    if (!read_exact_retry(fd, fmt_chunk, 52)) return -1;
    if (memcmp(fmt_chunk, "fmt ", 4) != 0) return -1;

    uint64_t fmt_size = read_u64_le(fmt_chunk + 4);
    if (fmt_size < 52) return -1;
    if (fmt_size > 52) {
        uint64_t extra = fmt_size - 52;
        if (extra > (uint64_t)file_len - 80 || seek_fd_64(fd, (int64_t)extra, SEEK_CUR) < 0) {
            return -1;
        }
    }

    uint32_t channel_count = read_u32_le(fmt_chunk + 20);
    uint32_t sample_rate = read_u32_le(fmt_chunk + 24);
    uint32_t bits_per_sample = read_u32_le(fmt_chunk + 28);
    uint64_t sample_count = read_u64_le(fmt_chunk + 32);
    uint32_t block_size = read_u32_le(fmt_chunk + 40);

    if (channel_count != 2 || bits_per_sample != 1 || sample_rate < 16u ||
        (sample_rate % 16u) != 0 || (sample_rate / 16u) < 44100u ||
        block_size < 2 || (block_size % 2u) != 0 || block_size > DSD_MAX_BLOCK_SIZE) {
        return -1;
    }

    uint8_t data_chunk_hdr[12];
    if (!read_exact_retry(fd, data_chunk_hdr, 12)) return -1;
    if (memcmp(data_chunk_hdr, "data", 4) != 0) return -1;

    uint64_t data_chunk_size = read_u64_le(data_chunk_hdr + 4);
    if (data_chunk_size < 12) return -1;

    int64_t cur_pos = seek_fd_64(fd, 0, SEEK_CUR);
    if (cur_pos < 0 || (uint64_t)cur_pos > (uint64_t)file_len) return -1;

    uint64_t data_start = (uint64_t)cur_pos;
    uint64_t data_size = data_chunk_size - 12;
    uint64_t file_rem = (uint64_t)file_len - data_start;
    if (data_size > file_rem) data_size = file_rem;

    uint8_t *buf0 = (uint8_t*)malloc(block_size);
    uint8_t *buf1 = (uint8_t*)malloc(block_size);
    if (!buf0 || !buf1) {
        free(buf0);
        free(buf1);
        return -1;
    }

    uint64_t frames_from_hdr = sample_count / 16ULL;
    uint64_t frames_from_data = data_size / 4ULL; /* stereo: 2 bytes/ch * 2 ch */
    uint64_t total_frames = (frames_from_hdr < frames_from_data) ? frames_from_hdr : frames_from_data;

    engine->ch_block_buffers[0] = buf0;
    engine->ch_block_buffers[1] = buf1;
    engine->block_size_per_channel = block_size;
    engine->data_start_offset = data_start;
    engine->data_size_bytes = data_size;
    engine->current_block_index = 0;
    engine->offset_in_block = 0;
    engine->block_loaded = false;

    engine->info.format_type = DSD_TYPE_DSF;
    engine->info.dsd_sample_rate = sample_rate;
    engine->info.channels = (uint8_t)channel_count;
    engine->info.pcm_target_rate = sample_rate / 16u;
    engine->info.total_dop_frames = total_frames;
    engine->info.current_dop_frame = 0;

    const char *dsd_ver = dsd_version_string(sample_rate);
    snprintf(engine->info.artist, sizeof(engine->info.artist),
             "%s (1-bit / %.3f MHz)", dsd_ver, (double)sample_rate / 1000000.0);
    update_album_label(engine);
    reset_fir_history(engine);

    return 0;
}

static int parse_dff_header(dsd_engine_t *engine) {
    int fd = engine->file_descriptor;
    int64_t file_len_s = seek_fd_64(fd, 0, SEEK_END);
    if (file_len_s < 16 || seek_fd_64(fd, 0, SEEK_SET) < 0) return -1;
    uint64_t file_len = (uint64_t)file_len_s;

    uint8_t frm8_hdr[12];
    if (!read_exact_retry(fd, frm8_hdr, 12)) return -1;
    if (memcmp(frm8_hdr, "FRM8", 4) != 0) return -1;
    uint64_t frm8_size = read_u64_be(frm8_hdr + 4);
    uint64_t max_frm8 = file_len - 12ULL;
    if (frm8_size > max_frm8) frm8_size = max_frm8;
    if (frm8_size < 4) return -1;

    uint8_t form_type[4];
    if (!read_exact_retry(fd, form_type, 4)) return -1;
    if (memcmp(form_type, "DSD ", 4) != 0) return -1;

    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    bool is_uncompressed = true;
    uint64_t data_offset = 0;
    uint64_t data_size = 0;

    /* Parse top-level chunks */
    uint64_t parsed_bytes = 4; /* form_type */
    while (parsed_bytes <= frm8_size && (frm8_size - parsed_bytes) >= 12) {
        uint8_t chunk_hdr[12];
        if (!read_exact_retry(fd, chunk_hdr, 12)) break;
        parsed_bytes += 12;

        uint64_t chunk_size = read_u64_be(chunk_hdr + 4);
        if (chunk_size > frm8_size - parsed_bytes) {
            break;
        }

        if (memcmp(chunk_hdr, "PROP", 4) == 0) {
            if (chunk_size < 4) return -1;
            uint8_t prop_type[4];
            if (!read_exact_retry(fd, prop_type, 4)) return -1;
            uint64_t prop_sub_read = 4;

            if (memcmp(prop_type, "SND ", 4) == 0) {
                while (prop_sub_read <= chunk_size && (chunk_size - prop_sub_read) >= 12) {
                    uint8_t sub_hdr[12];
                    if (!read_exact_retry(fd, sub_hdr, 12)) return -1;
                    prop_sub_read += 12;

                    uint64_t sub_size = read_u64_be(sub_hdr + 4);
                    if (sub_size > chunk_size - prop_sub_read) {
                        return -1;
                    }

                    uint64_t consumed = 0;
                    if (memcmp(sub_hdr, "FS  ", 4) == 0 && sub_size >= 4) {
                        uint8_t fs_bytes[4];
                        if (!read_exact_retry(fd, fs_bytes, 4)) return -1;
                        sample_rate = read_u32_be(fs_bytes);
                        consumed = 4;
                    } else if (memcmp(sub_hdr, "CHNL", 4) == 0 && sub_size >= 2) {
                        uint8_t ch_bytes[2];
                        if (!read_exact_retry(fd, ch_bytes, 2)) return -1;
                        channels = read_u16_be(ch_bytes);
                        consumed = 2;
                    } else if (memcmp(sub_hdr, "CMPR", 4) == 0 && sub_size >= 4) {
                        uint8_t cmpr_bytes[4];
                        if (!read_exact_retry(fd, cmpr_bytes, 4)) return -1;
                        if (memcmp(cmpr_bytes, "DSD ", 4) != 0) {
                            is_uncompressed = false;
                        }
                        consumed = 4;
                    }

                    if (sub_size > consumed) {
                        uint64_t skip = sub_size - consumed;
                        if (skip > (uint64_t)INT64_MAX || seek_fd_64(fd, (int64_t)skip, SEEK_CUR) < 0) {
                            return -1;
                        }
                    }
                    prop_sub_read += sub_size;

                    /* DFF sub-chunks are padded to 2-byte boundaries */
                    if ((sub_size & 1ULL) && prop_sub_read < chunk_size) {
                        if (seek_fd_64(fd, 1, SEEK_CUR) < 0) return -1;
                        prop_sub_read += 1;
                    }
                }
            }

            /* Skip any trailing unparsed bytes inside PROP chunk */
            if (prop_sub_read < chunk_size) {
                uint64_t trail = chunk_size - prop_sub_read;
                if (trail > (uint64_t)INT64_MAX || seek_fd_64(fd, (int64_t)trail, SEEK_CUR) < 0) {
                    return -1;
                }
            }
            parsed_bytes += chunk_size;
        } else if (memcmp(chunk_hdr, "DSD ", 4) == 0) {
            int64_t cur = seek_fd_64(fd, 0, SEEK_CUR);
            if (cur < 0 || (uint64_t)cur > file_len) return -1;
            data_offset = (uint64_t)cur;
            uint64_t file_rem = file_len - data_offset;
            data_size = (chunk_size < file_rem) ? chunk_size : file_rem;
            break;
        } else {
            if (chunk_size > (uint64_t)INT64_MAX || seek_fd_64(fd, (int64_t)chunk_size, SEEK_CUR) < 0) {
                return -1;
            }
            parsed_bytes += chunk_size;
        }

        /* Pad top-level chunk to 2-byte boundary if needed */
        if ((chunk_size & 1ULL) && parsed_bytes < frm8_size) {
            if (seek_fd_64(fd, 1, SEEK_CUR) < 0) return -1;
            parsed_bytes += 1;
        }
    }

    if (!is_uncompressed || channels != 2 || sample_rate < 16u ||
        (sample_rate % 16u) != 0 || (sample_rate / 16u) < 44100u ||
        data_offset == 0 || data_size < 4) {
        return -1;
    }

    size_t buf_sz = 16384;
    uint8_t *dff_buf = (uint8_t*)malloc(buf_sz);
    if (!dff_buf) return -1;

    if (data_offset > (uint64_t)INT64_MAX || seek_fd_64(fd, (int64_t)data_offset, SEEK_SET) < 0) {
        free(dff_buf);
        return -1;
    }

    engine->dff_buffer = dff_buf;
    engine->dff_buf_size = buf_sz;
    engine->dff_buf_pos = 0;
    engine->dff_buf_valid = 0;
    engine->data_start_offset = data_offset;
    engine->data_size_bytes = data_size;

    engine->info.format_type = DSD_TYPE_DFF;
    engine->info.dsd_sample_rate = sample_rate;
    engine->info.channels = (uint8_t)channels;
    engine->info.pcm_target_rate = sample_rate / 16u;
    /* In stereo DFF, each DoP frame = 16 DSD samples = 2 bytes per channel * 2 channels = 4 bytes */
    engine->info.total_dop_frames = data_size / ((uint64_t)channels * 2ULL);
    engine->info.current_dop_frame = 0;

    const char *dsd_ver = dsd_version_string(sample_rate);
    snprintf(engine->info.artist, sizeof(engine->info.artist),
             "%s (1-bit / %.3f MHz)", dsd_ver, (double)sample_rate / 1000000.0);
    update_album_label(engine);
    reset_fir_history(engine);

    return 0;
}

int dsd_engine_open_file(dsd_engine_t *engine, const char *path) {
    if (!engine || !path) return -1;
#if defined(_WIN32)
    int fd = _open(path, _O_RDONLY | _O_BINARY);
#else
    int fd = open(path, O_RDONLY);
#endif
    if (fd < 0) return -1;
    return dsd_engine_open_fd(engine, fd);
}

int dsd_engine_open_fd(dsd_engine_t *engine, int fd) {
    if (!engine || fd < 0) {
        if (fd >= 0) {
#if defined(_WIN32)
            _close(fd);
#else
            close(fd);
#endif
        }
        return -1;
    }
    dsd_engine_close(engine);
    engine->file_descriptor = fd;

    if (parse_dsf_header(engine) == 0) {
        return 0;
    }
    free_stream_buffers(engine);
    memset(&engine->info, 0, sizeof(engine->info));

    if (parse_dff_header(engine) == 0) {
        return 0;
    }

    /* If neither DSF nor DFF, close fd and reset all state */
    dsd_engine_close(engine);
    return -1;
}

int dsd_engine_get_info(const dsd_engine_t *engine, dsd_file_info_t *out_info) {
    if (!engine || engine->file_descriptor < 0 || !out_info) return -1;
    *out_info = engine->info;
    return 0;
}

void dsd_engine_set_dac_format(dsd_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth) {
    if (!engine) return;
    if (dac_bit_depth != 0 && dac_bit_depth < 24) {
        /* DoP and 24-bit DSD-to-PCM output require at least 24-bit resolution */
        engine->dac_subslot_size = 0;
        engine->dac_bit_depth = dac_bit_depth;
        return;
    }
    if (dac_subslot_size == 0) {
        engine->dac_subslot_size = 4;
    } else if (dac_subslot_size == 3 || dac_subslot_size == 4) {
        engine->dac_subslot_size = dac_subslot_size;
    } else {
        /* Reject unsupported subslot sizes (e.g. 2-byte 16-bit cannot hold DoP or 24-bit PCM output) */
        engine->dac_subslot_size = 0;
    }
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

static bool load_dsf_block(dsd_engine_t *engine, uint64_t block_index) {
    uint32_t bs = engine->block_size_per_channel;
    if (bs < 2 || !engine->ch_block_buffers[0] || !engine->ch_block_buffers[1]) return false;

    uint64_t block_bytes = (uint64_t)bs * 2ULL;
    if (block_index > UINT64_MAX / block_bytes) return false;
    uint64_t rel_offset = block_index * block_bytes;
    if (rel_offset >= engine->data_size_bytes) return false;
    if (engine->data_start_offset > (uint64_t)INT64_MAX - rel_offset) return false;

    int64_t file_offset = (int64_t)(engine->data_start_offset + rel_offset);
    if (seek_fd_64(engine->file_descriptor, file_offset, SEEK_SET) < 0) return false;

    if (!read_exact_retry(engine->file_descriptor, engine->ch_block_buffers[0], bs)) return false;
    if (!read_exact_retry(engine->file_descriptor, engine->ch_block_buffers[1], bs)) return false;

    engine->current_block_index = block_index;
    engine->offset_in_block = 0;
    engine->block_loaded = true;
    return true;
}

static inline void emit_dsd_frame(
    dsd_engine_t *engine,
    uint8_t *out_buffer,
    size_t *out_byte_pos,
    uint8_t subslot,
    uint8_t marker,
    uint8_t l0,
    uint8_t l1,
    uint8_t r0,
    uint8_t r1) {

    size_t pos = *out_byte_pos;
    if (engine->output_mode == DSD_OUTPUT_PCM) {
        uint32_t ul = (uint32_t)dsd_decimate_push_and_filter(engine->fir_hist[0], l0, l1);
        uint32_t ur = (uint32_t)dsd_decimate_push_and_filter(engine->fir_hist[1], r0, r1);
        if (subslot == 3) {
            out_buffer[pos++] = (uint8_t)(ul & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ul >> 8) & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ul >> 16) & 0xFFu);

            out_buffer[pos++] = (uint8_t)(ur & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ur >> 8) & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ur >> 16) & 0xFFu);
        } else {
            out_buffer[pos++] = 0x00;
            out_buffer[pos++] = (uint8_t)(ul & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ul >> 8) & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ul >> 16) & 0xFFu);

            out_buffer[pos++] = 0x00;
            out_buffer[pos++] = (uint8_t)(ur & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ur >> 8) & 0xFFu);
            out_buffer[pos++] = (uint8_t)((ur >> 16) & 0xFFu);
        }
    } else {
        if (subslot == 3) {
            /* 24-bit DoP PCM: [LSB=byte1, MSB=byte0, Marker] little-endian */
            out_buffer[pos++] = l1;
            out_buffer[pos++] = l0;
            out_buffer[pos++] = marker;

            out_buffer[pos++] = r1;
            out_buffer[pos++] = r0;
            out_buffer[pos++] = marker;
        } else {
            /* 32-bit subslot (UAC2 left-justified): [0x00, LSB=byte1, MSB=byte0, Marker] */
            out_buffer[pos++] = 0x00;
            out_buffer[pos++] = l1;
            out_buffer[pos++] = l0;
            out_buffer[pos++] = marker;

            out_buffer[pos++] = 0x00;
            out_buffer[pos++] = r1;
            out_buffer[pos++] = r0;
            out_buffer[pos++] = marker;
        }
    }
    *out_byte_pos = pos;
}

size_t dsd_engine_read_dop_frames(dsd_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || engine->file_descriptor < 0 || !out_buffer || num_frames == 0) return 0;

    uint8_t subslot = engine->dac_subslot_size;
    if (subslot != 3 && subslot != 4) {
        return 0;
    }
    if (engine->output_mode == DSD_OUTPUT_DOP && engine->dac_bit_depth < 24) {
        return 0;
    }

    size_t frames_written = 0;
    size_t out_byte_pos = 0;

    if (engine->info.format_type == DSD_TYPE_DFF) {
        if (!engine->dff_buffer || engine->dff_buf_size < 4) return 0;

        while (frames_written < num_frames) {
            if (engine->info.current_dop_frame >= engine->info.total_dop_frames) {
                break; /* EOF */
            }

            if (engine->dff_buf_pos + 4 > engine->dff_buf_valid) {
                /* Preserve any leftover 1..3 bytes across refills */
                size_t leftover = (engine->dff_buf_valid > engine->dff_buf_pos)
                                  ? (engine->dff_buf_valid - engine->dff_buf_pos) : 0;
                if (leftover > 0 && engine->dff_buf_pos > 0) {
                    memmove(engine->dff_buffer, engine->dff_buffer + engine->dff_buf_pos, leftover);
                }
                engine->dff_buf_pos = 0;
                engine->dff_buf_valid = leftover;

                while (engine->dff_buf_valid < 4) {
                    uint64_t current_file_bytes = engine->info.current_dop_frame * 4ULL + (uint64_t)engine->dff_buf_valid;
                    if (current_file_bytes >= engine->data_size_bytes) break;

                    uint64_t rem_u64 = engine->data_size_bytes - current_file_bytes;
                    size_t space = engine->dff_buf_size - engine->dff_buf_valid;
                    size_t to_read = (rem_u64 < (uint64_t)space) ? (size_t)rem_u64 : space;
                    if (to_read == 0) break;

                    ssize_t n = read_some_retry(engine->file_descriptor, engine->dff_buffer + engine->dff_buf_valid, to_read);
                    if (n <= 0) break;
                    engine->dff_buf_valid += (size_t)n;
                }

                if (engine->dff_buf_valid < 4) break;
            }

            uint8_t marker = ((engine->info.current_dop_frame & 1ULL) == 0) ? 0x05 : 0xFA;

            /* DFF interleaved stereo bitstream: L0, R0, L1, R1 */
            uint8_t l0 = engine->dff_buffer[engine->dff_buf_pos];
            uint8_t r0 = engine->dff_buffer[engine->dff_buf_pos + 1];
            uint8_t l1 = engine->dff_buffer[engine->dff_buf_pos + 2];
            uint8_t r1 = engine->dff_buffer[engine->dff_buf_pos + 3];

            emit_dsd_frame(engine, out_buffer, &out_byte_pos, subslot, marker, l0, l1, r0, r1);

            engine->dff_buf_pos += 4;
            engine->info.current_dop_frame++;
            frames_written++;
        }
        return frames_written;
    }

    if (engine->info.format_type != DSD_TYPE_DSF) {
        return 0;
    }

    uint32_t bs = engine->block_size_per_channel;
    if (bs < 2 || !engine->ch_block_buffers[0] || !engine->ch_block_buffers[1]) {
        return 0;
    }

    if (!engine->block_loaded) {
        if (engine->info.current_dop_frame >= engine->info.total_dop_frames) return 0;
        if (!load_dsf_block(engine, engine->current_block_index)) {
            return 0;
        }
    }

    while (frames_written < num_frames) {
        if (engine->info.current_dop_frame >= engine->info.total_dop_frames) {
            break; /* EOF */
        }

        if (engine->offset_in_block + 2 > bs) {
            if (!load_dsf_block(engine, engine->current_block_index + 1)) {
                break;
            }
        }

        /*
         * DoP Standard v1.1 Framing:
         * Alternating marker byte: 0x05 on even frames, 0xFA on odd frames.
         * DSF samples are LSB-first in byte -> reverse bits via lookup table.
         */
        uint8_t marker = ((engine->info.current_dop_frame & 1ULL) == 0) ? 0x05 : 0xFA;

        uint8_t l_byte0 = bit_reverse_table[engine->ch_block_buffers[0][engine->offset_in_block]];
        uint8_t l_byte1 = bit_reverse_table[engine->ch_block_buffers[0][engine->offset_in_block + 1]];

        uint8_t r_byte0 = bit_reverse_table[engine->ch_block_buffers[1][engine->offset_in_block]];
        uint8_t r_byte1 = bit_reverse_table[engine->ch_block_buffers[1][engine->offset_in_block + 1]];

        emit_dsd_frame(engine, out_buffer, &out_byte_pos, subslot, marker, l_byte0, l_byte1, r_byte0, r_byte1);

        engine->offset_in_block += 2;
        engine->info.current_dop_frame++;
        frames_written++;
    }

    return frames_written;
}

int dsd_engine_seek(dsd_engine_t *engine, uint64_t dop_frame_index) {
    if (!engine || engine->file_descriptor < 0) return -1;
    if (dop_frame_index > engine->info.total_dop_frames) {
        dop_frame_index = engine->info.total_dop_frames;
    }

    if (engine->info.format_type == DSD_TYPE_DFF) {
        if (dop_frame_index > UINT64_MAX / 4ULL) return -1;
        uint64_t rel_offset = dop_frame_index * 4ULL;
        if (engine->data_start_offset > (uint64_t)INT64_MAX - rel_offset) return -1;
        int64_t file_offset = (int64_t)(engine->data_start_offset + rel_offset);
        if (seek_fd_64(engine->file_descriptor, file_offset, SEEK_SET) < 0) return -1;

        engine->dff_buf_pos = 0;
        engine->dff_buf_valid = 0;
        engine->info.current_dop_frame = dop_frame_index;
        reset_fir_history(engine);
        return 0;
    }

    if (engine->info.format_type != DSD_TYPE_DSF || engine->block_size_per_channel == 0) {
        return -1;
    }

    if (dop_frame_index == engine->info.total_dop_frames) {
        engine->info.current_dop_frame = dop_frame_index;
        engine->block_loaded = false;
        engine->offset_in_block = 0;
        reset_fir_history(engine);
        return 0;
    }

    if (dop_frame_index > UINT64_MAX / 2ULL) return -1;
    uint64_t dsd_bytes_per_ch = dop_frame_index * 2ULL;
    uint32_t bs = engine->block_size_per_channel;
    uint64_t target_block = dsd_bytes_per_ch / (uint64_t)bs;
    uint32_t target_offset = (uint32_t)(dsd_bytes_per_ch % (uint64_t)bs);

    if (!load_dsf_block(engine, target_block)) {
        return -1;
    }

    engine->offset_in_block = target_offset;
    engine->info.current_dop_frame = dop_frame_index;
    reset_fir_history(engine);
    return 0;
}

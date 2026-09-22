#include "dsd_engine.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <math.h>

#if defined(_WIN32)
  #include <io.h>
  #define close _close
#else
  #include <unistd.h>
#endif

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
};

static uint16_t read_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_u64_le(const uint8_t *p) {
    return (uint64_t)read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static uint16_t read_u16_be(const uint8_t *p) {
    return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static uint32_t read_u32_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_u64_be(const uint8_t *p) {
    return ((uint64_t)read_u32_be(p) << 32) | (uint64_t)read_u32_be(p + 4);
}

static int32_t decimate_lut_hi[256];
static int32_t decimate_lut_lo[256];
static bool decimate_lut_initialized = false;

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void init_decimate_lut(void) {
    if (decimate_lut_initialized) return;
    double w[16];
    double sum_w = 0.0;
    for (int k = 0; k < 16; ++k) {
        w[k] = 0.5 - 0.5 * cos((2.0 * M_PI * (k + 0.5)) / 16.0);
        sum_w += w[k];
    }
    double scale = 8388600.0 / sum_w;
    for (int b = 0; b < 256; ++b) {
        double s_hi = 0.0;
        double s_lo = 0.0;
        for (int i = 0; i < 8; ++i) {
            double bit_val = (b & (1 << (7 - i))) ? 1.0 : -1.0;
            s_hi += bit_val * w[i];
            s_lo += bit_val * w[8 + i];
        }
        decimate_lut_hi[b] = (int32_t)(s_hi * scale);
        decimate_lut_lo[b] = (int32_t)(s_lo * scale);
    }
    decimate_lut_initialized = true;
}

static inline int32_t dsd_decimate_sample(uint8_t b0, uint8_t b1) {
    return decimate_lut_hi[b0] + decimate_lut_lo[b1];
}

dsd_engine_t* dsd_engine_create(void) {
    init_decimate_lut();
    dsd_engine_t *engine = (dsd_engine_t*)calloc(1, sizeof(dsd_engine_t));
    if (!engine) return NULL;
    engine->file_descriptor = -1;
    engine->dac_subslot_size = 4;
    engine->dac_bit_depth = 24;
    engine->output_mode = DSD_OUTPUT_DOP;
    return engine;
}

void dsd_engine_set_output_mode(dsd_engine_t *engine, dsd_output_mode_t mode) {
    if (!engine) return;
    engine->output_mode = mode;
    if (mode == DSD_OUTPUT_PCM) {
        engine->info.pcm_target_rate = (engine->info.dsd_sample_rate == 5644800) ? 176400 : 88200;
    } else {
        engine->info.pcm_target_rate = (engine->info.dsd_sample_rate == 5644800) ? 352800 : 176400;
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
    memset(&engine->info, 0, sizeof(engine->info));
    engine->block_loaded = false;
}

void dsd_engine_destroy(dsd_engine_t *engine) {
    if (!engine) return;
    dsd_engine_close(engine);
    free(engine);
}

static int parse_dsf_header(dsd_engine_t *engine) {
    int fd = engine->file_descriptor;
#if defined(_WIN32)
    _lseek(fd, 0, SEEK_SET);
#else
    lseek(fd, 0, SEEK_SET);
#endif

    uint8_t dsd_chunk[28];
    if (read(fd, dsd_chunk, 28) != 28) return -1;
    if (memcmp(dsd_chunk, "DSD ", 4) != 0) return -1;

    uint8_t fmt_chunk[52];
    if (read(fd, fmt_chunk, 52) != 52) return -1;
    if (memcmp(fmt_chunk, "fmt ", 4) != 0) return -1;

    uint32_t channel_count = read_u32_le(fmt_chunk + 20);
    uint32_t sample_rate = read_u32_le(fmt_chunk + 24);
    uint32_t bits_per_sample = read_u32_le(fmt_chunk + 28);
    uint64_t sample_count = read_u64_le(fmt_chunk + 32);
    uint32_t block_size = read_u32_le(fmt_chunk + 40);

    if (channel_count != 2 || bits_per_sample != 1 || block_size == 0) {
        return -1;
    }

    uint8_t data_chunk_hdr[12];
    if (read(fd, data_chunk_hdr, 12) != 12) return -1;
    if (memcmp(data_chunk_hdr, "data", 4) != 0) return -1;

    uint64_t data_size = read_u64_le(data_chunk_hdr + 4) - 12;

    engine->info.format_type = DSD_TYPE_DSF;
    engine->info.dsd_sample_rate = sample_rate;
    engine->info.channels = (uint8_t)channel_count;
    engine->info.pcm_target_rate = (sample_rate == 5644800) ? 352800 : 176400;
    engine->info.total_dop_frames = sample_count / 16;
    engine->info.current_dop_frame = 0;

    engine->block_size_per_channel = block_size;
    engine->data_start_offset = 28 + 52 + 12;
    engine->data_size_bytes = data_size;

    const char *dsd_ver = (sample_rate == 5644800) ? "DSD128" : "DSD64";
    strncpy(engine->info.title, "Native DSD Stream (DoP)", sizeof(engine->info.title) - 1);
    snprintf(engine->info.artist, sizeof(engine->info.artist) - 1, "%s (1-bit / %.3f MHz)", dsd_ver, sample_rate / 1000000.0);
    snprintf(engine->info.album, sizeof(engine->info.album) - 1, "DoP Bitstream @ %u kHz", engine->info.pcm_target_rate);

    for (int i = 0; i < 2; ++i) {
        engine->ch_block_buffers[i] = (uint8_t*)malloc(block_size);
    }

    return 0;
}

static int parse_dff_header(dsd_engine_t *engine) {
    int fd = engine->file_descriptor;
#if defined(_WIN32)
    _lseek(fd, 0, SEEK_SET);
#else
    lseek(fd, 0, SEEK_SET);
#endif

    uint8_t frm8_hdr[12];
    if (read(fd, frm8_hdr, 12) != 12) return -1;
    if (memcmp(frm8_hdr, "FRM8", 4) != 0) return -1;
    uint64_t frm8_size = read_u64_be(frm8_hdr + 4);

    uint8_t form_type[4];
    if (read(fd, form_type, 4) != 4) return -1;
    if (memcmp(form_type, "DSD ", 4) != 0) return -1;

    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    bool is_uncompressed = true;
    uint64_t data_offset = 0;
    uint64_t data_size = 0;

    /* Parse top-level chunks */
    uint64_t parsed_bytes = 4; /* form_type */
    while (parsed_bytes < frm8_size) {
        uint8_t chunk_hdr[12];
        if (read(fd, chunk_hdr, 12) != 12) break;
        parsed_bytes += 12;

        char chunk_id[5] = {0};
        memcpy(chunk_id, chunk_hdr, 4);
        uint64_t chunk_size = read_u64_be(chunk_hdr + 4);

        if (memcmp(chunk_id, "PROP", 4) == 0 && chunk_size >= 4) {
            uint8_t prop_type[4];
            if (read(fd, prop_type, 4) != 4) break;
            parsed_bytes += 4;
            uint64_t prop_sub_read = 4;

            if (memcmp(prop_type, "SND ", 4) == 0) {
                while (prop_sub_read + 12 <= chunk_size) {
                    uint8_t sub_hdr[12];
                    if (read(fd, sub_hdr, 12) != 12) break;
                    prop_sub_read += 12;
                    parsed_bytes += 12;

                    char sub_id[5] = {0};
                    memcpy(sub_id, sub_hdr, 4);
                    uint64_t sub_size = read_u64_be(sub_hdr + 4);

                    if (memcmp(sub_id, "FS  ", 4) == 0 && sub_size >= 4) {
                        uint8_t fs_bytes[4];
                        if (read(fd, fs_bytes, 4) == 4) {
                            sample_rate = read_u32_be(fs_bytes);
                        }
                        if (sub_size > 4) {
#if defined(_WIN32)
                            _lseek(fd, (long)(sub_size - 4), SEEK_CUR);
#else
                            lseek(fd, (off_t)(sub_size - 4), SEEK_CUR);
#endif
                        }
                    } else if (memcmp(sub_id, "CHNL", 4) == 0 && sub_size >= 2) {
                        uint8_t ch_bytes[2];
                        if (read(fd, ch_bytes, 2) == 2) {
                            channels = read_u16_be(ch_bytes);
                        }
                        if (sub_size > 2) {
#if defined(_WIN32)
                            _lseek(fd, (long)(sub_size - 2), SEEK_CUR);
#else
                            lseek(fd, (off_t)(sub_size - 2), SEEK_CUR);
#endif
                        }
                    } else if (memcmp(sub_id, "CMPR", 4) == 0 && sub_size >= 4) {
                        uint8_t cmpr_bytes[4];
                        if (read(fd, cmpr_bytes, 4) == 4) {
                            if (memcmp(cmpr_bytes, "DSD ", 4) != 0) {
                                is_uncompressed = false;
                            }
                        }
                        if (sub_size > 4) {
#if defined(_WIN32)
                            _lseek(fd, (long)(sub_size - 4), SEEK_CUR);
#else
                            lseek(fd, (off_t)(sub_size - 4), SEEK_CUR);
#endif
                        }
                    } else {
#if defined(_WIN32)
                        _lseek(fd, (long)sub_size, SEEK_CUR);
#else
                        lseek(fd, (off_t)sub_size, SEEK_CUR);
#endif
                    }
                    prop_sub_read += sub_size;
                    parsed_bytes += sub_size;
                }
            } else {
#if defined(_WIN32)
                _lseek(fd, (long)(chunk_size - 4), SEEK_CUR);
#else
                lseek(fd, (off_t)(chunk_size - 4), SEEK_CUR);
#endif
                parsed_bytes += (chunk_size - 4);
            }
        } else if (memcmp(chunk_id, "DSD ", 4) == 0) {
#if defined(_WIN32)
            data_offset = (uint64_t)_lseek(fd, 0, SEEK_CUR);
#else
            data_offset = (uint64_t)lseek(fd, 0, SEEK_CUR);
#endif
            data_size = chunk_size;
            break;
        } else {
            /* Skip unknown chunk */
#if defined(_WIN32)
            _lseek(fd, (long)chunk_size, SEEK_CUR);
#else
            lseek(fd, (off_t)chunk_size, SEEK_CUR);
#endif
            parsed_bytes += chunk_size;
        }

        /* Pad to 2-byte boundary if needed */
        if (chunk_size & 1) {
#if defined(_WIN32)
            _lseek(fd, 1, SEEK_CUR);
#else
            lseek(fd, 1, SEEK_CUR);
#endif
            parsed_bytes += 1;
        }
    }

    if (!is_uncompressed || channels != 2 || sample_rate == 0 || data_offset == 0 || data_size == 0) {
        return -1;
    }

    engine->info.format_type = DSD_TYPE_DFF;
    engine->info.dsd_sample_rate = sample_rate;
    engine->info.channels = (uint8_t)channels;
    engine->info.pcm_target_rate = (sample_rate == 5644800) ? 352800 : ((sample_rate == 11289600) ? 705600 : 176400);
    /* In stereo DFF, each DoP frame = 16 DSD samples = 2 bytes per channel * 2 channels = 4 bytes */
    engine->info.total_dop_frames = data_size / (channels * 2);
    engine->info.current_dop_frame = 0;

    engine->data_start_offset = data_offset;
    engine->data_size_bytes = data_size;

    const char *dsd_ver = (sample_rate == 5644800) ? "DSD128" : ((sample_rate == 11289600) ? "DSD256" : "DSD64");
    strncpy(engine->info.title, "Native DSD Stream (DSDIFF DoP)", sizeof(engine->info.title) - 1);
    snprintf(engine->info.artist, sizeof(engine->info.artist) - 1, "%s (1-bit / %.3f MHz)", dsd_ver, sample_rate / 1000000.0);
    snprintf(engine->info.album, sizeof(engine->info.album) - 1, "DoP Bitstream @ %u kHz", engine->info.pcm_target_rate);

    /* Allocate DFF chunk read buffer: 16384 bytes (4096 stereo frames) */
    engine->dff_buf_size = 16384;
    engine->dff_buffer = (uint8_t*)malloc(engine->dff_buf_size);
    engine->dff_buf_pos = 0;
    engine->dff_buf_valid = 0;

#if defined(_WIN32)
    _lseek(fd, (long)data_offset, SEEK_SET);
#else
    lseek(fd, (off_t)data_offset, SEEK_SET);
#endif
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
    if (!engine || fd < 0) return -1;
    dsd_engine_close(engine);
    engine->file_descriptor = fd;

    if (parse_dsf_header(engine) == 0) {
        return 0;
    }

    if (parse_dff_header(engine) == 0) {
        return 0;
    }

    /* If neither DSF nor DFF, close fd */
#if defined(_WIN32)
    _close(fd);
#else
    close(fd);
#endif
    engine->file_descriptor = -1;
    return -1;
}

int dsd_engine_get_info(const dsd_engine_t *engine, dsd_file_info_t *out_info) {
    if (!engine || engine->file_descriptor < 0 || !out_info) return -1;
    *out_info = engine->info;
    return 0;
}

void dsd_engine_set_dac_format(dsd_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth) {
    if (!engine) return;
    engine->dac_subslot_size = dac_subslot_size ? dac_subslot_size : 4;
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

static bool load_dsf_block(dsd_engine_t *engine, uint64_t block_index) {
    uint32_t bs = engine->block_size_per_channel;
    uint64_t file_offset = engine->data_start_offset + block_index * (uint64_t)(bs * 2);

#if defined(_WIN32)
    if (_lseek(engine->file_descriptor, file_offset, SEEK_SET) < 0) return false;
#else
    if (lseek(engine->file_descriptor, file_offset, SEEK_SET) < 0) return false;
#endif

    if (read(engine->file_descriptor, engine->ch_block_buffers[0], bs) != (ssize_t)bs) return false;
    if (read(engine->file_descriptor, engine->ch_block_buffers[1], bs) != (ssize_t)bs) return false;

    engine->current_block_index = block_index;
    engine->offset_in_block = 0;
    engine->block_loaded = true;
    return true;
}

size_t dsd_engine_read_dop_frames(dsd_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || engine->file_descriptor < 0 || !out_buffer || num_frames == 0) return 0;

    size_t frames_written = 0;
    uint8_t subslot = engine->dac_subslot_size;
    size_t out_byte_pos = 0;

    if (engine->info.format_type == DSD_TYPE_DFF) {
        while (frames_written < num_frames) {
            if (engine->info.current_dop_frame >= engine->info.total_dop_frames) {
                break; /* EOF */
            }

            if (engine->dff_buf_pos + 4 > engine->dff_buf_valid) {
                /* Refill DFF buffer */
                size_t remaining_in_file = 0;
                uint64_t current_file_bytes = engine->info.current_dop_frame * 4;
                if (current_file_bytes < engine->data_size_bytes) {
                    remaining_in_file = (size_t)(engine->data_size_bytes - current_file_bytes);
                }
                size_t to_read = engine->dff_buf_size;
                if (to_read > remaining_in_file) to_read = remaining_in_file;
                if (to_read < 4) break;

                ssize_t n = read(engine->file_descriptor, engine->dff_buffer, to_read);
                if (n <= 0) break;
                engine->dff_buf_valid = (size_t)n;
                engine->dff_buf_pos = 0;
            }

            uint8_t marker = ((engine->info.current_dop_frame & 1) == 0) ? 0x05 : 0xFA;

            /* DFF interleaved stereo bitstream: L0, R0, L1, R1 */
            uint8_t l0 = engine->dff_buffer[engine->dff_buf_pos];
            uint8_t r0 = engine->dff_buffer[engine->dff_buf_pos + 1];
            uint8_t l1 = engine->dff_buffer[engine->dff_buf_pos + 2];
            uint8_t r1 = engine->dff_buffer[engine->dff_buf_pos + 3];

            if (engine->output_mode == DSD_OUTPUT_PCM) {
                int32_t l_pcm = dsd_decimate_sample(l0, l1);
                int32_t r_pcm = dsd_decimate_sample(r0, r1);
                if (subslot == 3) {
                    out_buffer[out_byte_pos++] = (uint8_t)(l_pcm & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 8) & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 16) & 0xFF);

                    out_buffer[out_byte_pos++] = (uint8_t)(r_pcm & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 8) & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 16) & 0xFF);
                } else {
                    out_buffer[out_byte_pos++] = 0x00;
                    out_buffer[out_byte_pos++] = (uint8_t)(l_pcm & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 8) & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 16) & 0xFF);

                    out_buffer[out_byte_pos++] = 0x00;
                    out_buffer[out_byte_pos++] = (uint8_t)(r_pcm & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 8) & 0xFF);
                    out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 16) & 0xFF);
                }
            } else {
                if (subslot == 3) {
                    /* 24-bit DoP PCM: [LSB=byte1, MSB=byte0, Marker] little-endian */
                    out_buffer[out_byte_pos++] = l1;
                    out_buffer[out_byte_pos++] = l0;
                    out_buffer[out_byte_pos++] = marker;

                    out_buffer[out_byte_pos++] = r1;
                    out_buffer[out_byte_pos++] = r0;
                    out_buffer[out_byte_pos++] = marker;
                } else {
                    /* 32-bit subslot (UAC2 left-justified): [0x00, LSB=byte1, MSB=byte0, Marker] */
                    out_buffer[out_byte_pos++] = 0x00;
                    out_buffer[out_byte_pos++] = l1;
                    out_buffer[out_byte_pos++] = l0;
                    out_buffer[out_byte_pos++] = marker;

                    out_buffer[out_byte_pos++] = 0x00;
                    out_buffer[out_byte_pos++] = r1;
                    out_buffer[out_byte_pos++] = r0;
                    out_buffer[out_byte_pos++] = marker;
                }
            }

            engine->dff_buf_pos += 4;
            engine->info.current_dop_frame++;
            frames_written++;
        }
        return frames_written;
    }

    uint32_t bs = engine->block_size_per_channel;

    if (!engine->block_loaded) {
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
        uint8_t marker = ((engine->info.current_dop_frame & 1) == 0) ? 0x05 : 0xFA;

        uint8_t l_byte0 = bit_reverse_table[engine->ch_block_buffers[0][engine->offset_in_block]];
        uint8_t l_byte1 = bit_reverse_table[engine->ch_block_buffers[0][engine->offset_in_block + 1]];

        uint8_t r_byte0 = bit_reverse_table[engine->ch_block_buffers[1][engine->offset_in_block]];
        uint8_t r_byte1 = bit_reverse_table[engine->ch_block_buffers[1][engine->offset_in_block + 1]];

        if (engine->output_mode == DSD_OUTPUT_PCM) {
            int32_t l_pcm = dsd_decimate_sample(l_byte0, l_byte1);
            int32_t r_pcm = dsd_decimate_sample(r_byte0, r_byte1);
            if (subslot == 3) {
                out_buffer[out_byte_pos++] = (uint8_t)(l_pcm & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 8) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 16) & 0xFF);

                out_buffer[out_byte_pos++] = (uint8_t)(r_pcm & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 8) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 16) & 0xFF);
            } else {
                out_buffer[out_byte_pos++] = 0x00;
                out_buffer[out_byte_pos++] = (uint8_t)(l_pcm & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 8) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((l_pcm >> 16) & 0xFF);

                out_buffer[out_byte_pos++] = 0x00;
                out_buffer[out_byte_pos++] = (uint8_t)(r_pcm & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 8) & 0xFF);
                out_buffer[out_byte_pos++] = (uint8_t)((r_pcm >> 16) & 0xFF);
            }
        } else {
            if (subslot == 3) {
                /* 24-bit DoP PCM: [LSB=byte1, MSB=byte0, Marker] little-endian */
                out_buffer[out_byte_pos++] = l_byte1;
                out_buffer[out_byte_pos++] = l_byte0;
                out_buffer[out_byte_pos++] = marker;

                out_buffer[out_byte_pos++] = r_byte1;
                out_buffer[out_byte_pos++] = r_byte0;
                out_buffer[out_byte_pos++] = marker;
            } else {
                /* 32-bit subslot (UAC2 left-justified): [0x00, LSB=byte1, MSB=byte0, Marker] */
                out_buffer[out_byte_pos++] = 0x00;
                out_buffer[out_byte_pos++] = l_byte1;
                out_buffer[out_byte_pos++] = l_byte0;
                out_buffer[out_byte_pos++] = marker;

                out_buffer[out_byte_pos++] = 0x00;
                out_buffer[out_byte_pos++] = r_byte1;
                out_buffer[out_byte_pos++] = r_byte0;
                out_buffer[out_byte_pos++] = marker;
            }
        }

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
        uint64_t file_offset = engine->data_start_offset + dop_frame_index * 4;
#if defined(_WIN32)
        if (_lseek(engine->file_descriptor, (long)file_offset, SEEK_SET) < 0) return -1;
#else
        if (lseek(engine->file_descriptor, (off_t)file_offset, SEEK_SET) < 0) return -1;
#endif
        engine->dff_buf_pos = 0;
        engine->dff_buf_valid = 0;
        engine->info.current_dop_frame = dop_frame_index;
        return 0;
    }

    uint64_t dsd_bytes_per_ch = dop_frame_index * 2;
    uint32_t bs = engine->block_size_per_channel;
    uint64_t target_block = dsd_bytes_per_ch / bs;
    uint32_t target_offset = (uint32_t)(dsd_bytes_per_ch % bs);

    if (!load_dsf_block(engine, target_block)) {
        return -1;
    }

    engine->offset_in_block = target_offset;
    engine->info.current_dop_frame = dop_frame_index;
    return 0;
}

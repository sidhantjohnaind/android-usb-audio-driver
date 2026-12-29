#include "aiff_engine.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <math.h>
#include <errno.h>
#include <limits.h>

#define DECODE_SCRATCH_FRAMES 2048
#define MAX_FRAME_BYTES       (8 * 4) /* up to 8 channels, 32-bit PCM */

struct aiff_engine_t {
    int               fd;
    bool              is_open;
    bool              is_little_endian; /* true for AIFC "sowt" */
    aiff_file_info_t  info;
    uint64_t          ssnd_data_offset;
    uint64_t          ssnd_data_bytes;
    uint8_t           dac_subslot_size;
    uint8_t           dac_bit_depth;
    uint8_t          *temp_buf;
    size_t            temp_buf_cap;
};

static inline uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static double decode_ieee80_be(const uint8_t *b) {
    int expon = (((int)b[0] & 0x7F) << 8) | (int)b[1];
    uint32_t hi = rd_be32(b + 2);
    uint32_t lo = rd_be32(b + 6);
    if (expon == 0 && hi == 0 && lo == 0) return 0.0;
    if (expon == 0x7FFF) return 0.0; /* Inf / NaN */
    int true_exp = (expon == 0) ? -16382 : (expon - 16383);
    double f = ldexp((double)hi, true_exp - 31) + ldexp((double)lo, true_exp - 63);
    return (b[0] & 0x80u) ? -f : f;
}

static ssize_t pread_exact(int fd, void *buf, size_t len, uint64_t offset) {
    if (offset > (uint64_t)INT64_MAX) return -1;
    size_t done = 0;
    uint8_t *p = (uint8_t*)buf;
    while (done < len) {
        if (offset > (uint64_t)INT64_MAX - (uint64_t)done) break;
        ssize_t n = pread(fd, p + done, len - done, (off_t)(offset + (uint64_t)done));
        if (n > 0) {
            done += (size_t)n;
        } else if (n == 0) {
            break; /* EOF */
        } else {
            if (errno == EINTR) continue;
            return (done > 0) ? (ssize_t)done : -1;
        }
    }
    return (ssize_t)done;
}

static void copy_tag_text(char *dst, size_t dst_cap, const uint8_t *src, size_t len) {
    if (!dst || dst_cap == 0) return;
    size_t c = len < dst_cap - 1 ? len : dst_cap - 1;
    memcpy(dst, src, c);
    dst[c] = '\0';
}

aiff_engine_t* aiff_engine_create(void) {
    aiff_engine_t *e = (aiff_engine_t*)calloc(1, sizeof(aiff_engine_t));
    if (!e) return NULL;

    e->fd = -1;
    e->dac_subslot_size = 3;
    e->dac_bit_depth = 24;
    e->temp_buf_cap = (size_t)DECODE_SCRATCH_FRAMES * MAX_FRAME_BYTES;
    e->temp_buf = (uint8_t*)malloc(e->temp_buf_cap);
    if (!e->temp_buf) {
        free(e);
        return NULL;
    }
    return e;
}

int aiff_engine_open_fd(aiff_engine_t *engine, int fd) {
    if (!engine || fd < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    aiff_engine_close(engine);

    uint8_t hdr[12];
    if (pread_exact(fd, hdr, 12, 0) != 12) goto fail;
    if (memcmp(hdr, "FORM", 4) != 0) goto fail;
    bool is_aifc = false;
    if (memcmp(hdr + 8, "AIFC", 4) == 0) is_aifc = true;
    else if (memcmp(hdr + 8, "AIFF", 4) != 0) goto fail;

    off_t fl = lseek(fd, 0, SEEK_END);
    if (fl <= 12) goto fail;
    uint64_t file_len = (uint64_t)fl;

    memset(&engine->info, 0, sizeof(engine->info));
    bool found_comm = false;
    bool found_ssnd = false;
    bool is_sowt = false;
    uint64_t ssnd_off = 0;
    uint64_t ssnd_len = 0;

    uint64_t pos = 12;
    while (pos <= file_len && (file_len - pos) >= 8) {
        uint8_t chdr[8];
        if (pread_exact(fd, chdr, 8, pos) != 8) break;
        uint32_t csize = rd_be32(chdr + 4);
        uint64_t body_off = pos + 8;

        if (memcmp(chdr, "COMM", 4) == 0) {
            if (csize < 18 || (is_aifc && csize < 22)) goto fail;
            if ((uint64_t)csize > file_len - body_off) goto fail;

            uint8_t comm[26];
            size_t to_read = (csize < sizeof(comm)) ? (size_t)csize : sizeof(comm);
            if (pread_exact(fd, comm, to_read, body_off) != (ssize_t)to_read) goto fail;

            uint16_t ch = rd_be16(comm);
            uint32_t frames = rd_be32(comm + 2);
            uint16_t bits = rd_be16(comm + 6);
            double rate = decode_ieee80_be(comm + 8);
            is_sowt = false;
            if (is_aifc) {
                if (to_read < 22) goto fail;
                if (memcmp(comm + 18, "sowt", 4) == 0) {
                    is_sowt = true;
                } else if (memcmp(comm + 18, "NONE", 4) != 0) {
                    /* Compressed AIFC codecs (e.g. ima4/alaw) are not uncompressed PCM */
                    goto fail;
                }
            }
            if (ch < 1 || ch > 8 || !isfinite(rate) || rate < 1.0 || rate > 768000.0 ||
                (bits != 16 && bits != 24 && bits != 32)) {
                goto fail;
            }
            engine->info.channels = (uint8_t)ch;
            engine->info.bits_per_sample = (uint8_t)bits;
            engine->info.sample_rate = (uint32_t)llround(rate);
            engine->info.total_frames = frames;
            found_comm = true;
        } else if (memcmp(chdr, "SSND", 4) == 0) {
            if (csize < 8 || (uint64_t)csize > file_len - body_off) goto fail;
            uint8_t ssnd_meta[8];
            if (pread_exact(fd, ssnd_meta, 8, body_off) != 8) goto fail;

            uint32_t data_offset = rd_be32(ssnd_meta);
            uint64_t hdr_plus_off = 8ULL + (uint64_t)data_offset;
            if (hdr_plus_off > (uint64_t)csize) goto fail;
            if (body_off > UINT64_MAX - hdr_plus_off) goto fail;
            ssnd_off = body_off + hdr_plus_off;
            if (ssnd_off > file_len) goto fail;

            uint64_t chunk_rem = (uint64_t)csize - hdr_plus_off;
            uint64_t file_rem = file_len - ssnd_off;
            ssnd_len = (chunk_rem < file_rem) ? chunk_rem : file_rem;
            found_ssnd = true;
        } else if (memcmp(chdr, "NAME", 4) == 0 && csize > 0) {
            uint8_t txt[256];
            size_t avail = (size_t)((file_len - body_off < (uint64_t)csize) ? (file_len - body_off) : (uint64_t)csize);
            size_t to_read = (avail < sizeof(txt) - 1) ? avail : (sizeof(txt) - 1);
            if (to_read > 0 && pread_exact(fd, txt, to_read, body_off) == (ssize_t)to_read) {
                copy_tag_text(engine->info.title, sizeof(engine->info.title), txt, to_read);
            }
        } else if (memcmp(chdr, "AUTH", 4) == 0 && csize > 0) {
            uint8_t txt[256];
            size_t avail = (size_t)((file_len - body_off < (uint64_t)csize) ? (file_len - body_off) : (uint64_t)csize);
            size_t to_read = (avail < sizeof(txt) - 1) ? avail : (sizeof(txt) - 1);
            if (to_read > 0 && pread_exact(fd, txt, to_read, body_off) == (ssize_t)to_read) {
                copy_tag_text(engine->info.artist, sizeof(engine->info.artist), txt, to_read);
            }
        } else if (memcmp(chdr, "ANNO", 4) == 0 && csize > 0) {
            uint8_t txt[256];
            size_t avail = (size_t)((file_len - body_off < (uint64_t)csize) ? (file_len - body_off) : (uint64_t)csize);
            size_t to_read = (avail < sizeof(txt) - 1) ? avail : (sizeof(txt) - 1);
            if (to_read > 0 && pread_exact(fd, txt, to_read, body_off) == (ssize_t)to_read) {
                copy_tag_text(engine->info.album, sizeof(engine->info.album), txt, to_read);
            }
        }

        uint64_t advance = 8ULL + (uint64_t)csize + (uint64_t)(csize & 1u);
        if (advance > file_len - pos) break;
        pos += advance;
    }

    if (!found_comm || !found_ssnd) goto fail;

    uint64_t src_frame_bytes = (uint64_t)(engine->info.bits_per_sample / 8) * (uint64_t)engine->info.channels;
    if (src_frame_bytes == 0) goto fail;
    uint64_t max_frames = ssnd_len / src_frame_bytes;
    if (engine->info.total_frames > max_frames) {
        engine->info.total_frames = max_frames;
    }

    engine->fd = fd;
    engine->is_open = true;
    engine->is_little_endian = is_sowt;
    engine->ssnd_data_offset = ssnd_off;
    engine->ssnd_data_bytes = ssnd_len;
    engine->info.current_frame = 0;
    return 0;

fail:
    memset(&engine->info, 0, sizeof(engine->info));
    close(fd);
    return -1;
}

int aiff_engine_open_file(aiff_engine_t *engine, const char *path) {
    if (!engine || !path) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    return aiff_engine_open_fd(engine, fd);
}

int aiff_engine_get_info(const aiff_engine_t *engine, aiff_file_info_t *out_info) {
    if (!engine || !engine->is_open || !out_info) return -1;
    *out_info = engine->info;
    return 0;
}

void aiff_engine_set_dac_format(aiff_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth) {
    if (!engine) return;
    if (dac_subslot_size == 2 || dac_subslot_size == 3 || dac_subslot_size == 4) {
        engine->dac_subslot_size = dac_subslot_size;
    } else {
        engine->dac_subslot_size = 3;
    }
    engine->dac_bit_depth = dac_bit_depth ? dac_bit_depth : 24;
}

size_t aiff_engine_read_frames(aiff_engine_t *engine, uint8_t *out_buffer, size_t num_frames) {
    if (!engine || !engine->is_open || !engine->temp_buf || !out_buffer || num_frames == 0) return 0;

    size_t src_bps = engine->info.bits_per_sample / 8;
    uint8_t channels = engine->info.channels;
    if ((src_bps != 2 && src_bps != 3 && src_bps != 4) || channels < 1 || channels > 8) {
        return 0;
    }

    size_t src_frame_bytes = src_bps * (size_t)channels;
    uint64_t max_ssnd_frames = engine->ssnd_data_bytes / (uint64_t)src_frame_bytes;
    uint64_t frame_limit = (engine->info.total_frames < max_ssnd_frames)
                           ? engine->info.total_frames : max_ssnd_frames;

    if (engine->info.current_frame >= frame_limit) return 0;

    uint8_t dst_sub = engine->dac_subslot_size;
    if (dst_sub != 2 && dst_sub != 3 && dst_sub != 4) {
        dst_sub = 3;
    }

    size_t total_got_frames = 0;
    size_t frames_left = num_frames;
    size_t out_byte_pos = 0;

    while (frames_left > 0 && engine->info.current_frame < frame_limit) {
        uint64_t rem = frame_limit - engine->info.current_frame;
        size_t chunk_frames = frames_left;
        if (chunk_frames > DECODE_SCRATCH_FRAMES) chunk_frames = DECODE_SCRATCH_FRAMES;
        if ((uint64_t)chunk_frames > rem) chunk_frames = (size_t)rem;

        size_t req_bytes = chunk_frames * src_frame_bytes;
        if (req_bytes > engine->temp_buf_cap) {
            chunk_frames = engine->temp_buf_cap / src_frame_bytes;
            if (chunk_frames == 0) break;
            req_bytes = chunk_frames * src_frame_bytes;
        }

        if (engine->info.current_frame > UINT64_MAX / (uint64_t)src_frame_bytes) break;
        uint64_t byte_off = engine->info.current_frame * (uint64_t)src_frame_bytes;
        if (byte_off >= engine->ssnd_data_bytes) break;
        uint64_t avail_bytes = engine->ssnd_data_bytes - byte_off;
        if ((uint64_t)req_bytes > avail_bytes) {
            chunk_frames = (size_t)(avail_bytes / (uint64_t)src_frame_bytes);
            if (chunk_frames == 0) break;
            req_bytes = chunk_frames * src_frame_bytes;
        }

        if (engine->ssnd_data_offset > UINT64_MAX - byte_off) break;
        uint64_t read_off = engine->ssnd_data_offset + byte_off;

        ssize_t got_bytes = pread_exact(engine->fd, engine->temp_buf, req_bytes, read_off);
        if (got_bytes <= 0) break;

        size_t got_frames = (size_t)got_bytes / src_frame_bytes;
        if (got_frames == 0) break;

        size_t total_samples = got_frames * (size_t)channels;
        for (size_t i = 0; i < total_samples; i++) {
            const uint8_t *sp = engine->temp_buf + i * src_bps;
            uint32_t u32 = 0;
            if (src_bps == 2) {
                uint16_t u16 = engine->is_little_endian
                    ? (uint16_t)((uint16_t)sp[0] | ((uint16_t)sp[1] << 8))
                    : (uint16_t)(((uint16_t)sp[0] << 8) | (uint16_t)sp[1]);
                u32 = (uint32_t)u16 << 16;
            } else if (src_bps == 3) {
                uint32_t u24 = engine->is_little_endian
                    ? ((uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16))
                    : (((uint32_t)sp[0] << 16) | ((uint32_t)sp[1] << 8) | (uint32_t)sp[2]);
                u32 = u24 << 8;
            } else {
                u32 = engine->is_little_endian
                    ? ((uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16) | ((uint32_t)sp[3] << 24))
                    : (((uint32_t)sp[0] << 24) | ((uint32_t)sp[1] << 16) | ((uint32_t)sp[2] << 8) | (uint32_t)sp[3]);
            }

            uint8_t *dp = out_buffer + out_byte_pos;
            if (dst_sub == 2) {
                dp[0] = (uint8_t)((u32 >> 16) & 0xFFu);
                dp[1] = (uint8_t)((u32 >> 24) & 0xFFu);
            } else if (dst_sub == 3) {
                dp[0] = (uint8_t)((u32 >> 8) & 0xFFu);
                dp[1] = (uint8_t)((u32 >> 16) & 0xFFu);
                dp[2] = (uint8_t)((u32 >> 24) & 0xFFu);
            } else {
                dp[0] = (uint8_t)(u32 & 0xFFu);
                dp[1] = (uint8_t)((u32 >> 8) & 0xFFu);
                dp[2] = (uint8_t)((u32 >> 16) & 0xFFu);
                dp[3] = (uint8_t)((u32 >> 24) & 0xFFu);
            }
            out_byte_pos += dst_sub;
        }

        engine->info.current_frame += got_frames;
        total_got_frames += got_frames;
        frames_left -= got_frames;

        if (got_frames < chunk_frames) break;
    }

    return total_got_frames;
}

int aiff_engine_seek(aiff_engine_t *engine, uint64_t frame_index) {
    if (!engine || !engine->is_open) return -1;
    if (frame_index > engine->info.total_frames) {
        frame_index = engine->info.total_frames;
    }
    engine->info.current_frame = frame_index;
    return 0;
}

void aiff_engine_close(aiff_engine_t *engine) {
    if (!engine) return;
    if (engine->fd >= 0) {
        close(engine->fd);
        engine->fd = -1;
    }
    engine->is_open = false;
    engine->is_little_endian = false;
    engine->ssnd_data_offset = 0;
    engine->ssnd_data_bytes = 0;
    memset(&engine->info, 0, sizeof(engine->info));
}

void aiff_engine_destroy(aiff_engine_t *engine) {
    if (!engine) return;
    aiff_engine_close(engine);
    free(engine->temp_buf);
    free(engine);
}

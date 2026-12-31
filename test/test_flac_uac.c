#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#if defined(__linux__) && defined(__GLIBC__)
#include <sys/syscall.h>
#endif

#include "../driver/src/main/cpp/uac_defs.h"
#include "../driver/src/main/cpp/uac_parser.h"
#include "../driver/src/main/cpp/uac_control.h"
#include "../driver/src/main/cpp/uac_streamer.h"
#include "../driver/src/main/cpp/flac_engine.h"
#include "../driver/src/main/cpp/wav_engine.h"
#include "../driver/src/main/cpp/aiff_engine.h"
#include "../driver/src/main/cpp/dsd_engine.h"
#include "../driver/src/main/cpp/resampler.h"
#include "../driver/src/main/cpp/crossfeed.h"
#include "../driver/src/main/cpp/equalizer.h"
#include "../driver/src/main/cpp/convolver.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_failures = 0;

#define TEST_CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static int create_temp_fd(const void *data, size_t len) {
    char path[] = "/tmp/bitperfect_test_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);

    const uint8_t *p = (const uint8_t*)data;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        done += (size_t)n;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool fd_is_closed(int fd) {
    errno = 0;
    int r = fcntl(fd, F_GETFD);
    return (r == -1 && errno == EBADF);
}

#if defined(__linux__) && defined(__GLIBC__)
static int    g_read_hook_fd = -1;
static size_t g_read_hook_max_chunk = 0;
static size_t g_read_hook_eof_after = SIZE_MAX;
static size_t g_read_hook_total = 0;

static void read_hook_reset(void) {
    g_read_hook_fd = -1;
    g_read_hook_max_chunk = 0;
    g_read_hook_eof_after = SIZE_MAX;
    g_read_hook_total = 0;
}

ssize_t read(int fd, void *buf, size_t count) {
    if (g_read_hook_fd >= 0 && fd == g_read_hook_fd) {
        if (g_read_hook_eof_after != SIZE_MAX) {
            if (g_read_hook_total >= g_read_hook_eof_after) {
                return 0;
            }
            size_t rem = g_read_hook_eof_after - g_read_hook_total;
            if (count > rem) count = rem;
        }
        if (g_read_hook_max_chunk > 0 && count > g_read_hook_max_chunk) {
            count = g_read_hook_max_chunk;
        }
    }
    ssize_t n = (ssize_t)syscall(SYS_read, fd, buf, count);
    if (g_read_hook_fd >= 0 && fd == g_read_hook_fd && n > 0) {
        g_read_hook_total += (size_t)n;
    }
    return n;
}
#endif

static uint8_t flac_crc8(const uint8_t *data, size_t len) {
    uint8_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

static uint16_t flac_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x8005u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void wr_be16(uint8_t *p, uint16_t v);
static void wr_be32(uint8_t *p, uint32_t v);

static int make_verbatim_flac_fd(uint32_t rate, const int32_t *samples_l, const int32_t *samples_r,
                                 size_t block_size, size_t num_frames_blocks) {
    size_t total_samples = block_size * num_frames_blocks;
    size_t frame_bytes = 7 + 2 * (1 + block_size * 3) + 2;
    size_t cap = 4 + 4 + 34 + num_frames_blocks * frame_bytes;
    uint8_t *buf = (uint8_t*)calloc(1, cap);
    if (!buf) return -1;

    size_t pos = 0;
    memcpy(buf + pos, "fLaC", 4); pos += 4;
    /* STREAMINFO block header: is_last=1, type=0, length=34 */
    buf[pos++] = 0x80;
    buf[pos++] = 0x00; buf[pos++] = 0x00; buf[pos++] = 0x22;
    wr_be16(buf + pos, (uint16_t)block_size); pos += 2;
    wr_be16(buf + pos, (uint16_t)block_size); pos += 2;
    pos += 6; /* min/max frame size = 0 (unknown) */
    uint8_t ch = 2, bps = 24;
    buf[pos++] = (uint8_t)((rate >> 12) & 0xFFu);
    buf[pos++] = (uint8_t)((rate >> 4) & 0xFFu);
    buf[pos++] = (uint8_t)(((rate & 0x0Fu) << 4) | (((ch - 1) & 0x07u) << 1) | (((bps - 1) >> 4) & 0x01u));
    buf[pos++] = (uint8_t)((((bps - 1) & 0x0Fu) << 4) | (uint8_t)(((uint64_t)total_samples >> 32) & 0x0Fu));
    wr_be32(buf + pos, (uint32_t)(total_samples & 0xFFFFFFFFu)); pos += 4;
    pos += 16; /* MD5 = 0 */

    for (size_t fi = 0; fi < num_frames_blocks; fi++) {
        size_t fstart = pos;
        buf[pos++] = 0xFF;
        buf[pos++] = 0xF8; /* sync + fixed block size */
        buf[pos++] = 0x60; /* blocksize=8-bit (bs-1), sample rate=from STREAMINFO */
        buf[pos++] = 0x1C; /* channels=stereo(0001), sample_size=24-bit(110), reserved=0 */
        buf[pos++] = (uint8_t)(fi & 0x7Fu); /* UTF-8 coded frame number (<128) */
        buf[pos++] = (uint8_t)(block_size - 1);
        buf[pos] = flac_crc8(buf + fstart, pos - fstart);
        pos++;

        /* Subframe 0 (Left): VERBATIM (0x02) */
        buf[pos++] = 0x02;
        for (size_t i = 0; i < block_size; i++) {
            uint32_t u = (uint32_t)samples_l[fi * block_size + i];
            buf[pos++] = (uint8_t)((u >> 16) & 0xFFu);
            buf[pos++] = (uint8_t)((u >> 8) & 0xFFu);
            buf[pos++] = (uint8_t)(u & 0xFFu);
        }
        /* Subframe 1 (Right): VERBATIM (0x02) */
        buf[pos++] = 0x02;
        for (size_t i = 0; i < block_size; i++) {
            uint32_t u = (uint32_t)samples_r[fi * block_size + i];
            buf[pos++] = (uint8_t)((u >> 16) & 0xFFu);
            buf[pos++] = (uint8_t)((u >> 8) & 0xFFu);
            buf[pos++] = (uint8_t)(u & 0xFFu);
        }
        uint16_t crc = flac_crc16(buf + fstart, pos - fstart);
        wr_be16(buf + pos, crc);
        pos += 2;
    }

    int fd = create_temp_fd(buf, pos);
    free(buf);
    return fd;
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFULL));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void wr_be64(uint8_t *p, uint64_t v) {
    wr_be32(p, (uint32_t)(v >> 32));
    wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFULL));
}

static void encode_ieee80_be(uint8_t out[10], uint32_t rate) {
    memset(out, 0, 10);
    if (rate == 0) return;
    uint32_t m = rate;
    int exp = 31;
    while ((m & 0x80000000u) == 0) {
        m <<= 1;
        exp--;
    }
    int biased = exp + 16383;
    out[0] = (uint8_t)((biased >> 8) & 0x7Fu);
    out[1] = (uint8_t)(biased & 0xFFu);
    wr_be32(out + 2, m);
    wr_be32(out + 6, 0);
}

static void test_uac2_descriptor_parsing(void) {
    printf("[TEST] Testing UAC 2.0 Descriptor Parsing...\n");

    /* Synthetic UAC2 Configuration Descriptor for a 192kHz/24-bit Hi-Res DAC */
    uint8_t uac2_desc[] = {
        /* Standard AC Interface Descriptor (Interface 0, Alt 0) */
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_2, 0x00,

        /* UAC2 AC Header Descriptor (wTotalLength = 9 + 8 = 17 = 0x0011) */
        0x09, USB_DT_CS_INTERFACE, UAC2_AC_HEADER, 0x00, 0x02, 0x01, 0x11, 0x00, 0x00,

        /* UAC2 Clock Source Descriptor (ID: 1, Host Programmable) */
        0x08, USB_DT_CS_INTERFACE, UAC2_AC_CLOCK_SOURCE, 0x01, 0x03, 0x03, 0x00, 0x00,

        /* Standard AS Interface Descriptor (Interface 1, Alt 0 - Zero Bandwidth) */
        0x09, USB_DT_INTERFACE, 0x01, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,

        /* Standard AS Interface Descriptor (Interface 1, Alt 1 - Active Streaming) */
        0x09, USB_DT_INTERFACE, 0x01, 0x01, 0x01, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,

        /* UAC2 AS General Descriptor */
        0x10, USB_DT_CS_INTERFACE, UAC2_AS_GENERAL, 0x01, 0x00, 0x01,
        0x01, 0x00, 0x00, 0x00, /* bmFormats: PCM */
        0x02,                   /* 2 Channels */
        0x03, 0x00, 0x00, 0x00, /* bmChannelConfig: Front Left + Front Right */
        0x00,                   /* iChannelNames */

        /* UAC2 Format Type I Descriptor */
        0x06, USB_DT_CS_INTERFACE, UAC2_AS_FORMAT_TYPE, 0x01,
        0x04,                   /* bSubslotSize: 4 bytes */
        0x18,                   /* bBitResolution: 24 bits */

        /* Isochronous Audio Data OUT Endpoint Descriptor */
        0x07, USB_DT_ENDPOINT, 0x01, 0x05, 0x00, 0x04, 0x01 /* EP 1 OUT, MaxPacket 1024, Interval 1 (microframe) */
    };

    uac_device_info_t info;
    int ret = uac_parse_descriptors(uac2_desc, sizeof(uac2_desc), &info);
    TEST_CHECK(ret == 0);
    TEST_CHECK(info.uac_version == UAC_VERSION_2);
    TEST_CHECK(info.ac_interface_num == 0);
    TEST_CHECK(info.as_interface_num == 1);
    TEST_CHECK(info.num_clock_sources == 1);
    TEST_CHECK(info.primary_clock_id == 1);
    TEST_CHECK(info.num_alt_settings == 1);

    const uac_alt_setting_t *alt = &info.alt_settings[0];
    TEST_CHECK(alt->alt_setting_idx == 1);
    TEST_CHECK(alt->num_channels == 2);
    TEST_CHECK(alt->subslot_size == 4);
    TEST_CHECK(alt->bit_resolution == 24);
    TEST_CHECK(alt->ep_out_addr == 0x01);
    TEST_CHECK(alt->ep_out_max_packet == 1024);
    TEST_CHECK(info.is_high_speed == true);

    const uac_alt_setting_t *match = uac_find_matching_alt_setting(&info, 192000, 24, 2);
    TEST_CHECK(match != NULL);
    if (match) TEST_CHECK(match->alt_setting_idx == 1);

    char dump_buf[1024];
    uac_dump_info(&info, dump_buf, sizeof(dump_buf));
    printf("%s\n", dump_buf);

    /* UAC 2.0 High-Speed with bInterval=1, max_packet=512, 4-byte feedback MUST be classified as High-Speed */
    uint8_t uac2_hs_fb4_desc[] = {
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_2, 0x00,
        0x09, USB_DT_CS_INTERFACE, UAC2_AC_HEADER, 0x00, 0x02, 0x01, 0x11, 0x00, 0x00,
        0x08, USB_DT_CS_INTERFACE, UAC2_AC_CLOCK_SOURCE, 0x01, 0x03, 0x03, 0x00, 0x00,
        0x09, USB_DT_INTERFACE, 0x01, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,
        0x09, USB_DT_INTERFACE, 0x01, 0x01, 0x02, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,
        0x10, USB_DT_CS_INTERFACE, UAC2_AS_GENERAL, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x06, USB_DT_CS_INTERFACE, UAC2_AS_FORMAT_TYPE, 0x01, 0x04, 0x18,
        0x07, USB_DT_ENDPOINT, 0x01, 0x05, 0x00, 0x02, 0x01, /* EP OUT, MaxPacket 512, Interval 1 */
        0x07, USB_DT_ENDPOINT, 0x81, 0x11, 0x04, 0x00, 0x04  /* EP IN feedback, MaxPacket 4 (16.16 HS) */
    };
    uac_device_info_t hs_fb4_info;
    TEST_CHECK(uac_parse_descriptors(uac2_hs_fb4_desc, sizeof(uac2_hs_fb4_desc), &hs_fb4_info) == 0);
    TEST_CHECK(hs_fb4_info.is_high_speed == true);

    /* UAC 2.0 High-Speed with bInterval=2, max_packet=512 (no feedback) MUST be classified as High-Speed */
    uint8_t uac2_hs_int2_desc[] = {
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_2, 0x00,
        0x09, USB_DT_CS_INTERFACE, UAC2_AC_HEADER, 0x00, 0x02, 0x01, 0x11, 0x00, 0x00,
        0x08, USB_DT_CS_INTERFACE, UAC2_AC_CLOCK_SOURCE, 0x01, 0x03, 0x03, 0x00, 0x00,
        0x09, USB_DT_INTERFACE, 0x01, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,
        0x09, USB_DT_INTERFACE, 0x01, 0x01, 0x01, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,
        0x10, USB_DT_CS_INTERFACE, UAC2_AS_GENERAL, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x06, USB_DT_CS_INTERFACE, UAC2_AS_FORMAT_TYPE, 0x01, 0x04, 0x18,
        0x07, USB_DT_ENDPOINT, 0x01, 0x05, 0x00, 0x02, 0x02  /* EP OUT, MaxPacket 512, Interval 2 */
    };
    uac_device_info_t hs_int2_info;
    TEST_CHECK(uac_parse_descriptors(uac2_hs_int2_desc, sizeof(uac2_hs_int2_desc), &hs_int2_info) == 0);
    TEST_CHECK(hs_int2_info.is_high_speed == true);

    /* UAC 2.0 Full-Speed with bInterval=1, max_packet=384, 3-byte feedback MUST stay Full-Speed */
    uint8_t uac2_fs_desc[] = {
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_2, 0x00,
        0x09, USB_DT_CS_INTERFACE, UAC2_AC_HEADER, 0x00, 0x02, 0x01, 0x11, 0x00, 0x00,
        0x08, USB_DT_CS_INTERFACE, UAC2_AC_CLOCK_SOURCE, 0x01, 0x03, 0x03, 0x00, 0x00,
        0x09, USB_DT_INTERFACE, 0x01, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,
        0x09, USB_DT_INTERFACE, 0x01, 0x01, 0x02, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_2, 0x00,
        0x10, USB_DT_CS_INTERFACE, UAC2_AS_GENERAL, 0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x06, USB_DT_CS_INTERFACE, UAC2_AS_FORMAT_TYPE, 0x01, 0x04, 0x18,
        0x07, USB_DT_ENDPOINT, 0x01, 0x05, 0x80, 0x01, 0x01, /* EP OUT, MaxPacket 384, Interval 1 */
        0x07, USB_DT_ENDPOINT, 0x81, 0x11, 0x03, 0x00, 0x01  /* EP IN feedback, MaxPacket 3 (10.14 FS) */
    };
    uac_device_info_t fs_info;
    TEST_CHECK(uac_parse_descriptors(uac2_fs_desc, sizeof(uac2_fs_desc), &fs_info) == 0);
    TEST_CHECK(fs_info.is_high_speed == false);

    printf("[PASS] UAC 2.0 Descriptor Parsing Passed.\n\n");
}

static void test_uac1_descriptor_parsing(void) {
    printf("[TEST] Testing UAC 1.0 Descriptor Parsing...\n");

    /* Synthetic UAC1 Configuration Descriptor for a 44.1k/48k 16-bit Full-Speed DAC */
    uint8_t uac1_desc[] = {
        /* Standard AC Interface (Interface 0, Alt 0) */
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_1, 0x00,

        /* UAC1 AC Header (wTotalLength = 9 = 0x0009) */
        0x09, USB_DT_CS_INTERFACE, UAC1_AC_HEADER, 0x00, 0x01, 0x09, 0x00, 0x01, 0x01,

        /* Standard AS Interface (Interface 1, Alt 0 - Inactive) */
        0x09, USB_DT_INTERFACE, 0x01, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_1, 0x00,

        /* Standard AS Interface (Interface 1, Alt 1 - Active 16-bit) */
        0x09, USB_DT_INTERFACE, 0x01, 0x01, 0x01, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOSTREAMING, UAC_VERSION_1, 0x00,

        /* UAC1 AS General */
        0x07, USB_DT_CS_INTERFACE, UAC1_AS_GENERAL, 0x01, 0x01, 0x01, 0x00,

        /* UAC1 Format Type I (16-bit, 2 channels, 2 discrete sample rates: 44100 and 48000) */
        0x0E, USB_DT_CS_INTERFACE, UAC1_AS_FORMAT_TYPE, 0x01,
        0x02, /* Channels: 2 */
        0x02, /* Subframe size: 2 bytes */
        0x10, /* Bit resolution: 16 bits */
        0x02, /* Discrete rates: 2 */
        0x44, 0xAC, 0x00, /* 44100 Hz */
        0x80, 0xBB, 0x00, /* 48000 Hz */

        /* Isochronous Audio Data OUT Endpoint (MaxPacket 200 <= 1023, Full-Speed bInterval 1) */
        0x09, USB_DT_ENDPOINT, 0x02, 0x09, 0xC8, 0x00, 0x01, 0x00, 0x00
    };

    uac_device_info_t info;
    int ret = uac_parse_descriptors(uac1_desc, sizeof(uac1_desc), &info);
    TEST_CHECK(ret == 0);
    TEST_CHECK(info.uac_version == UAC_VERSION_1);
    TEST_CHECK(info.num_alt_settings == 1);
    TEST_CHECK(info.is_high_speed == false);

    const uac_alt_setting_t *alt = &info.alt_settings[0];
    TEST_CHECK(alt->num_channels == 2);
    TEST_CHECK(alt->subslot_size == 2);
    TEST_CHECK(alt->bit_resolution == 16);
    TEST_CHECK(alt->num_sample_rates == 2);
    TEST_CHECK(alt->sample_rates[0] == 44100);
    TEST_CHECK(alt->sample_rates[1] == 48000);
    TEST_CHECK(uac_is_sample_rate_supported(alt, 44100));
    TEST_CHECK(uac_is_sample_rate_supported(alt, 48000));
    TEST_CHECK(!uac_is_sample_rate_supported(alt, 96000));

    printf("[PASS] UAC 1.0 Descriptor Parsing Passed.\n\n");
}

static void test_microframe_packet_timing(void) {
    printf("[TEST] Testing Microframe & Full-Speed Packet Timing...\n");

    uac_device_info_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.is_high_speed = true;

    uac_alt_setting_t alt;
    memset(&alt, 0, sizeof(alt));
    alt.subslot_size = 4;
    alt.bit_resolution = 24;
    alt.ep_out_addr = 0x01;
    alt.ep_out_max_packet = 1024;
    alt.ep_out_interval = 1;

    /* Verify high-speed rates over 1 full second (8000 microframes) */
    uint32_t test_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000 };
    size_t num_rates = sizeof(test_rates) / sizeof(test_rates[0]);

    for (size_t r = 0; r < num_rates; ++r) {
        uint32_t rate = test_rates[r];
        uac_streamer_t streamer;
        int init_ret = uac_streamer_init(&streamer, -1, &dev, &alt, rate, 24, 2, BUFFER_PRESET_BALANCED, NULL, NULL);
        TEST_CHECK(init_ret == 0);
        if (init_ret != 0) continue;
        TEST_CHECK(streamer.packets_per_sec == 8000);

        uint64_t accumulated_samples = 0;
        for (int mf = 0; mf < 8000; ++mf) {
            accumulated_samples += uac_streamer_next_packet_samples(&streamer);
        }

        printf("  -> HS Target Rate: %6u Hz | Streamed in 8000 microframes: %6llu samples (Delta: %lld)\n",
               rate, (unsigned long long)accumulated_samples, (long long)(accumulated_samples - rate));
        TEST_CHECK(accumulated_samples == rate);

        uac_streamer_destroy(&streamer);
    }

    /* Verify full-speed rates over 1 full second (1000 frames) */
    dev.is_high_speed = false;
    alt.subslot_size = 2;
    alt.bit_resolution = 16;
    alt.ep_out_max_packet = 200;
    alt.ep_out_interval = 1;
    uint32_t fs_rates[] = { 44100, 48000 };
    for (size_t r = 0; r < 2; ++r) {
        uint32_t rate = fs_rates[r];
        uac_streamer_t streamer;
        int init_ret = uac_streamer_init(&streamer, -1, &dev, &alt, rate, 16, 2, BUFFER_PRESET_BALANCED, NULL, NULL);
        TEST_CHECK(init_ret == 0);
        if (init_ret != 0) continue;
        TEST_CHECK(streamer.packets_per_sec == 1000);

        uint64_t accumulated_samples = 0;
        for (int f = 0; f < 1000; ++f) {
            accumulated_samples += uac_streamer_next_packet_samples(&streamer);
        }
        printf("  -> FS Target Rate: %6u Hz | Streamed in 1000 frames: %6llu samples (Delta: %lld)\n",
               rate, (unsigned long long)accumulated_samples, (long long)(accumulated_samples - rate));
        TEST_CHECK(accumulated_samples == rate);

        uac_streamer_destroy(&streamer);
    }

    printf("[PASS] Packet Timing Verified.\n\n");
}

static void test_multichannel_and_rate_updates(void) {
    printf("[TEST] Testing Multichannel Matching and Dynamic Rate Updates...\n");

    uac_device_info_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.uac_version = UAC_VERSION_2;
    dev.is_high_speed = true;
    dev.num_alt_settings = 1;

    uac_alt_setting_t *alt = &dev.alt_settings[0];
    alt->alt_setting_idx = 1;
    alt->num_channels = 8;
    alt->subslot_size = 4;
    alt->bit_resolution = 32;
    alt->ep_out_addr = 0x01;
    alt->ep_out_max_packet = 1024;

    uint32_t queried_rates[] = { 44100, 48000, 96000, 192000 };
    uac_update_device_sample_rates(&dev, queried_rates, 4, false, 44100, 192000);

    TEST_CHECK(alt->num_sample_rates == 4);
    TEST_CHECK(alt->sample_rates[3] == 192000);
    TEST_CHECK(uac_is_sample_rate_supported(alt, 96000));
    TEST_CHECK(!uac_is_sample_rate_supported(alt, 384000));

    const uac_alt_setting_t *match = uac_find_matching_alt_setting(&dev, 96000, 24, 2);
    TEST_CHECK(match != NULL);
    if (match) TEST_CHECK(match->num_channels == 8);

    uac_streamer_t streamer;
    int ret = uac_streamer_init(&streamer, -1, &dev, match, 96000, 24, 2, BUFFER_PRESET_BALANCED, NULL, NULL);
    TEST_CHECK(ret == 0);
    if (ret == 0) {
        TEST_CHECK(streamer.channels == 2);
        TEST_CHECK(streamer.dac_channels == 8);
        TEST_CHECK(streamer.bytes_per_frame == 8 * 4);
        uac_streamer_destroy(&streamer);
    }

    printf("[PASS] Multichannel Matching and Dynamic Rate Updates Verified.\n\n");
}

static void test_flac_engine_and_bit_packing(void) {
    printf("[TEST] Testing FLAC Engine (VERBATIM Decode, 16/24/32-bit Packing, Volume, Seek, FD Close)...\n");

    flac_engine_t *engine = flac_engine_create();
    TEST_CHECK(engine != NULL);
    if (!engine) return;

    flac_engine_set_dac_format(engine, 4, 24);
    flac_engine_set_dac_format(engine, 9, 24); /* Invalid subslot falls back safely */
    flac_engine_set_volume(engine, NAN);
    flac_engine_set_volume(engine, INFINITY);

    flac_file_info_t info;
    TEST_CHECK(flac_engine_get_info(engine, &info) == -1);

    /* NULL engine closes passed fd */
    const uint8_t garbage[] = "NOT_A_FLAC_FILE";
    int null_fd = create_temp_fd(garbage, sizeof(garbage));
    TEST_CHECK(null_fd >= 0);
    if (null_fd >= 0) {
        TEST_CHECK(flac_engine_open_fd(NULL, null_fd) == -1);
        TEST_CHECK(fd_is_closed(null_fd));
    }

    int bad_fd = create_temp_fd(garbage, sizeof(garbage));
    TEST_CHECK(bad_fd >= 0);
    if (bad_fd >= 0) {
        TEST_CHECK(flac_engine_open_fd(engine, bad_fd) == -1);
        TEST_CHECK(fd_is_closed(bad_fd));
    }

    /* Synthesize 2-frame x 32-sample (64 total) 48kHz stereo 24-bit VERBATIM FLAC */
    int32_t sl[64], sr[64];
    for (size_t i = 0; i < 64; i++) {
        sl[i] = 0x123456 - (int32_t)i * 10000;
        sr[i] = -0x234567 + (int32_t)i * 12000;
    }
    int flac_fd = make_verbatim_flac_fd(48000, sl, sr, 32, 2);
    TEST_CHECK(flac_fd >= 0);
    if (flac_fd >= 0) {
        TEST_CHECK(flac_engine_open_fd(engine, flac_fd) == 0);
        TEST_CHECK(flac_engine_get_info(engine, &info) == 0);
        TEST_CHECK(info.sample_rate == 48000);
        TEST_CHECK(info.bits_per_sample == 24);
        TEST_CHECK(info.channels == 2);
        TEST_CHECK(info.total_frames == 64);

        /* 32-bit subslot (4 bytes/sample, left-justified) */
        flac_engine_set_dac_format(engine, 4, 24);
        flac_engine_set_volume(engine, 1.0f);
        uint8_t out32[64 * 8];
        TEST_CHECK(flac_engine_read_frames(engine, out32, 64) == 64);
        for (size_t i = 0; i < 64; i++) {
            uint32_t ul = (uint32_t)((int32_t)((uint32_t)sl[i] << 8));
            uint32_t ur = (uint32_t)((int32_t)((uint32_t)sr[i] << 8));
            const uint8_t *pl = out32 + i * 8;
            const uint8_t *pr = pl + 4;
            TEST_CHECK(pl[0] == 0x00 && pl[1] == (uint8_t)(ul >> 8) &&
                       pl[2] == (uint8_t)(ul >> 16) && pl[3] == (uint8_t)(ul >> 24));
            TEST_CHECK(pr[0] == 0x00 && pr[1] == (uint8_t)(ur >> 8) &&
                       pr[2] == (uint8_t)(ur >> 16) && pr[3] == (uint8_t)(ur >> 24));
        }

        /* Rewind to 0 and verify 24-bit subslot (3 bytes/sample) */
        TEST_CHECK(flac_engine_seek(engine, 0) == 0);
        flac_engine_set_dac_format(engine, 3, 24);
        uint8_t out24[64 * 6];
        TEST_CHECK(flac_engine_read_frames(engine, out24, 64) == 64);
        for (size_t i = 0; i < 64; i++) {
            uint32_t ul = (uint32_t)sl[i];
            uint32_t ur = (uint32_t)sr[i];
            const uint8_t *pl = out24 + i * 6;
            const uint8_t *pr = pl + 3;
            TEST_CHECK(pl[0] == (uint8_t)(ul & 0xFFu) && pl[1] == (uint8_t)((ul >> 8) & 0xFFu) &&
                       pl[2] == (uint8_t)((ul >> 16) & 0xFFu));
            TEST_CHECK(pr[0] == (uint8_t)(ur & 0xFFu) && pr[1] == (uint8_t)((ur >> 8) & 0xFFu) &&
                       pr[2] == (uint8_t)((ur >> 16) & 0xFFu));
        }

        /* Rewind to 0 and verify 16-bit subslot (2 bytes/sample) */
        TEST_CHECK(flac_engine_seek(engine, 0) == 0);
        flac_engine_set_dac_format(engine, 2, 16);
        int16_t out16[64 * 2];
        TEST_CHECK(flac_engine_read_frames(engine, (uint8_t*)out16, 64) == 64);
        for (size_t i = 0; i < 64; i++) {
            int16_t exp_l = (int16_t)(sl[i] >> 8);
            int16_t exp_r = (int16_t)(sr[i] >> 8);
            TEST_CHECK(out16[i * 2] == exp_l);
            TEST_CHECK(out16[i * 2 + 1] == exp_r);
        }

        /* Volume scaling at 0.5f and mute at 0.0f */
        TEST_CHECK(flac_engine_seek(engine, 0) == 0);
        flac_engine_set_dac_format(engine, 4, 24);
        flac_engine_set_volume(engine, 0.5f);
        TEST_CHECK(flac_engine_read_frames(engine, out32, 8) == 8);
        int32_t got_l0 = (int32_t)((uint32_t)out32[0] | ((uint32_t)out32[1] << 8) |
                                   ((uint32_t)out32[2] << 16) | ((uint32_t)out32[3] << 24));
        int32_t exp_l0 = (int32_t)(((int64_t)((int32_t)((uint32_t)sl[0] << 8)) * 32768) >> 16);
        TEST_CHECK(abs(got_l0 - exp_l0) <= 256);

        flac_engine_set_volume(engine, 0.0f);
        TEST_CHECK(flac_engine_read_frames(engine, out32, 4) == 4);
        for (size_t k = 0; k < 4 * 8; k++) TEST_CHECK(out32[k] == 0);

        /* Cross-frame seek to frame 32 and rewind to 0 at unity */
        flac_engine_set_volume(engine, 1.0f);
        TEST_CHECK(flac_engine_seek(engine, 32) == 0);
        TEST_CHECK(flac_engine_read_frames(engine, out32, 1) == 1);
        int32_t got_l32 = (int32_t)((uint32_t)out32[0] | ((uint32_t)out32[1] << 8) |
                                    ((uint32_t)out32[2] << 16) | ((uint32_t)out32[3] << 24));
        TEST_CHECK(got_l32 == (int32_t)((uint32_t)sl[32] << 8));

        TEST_CHECK(flac_engine_seek(engine, 0) == 0);
        TEST_CHECK(flac_engine_read_frames(engine, out32, 1) == 1);
        int32_t got_rew = (int32_t)((uint32_t)out32[0] | ((uint32_t)out32[1] << 8) |
                                    ((uint32_t)out32[2] << 16) | ((uint32_t)out32[3] << 24));
        TEST_CHECK(got_rew == (int32_t)((uint32_t)sl[0] << 8));
    }

    flac_engine_destroy(engine);
    printf("[PASS] FLAC Engine & Bit Packing Passed.\n\n");
}

static int make_wav_extensible_fd(uint32_t rate, uint16_t ch, uint16_t bits, uint16_t subfmt,
                                  bool corrupt_guid, const uint8_t *pcm, size_t pcm_bytes) {
    size_t total = 12 + 8 + 40 + 8 + pcm_bytes;
    uint8_t *buf = (uint8_t*)calloc(1, total);
    if (!buf) return -1;
    memcpy(buf, "RIFF", 4);
    wr_le32(buf + 4, (uint32_t)(total - 8));
    memcpy(buf + 8, "WAVE", 4);
    memcpy(buf + 12, "fmt ", 4);
    wr_le32(buf + 16, 40);
    wr_le16(buf + 20, 0xFFFE);
    wr_le16(buf + 22, ch);
    wr_le32(buf + 24, rate);
    uint16_t block_align = (uint16_t)(ch * (bits / 8));
    wr_le32(buf + 28, rate * block_align);
    wr_le16(buf + 32, block_align);
    wr_le16(buf + 34, bits);
    wr_le16(buf + 36, 22); /* cbSize */
    wr_le16(buf + 38, bits); /* wValidBitsPerSample */
    wr_le32(buf + 40, ch == 2 ? 3u : 4u);
    static const uint8_t base_guid[14] = {
        0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
        0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
    };
    wr_le16(buf + 44, subfmt);
    memcpy(buf + 46, base_guid, sizeof(base_guid));
    if (corrupt_guid) buf[59] ^= 0xFFu;
    memcpy(buf + 60, "data", 4);
    wr_le32(buf + 64, (uint32_t)pcm_bytes);
    if (pcm && pcm_bytes > 0) memcpy(buf + 68, pcm, pcm_bytes);
    int fd = create_temp_fd(buf, total);
    free(buf);
    return fd;
}

static int make_wav_fd(uint32_t rate, uint16_t ch, uint16_t bits, uint16_t fmt,
                       const uint8_t *pcm, size_t pcm_bytes) {
    size_t total = 44 + pcm_bytes;
    uint8_t *buf = (uint8_t*)calloc(1, total);
    if (!buf) return -1;
    memcpy(buf, "RIFF", 4);
    wr_le32(buf + 4, (uint32_t)(total - 8));
    memcpy(buf + 8, "WAVE", 4);
    memcpy(buf + 12, "fmt ", 4);
    wr_le32(buf + 16, 16);
    wr_le16(buf + 20, fmt);
    wr_le16(buf + 22, ch);
    wr_le32(buf + 24, rate);
    uint16_t block_align = (uint16_t)(ch * (bits / 8));
    wr_le32(buf + 28, rate * block_align);
    wr_le16(buf + 32, block_align);
    wr_le16(buf + 34, bits);
    memcpy(buf + 36, "data", 4);
    wr_le32(buf + 40, (uint32_t)pcm_bytes);
    if (pcm && pcm_bytes > 0) memcpy(buf + 44, pcm, pcm_bytes);
    int fd = create_temp_fd(buf, total);
    free(buf);
    return fd;
}

static void test_wav_engine(void) {
    printf("[TEST] Testing WAV Engine (Label, Volume Bypass/Scaling, Validation)...\n");

    int16_t pcm[64 * 2];
    for (int i = 0; i < 64; i++) {
        pcm[i * 2] = (i & 1) ? -16000 : 16000;
        pcm[i * 2 + 1] = -8000;
    }

    int fd = make_wav_fd(44100, 2, 16, 1, (const uint8_t*)pcm, sizeof(pcm));
    TEST_CHECK(fd >= 0);

    wav_engine_t *w = wav_engine_create();
    TEST_CHECK(w != NULL);
    if (w && fd >= 0) {
        TEST_CHECK(wav_engine_open_fd(w, fd) == 0);
        wav_file_info_t info;
        TEST_CHECK(wav_engine_get_info(w, &info) == 0);
        TEST_CHECK(info.sample_rate == 44100);
        TEST_CHECK(info.channels == 2);
        TEST_CHECK(strstr(info.album, "44.1 kHz") != NULL);

        wav_engine_set_dac_format(w, 2, 16);
        wav_engine_set_volume(w, NAN); /* Ignored; stays unity */
        int16_t out[64 * 2];
        size_t got = wav_engine_read_frames(w, (uint8_t*)out, 64);
        TEST_CHECK(got == 64);
        TEST_CHECK(memcmp(out, pcm, sizeof(pcm)) == 0);

        TEST_CHECK(wav_engine_seek(w, 0) == 0);
        wav_engine_set_volume(w, 0.5f);
        got = wav_engine_read_frames(w, (uint8_t*)out, 64);
        TEST_CHECK(got == 64);
        TEST_CHECK(abs((int)out[0] - 8000) <= 2);
        TEST_CHECK(abs((int)out[1] + 4000) <= 2);
    }

    /* NULL engine closes passed fd */
    int null_fd = make_wav_fd(44100, 2, 16, 1, (const uint8_t*)pcm, sizeof(pcm));
    TEST_CHECK(null_fd >= 0);
    if (null_fd >= 0) {
        TEST_CHECK(wav_engine_open_fd(NULL, null_fd) == -1);
        TEST_CHECK(fd_is_closed(null_fd));
    }

    /* Invalid 9-channel WAV rejected and fd closed */
    uint8_t dummy9[18] = {0};
    int bad_fd = make_wav_fd(48000, 9, 16, 1, dummy9, sizeof(dummy9));
    TEST_CHECK(bad_fd >= 0);
    if (w && bad_fd >= 0) {
        TEST_CHECK(wav_engine_open_fd(w, bad_fd) == -1);
        TEST_CHECK(fd_is_closed(bad_fd));
    }

    wav_engine_destroy(w);
    printf("[PASS] WAV Engine Passed.\n\n");
}

static void test_aiff_engine(void) {
    printf("[TEST] Testing AIFF Engine (Signed Decoding, SSND Bounds, FD Close)...\n");

    /* Build AIFF: 24-bit stereo, 2 frames + long NAME + trailing fake noise after SSND */
    uint8_t buf[1024];
    memset(buf, 0, sizeof(buf));
    size_t pos = 12;

    /* COMM chunk (18 bytes) */
    memcpy(buf + pos, "COMM", 4);
    wr_be32(buf + pos + 4, 18);
    wr_be16(buf + pos + 8, 2);   /* channels */
    wr_be32(buf + pos + 10, 10); /* intentionally inflated frame count > SSND */
    wr_be16(buf + pos + 14, 24); /* bits */
    encode_ieee80_be(buf + pos + 16, 48000);
    pos += 8 + 18;

    /* NAME chunk with 260 bytes (>255 should truncate, not skip) */
    memcpy(buf + pos, "NAME", 4);
    wr_be32(buf + pos + 4, 260);
    memset(buf + pos + 8, 'A', 260);
    pos += 8 + 260;

    /* SSND chunk: 8 header bytes + 2 stereo 24-bit frames (12 bytes) */
    memcpy(buf + pos, "SSND", 4);
    wr_be32(buf + pos + 4, 8 + 12);
    wr_be32(buf + pos + 8, 0); /* offset */
    wr_be32(buf + pos + 12, 0); /* blockSize */
    /* Frame 0: L = -1 (0xFFFFFF), R = -8388608 (0x800000) */
    buf[pos + 16] = 0xFF; buf[pos + 17] = 0xFF; buf[pos + 18] = 0xFF;
    buf[pos + 19] = 0x80; buf[pos + 20] = 0x00; buf[pos + 21] = 0x00;
    /* Frame 1: L = +8388607 (0x7FFFFF), R = -2 (0xFFFFFE) */
    buf[pos + 22] = 0x7F; buf[pos + 23] = 0xFF; buf[pos + 24] = 0xFF;
    buf[pos + 25] = 0xFF; buf[pos + 26] = 0xFF; buf[pos + 27] = 0xFE;
    pos += 8 + 8 + 12;

    /* Fake metadata/noise chunk right after SSND */
    memcpy(buf + pos, "ANNO", 4);
    wr_be32(buf + pos + 4, 4);
    memcpy(buf + pos + 8, "TEST", 4);
    pos += 8 + 4;

    memcpy(buf, "FORM", 4);
    wr_be32(buf + 4, (uint32_t)(pos - 8));
    memcpy(buf + 8, "AIFF", 4);

    aiff_engine_t *a = aiff_engine_create();
    TEST_CHECK(a != NULL);
    int fd = create_temp_fd(buf, pos);
    TEST_CHECK(fd >= 0);

    if (a && fd >= 0) {
        TEST_CHECK(aiff_engine_open_fd(a, fd) == 0);
        aiff_file_info_t info;
        TEST_CHECK(aiff_engine_get_info(a, &info) == 0);
        TEST_CHECK(info.sample_rate == 48000);
        TEST_CHECK(info.bits_per_sample == 24);
        TEST_CHECK(info.channels == 2);
        TEST_CHECK(info.total_frames == 2); /* Clamped to SSND size */
        TEST_CHECK(strlen(info.title) == 255);
        TEST_CHECK(strcmp(info.album, "TEST") == 0);

        aiff_engine_set_dac_format(a, 3, 24);
        uint8_t out[10 * 6];
        memset(out, 0x55, sizeof(out));
        size_t got = aiff_engine_read_frames(a, out, 10);
        TEST_CHECK(got == 2); /* Does NOT read trailing ANNO chunk */
        TEST_CHECK(out[0] == 0xFF && out[1] == 0xFF && out[2] == 0xFF);
        TEST_CHECK(out[3] == 0x00 && out[4] == 0x00 && out[5] == 0x80);
        TEST_CHECK(out[6] == 0xFF && out[7] == 0xFF && out[8] == 0x7F);
        TEST_CHECK(out[9] == 0xFE && out[10] == 0xFF && out[11] == 0xFF);
    }

    /* AIFC with COMM csize == 18 (< 22) must fail and close fd */
    uint8_t bad_aifc[64];
    memset(bad_aifc, 0, sizeof(bad_aifc));
    memcpy(bad_aifc, "FORM", 4);
    wr_be32(bad_aifc + 4, 46);
    memcpy(bad_aifc + 8, "AIFC", 4);
    memcpy(bad_aifc + 12, "COMM", 4);
    wr_be32(bad_aifc + 16, 18);
    wr_be16(bad_aifc + 20, 2);
    wr_be32(bad_aifc + 22, 0);
    wr_be16(bad_aifc + 26, 16);
    encode_ieee80_be(bad_aifc + 28, 44100);
    memcpy(bad_aifc + 38, "SSND", 4);
    wr_be32(bad_aifc + 42, 8);
    int bad_fd = create_temp_fd(bad_aifc, 54);
    TEST_CHECK(bad_fd >= 0);
    if (a && bad_fd >= 0) {
        TEST_CHECK(aiff_engine_open_fd(a, bad_fd) == -1);
        TEST_CHECK(fd_is_closed(bad_fd));
    }

    /* AIFC with two COMM chunks ("sowt" then "NONE") must reset is_sowt and decode big-endian */
    uint8_t two_comm[128];
    memset(two_comm, 0, sizeof(two_comm));
    size_t tp = 12;
    memcpy(two_comm + tp, "COMM", 4); wr_be32(two_comm + tp + 4, 22);
    wr_be16(two_comm + tp + 8, 1); wr_be32(two_comm + tp + 10, 1); wr_be16(two_comm + tp + 14, 16);
    encode_ieee80_be(two_comm + tp + 16, 48000);
    memcpy(two_comm + tp + 26, "sowt", 4); tp += 8 + 22;
    memcpy(two_comm + tp, "COMM", 4); wr_be32(two_comm + tp + 4, 22);
    wr_be16(two_comm + tp + 8, 1); wr_be32(two_comm + tp + 10, 1); wr_be16(two_comm + tp + 14, 16);
    encode_ieee80_be(two_comm + tp + 16, 48000);
    memcpy(two_comm + tp + 26, "NONE", 4); tp += 8 + 22;
    memcpy(two_comm + tp, "SSND", 4); wr_be32(two_comm + tp + 4, 10);
    two_comm[tp + 16] = 0x12; two_comm[tp + 17] = 0x34; tp += 8 + 10;
    memcpy(two_comm, "FORM", 4); wr_be32(two_comm + 4, (uint32_t)(tp - 8));
    memcpy(two_comm + 8, "AIFC", 4);
    int tc_fd = create_temp_fd(two_comm, tp);
    TEST_CHECK(tc_fd >= 0);
    if (a && tc_fd >= 0) {
        TEST_CHECK(aiff_engine_open_fd(a, tc_fd) == 0);
        aiff_engine_set_dac_format(a, 2, 16);
        uint8_t s_out[2] = {0, 0};
        TEST_CHECK(aiff_engine_read_frames(a, s_out, 1) == 1);
        /* Big-endian 0x1234 packed as little-endian 16-bit is [0x34, 0x12] */
        TEST_CHECK(s_out[0] == 0x34 && s_out[1] == 0x12);
    }

    aiff_engine_destroy(a);
    printf("[PASS] AIFF Engine Passed.\n\n");
}

static int make_dsf_fd(uint32_t dsd_rate, uint32_t block_size, uint8_t ch0_byte, uint8_t ch1_byte) {
    size_t data_bytes = (size_t)block_size * 2;
    size_t total = 28 + 52 + 12 + data_bytes;
    uint8_t *buf = (uint8_t*)calloc(1, total);
    if (!buf) return -1;

    /* DSD chunk */
    memcpy(buf, "DSD ", 4);
    wr_le64(buf + 4, 28);
    wr_le64(buf + 12, total);
    wr_le64(buf + 20, 0);

    /* fmt chunk */
    memcpy(buf + 28, "fmt ", 4);
    wr_le64(buf + 28 + 4, 52);
    wr_le32(buf + 28 + 12, 1); /* format version */
    wr_le32(buf + 28 + 16, 0); /* format ID: DSD raw */
    wr_le32(buf + 28 + 20, 2); /* channel num */
    wr_le32(buf + 28 + 24, dsd_rate);
    wr_le32(buf + 28 + 28, 1); /* bits per sample */
    wr_le64(buf + 28 + 32, (uint64_t)block_size * 8ULL);
    wr_le32(buf + 28 + 40, block_size);
    wr_le32(buf + 28 + 44, 0);

    /* data chunk */
    memcpy(buf + 80, "data", 4);
    wr_le64(buf + 84, 12 + data_bytes);
    memset(buf + 92, ch0_byte, block_size);
    memset(buf + 92 + block_size, ch1_byte, block_size);

    int fd = create_temp_fd(buf, total);
    free(buf);
    return fd;
}

static void test_dsd_engine(void) {
    printf("[TEST] Testing DSD Engine (subslot==2 Reject, PCM Rate, FIR Decimation, DFF Odd Pad)...\n");

    dsd_engine_t *d = dsd_engine_create();
    TEST_CHECK(d != NULL);
    if (!d) return;

    /* Verify DSD64, DSD128, DSD256 PCM rate == dsd_sample_rate / 16 */
    uint32_t rates[] = { 2822400u, 5644800u, 11289600u };
    for (int i = 0; i < 3; i++) {
        dsd_engine_set_output_mode(d, DSD_OUTPUT_PCM);
        /* L = all 1s (0xFF -> +DC), R = alternating 0xAA (Nyquist noise -> ~0) */
        int fd = make_dsf_fd(rates[i], 256, 0xFF, 0xAA);
        TEST_CHECK(fd >= 0);
        if (fd < 0) continue;
        TEST_CHECK(dsd_engine_open_fd(d, fd) == 0);

        dsd_file_info_t info;
        TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
        TEST_CHECK(info.dsd_sample_rate == rates[i]);
        TEST_CHECK(info.pcm_target_rate == rates[i] / 16u);
        TEST_CHECK(strstr(info.album, "kHz") != NULL);
        TEST_CHECK(strstr(info.title, "(PCM)") != NULL);

        if (i == 0) {
            /* Invalid output mode MUST be ignored */
            dsd_engine_set_output_mode(d, (dsd_output_mode_t)99);
            TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
            TEST_CHECK(strstr(info.title, "(PCM)") != NULL);
            TEST_CHECK(strstr(info.album, "PCM") != NULL);

            /* Switch dynamically to DoP and back to PCM */
            dsd_engine_set_output_mode(d, DSD_OUTPUT_DOP);
            TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
            TEST_CHECK(strstr(info.title, "(DoP)") != NULL);
            dsd_engine_set_output_mode(d, DSD_OUTPUT_PCM);
            TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
            TEST_CHECK(strstr(info.title, "(PCM)") != NULL);

            /* subslot == 2 MUST be rejected with 0 frames written and no canary overwrite */
            dsd_engine_set_dac_format(d, 2, 16);
            uint8_t out_canary[16];
            memset(out_canary, 0xA5, sizeof(out_canary));
            TEST_CHECK(dsd_engine_read_dop_frames(d, out_canary, 4) == 0);
            for (size_t k = 0; k < sizeof(out_canary); k++) {
                TEST_CHECK(out_canary[k] == 0xA5);
            }

            /* Switch to valid 3-byte subslot and verify 256-tap FIR decimation */
            dsd_engine_set_dac_format(d, 3, 24);
            uint8_t pcm_out[64 * 6];
            size_t got = dsd_engine_read_dop_frames(d, pcm_out, 64);
            TEST_CHECK(got == 64);
            /* Inspect settled frame 40 (after 16-frame 256-tap FIR fill) */
            const uint8_t *fl = pcm_out + 40 * 6;
            const uint8_t *fr = fl + 3;
            uint32_t ul = (uint32_t)fl[0] | ((uint32_t)fl[1] << 8) | ((uint32_t)fl[2] << 16);
            if (ul & 0x800000u) ul |= 0xFF000000u;
            uint32_t ur = (uint32_t)fr[0] | ((uint32_t)fr[1] << 8) | ((uint32_t)fr[2] << 16);
            if (ur & 0x800000u) ur |= 0xFF000000u;
            int32_t sl = (int32_t)ul;
            int32_t sr = (int32_t)ur;
            TEST_CHECK(sl > 8000000);       /* DC near +full scale */
            TEST_CHECK(abs(sr) < 5000);     /* Ultrasonic 0xAA heavily attenuated */

            /* Seek to EOF and to 0 */
            TEST_CHECK(dsd_engine_seek(d, info.total_dop_frames) == 0);
            TEST_CHECK(dsd_engine_read_dop_frames(d, pcm_out, 4) == 0);
            TEST_CHECK(dsd_engine_seek(d, 0) == 0);
        }
    }

    /* DFF with odd-sized PROP sub-chunk (5-byte FS payload? No, odd custom sub-chunk before CMPR) */
    uint8_t dff[256];
    memset(dff, 0, sizeof(dff));
    size_t p = 12;
    memcpy(dff + p, "DSD ", 4); p += 4;
    size_t prop_start = p;
    memcpy(dff + p, "PROP", 4); p += 12;
    memcpy(dff + p, "SND ", 4); p += 4;
    /* FS sub-chunk (4 bytes) */
    memcpy(dff + p, "FS  ", 4); wr_be64(dff + p + 4, 4); wr_be32(dff + p + 12, 2822400u); p += 16;
    /* Odd unknown sub-chunk (3 bytes + 1 pad byte!) */
    memcpy(dff + p, "ODD ", 4); wr_be64(dff + p + 4, 3);
    dff[p + 12] = 1; dff[p + 13] = 2; dff[p + 14] = 3; dff[p + 15] = 0; p += 16;
    /* CHNL sub-chunk (2 bytes) */
    memcpy(dff + p, "CHNL", 4); wr_be64(dff + p + 4, 2); wr_be16(dff + p + 12, 2); p += 14;
    /* CMPR sub-chunk (4 bytes) */
    memcpy(dff + p, "CMPR", 4); wr_be64(dff + p + 4, 4); memcpy(dff + p + 12, "DSD ", 4); p += 16;
    wr_be64(dff + prop_start + 4, (uint64_t)(p - prop_start - 12));
    /* DSD data chunk (16 frames = 64 bytes with unique payload per frame) */
    memcpy(dff + p, "DSD ", 4); wr_be64(dff + p + 4, 64); p += 12;
    size_t dff_data_off = p;
    for (size_t f = 0; f < 16; f++) {
        dff[p++] = (uint8_t)(0x10 + f * 4); /* l0 */
        dff[p++] = (uint8_t)(0x11 + f * 4); /* r0 */
        dff[p++] = (uint8_t)(0x12 + f * 4); /* l1 */
        dff[p++] = (uint8_t)(0x13 + f * 4); /* r1 */
    }
    memcpy(dff, "FRM8", 4); wr_be64(dff + 4, (uint64_t)(p - 12));

    int dff_fd = create_temp_fd(dff, p);
    TEST_CHECK(dff_fd >= 0);
    if (dff_fd >= 0) {
        dsd_engine_set_output_mode(d, DSD_OUTPUT_DOP);
        TEST_CHECK(dsd_engine_open_fd(d, dff_fd) == 0);
        dsd_file_info_t info;
        TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
        TEST_CHECK(info.format_type == DSD_TYPE_DFF);
        TEST_CHECK(info.dsd_sample_rate == 2822400u);
        TEST_CHECK(info.pcm_target_rate == 176400u);
        TEST_CHECK(info.total_dop_frames == 16);
        TEST_CHECK(strstr(info.title, "(DSDIFF DoP)") != NULL);

        /* subslot == 0 defaults to 4-byte left-justified DoP framing */
        dsd_engine_set_dac_format(d, 0, 24);
        uint8_t dop4[16 * 8];
        TEST_CHECK(dsd_engine_read_dop_frames(d, dop4, 16) == 16);
        for (size_t f = 0; f < 16; f++) {
            uint8_t exp_m = (f & 1) ? 0xFA : 0x05;
            const uint8_t *fr = dop4 + f * 8;
            const uint8_t *sp = dff + dff_data_off + f * 4;
            TEST_CHECK(fr[0] == 0x00 && fr[1] == sp[2] && fr[2] == sp[0] && fr[3] == exp_m);
            TEST_CHECK(fr[4] == 0x00 && fr[5] == sp[3] && fr[6] == sp[1] && fr[7] == exp_m);
        }

        /* PCM mode updates DFF title to reflect (DSDIFF PCM) */
        dsd_engine_set_output_mode(d, DSD_OUTPUT_PCM);
        TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
        TEST_CHECK(strstr(info.title, "(DSDIFF PCM)") != NULL);
        dsd_engine_set_output_mode(d, DSD_OUTPUT_DOP);
        dsd_engine_set_output_mode(d, (dsd_output_mode_t)123);
        TEST_CHECK(dsd_engine_get_info(d, &info) == 0);
        TEST_CHECK(strstr(info.title, "(DSDIFF DoP)") != NULL);

        /* Test DFF short-read leftover preservation with max 3-byte reads and odd chunk sizes */
        dsd_engine_set_dac_format(d, 3, 24);
        TEST_CHECK(dsd_engine_seek(d, 0) == 0);
#if defined(__linux__) && defined(__GLIBC__)
        g_read_hook_fd = dff_fd;
        g_read_hook_max_chunk = 3;
        g_read_hook_eof_after = SIZE_MAX;
        g_read_hook_total = 0;
#endif
        uint8_t dop3[16 * 6];
        size_t reads[] = { 1, 2, 5, 8 };
        size_t got_tot = 0;
        for (size_t ri = 0; ri < 4; ri++) {
            size_t got = dsd_engine_read_dop_frames(d, dop3 + got_tot * 6, reads[ri]);
            TEST_CHECK(got == reads[ri]);
            got_tot += got;
        }
#if defined(__linux__) && defined(__GLIBC__)
        read_hook_reset();
#endif
        TEST_CHECK(got_tot == 16);
        for (size_t f = 0; f < 16; f++) {
            uint8_t exp_m = (f & 1) ? 0xFA : 0x05;
            const uint8_t *fr = dop3 + f * 6;
            const uint8_t *sp = dff + dff_data_off + f * 4;
            TEST_CHECK(fr[0] == sp[2] && fr[1] == sp[0] && fr[2] == exp_m);
            TEST_CHECK(fr[3] == sp[3] && fr[4] == sp[1] && fr[5] == exp_m);
        }
    }

    /* Large DFF (>16384-byte buffer refill boundary) + 3 trailing orphan bytes */
    const size_t large_frames = 4100;
    const size_t large_data = large_frames * 4 + 3;
    uint8_t *ldff = (uint8_t*)calloc(1, 128 + large_data);
    TEST_CHECK(ldff != NULL);
    if (ldff) {
        size_t lp = 12;
        memcpy(ldff + lp, "DSD ", 4); lp += 4;
        size_t lps = lp;
        memcpy(ldff + lp, "PROP", 4); lp += 12;
        memcpy(ldff + lp, "SND ", 4); lp += 4;
        memcpy(ldff + lp, "FS  ", 4); wr_be64(ldff + lp + 4, 4); wr_be32(ldff + lp + 12, 2822400u); lp += 16;
        memcpy(ldff + lp, "CHNL", 4); wr_be64(ldff + lp + 4, 2); wr_be16(ldff + lp + 12, 2); lp += 14;
        memcpy(ldff + lp, "CMPR", 4); wr_be64(ldff + lp + 4, 4); memcpy(ldff + lp + 12, "DSD ", 4); lp += 16;
        wr_be64(ldff + lps + 4, (uint64_t)(lp - lps - 12));
        memcpy(ldff + lp, "DSD ", 4); wr_be64(ldff + lp + 4, large_data); lp += 12;
        for (size_t i = 0; i < large_data; i++) ldff[lp + i] = (uint8_t)(i & 0xFFu);
        lp += large_data;
        memcpy(ldff, "FRM8", 4); wr_be64(ldff + 4, (uint64_t)(lp - 12));
        int lfd = create_temp_fd(ldff, lp);
        TEST_CHECK(lfd >= 0);
        if (lfd >= 0) {
            dsd_engine_set_output_mode(d, DSD_OUTPUT_DOP);
            dsd_engine_set_dac_format(d, 3, 24);
            TEST_CHECK(dsd_engine_open_fd(d, lfd) == 0);
            dsd_file_info_t linfo;
            TEST_CHECK(dsd_engine_get_info(d, &linfo) == 0);
            TEST_CHECK(linfo.total_dop_frames == large_frames);
            uint8_t *lout = (uint8_t*)malloc(4200 * 6);
            TEST_CHECK(lout != NULL);
            if (lout) {
                TEST_CHECK(dsd_engine_read_dop_frames(d, lout, 4200) == large_frames);
                TEST_CHECK(lout[4099 * 6 + 2] == 0xFA);
                TEST_CHECK(lout[4096 * 6 + 2] == 0x05);
                free(lout);
            }
        }
        free(ldff);
    }

    /* Bad DSF sample rates (too low / non-multiple-of-16) must be rejected */
    int low_dsf_fd = make_dsf_fd(48000u, 64, 0x69, 0x69);
    TEST_CHECK(low_dsf_fd >= 0);
    if (low_dsf_fd >= 0) {
        TEST_CHECK(dsd_engine_open_fd(d, low_dsf_fd) == -1);
        TEST_CHECK(fd_is_closed(low_dsf_fd));
    }
    int odd_dsf_fd = make_dsf_fd(2822401u, 64, 0x69, 0x69);
    TEST_CHECK(odd_dsf_fd >= 0);
    if (odd_dsf_fd >= 0) {
        TEST_CHECK(dsd_engine_open_fd(d, odd_dsf_fd) == -1);
        TEST_CHECK(fd_is_closed(odd_dsf_fd));
    }

    /* DoP with subslot==4 and bit_depth==16 MUST be rejected */
    int dop_chk_fd = make_dsf_fd(2822400u, 64, 0x55, 0xAA);
    TEST_CHECK(dop_chk_fd >= 0);
    if (dop_chk_fd >= 0) {
        dsd_engine_set_output_mode(d, DSD_OUTPUT_DOP);
        TEST_CHECK(dsd_engine_open_fd(d, dop_chk_fd) == 0);
        dsd_engine_set_dac_format(d, 4, 16);
        uint8_t out_chk[32];
        memset(out_chk, 0x5A, sizeof(out_chk));
        TEST_CHECK(dsd_engine_read_dop_frames(d, out_chk, 4) == 0);
        for (size_t k = 0; k < sizeof(out_chk); k++) TEST_CHECK(out_chk[k] == 0x5A);
    }

    /* Bad DSF closes fd */
    const uint8_t garbage[] = "NOT_DSD";
    int bad_fd = create_temp_fd(garbage, sizeof(garbage));
    TEST_CHECK(bad_fd >= 0);
    if (bad_fd >= 0) {
        TEST_CHECK(dsd_engine_open_fd(d, bad_fd) == -1);
        TEST_CHECK(fd_is_closed(bad_fd));
    }

    dsd_engine_destroy(d);
    printf("[PASS] DSD Engine Passed.\n\n");
}

static void test_resampler(void) {
    printf("[TEST] Testing Resampler (No Phase-0 Polarity Inversion, Downsample LPF, Streaming)...\n");

    resampler_t r;
    TEST_CHECK(resampler_init(&r, 48000, 96000, 2, 1) == -1);
    TEST_CHECK(resampler_init(&r, 48000, 96000, 2, 5) == -1);
    TEST_CHECK(resampler_init(&r, UINT32_MAX, 1, 2, 2) == -1);
    TEST_CHECK(resampler_init(&r, 1, UINT32_MAX, 2, 2) == -1);
    TEST_CHECK(resampler_init(&r, 48000, 1, 2, 2) == -1);
    TEST_CHECK(resampler_init(&r, 48000, 96000, 2, 2) == 0);

    /* in_frames == 0 with in_buf == NULL must return 0 cleanly */
    int16_t dummy_out[16];
    size_t c0 = 99, w0 = 99;
    TEST_CHECK(resampler_process(&r, NULL, 0, &c0, (uint8_t*)dummy_out, 8, &w0) == 0);
    TEST_CHECK(c0 == 0 && w0 == 0);
    resampler_t r_eq;
    TEST_CHECK(resampler_init(&r_eq, 48000, 48000, 2, 2) == 0);
    TEST_CHECK(resampler_process(&r_eq, NULL, 0, &c0, (uint8_t*)dummy_out, 8, &w0) == 0);
    TEST_CHECK(c0 == 0 && w0 == 0);
    r_eq.in_rate = 48000; r_eq.out_rate = 96000; r_eq.phase_step = UINT64_MAX;
    TEST_CHECK(resampler_process(&r_eq, NULL, 0, &c0, (uint8_t*)dummy_out, 8, &w0) == -1);

    /* DC test: 48k -> 96k, verify zero polarity inversion at phase 0 or anywhere after fill */
    int16_t dc_in[128 * 2];
    int16_t dc_out[512 * 2];
    for (int i = 0; i < 128; i++) {
        dc_in[i * 2] = 10000;
        dc_in[i * 2 + 1] = -10000;
    }
    size_t consumed = 0, written = 0;
    TEST_CHECK(resampler_process(&r, (const uint8_t*)dc_in, 128, &consumed, (uint8_t*)dc_out, 512, &written) == 0);
    TEST_CHECK(consumed == 128 && written == 256);
    for (size_t i = 80; i < written; i++) {
        TEST_CHECK(abs((int)dc_out[i * 2] - 10000) < 10);
        TEST_CHECK(abs((int)dc_out[i * 2 + 1] + 10000) < 10);
    }

    /* Streaming invariance: 1-frame chunks vs batch */
    resampler_t r_stream;
    TEST_CHECK(resampler_init(&r_stream, 48000, 96000, 2, 2) == 0);
    int16_t s_in[100 * 2], s_batch[256 * 2], s_one[256 * 2];
    for (int i = 0; i < 100; i++) {
        int16_t v = (int16_t)(12000.0 * sin(2.0 * M_PI * 1000.0 * i / 48000.0));
        s_in[i * 2] = v;
        s_in[i * 2 + 1] = (int16_t)(-v);
    }
    resampler_reset(&r);
    size_t c_b = 0, w_b = 0;
    TEST_CHECK(resampler_process(&r, (const uint8_t*)s_in, 100, &c_b, (uint8_t*)s_batch, 256, &w_b) == 0);
    size_t total_w = 0;
    for (int i = 0; i < 100; i++) {
        size_t c1 = 0, w1 = 0;
        TEST_CHECK(resampler_process(&r_stream, (const uint8_t*)(s_in + i * 2), 1,
                                     &c1, (uint8_t*)(s_one + total_w * 2), 256 - total_w, &w1) == 0);
        TEST_CHECK(c1 == 1);
        total_w += w1;
    }
    TEST_CHECK(total_w == w_b);
    if (total_w == w_b) {
        TEST_CHECK(memcmp(s_batch, s_one, total_w * 4) == 0);
    }

    /* Downsampling anti-aliasing: 96k -> 48k should pass 1 kHz and heavily attenuate 36 kHz */
    resampler_t rd;
    TEST_CHECK(resampler_init(&rd, 96000, 48000, 2, 2) == 0);
    int16_t lo_in[256 * 2], hi_in[256 * 2], lo_out[256 * 2], hi_out[256 * 2];
    for (int i = 0; i < 256; i++) {
        lo_in[i * 2] = lo_in[i * 2 + 1] = (int16_t)(16000.0 * sin(2.0 * M_PI * 1000.0 * i / 96000.0));
        hi_in[i * 2] = hi_in[i * 2 + 1] = (int16_t)(16000.0 * sin(2.0 * M_PI * 36000.0 * i / 96000.0));
    }
    size_t cl = 0, wl = 0, ch = 0, wh = 0;
    TEST_CHECK(resampler_process(&rd, (const uint8_t*)lo_in, 256, &cl, (uint8_t*)lo_out, 256, &wl) == 0);
    resampler_reset(&rd);
    TEST_CHECK(resampler_process(&rd, (const uint8_t*)hi_in, 256, &ch, (uint8_t*)hi_out, 256, &wh) == 0);
    int lo_peak = 0, hi_peak = 0;
    for (size_t i = 40; i < wl; i++) if (abs((int)lo_out[i * 2]) > lo_peak) lo_peak = abs((int)lo_out[i * 2]);
    for (size_t i = 40; i < wh; i++) if (abs((int)hi_out[i * 2]) > hi_peak) hi_peak = abs((int)hi_out[i * 2]);
    printf("  -> Downsample 96k->48k: 1kHz peak=%d | 36kHz peak=%d\n", lo_peak, hi_peak);
    TEST_CHECK(lo_peak > 14000);
    TEST_CHECK(hi_peak < 500);

    printf("[PASS] Resampler Passed.\n\n");
}

static void test_crossfeed(void) {
    printf("[TEST] Testing Crossfeed (Bauer DC & Nyquist Mono Sum, NaN Safety)...\n");

    crossfeed_filter_t cf;
    crossfeed_init(&cf, 48000, 700.0, 4.5);
    TEST_CHECK(cf.initialized);

    /* Verify exact bilinear transfer function mono sum at DC (z=1) and Nyquist (z=-1) */
    double hd_dc = (cf.a0_d + cf.a1_d) / (1.0 + cf.b1);
    double hx_dc = (cf.a0_x + cf.a1_x) / (1.0 + cf.b1);
    double hd_nyq = (cf.a0_d - cf.a1_d) / (1.0 - cf.b1);
    double hx_nyq = (cf.a0_x - cf.a1_x) / (1.0 - cf.b1);
    printf("  -> Mono sum DC=%.6f | Nyquist=%.6f\n", hd_dc + hx_dc, hd_nyq + hx_nyq);
    TEST_CHECK(fabs((hd_dc + hx_dc) - 1.0) < 1e-6);
    TEST_CHECK(fabs((hd_nyq + hx_nyq) - 1.0) < 1e-6);

    /* NaN/Inf safety on init */
    crossfeed_init(&cf, 48000, NAN, INFINITY);
    TEST_CHECK(cf.initialized);
    TEST_CHECK(isfinite(cf.a0_d) && isfinite(cf.a1_d) && isfinite(cf.a0_x) && isfinite(cf.b1));

    /* Runtime mono invariance on 16-bit DC & Nyquist */
    crossfeed_init(&cf, 48000, 700.0, 4.5);
    crossfeed_set_enabled(&cf, true);
    int16_t mono_dc[512 * 2];
    for (int i = 0; i < 512; i++) mono_dc[i * 2] = mono_dc[i * 2 + 1] = 10000;
    crossfeed_process_16bit(&cf, mono_dc, 512);
    TEST_CHECK(abs((int)mono_dc[511 * 2] - 10000) <= 2);

    crossfeed_reset(&cf);
    int16_t mono_nyq[512 * 2];
    for (int i = 0; i < 512; i++) mono_nyq[i * 2] = mono_nyq[i * 2 + 1] = (i & 1) ? -10000 : 10000;
    crossfeed_process_16bit(&cf, mono_nyq, 512);
    TEST_CHECK(abs((int)mono_nyq[511 * 2] + 10000) <= 2);

    printf("[PASS] Crossfeed Passed.\n\n");
}

static void test_equalizer(void) {
    printf("[TEST] Testing Equalizer (Atomic NaN Reject, 24/32-bit, Cutoff, ReplayGain, SR Reset)...\n");

    equalizer_t eq;
    equalizer_init(&eq, 48000);
    equalizer_set_enabled(&eq, true);

    equalizer_set_preamp(&eq, NAN);
    TEST_CHECK(isfinite(eq.preamp_db) && isfinite(eq.preamp_gain));

    equalizer_set_band_gain(&eq, 0, INFINITY);
    TEST_CHECK(isfinite(eq.band_gains[0]));

    float valid_extreme[EQ_NUM_BANDS] = { 25.0f, -25.0f, 0, 0, 0, 0, 0, 0, 0, 0 };
    equalizer_set_all_bands(&eq, 2.0f, valid_extreme);
    TEST_CHECK(eq.preamp_db == 2.0f);
    TEST_CHECK(eq.band_gains[0] == 12.0f);
    TEST_CHECK(eq.band_gains[1] == -12.0f);
    TEST_CHECK(eq.band_gains[2] == 0.0f);

    /* Atomic reject when any band or preamp is NaN/Inf (no partial update) */
    float with_nan[EQ_NUM_BANDS] = { 3.0f, 4.0f, NAN, 0, 0, 0, 0, 0, 0, 0 };
    equalizer_set_all_bands(&eq, 5.0f, with_nan);
    TEST_CHECK(eq.preamp_db == 2.0f);
    TEST_CHECK(eq.band_gains[0] == 12.0f);
    TEST_CHECK(eq.band_gains[1] == -12.0f);
    TEST_CHECK(eq.band_gains[2] == 0.0f);

    equalizer_set_all_bands(&eq, INFINITY, with_nan);
    TEST_CHECK(eq.preamp_db == 2.0f);
    TEST_CHECK(eq.band_gains[0] == 12.0f);

    equalizer_set_channel_balance(&eq, 5.0f);
    TEST_CHECK(eq.channel_balance == 1.0f);
    equalizer_set_channel_balance(&eq, NAN);
    TEST_CHECK(eq.channel_balance == 1.0f);
    equalizer_set_channel_balance(&eq, 0.0f);

    /* PEQ negative type disabled, q < 0.1 clamped, freq_hz clamped to [10, 192000], disable with NaN preamp */
    int types[2] = { -1, PEQ_TYPE_PEAKING };
    float freqs[2] = { 1000.0f, 500000.0f };
    float gains[2] = { 6.0f, 6.0f };
    float qs[2] = { 1.0f, 0.01f };
    equalizer_set_parametric_eq(&eq, true, 0.0f, 2, types, freqs, gains, qs);
    TEST_CHECK(!eq.peq_bands[0].enabled);
    TEST_CHECK(eq.peq_bands[1].enabled);
    TEST_CHECK(fabsf(eq.peq_bands[1].q_factor - 0.1f) < 1e-6f);
    TEST_CHECK(fabsf(eq.peq_bands[1].freq_hz - 192000.0f) < 1e-3f);

    freqs[1] = 1.0f;
    equalizer_set_parametric_eq(&eq, true, 0.0f, 2, types, freqs, gains, qs);
    TEST_CHECK(fabsf(eq.peq_bands[1].freq_hz - 10.0f) < 1e-3f);

    equalizer_set_parametric_eq(&eq, false, NAN, 0, NULL, NULL, NULL, NULL);
    TEST_CHECK(!eq.peq_enabled);
    TEST_CHECK(isfinite(eq.peq_preamp_db));

    /* NaN state recovery */
    eq.filters[0].s1_l = NAN;
    int16_t buf[16 * 2];
    for (int i = 0; i < 16 * 2; i++) buf[i] = 1000;
    equalizer_process_16bit(&eq, buf, 16);
    TEST_CHECK(isfinite(eq.filters[0].s1_l) && isfinite(eq.filters[0].s2_l));

    /* 24-bit and 32-bit ReplayGain (+6.0206 dB ~= 2x) + llround rounding check */
    equalizer_init(&eq, 48000);
    equalizer_set_replay_gain(&eq, true, 6.0206f);
    uint8_t s24[6] = { 100, 0, 0, 0x9C, 0xFF, 0xFF }; /* L=+100, R=-100 */
    equalizer_process_24bit(&eq, s24, 1);
    uint32_t ul24 = (uint32_t)s24[0] | ((uint32_t)s24[1] << 8) | ((uint32_t)s24[2] << 16);
    if (ul24 & 0x800000u) ul24 |= 0xFF000000u;
    uint32_t ur24 = (uint32_t)s24[3] | ((uint32_t)s24[4] << 8) | ((uint32_t)s24[5] << 16);
    if (ur24 & 0x800000u) ur24 |= 0xFF000000u;
    TEST_CHECK((int32_t)ul24 == 200);
    TEST_CHECK((int32_t)ur24 == -200);

    int32_t s32[2] = { 1000000, -1000000 };
    equalizer_process_32bit(&eq, s32, 1);
    TEST_CHECK(abs(s32[0] - 2000000) <= 10);
    TEST_CHECK(abs(s32[1] + 2000000) <= 10);

    equalizer_set_replay_gain(&eq, false, NAN);
    TEST_CHECK(!eq.replay_gain_enabled);

    /* Cutoff filter: Butterworth HPF (-24 dB @ 200 Hz) attenuates DC; LPF (-24 dB @ 2000 Hz) attenuates 16 kHz */
    equalizer_init(&eq, 48000);
    equalizer_set_cutoff_filter(&eq, true, 200.0f, -24.0f, 2000.0f, -24.0f);
    int32_t dc32[1024 * 2];
    for (int i = 0; i < 1024; i++) dc32[i * 2] = dc32[i * 2 + 1] = 1000000;
    equalizer_process_32bit(&eq, dc32, 1024);
    TEST_CHECK(abs(dc32[1023 * 2]) < 1000);

    equalizer_set_sample_rate(&eq, 96000);
    TEST_CHECK(eq.sample_rate == 96000);
    TEST_CHECK(eq.hp_filter.s1_l == 0.0 && eq.hp_filter.s2_l == 0.0);
    TEST_CHECK(eq.lp_filter.s1_l == 0.0 && eq.lp_filter.s2_l == 0.0);

    int32_t hi32[512 * 2];
    for (int i = 0; i < 512; i++) {
        int32_t v = (int32_t)(1000000.0 * sin(2.0 * M_PI * 16000.0 * i / 96000.0));
        hi32[i * 2] = hi32[i * 2 + 1] = v;
    }
    equalizer_process_32bit(&eq, hi32, 512);
    int32_t hi_peak = 0;
    for (int i = 256; i < 512; i++) {
        if (abs(hi32[i * 2]) > hi_peak) hi_peak = abs(hi32[i * 2]);
    }
    TEST_CHECK(hi_peak < 30000);

    equalizer_set_cutoff_filter(&eq, false, NAN, NAN, NAN, NAN);
    TEST_CHECK(!eq.cutoff_enabled);

    printf("[PASS] Equalizer Passed.\n\n");
}

static void test_convolver(void) {
    printf("[TEST] Testing Convolver (Chunks, 24/32-bit, SR Rebuild, 0xFFFE, LPF, Short-Read, Fade)...\n");

    /* Create 700-sample multi-partition stereo IR (2 partitions): impulse at 0, echo at 600 */
    int16_t ir_pcm[700 * 2];
    memset(ir_pcm, 0, sizeof(ir_pcm));
    ir_pcm[0] = 16384;     /* 0.5 */
    ir_pcm[1] = 16384;
    ir_pcm[600 * 2] = 8192;     /* 0.25 */
    ir_pcm[600 * 2 + 1] = -8192;

    int ir_fd = make_wav_fd(48000, 2, 16, 1, (const uint8_t*)ir_pcm, sizeof(ir_pcm));
    TEST_CHECK(ir_fd >= 0);
    if (ir_fd < 0) return;

    convolver_t ref;
    convolver_init(&ref, 48000);
    TEST_CHECK(convolver_load_wav_fd(&ref, ir_fd, 48000) == 0);
    close(ir_fd);
    TEST_CHECK(ref.has_ir && ref.num_parts == 2);
    convolver_set_enabled(&ref, true);
    convolver_set_gain(&ref, NAN);
    TEST_CHECK(isfinite(ref.gain_db) && ref.gain_linear == 1.0);

    const size_t stream_len = 2048;
    int16_t input[2048 * 2];
    for (size_t i = 0; i < stream_len; i++) {
        input[i * 2]     = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 48000.0));
        input[i * 2 + 1] = (int16_t)(12000.0 * cos(2.0 * M_PI * 880.0 * i / 48000.0));
    }

    int16_t ref_out[2048 * 2];
    memcpy(ref_out, input, sizeof(input));
    convolver_process_16bit(&ref, ref_out, stream_len);

    size_t chunk_sizes[] = { 100, 256, 512, 1000 };
    for (size_t ci = 0; ci < 4; ci++) {
        size_t cs = chunk_sizes[ci];
        int fd2 = make_wav_fd(48000, 2, 16, 1, (const uint8_t*)ir_pcm, sizeof(ir_pcm));
        TEST_CHECK(fd2 >= 0);
        if (fd2 < 0) continue;
        convolver_t cv;
        convolver_init(&cv, 48000);
        TEST_CHECK(convolver_load_wav_fd(&cv, fd2, 48000) == 0);
        close(fd2);
        convolver_set_enabled(&cv, true);

        int16_t test_out[2048 * 2];
        memcpy(test_out, input, sizeof(input));
        for (size_t off = 0; off < stream_len; off += cs) {
            size_t n = (stream_len - off < cs) ? (stream_len - off) : cs;
            convolver_process_16bit(&cv, test_out + off * 2, n);
        }

        int max_diff = 0;
        for (size_t i = 0; i < stream_len * 2; i++) {
            int d = abs((int)test_out[i] - (int)ref_out[i]);
            if (d > max_diff) max_diff = d;
        }
        printf("  -> Chunk size %4zu vs 512 ref: max_diff = %d LSB\n", cs, max_diff);
        TEST_CHECK(max_diff <= 2);
        convolver_destroy(&cv);
    }

    /* 24-bit and 32-bit convolver processing with 0.5 gain impulse */
    convolver_reset(&ref);
    uint8_t c24[6] = { 0x00, 0x00, 0x20, 0x00, 0x00, 0xE0 }; /* L=+0x200000, R=-0x200000 */
    convolver_process_24bit(&ref, c24, 1);
    uint32_t out24_l = (uint32_t)c24[0] | ((uint32_t)c24[1] << 8) | ((uint32_t)c24[2] << 16);
    if (out24_l & 0x800000u) out24_l |= 0xFF000000u;
    uint32_t out24_r = (uint32_t)c24[3] | ((uint32_t)c24[4] << 8) | ((uint32_t)c24[5] << 16);
    if (out24_r & 0x800000u) out24_r |= 0xFF000000u;
    TEST_CHECK(abs((int32_t)out24_l - 0x100000) <= 4);
    TEST_CHECK(abs((int32_t)out24_r + 0x100000) <= 4);

    convolver_reset(&ref);
    int32_t c32[2] = { 0x20000000, -0x20000000 };
    convolver_process_32bit(&ref, c32, 1);
    TEST_CHECK(abs(c32[0] - 0x10000000) <= 1024);
    TEST_CHECK(abs(c32[1] + 0x10000000) <= 1024);

    /* convolver_set_sample_rate rebuild (48k -> 96k doubles 700-tap IR to ~1400 taps = 3 parts) */
    convolver_set_sample_rate(&ref, 96000);
    TEST_CHECK(ref.sample_rate == 96000);
    TEST_CHECK(ref.num_parts == 3);
    int16_t sr_dc[1600 * 2];
    for (int i = 0; i < 1600; i++) sr_dc[i * 2] = sr_dc[i * 2 + 1] = 10000;
    convolver_process_16bit(&ref, sr_dc, 1600);
    /* Steady-state DC gain at 2x linear resample:
     * Causal impulse at idx 0 contributes (0.5 + 0.25) * 0.5 = 0.375;
     * interior echo at idx 600 contributes (0.125 + 0.25 + 0.125) * 0.5 = 0.25.
     * Expected: L = 0.625 (6250), R = 0.125 (1250). */
    TEST_CHECK(abs((int)sr_dc[1550 * 2] - 6250) < 50);
    TEST_CHECK(abs((int)sr_dc[1550 * 2 + 1] - 1250) < 50);

    /* IR resample gain compensation: centered pulse at 44.1 kHz resampled to 176.4 kHz (4x) */
    int16_t pulse_ir[16 * 2];
    memset(pulse_ir, 0, sizeof(pulse_ir));
    pulse_ir[4 * 2] = 16384;     /* 0.5 */
    pulse_ir[4 * 2 + 1] = 16384;
    int p_fd = make_wav_fd(44100, 2, 16, 1, (const uint8_t*)pulse_ir, sizeof(pulse_ir));
    TEST_CHECK(p_fd >= 0);
    if (p_fd >= 0) {
        convolver_t rc;
        convolver_init(&rc, 176400);
        TEST_CHECK(convolver_load_wav_fd(&rc, p_fd, 176400) == 0);
        close(p_fd);
        convolver_set_enabled(&rc, true);

        int16_t dc_buf[256 * 2];
        for (int i = 0; i < 256; i++) dc_buf[i * 2] = dc_buf[i * 2 + 1] = 10000;
        convolver_process_16bit(&rc, dc_buf, 256);
        printf("  -> IR 44.1k->176.4k DC output (expect ~5000): L=%d R=%d\n", dc_buf[200 * 2], dc_buf[200 * 2 + 1]);
        TEST_CHECK(abs((int)dc_buf[200 * 2] - 5000) < 100);
        TEST_CHECK(abs((int)dc_buf[200 * 2 + 1] - 5000) < 100);
        convolver_destroy(&rc);
    }

    /* Ultra-short 1-sample IR upsampled 4x zero-extends past raw_ir_len - 1 */
    int16_t one_ir[2] = { 16384, 16384 }; /* [0.5, 0.5] */
    int o_fd = make_wav_fd(44100, 2, 16, 1, (const uint8_t*)one_ir, sizeof(one_ir));
    TEST_CHECK(o_fd >= 0);
    if (o_fd >= 0) {
        convolver_t oc;
        convolver_init(&oc, 176400);
        TEST_CHECK(convolver_load_wav_fd(&oc, o_fd, 176400) == 0);
        close(o_fd);
        convolver_set_enabled(&oc, true);
        int16_t imp[16 * 2];
        memset(imp, 0, sizeof(imp));
        imp[0] = imp[1] = 16000;
        convolver_process_16bit(&oc, imp, 16);
        /* Expected taps: [0.5, 0.375, 0.25, 0.125] * 0.25 = [0.125, 0.09375, 0.0625, 0.03125] */
        TEST_CHECK(abs((int)imp[0] - 2000) <= 5);
        TEST_CHECK(abs((int)imp[2] - 1500) <= 5);
        TEST_CHECK(abs((int)imp[4] - 1000) <= 5);
        TEST_CHECK(abs((int)imp[6] - 500) <= 5);
        TEST_CHECK(abs((int)imp[8]) <= 2);
        convolver_destroy(&oc);
    }

    /* Downsampling IR LPF: 96kHz alternating +0.5/-0.5 IR downsampled to 48kHz heavily attenuated */
    int16_t nyq_ir[256 * 2];
    for (int i = 0; i < 256; i++) {
        int16_t v = (i & 1) ? -16384 : 16384;
        nyq_ir[i * 2] = nyq_ir[i * 2 + 1] = v;
    }
    int n_fd = make_wav_fd(96000, 2, 16, 1, (const uint8_t*)nyq_ir, sizeof(nyq_ir));
    TEST_CHECK(n_fd >= 0);
    if (n_fd >= 0) {
        convolver_t nc;
        convolver_init(&nc, 48000);
        TEST_CHECK(convolver_load_wav_fd(&nc, n_fd, 48000) == 0);
        close(n_fd);
        convolver_set_enabled(&nc, true);
        int16_t imp[256 * 2];
        memset(imp, 0, sizeof(imp));
        imp[0] = imp[1] = 20000;
        convolver_process_16bit(&nc, imp, 256);
        int mid_peak = 0;
        for (int i = 40; i < 90; i++) {
            if (abs((int)imp[i * 2]) > mid_peak) mid_peak = abs((int)imp[i * 2]);
        }
        TEST_CHECK(mid_peak < 100);
        convolver_destroy(&nc);
    }

    /* 0xFFFE WAVE_FORMAT_EXTENSIBLE: valid PCM/float GUID accepted, corrupt GUID rejected */
    float ext_f[2] = { 0.5f, 0.5f };
    int ext_ok = make_wav_extensible_fd(48000, 2, 32, 3, false, (const uint8_t*)ext_f, sizeof(ext_f));
    TEST_CHECK(ext_ok >= 0);
    if (ext_ok >= 0) {
        convolver_t ec;
        convolver_init(&ec, 48000);
        TEST_CHECK(convolver_load_wav_fd(&ec, ext_ok, 48000) == 0);
        close(ext_ok);
        TEST_CHECK(ec.has_ir);
        convolver_destroy(&ec);
    }
    int ext_bad = make_wav_extensible_fd(48000, 2, 32, 3, true, (const uint8_t*)ext_f, sizeof(ext_f));
    TEST_CHECK(ext_bad >= 0);
    if (ext_bad >= 0) {
        convolver_t ec;
        convolver_init(&ec, 48000);
        TEST_CHECK(convolver_load_wav_fd(&ec, ext_bad, 48000) == -1);
        close(ext_bad);
        TEST_CHECK(!ec.has_ir);
        convolver_destroy(&ec);
    }

    /* Truncation fade: 17000-tap constant 0.5 IR truncated to CONVOLVER_MAX_TAPS (16384) */
    const size_t long_len = 17000;
    int16_t *long_ir = (int16_t*)malloc(long_len * 4);
    TEST_CHECK(long_ir != NULL);
    if (long_ir) {
        for (size_t i = 0; i < long_len * 2; i++) long_ir[i] = 16384;
        int l_fd = make_wav_fd(48000, 2, 16, 1, (const uint8_t*)long_ir, long_len * 4);
        free(long_ir);
        TEST_CHECK(l_fd >= 0);
        if (l_fd >= 0) {
            convolver_t lc;
            convolver_init(&lc, 48000);
            TEST_CHECK(convolver_load_wav_fd(&lc, l_fd, 48000) == 0);
            close(l_fd);
            TEST_CHECK(lc.num_parts == CONVOLVER_MAX_PARTS);
            convolver_set_enabled(&lc, true);
            int16_t *imp = (int16_t*)calloc(CONVOLVER_MAX_TAPS + 64, 4);
            TEST_CHECK(imp != NULL);
            if (imp) {
                imp[0] = imp[1] = 20000;
                convolver_process_16bit(&lc, imp, CONVOLVER_MAX_TAPS + 64);
                TEST_CHECK(abs((int)imp[0] - 10000) < 50);
                TEST_CHECK(abs((int)imp[16000 * 2] - 10000) < 50);
                TEST_CHECK(abs((int)imp[(CONVOLVER_MAX_TAPS - 1) * 2]) < 50);
                TEST_CHECK(abs((int)imp[CONVOLVER_MAX_TAPS * 2]) < 50);
                free(imp);
            }
            convolver_destroy(&lc);
        }
    }

    /* Short-read rejection: valid WAV where read() hits EOF before full file size */
#if defined(__linux__) && defined(__GLIBC__)
    int sr_wav = make_wav_fd(48000, 2, 16, 1, (const uint8_t*)ir_pcm, sizeof(ir_pcm));
    TEST_CHECK(sr_wav >= 0);
    if (sr_wav >= 0) {
        convolver_t sc;
        convolver_init(&sc, 48000);
        g_read_hook_fd = sr_wav;
        g_read_hook_eof_after = 60; /* > 44 byte header, < full WAV size */
        g_read_hook_max_chunk = 0;
        g_read_hook_total = 0;
        TEST_CHECK(convolver_load_wav_fd(&sc, sr_wav, 48000) == -1);
        read_hook_reset();
        close(sr_wav);
        TEST_CHECK(!sc.has_ir);
        convolver_destroy(&sc);
    }
#endif

    /* Reject IEEE float WAV with 16-bit bits_per_sample */
    uint8_t dummy_f[16] = {0};
    int bad_wav = make_wav_fd(48000, 2, 16, 3, dummy_f, sizeof(dummy_f));
    TEST_CHECK(bad_wav >= 0);
    if (bad_wav >= 0) {
        convolver_t bc;
        convolver_init(&bc, 48000);
        TEST_CHECK(convolver_load_wav_fd(&bc, bad_wav, 48000) == -1);
        close(bad_wav);
        TEST_CHECK(!bc.has_ir);
        convolver_destroy(&bc);
    }

    /* Reject IEEE float WAV with huge (>1e6), Inf, or NaN samples */
    float bad_vals[3] = { 2.0e6f, INFINITY, NAN };
    for (int bi = 0; bi < 3; bi++) {
        float bad_ir[4] = { bad_vals[bi], 0.0f, 0.0f, 0.0f };
        int bw = make_wav_fd(48000, 2, 32, 3, (const uint8_t*)bad_ir, sizeof(bad_ir));
        TEST_CHECK(bw >= 0);
        if (bw >= 0) {
            convolver_t bc;
            convolver_init(&bc, 48000);
            TEST_CHECK(convolver_load_wav_fd(&bc, bw, 48000) == -1);
            close(bw);
            TEST_CHECK(!bc.has_ir);
            convolver_destroy(&bc);
        }
    }

    convolver_destroy(&ref);
    printf("[PASS] Convolver Passed.\n\n");
}

int main(void) {
    printf("========================================================\n");
    printf(" Android Bit-Perfect DAC Driver & DSP Verification Suite\n");
    printf("========================================================\n\n");

    test_uac2_descriptor_parsing();
    test_uac1_descriptor_parsing();
    test_microframe_packet_timing();
    test_multichannel_and_rate_updates();
    test_flac_engine_and_bit_packing();
    test_wav_engine();
    test_aiff_engine();
    test_dsd_engine();
    test_resampler();
    test_crossfeed();
    test_equalizer();
    test_convolver();

    if (g_failures > 0) {
        fprintf(stderr, "========================================================\n");
        fprintf(stderr, " VERIFICATION FAILED: %d check(s) failed!\n", g_failures);
        fprintf(stderr, "========================================================\n");
        return 1;
    }

    printf("========================================================\n");
    printf(" ALL BIT-PERFECT DRIVER & DSP VERIFICATION TESTS PASSED!\n");
    printf("========================================================\n");
    return 0;
}

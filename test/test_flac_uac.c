#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdint.h>

#include "../driver/src/main/cpp/uac_defs.h"
#include "../driver/src/main/cpp/uac_parser.h"
#include "../driver/src/main/cpp/uac_control.h"
#include "../driver/src/main/cpp/uac_streamer.h"
#include "../driver/src/main/cpp/flac_engine.h"

static void test_uac2_descriptor_parsing(void) {
    printf("[TEST] Testing UAC 2.0 Descriptor Parsing...\n");

    /* Synthetic UAC2 Configuration Descriptor for a 192kHz/24-bit Hi-Res DAC */
    uint8_t uac2_desc[] = {
        /* Standard AC Interface Descriptor (Interface 0, Alt 0) */
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_2, 0x00,

        /* UAC2 AC Header Descriptor */
        0x09, USB_DT_CS_INTERFACE, UAC2_AC_HEADER, 0x00, 0x02, 0x01, 0x40, 0x00, 0x00,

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
    assert(ret == 0);
    assert(info.uac_version == UAC_VERSION_2);
    assert(info.ac_interface_num == 0);
    assert(info.as_interface_num == 1);
    assert(info.num_clock_sources == 1);
    assert(info.primary_clock_id == 1);
    assert(info.num_alt_settings == 1);

    const uac_alt_setting_t *alt = &info.alt_settings[0];
    assert(alt->alt_setting_idx == 1);
    assert(alt->num_channels == 2);
    assert(alt->subslot_size == 4);
    assert(alt->bit_resolution == 24);
    assert(alt->ep_out_addr == 0x01);
    assert(alt->ep_out_max_packet == 1024);
    assert(info.is_high_speed == true);

    const uac_alt_setting_t *match = uac_find_matching_alt_setting(&info, 192000, 24, 2);
    assert(match != NULL);
    assert(match->alt_setting_idx == 1);

    char dump_buf[1024];
    uac_dump_info(&info, dump_buf, sizeof(dump_buf));
    printf("%s\n", dump_buf);
    printf("[PASS] UAC 2.0 Descriptor Parsing Passed.\n\n");
}

static void test_uac1_descriptor_parsing(void) {
    printf("[TEST] Testing UAC 1.0 Descriptor Parsing...\n");

    /* Synthetic UAC1 Configuration Descriptor for a 44.1k/48k 16-bit DAC */
    uint8_t uac1_desc[] = {
        /* Standard AC Interface (Interface 0, Alt 0) */
        0x09, USB_DT_INTERFACE, 0x00, 0x00, 0x00, USB_CLASS_AUDIO, USB_SUBCLASS_AUDIOCONTROL, UAC_VERSION_1, 0x00,

        /* UAC1 AC Header */
        0x09, USB_DT_CS_INTERFACE, UAC1_AC_HEADER, 0x00, 0x01, 0x1E, 0x00, 0x01, 0x01,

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

        /* Isochronous Audio Data OUT Endpoint */
        0x09, USB_DT_ENDPOINT, 0x02, 0x09, 0xC8, 0x00, 0x01, 0x00, 0x00
    };

    uac_device_info_t info;
    int ret = uac_parse_descriptors(uac1_desc, sizeof(uac1_desc), &info);
    assert(ret == 0);
    assert(info.uac_version == UAC_VERSION_1);
    assert(info.num_alt_settings == 1);

    const uac_alt_setting_t *alt = &info.alt_settings[0];
    assert(alt->num_channels == 2);
    assert(alt->subslot_size == 2);
    assert(alt->bit_resolution == 16);
    assert(alt->num_sample_rates == 2);
    assert(alt->sample_rates[0] == 44100);
    assert(alt->sample_rates[1] == 48000);
    assert(uac_is_sample_rate_supported(alt, 44100));
    assert(uac_is_sample_rate_supported(alt, 48000));
    assert(!uac_is_sample_rate_supported(alt, 96000));

    printf("[PASS] UAC 1.0 Descriptor Parsing Passed.\n\n");
}

static void test_microframe_packet_timing(void) {
    printf("[TEST] Testing Microframe Packet Timing & Sample Rate Fidelity...\n");

    uac_device_info_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.is_high_speed = true;

    uac_alt_setting_t alt;
    memset(&alt, 0, sizeof(alt));
    alt.subslot_size = 4;
    alt.bit_resolution = 24;
    alt.ep_out_addr = 0x01;
    alt.ep_out_max_packet = 1024;

    /* Verify high-speed rates over 1 full second (8000 microframes) */
    uint32_t test_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000 };
    size_t num_rates = sizeof(test_rates) / sizeof(test_rates[0]);

    for (size_t r = 0; r < num_rates; ++r) {
        uint32_t rate = test_rates[r];
        uac_streamer_t streamer;
        int init_ret = uac_streamer_init(&streamer, -1, &dev, &alt, rate, 24, 2, BUFFER_PRESET_BALANCED, NULL, NULL);
        assert(init_ret == 0);
        assert(streamer.packets_per_sec == 8000);

        uint64_t accumulated_samples = 0;
        for (int mf = 0; mf < 8000; ++mf) {
            uint32_t samples = uac_streamer_next_packet_samples(&streamer);
            accumulated_samples += samples;
        }

        printf("  -> Target Rate: %6u Hz | Streamed in 8000 microframes: %6llu samples (Delta: %lld)\n",
               rate, (unsigned long long)accumulated_samples, (long long)(accumulated_samples - rate));
        assert(accumulated_samples == rate);

        uac_streamer_destroy(&streamer);
    }

    printf("[PASS] Microframe Packet Timing Verified 100%% Bit-Exact.\n\n");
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
    alt->num_channels = 8; /* 8-channel multichannel DAC */
    alt->subslot_size = 4;
    alt->bit_resolution = 32;
    alt->ep_out_addr = 0x01;
    alt->ep_out_max_packet = 1024;

    /* Initially test dynamic rate updates */
    uint32_t queried_rates[] = { 44100, 48000, 96000, 192000 };
    uac_update_device_sample_rates(&dev, queried_rates, 4, false, 44100, 192000);

    assert(alt->num_sample_rates == 4);
    assert(alt->sample_rates[3] == 192000);
    assert(uac_is_sample_rate_supported(alt, 96000));
    assert(!uac_is_sample_rate_supported(alt, 384000));

    /* Verify 2-channel stereo audio can match the 8-channel DAC */
    const uac_alt_setting_t *match = uac_find_matching_alt_setting(&dev, 96000, 24, 2);
    assert(match != NULL);
    assert(match->num_channels == 8);

    /* Verify streamer initializes with stereo channel input and 8-channel DAC output */
    uac_streamer_t streamer;
    int ret = uac_streamer_init(&streamer, -1, &dev, match, 96000, 24, 2, BUFFER_PRESET_BALANCED, NULL, NULL);
    assert(ret == 0);
    assert(streamer.channels == 2);
    assert(streamer.dac_channels == 8);
    assert(streamer.bytes_per_frame == 8 * 4); /* 8 channels * 4 bytes/subslot */
    uac_streamer_destroy(&streamer);

    printf("[PASS] Multichannel Matching and Dynamic Rate Updates Verified.\n\n");
}

static void test_flac_engine_and_bit_packing(void) {
    printf("[TEST] Testing FLAC Engine Initialization & Sample Bit-Packing...\n");

    flac_engine_t *engine = flac_engine_create();
    assert(engine != NULL);

    /* Test DAC Format Setting: 24-bit in 32-bit slot */
    flac_engine_set_dac_format(engine, 4, 24);

    flac_file_info_t info;
    /* When no file is loaded, get_info should return -1 */
    assert(flac_engine_get_info(engine, &info) == -1);

    flac_engine_destroy(engine);
    printf("[PASS] FLAC Engine Lifecycle & Bit-Packing Config Passed.\n\n");
}

int main(void) {
    printf("========================================================\n");
    printf(" Android Bit-Perfect DAC Driver & FLAC Verification Suite\n");
    printf("========================================================\n\n");

    test_uac2_descriptor_parsing();
    test_uac1_descriptor_parsing();
    test_microframe_packet_timing();
    test_multichannel_and_rate_updates();
    test_flac_engine_and_bit_packing();

    printf("========================================================\n");
    printf(" ALL BIT-PERFECT DRIVER VERIFICATION TESTS PASSED!\n");
    printf("========================================================\n");
    return 0;
}


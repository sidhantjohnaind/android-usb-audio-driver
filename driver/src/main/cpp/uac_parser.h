#ifndef UAC_PARSER_H
#define UAC_PARSER_H

#include "uac_defs.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_ALT_SETTINGS        16
#define MAX_SAMPLE_RATES        32
#define MAX_CLOCK_SOURCES       8
#define MAX_CLOCK_SELECTORS     4
#define MAX_ROUTING_UNITS       8
#define MAX_UNIT_INPUT_PINS     8

typedef struct {
    uint8_t  alt_setting_idx;
    uint8_t  interface_num;
    uint8_t  format_tag;          /* UAC_FORMAT_TYPE_I */
    uint32_t pcm_format;          /* bitmask (UAC2) or format code (UAC1) */
    uint8_t  num_channels;
    uint8_t  subslot_size;        /* 2, 3, or 4 bytes */
    uint8_t  bit_resolution;      /* 16, 24, or 32 bits */

    /* Terminal Link ID (bTerminalLink from AS_GENERAL) */
    uint8_t  terminal_link;

    /* Clock source linked to this interface (UAC2) */
    uint8_t  clock_source_id;

    /* Supported Sample Rates */
    uint32_t sample_rates[MAX_SAMPLE_RATES];
    uint8_t  num_sample_rates;
    bool     is_continuous;
    bool     rates_are_fallback;  /* True when sample_rates[] contains fabricated defaults pending UAC2_CS_RANGE */
    uint32_t min_rate;
    uint32_t max_rate;

    /* Isochronous Data OUT Endpoint */
    uint8_t  ep_out_addr;
    uint8_t  ep_out_attr;         /* Sync type: Async (0x04), Adaptive (0x08), Sync (0x0C) */
    uint16_t ep_out_max_packet;
    uint8_t  ep_out_interval;

    /* Isochronous Sync/Feedback IN Endpoint (if present) */
    uint8_t  ep_sync_addr;
    uint16_t ep_sync_max_packet;
    uint8_t  ep_sync_refresh;
} uac_alt_setting_t;

typedef struct {
    uint8_t clock_id;
    uint8_t clock_type;          /* internal fixed (0x01), internal variable (0x02), etc. */
    uint8_t clock_controls;      /* programmable sample rate freq control */
} uac_clock_source_t;

typedef struct {
    uint8_t selector_id;
    uint8_t num_pins;
    uint8_t source_ids[MAX_UNIT_INPUT_PINS];
} uac_clock_selector_t;

typedef struct {
    uint8_t unit_id;
    uint8_t num_inputs;
    uint8_t source_ids[MAX_UNIT_INPUT_PINS];
} uac_routing_unit_t;

#define MAX_FEATURE_UNITS       8
#define MAX_TERMINALS           8

typedef struct {
    uint8_t unit_id;
    uint8_t source_id;
    uint32_t bma_controls[4]; /* ch0 (master), ch1, ch2, ch3 */
    uint8_t num_channels;
    bool has_master_vol;
    bool has_ch1_vol;
    bool has_ch2_vol;
    bool has_master_mute;
    bool has_ch1_mute;
    bool has_ch2_mute;
} uac_feature_unit_t;

typedef struct {
    uint8_t  terminal_id;
    uint16_t terminal_type;
    uint8_t  assoc_terminal;
    uint8_t  clock_source_id;
    uint8_t  num_channels;
} uac_input_terminal_t;

typedef struct {
    uint8_t  terminal_id;
    uint16_t terminal_type;
    uint8_t  assoc_terminal;
    uint8_t  source_id;
    uint8_t  clock_source_id;
} uac_output_terminal_t;

typedef struct {
    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t  uac_version;        /* UAC_VERSION_1 (0x00) or UAC_VERSION_2 (0x20) */
    uint8_t  ac_interface_num;   /* Audio Control Interface ID */
    uint8_t  as_interface_num;   /* Audio Streaming Interface ID */

    /* Clock Sources & Selectors (UAC2) */
    uac_clock_source_t    clock_sources[MAX_CLOCK_SOURCES];
    uint8_t               num_clock_sources;
    uac_clock_selector_t  clock_selectors[MAX_CLOCK_SELECTORS];
    uint8_t               num_clock_selectors;
    uint8_t               primary_clock_id;

    /* Mixer / Selector Routing Units */
    uac_routing_unit_t    routing_units[MAX_ROUTING_UNITS];
    uint8_t               num_routing_units;

    /* Terminals */
    uac_input_terminal_t  input_terminals[MAX_TERMINALS];
    uint8_t               num_input_terminals;
    uac_output_terminal_t output_terminals[MAX_TERMINALS];
    uint8_t               num_output_terminals;

    /* Feature Units */
    uac_feature_unit_t    feature_units[MAX_FEATURE_UNITS];
    uint8_t               num_feature_units;
    uint8_t               feature_unit_id;       /* Playback Feature Unit ID */
    uac_feature_unit_t    playback_fu;           /* Playback Feature Unit details */
    bool                  has_volume_control;
    bool                  has_mute_control;

    /* Audio Streaming Alternate Settings */
    uac_alt_setting_t alt_settings[MAX_ALT_SETTINGS];
    uint8_t  num_alt_settings;

    /* USB Device Speed (Full Speed 12 Mbps vs High Speed 480 Mbps) */
    bool     is_high_speed;
} uac_device_info_t;

/**
 * Parses raw USB Configuration Descriptors into structured UAC device info.
 * @param desc_data Pointer to the raw descriptor bytes (from getRawDescriptors).
 * @param desc_len  Total length in bytes.
 * @param out_info  Output parsed struct.
 * @return 0 on success, negative error code on failure.
 */
int uac_parse_descriptors(const uint8_t *desc_data, size_t desc_len, uac_device_info_t *out_info);

/**
 * Searches the parsed device info for the best matching alternate setting
 * for the requested sample rate, bit depth, and channel count.
 * @return Pointer to best uac_alt_setting_t or NULL if no match found.
 */
const uac_alt_setting_t* uac_find_matching_alt_setting(
    const uac_device_info_t *info,
    uint32_t sample_rate,
    uint8_t bit_depth,
    uint8_t channels);

/**
 * Finds the optimal alternate setting and output sample rate.
 * If requested_rate is natively supported, *out_actual_rate == requested_rate (bit-perfect).
 * If unsupported, picks the optimal hardware rate for resampler fallback.
 */
const uac_alt_setting_t* uac_find_best_alt_setting(
    const uac_device_info_t *info,
    uint32_t requested_rate,
    uint8_t bit_depth,
    uint8_t channels,
    uint32_t *out_actual_rate);

/**
 * Checks if a given sample rate is supported by an alternate setting.
 */
bool uac_is_sample_rate_supported(const uac_alt_setting_t *alt, uint32_t sample_rate);

/**
 * Formats parsed UAC device info into a human-readable diagnostic string.
 */
void uac_dump_info(const uac_device_info_t *info, char *buffer, size_t max_len);

/**
 * Updates sample rate support across alternate settings with dynamically queried rates.
 */
void uac_update_device_sample_rates(
    uac_device_info_t *info,
    const uint32_t *rates,
    uint8_t num_rates,
    bool is_continuous,
    uint32_t min_rate,
    uint32_t max_rate);

#ifdef __cplusplus
}
#endif

#endif /* UAC_PARSER_H */


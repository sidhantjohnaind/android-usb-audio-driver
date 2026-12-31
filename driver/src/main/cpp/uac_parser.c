#include "uac_parser.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#if defined(__ANDROID__)
  #include <android/log.h>
  #define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "BitPerfectDriver", __VA_ARGS__)
  #define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "BitPerfectDriver", __VA_ARGS__)
#else
  #define LOGI(...) do {} while (0)
  #define LOGE(...) do {} while (0)
#endif

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le24(const uint8_t *p) {
    return (uint32_t)(p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)(p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

static uint32_t alt_highest_rate(const uac_alt_setting_t *alt) {
    if (!alt) return 0;
    if (alt->is_continuous && alt->max_rate > 0) return alt->max_rate;
    uint32_t max_r = 0;
    for (uint8_t r = 0; r < alt->num_sample_rates; ++r) {
        if (alt->sample_rates[r] > max_r) max_r = alt->sample_rates[r];
    }
    return max_r;
}

static void recompute_usb_speed(uac_device_info_t *info) {
    if (!info) return;
    info->is_high_speed = false;

    if (info->uac_version == UAC_VERSION_2) {
        for (uint8_t i = 0; i < info->num_alt_settings; ++i) {
            const uac_alt_setting_t *alt = &info->alt_settings[i];
            if (alt->ep_out_addr == 0) continue;
            if (alt->ep_out_max_packet > 1023) {
                info->is_high_speed = true;
                return;
            }
            /* UAC 2.0 High-Speed explicit feedback endpoints use 4-byte 16.16 format (vs 3-byte 10.14 on FS) */
            if (alt->ep_sync_max_packet >= 4) {
                info->is_high_speed = true;
                return;
            }
            /* UAC 2.0 High-Speed uses bInterval 1..4 microframes; FS audio endpoints use bInterval == 1 (1 ms) */
            if (alt->ep_out_interval >= 2 && alt->ep_out_interval <= 4) {
                info->is_high_speed = true;
                return;
            }
            if (alt->ep_out_interval >= 1 && alt->ep_out_interval <= 4 &&
                alt->ep_out_max_packet > 0 && alt->num_channels > 0 && alt->subslot_size > 0) {
                uint32_t min_fs_bytes = 44U * (uint32_t)alt->num_channels * (uint32_t)alt->subslot_size;
                if (alt->ep_out_max_packet < min_fs_bytes) {
                    info->is_high_speed = true;
                    return;
                }
                if (!alt->rates_are_fallback) {
                    uint32_t top_rate = alt_highest_rate(alt);
                    if (top_rate > 0) {
                        uint64_t fs_bytes_per_ms = ((uint64_t)top_rate * alt->num_channels * alt->subslot_size + 999ULL) / 1000ULL;
                        if (fs_bytes_per_ms > alt->ep_out_max_packet || fs_bytes_per_ms > 1023ULL) {
                            info->is_high_speed = true;
                            return;
                        }
                    }
                }
            }
        }
    } else {
        for (uint8_t i = 0; i < info->num_alt_settings; ++i) {
            const uac_alt_setting_t *alt = &info->alt_settings[i];
            if (alt->ep_out_addr == 0) continue;
            if (alt->ep_out_max_packet > 1023 && alt->ep_out_interval == 1) {
                info->is_high_speed = true;
                return;
            }
        }
    }
}

static uint8_t resolve_clock_source_id(const uac_device_info_t *info, uint8_t id, int depth) {
    if (!info || id == 0 || depth > 6) return 0;
    for (uint8_t c = 0; c < info->num_clock_sources; ++c) {
        if (info->clock_sources[c].clock_id == id) return id;
    }
    for (uint8_t s = 0; s < info->num_clock_selectors; ++s) {
        const uac_clock_selector_t *cs = &info->clock_selectors[s];
        if (cs->selector_id == id) {
            for (uint8_t p = 0; p < cs->num_pins; ++p) {
                uint8_t resolved = resolve_clock_source_id(info, cs->source_ids[p], depth + 1);
                if (resolved != 0) return resolved;
            }
        }
    }
    return 0;
}

static const uac_feature_unit_t* resolve_fu_backwards(const uac_device_info_t *info, uint8_t entity_id, int depth) {
    if (!info || entity_id == 0 || depth > 6) return NULL;
    for (uint8_t f = 0; f < info->num_feature_units; ++f) {
        if (info->feature_units[f].unit_id == entity_id) {
            return &info->feature_units[f];
        }
    }
    for (uint8_t r = 0; r < info->num_routing_units; ++r) {
        const uac_routing_unit_t *ru = &info->routing_units[r];
        if (ru->unit_id == entity_id) {
            for (uint8_t p = 0; p < ru->num_inputs; ++p) {
                const uac_feature_unit_t *fu = resolve_fu_backwards(info, ru->source_ids[p], depth + 1);
                if (fu) return fu;
            }
        }
    }
    return NULL;
}

static const uac_feature_unit_t* resolve_fu_forwards(const uac_device_info_t *info, uint8_t source_id, int depth) {
    if (!info || source_id == 0 || depth > 6) return NULL;
    for (uint8_t f = 0; f < info->num_feature_units; ++f) {
        if (info->feature_units[f].source_id == source_id) {
            return &info->feature_units[f];
        }
    }
    for (uint8_t r = 0; r < info->num_routing_units; ++r) {
        const uac_routing_unit_t *ru = &info->routing_units[r];
        for (uint8_t p = 0; p < ru->num_inputs; ++p) {
            if (ru->source_ids[p] == source_id) {
                const uac_feature_unit_t *fu = resolve_fu_forwards(info, ru->unit_id, depth + 1);
                if (fu) return fu;
                break;
            }
        }
    }
    return NULL;
}

static bool entity_contains_source(const uac_device_info_t *info, uint8_t curr_id, uint8_t target_id, int depth) {
    if (!info || curr_id == 0 || target_id == 0 || depth > 6) return false;
    if (curr_id == target_id) return true;
    for (uint8_t f = 0; f < info->num_feature_units; ++f) {
        if (info->feature_units[f].unit_id == curr_id) {
            return entity_contains_source(info, info->feature_units[f].source_id, target_id, depth + 1);
        }
    }
    for (uint8_t r = 0; r < info->num_routing_units; ++r) {
        const uac_routing_unit_t *ru = &info->routing_units[r];
        if (ru->unit_id == curr_id) {
            for (uint8_t p = 0; p < ru->num_inputs; ++p) {
                if (entity_contains_source(info, ru->source_ids[p], target_id, depth + 1)) {
                    return true;
                }
            }
            return false;
        }
    }
    return false;
}

static bool is_fu_feeding_capture_terminal(const uac_device_info_t *info, uint8_t fu_id) {
    if (!info || fu_id == 0) return false;
    for (uint8_t o = 0; o < info->num_output_terminals; ++o) {
        if (info->output_terminals[o].terminal_type == UAC_TERMINAL_USB_STREAMING) {
            if (entity_contains_source(info, info->output_terminals[o].source_id, fu_id, 0)) {
                return true;
            }
        }
    }
    return false;
}

static void flush_pending_alt(uac_device_info_t *out_info, uac_alt_setting_t *pending, bool *has_pending) {
    if (!out_info || !pending || !has_pending || !*has_pending) return;
    /* Only consume alt_settings slots for playback alts (ep_out_addr != 0) */
    if (pending->ep_out_addr != 0 && out_info->num_alt_settings < MAX_ALT_SETTINGS) {
        out_info->alt_settings[out_info->num_alt_settings++] = *pending;
    }
    memset(pending, 0, sizeof(*pending));
    *has_pending = false;
}

static bool alt_is_pcm_compatible(const uac_device_info_t *info, const uac_alt_setting_t *alt) {
    if (!alt || alt->ep_out_addr == 0) return false;
    if (alt->format_tag != 0 && alt->format_tag != UAC_FORMAT_TYPE_I) return false;
    if (alt->subslot_size != 0 && alt->subslot_size != 2 && alt->subslot_size != 3 && alt->subslot_size != 4) {
        return false;
    }
    if (info && info->uac_version == UAC_VERSION_2) {
        if (alt->pcm_format != 0 && (alt->pcm_format & UAC2_FORMAT_TYPE_I_PCM) == 0) {
            return false;
        }
    } else {
        if (alt->pcm_format != 0 && alt->pcm_format != UAC1_FORMAT_TYPE_I_PCM) {
            return false;
        }
    }
    return true;
}

static void append_fmt(char *buffer, size_t max_len, size_t *pos, const char *fmt, ...) {
    if (!buffer || !pos || max_len == 0 || *pos >= max_len - 1) return;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buffer + *pos, max_len - *pos, fmt, args);
    va_end(args);
    if (n <= 0) return;
    if ((size_t)n >= max_len - *pos) {
        *pos = max_len - 1;
    } else {
        *pos += (size_t)n;
    }
}

int uac_parse_descriptors(const uint8_t *desc_data, size_t desc_len, uac_device_info_t *out_info) {
    if (!desc_data || desc_len < 9 || !out_info) {
        return -1;
    }

    memset(out_info, 0, sizeof(uac_device_info_t));

    LOGI("uac_parse_descriptors: RAW DESCRIPTORS (len=%zu):", desc_len);
    for (size_t d = 0; d < desc_len; ) {
        uint8_t len = desc_data[d];
        if (len < 2 || d + len > desc_len) break;
        uint8_t dtype = desc_data[d + 1];
        uint8_t subtype = (len >= 3) ? desc_data[d + 2] : 0;
        char hex[128] = {0};
        size_t pos = 0;
        for (size_t b = 0; b < len && b < 24; ++b) {
            append_fmt(hex, sizeof(hex), &pos, "%02X ", desc_data[d + b]);
        }
        LOGI("  desc[%03zu]: len=%u type=0x%02X sub=0x%02X | %s", d, len, dtype, subtype, hex);
        d += len;
    }

    size_t offset = 0;
    int current_subclass = -1;
    uac_alt_setting_t pending_alt;
    memset(&pending_alt, 0, sizeof(pending_alt));
    bool has_pending_alt = false;
    uac_alt_setting_t *curr_alt = NULL;

    while (offset + 2 <= desc_len) {
        uint8_t bLength = desc_data[offset];
        if (bLength < 2 || offset + bLength > desc_len) {
            break; /* Malformed descriptor or reached end */
        }
        uint8_t bDescriptorType = desc_data[offset + 1];
        const uint8_t *desc = &desc_data[offset];

        if (bDescriptorType == USB_DT_INTERFACE && bLength >= 9) {
            flush_pending_alt(out_info, &pending_alt, &has_pending_alt);
            uint8_t iface_num = desc[2];
            uint8_t alt_num   = desc[3];
            uint8_t if_class  = desc[5];
            uint8_t if_subclass = desc[6];
            uint8_t if_protocol = desc[7];

            current_subclass = (if_class == USB_CLASS_AUDIO) ? if_subclass : -1;
            curr_alt = NULL;

            if (if_class == USB_CLASS_AUDIO) {
                if (if_subclass == USB_SUBCLASS_AUDIOCONTROL) {
                    out_info->ac_interface_num = iface_num;
                    out_info->uac_version = if_protocol;
                } else if (if_subclass == USB_SUBCLASS_AUDIOSTREAMING) {
                    out_info->as_interface_num = iface_num;
                    if (alt_num > 0) {
                        memset(&pending_alt, 0, sizeof(pending_alt));
                        pending_alt.alt_setting_idx = alt_num;
                        pending_alt.interface_num = iface_num;
                        has_pending_alt = true;
                        curr_alt = &pending_alt;
                    }
                }
            }
        }
        else if (bDescriptorType == USB_DT_CS_INTERFACE && bLength >= 3) {
            uint8_t bDescriptorSubtype = desc[2];

            if (current_subclass == USB_SUBCLASS_AUDIOCONTROL) {
                /* Audio Control Specific Descriptors */
                if (out_info->uac_version == UAC_VERSION_2) {
                    if (bDescriptorSubtype == UAC2_AC_CLOCK_SOURCE && bLength >= 8) {
                        if (out_info->num_clock_sources < MAX_CLOCK_SOURCES) {
                            uac_clock_source_t *clk = &out_info->clock_sources[out_info->num_clock_sources++];
                            clk->clock_id = desc[3];
                            clk->clock_type = desc[4];
                            clk->clock_controls = desc[5];
                            LOGI("uac_parse_descriptors: Clock Source id=%u type=0x%02x controls=0x%02x",
                                 clk->clock_id, clk->clock_type, clk->clock_controls);
                        }
                    } else if (bDescriptorSubtype == UAC2_AC_CLOCK_SELECTOR && bLength >= 7) {
                        if (out_info->num_clock_selectors < MAX_CLOCK_SELECTORS) {
                            uac_clock_selector_t *cs = &out_info->clock_selectors[out_info->num_clock_selectors++];
                            cs->selector_id = desc[3];
                            uint8_t npins = desc[4];
                            if (npins > MAX_UNIT_INPUT_PINS) npins = MAX_UNIT_INPUT_PINS;
                            cs->num_pins = 0;
                            for (uint8_t p = 0; p < npins && (5 + p) < bLength; ++p) {
                                cs->source_ids[cs->num_pins++] = desc[5 + p];
                            }
                            LOGI("uac_parse_descriptors: Clock Selector id=%u pins=%u", cs->selector_id, cs->num_pins);
                        }
                    } else if ((bDescriptorSubtype == UAC2_AC_MIXER_UNIT || bDescriptorSubtype == UAC2_AC_SELECTOR_UNIT) && bLength >= 6) {
                        if (out_info->num_routing_units < MAX_ROUTING_UNITS) {
                            uac_routing_unit_t *ru = &out_info->routing_units[out_info->num_routing_units++];
                            ru->unit_id = desc[3];
                            uint8_t nin = desc[4];
                            if (nin > MAX_UNIT_INPUT_PINS) nin = MAX_UNIT_INPUT_PINS;
                            ru->num_inputs = 0;
                            for (uint8_t p = 0; p < nin && (5 + p) < bLength; ++p) {
                                ru->source_ids[ru->num_inputs++] = desc[5 + p];
                            }
                        }
                    } else if (bDescriptorSubtype == UAC2_AC_INPUT_TERMINAL && bLength >= 17) {
                        if (out_info->num_input_terminals < MAX_TERMINALS) {
                            uac_input_terminal_t *it = &out_info->input_terminals[out_info->num_input_terminals++];
                            it->terminal_id = desc[3];
                            it->terminal_type = get_le16(&desc[4]);
                            it->assoc_terminal = desc[6];
                            it->clock_source_id = desc[7];
                            it->num_channels = desc[8];
                            LOGI("uac_parse_descriptors: UAC2 Input Terminal id=%u type=0x%04x assoc=%u clk=%u ch=%u",
                                 it->terminal_id, it->terminal_type, it->assoc_terminal, it->clock_source_id, it->num_channels);
                        }
                    } else if (bDescriptorSubtype == UAC2_AC_OUTPUT_TERMINAL && bLength >= 12) {
                        if (out_info->num_output_terminals < MAX_TERMINALS) {
                            uac_output_terminal_t *ot = &out_info->output_terminals[out_info->num_output_terminals++];
                            ot->terminal_id = desc[3];
                            ot->terminal_type = get_le16(&desc[4]);
                            ot->assoc_terminal = desc[6];
                            ot->source_id = desc[7];
                            ot->clock_source_id = desc[8];
                            LOGI("uac_parse_descriptors: UAC2 Output Terminal id=%u type=0x%04x assoc=%u src=%u clk=%u",
                                 ot->terminal_id, ot->terminal_type, ot->assoc_terminal, ot->source_id, ot->clock_source_id);
                        }
                    } else if (bDescriptorSubtype == UAC2_AC_FEATURE_UNIT && bLength >= 6) {
                        if (out_info->num_feature_units < MAX_FEATURE_UNITS) {
                            uac_feature_unit_t *fu = &out_info->feature_units[out_info->num_feature_units++];
                            fu->unit_id = desc[3];
                            fu->source_id = desc[4];
                            fu->num_channels = (bLength > 6) ? (uint8_t)((bLength - 6) / 4) : 0;
                            if (fu->num_channels > 4) fu->num_channels = 4;
                            for (uint8_t ch = 0; ch < fu->num_channels; ++ch) {
                                fu->bma_controls[ch] = get_le32(&desc[5 + ch * 4]);
                            }
                            /* UAC2 2-bit control fields: 0b00=absent, 0b01=read-only, 0b11=host-programmable (writable) */
                            fu->has_master_mute = (fu->num_channels > 0) && ((fu->bma_controls[0] & 0x03) == 0x03);
                            fu->has_master_vol  = (fu->num_channels > 0) && ((fu->bma_controls[0] & 0x0C) == 0x0C);
                            fu->has_ch1_mute    = (fu->num_channels > 1) && ((fu->bma_controls[1] & 0x03) == 0x03);
                            fu->has_ch1_vol     = (fu->num_channels > 1) && ((fu->bma_controls[1] & 0x0C) == 0x0C);
                            fu->has_ch2_mute    = (fu->num_channels > 2) && ((fu->bma_controls[2] & 0x03) == 0x03);
                            fu->has_ch2_vol     = (fu->num_channels > 2) && ((fu->bma_controls[2] & 0x0C) == 0x0C);
                            LOGI("uac_parse_descriptors: UAC2 Feature Unit id=%u src=%u chCount=%u | vol: m=%d ch1=%d ch2=%d | mute: m=%d ch1=%d ch2=%d",
                                 fu->unit_id, fu->source_id, fu->num_channels,
                                 fu->has_master_vol, fu->has_ch1_vol, fu->has_ch2_vol,
                                 fu->has_master_mute, fu->has_ch1_mute, fu->has_ch2_mute);
                        }
                    }
                } else {
                    /* UAC 1.0 */
                    if ((bDescriptorSubtype == UAC1_AC_MIXER_UNIT || bDescriptorSubtype == UAC1_AC_SELECTOR_UNIT) && bLength >= 6) {
                        if (out_info->num_routing_units < MAX_ROUTING_UNITS) {
                            uac_routing_unit_t *ru = &out_info->routing_units[out_info->num_routing_units++];
                            ru->unit_id = desc[3];
                            uint8_t nin = desc[4];
                            if (nin > MAX_UNIT_INPUT_PINS) nin = MAX_UNIT_INPUT_PINS;
                            ru->num_inputs = 0;
                            for (uint8_t p = 0; p < nin && (5 + p) < bLength; ++p) {
                                ru->source_ids[ru->num_inputs++] = desc[5 + p];
                            }
                        }
                    } else if (bDescriptorSubtype == UAC1_AC_INPUT_TERMINAL && bLength >= 12) {
                        if (out_info->num_input_terminals < MAX_TERMINALS) {
                            uac_input_terminal_t *it = &out_info->input_terminals[out_info->num_input_terminals++];
                            it->terminal_id = desc[3];
                            it->terminal_type = get_le16(&desc[4]);
                            it->assoc_terminal = desc[6];
                            it->num_channels = desc[7];
                            LOGI("uac_parse_descriptors: UAC1 Input Terminal id=%u type=0x%04x assoc=%u ch=%u",
                                 it->terminal_id, it->terminal_type, it->assoc_terminal, it->num_channels);
                        }
                    } else if (bDescriptorSubtype == UAC1_AC_OUTPUT_TERMINAL && bLength >= 9) {
                        if (out_info->num_output_terminals < MAX_TERMINALS) {
                            uac_output_terminal_t *ot = &out_info->output_terminals[out_info->num_output_terminals++];
                            ot->terminal_id = desc[3];
                            ot->terminal_type = get_le16(&desc[4]);
                            ot->assoc_terminal = desc[6];
                            ot->source_id = desc[7];
                            LOGI("uac_parse_descriptors: UAC1 Output Terminal id=%u type=0x%04x assoc=%u src=%u",
                                 ot->terminal_id, ot->terminal_type, ot->assoc_terminal, ot->source_id);
                        }
                    } else if (bDescriptorSubtype == UAC1_AC_FEATURE_UNIT && bLength >= 7) {
                        if (out_info->num_feature_units < MAX_FEATURE_UNITS) {
                            uac_feature_unit_t *fu = &out_info->feature_units[out_info->num_feature_units++];
                            fu->unit_id = desc[3];
                            fu->source_id = desc[4];
                            uint8_t control_size = desc[5];
                            if (control_size == 0) control_size = 1;
                            fu->num_channels = (bLength > 7) ? (uint8_t)((bLength - 7) / control_size) : 0;
                            if (fu->num_channels > 4) fu->num_channels = 4;
                            for (uint8_t ch = 0; ch < fu->num_channels; ++ch) {
                                fu->bma_controls[ch] = desc[6 + ch * control_size];
                            }
                            fu->has_master_mute = (fu->num_channels > 0) && ((fu->bma_controls[0] & 0x01) != 0);
                            fu->has_master_vol  = (fu->num_channels > 0) && ((fu->bma_controls[0] & 0x02) != 0);
                            fu->has_ch1_mute    = (fu->num_channels > 1) && ((fu->bma_controls[1] & 0x01) != 0);
                            fu->has_ch1_vol     = (fu->num_channels > 1) && ((fu->bma_controls[1] & 0x02) != 0);
                            fu->has_ch2_mute    = (fu->num_channels > 2) && ((fu->bma_controls[2] & 0x01) != 0);
                            fu->has_ch2_vol     = (fu->num_channels > 2) && ((fu->bma_controls[2] & 0x02) != 0);
                            LOGI("uac_parse_descriptors: UAC1 Feature Unit id=%u src=%u chCount=%u | vol: m=%d ch1=%d ch2=%d | mute: m=%d ch1=%d ch2=%d",
                                 fu->unit_id, fu->source_id, fu->num_channels,
                                 fu->has_master_vol, fu->has_ch1_vol, fu->has_ch2_vol,
                                 fu->has_master_mute, fu->has_ch1_mute, fu->has_ch2_mute);
                        }
                    }
                }
            } else if (current_subclass == USB_SUBCLASS_AUDIOSTREAMING && curr_alt != NULL) {
                /* Audio Streaming Specific Descriptors */
                if (out_info->uac_version == UAC_VERSION_2) {
                    if (bDescriptorSubtype == UAC2_AS_GENERAL && bLength >= 16) {
                        curr_alt->terminal_link = desc[3]; /* bTerminalLink */
                        curr_alt->format_tag = desc[5];
                        curr_alt->pcm_format = get_le32(&desc[6]);
                        curr_alt->num_channels = desc[10];
                    } else if (bDescriptorSubtype == UAC2_AS_FORMAT_TYPE && bLength >= 6) {
                        curr_alt->format_tag = desc[3];
                        if (desc[3] == UAC_FORMAT_TYPE_I) {
                            curr_alt->subslot_size = desc[4];
                            curr_alt->bit_resolution = desc[5];

                            /* Conservative fallback rates until UAC2_CS_RANGE queries the actual DAC clock */
                            if (curr_alt->pcm_format == 0 || (curr_alt->pcm_format & UAC2_FORMAT_TYPE_I_PCM) != 0) {
                                static const uint32_t standard_uac2_rates[] = {
                                    44100, 48000, 88200, 96000, 176400, 192000
                                };
                                size_t n_rates = sizeof(standard_uac2_rates)/sizeof(standard_uac2_rates[0]);
                                curr_alt->num_sample_rates = 0;
                                for (size_t r = 0; r < n_rates && curr_alt->num_sample_rates < MAX_SAMPLE_RATES; ++r) {
                                    curr_alt->sample_rates[curr_alt->num_sample_rates++] = standard_uac2_rates[r];
                                }
                                curr_alt->rates_are_fallback = true;
                            }
                        }
                    }
                } else {
                    /* UAC 1.0 */
                    if (bDescriptorSubtype == UAC1_AS_GENERAL && bLength >= 7) {
                        curr_alt->terminal_link = desc[3]; /* bTerminalLink */
                        curr_alt->pcm_format = get_le16(&desc[5]);
                    } else if (bDescriptorSubtype == UAC1_AS_FORMAT_TYPE && bLength >= 8) {
                        curr_alt->format_tag = desc[3];
                        if (desc[3] == UAC_FORMAT_TYPE_I) {
                            curr_alt->num_channels = desc[4];
                            curr_alt->subslot_size = desc[5];
                            curr_alt->bit_resolution = desc[6];

                            uint8_t bSamFreqType = desc[7];
                            if (bSamFreqType == 0 && bLength >= 14) {
                                curr_alt->is_continuous = true;
                                curr_alt->min_rate = get_le24(&desc[8]);
                                curr_alt->max_rate = get_le24(&desc[11]);
                            } else if (bSamFreqType > 0) {
                                curr_alt->is_continuous = false;
                                curr_alt->num_sample_rates = 0;
                                for (uint8_t i = 0; i < bSamFreqType && (8 + i * 3 + 3) <= bLength; ++i) {
                                    if (curr_alt->num_sample_rates < MAX_SAMPLE_RATES) {
                                        curr_alt->sample_rates[curr_alt->num_sample_rates++] = get_le24(&desc[8 + i * 3]);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        else if (bDescriptorType == USB_DT_ENDPOINT && bLength >= 7 && curr_alt != NULL) {
            uint8_t ep_addr = desc[2];
            uint8_t ep_attr = desc[3];
            uint8_t xfer_type = ep_attr & 0x03;

            /* Only consider Isochronous endpoints (transfer type 01b) */
            if (xfer_type == 0x01) {
                uint16_t raw_max_packet = get_le16(&desc[4]);
                uint8_t interval = desc[6];

                /* USB 2.0 High-Speed Isochronous Endpoint Multiplier (bits 11-12):
                 * 00b = 1 transaction/microframe, 01b = 2, 10b = 3. Total microframe payload = base * mult */
                uint16_t base_size = raw_max_packet & 0x07FF;
                uint16_t mult = 1 + ((raw_max_packet >> 11) & 0x03);
                uint16_t max_packet = (uint16_t)(base_size * mult);

                uint8_t usage_type = (ep_attr >> 4) & 0x03;

                if ((ep_addr & USB_DIR_IN) == USB_DIR_IN && usage_type == 0x01) {
                    /* Explicit Isochronous Async Feedback IN Endpoint (Usage Type 01b, DIR_IN) */
                    curr_alt->ep_sync_addr = ep_addr;
                    curr_alt->ep_sync_max_packet = max_packet;
                    curr_alt->ep_sync_refresh = (bLength >= 8) ? desc[7] : 0;
                } else if ((ep_addr & USB_DIR_IN) == USB_DIR_OUT && usage_type != 0x01) {
                    /* Isochronous Audio Data OUT */
                    curr_alt->ep_out_addr = ep_addr;
                    curr_alt->ep_out_attr = ep_attr;
                    curr_alt->ep_out_max_packet = max_packet;
                    curr_alt->ep_out_interval = interval;
                }
            }
        }

        offset += bLength;
    }

    flush_pending_alt(out_info, &pending_alt, &has_pending_alt);

    /* 1. Resolve clock_source_id for each alternate setting via terminal_link (including Clock Selectors) */
    for (uint8_t i = 0; i < out_info->num_alt_settings; ++i) {
        uac_alt_setting_t *alt = &out_info->alt_settings[i];
        if (alt->terminal_link != 0) {
            uint8_t raw_clk = 0;
            /* Check input terminals */
            for (uint8_t t = 0; t < out_info->num_input_terminals; ++t) {
                if (out_info->input_terminals[t].terminal_id == alt->terminal_link) {
                    raw_clk = out_info->input_terminals[t].clock_source_id;
                    break;
                }
            }
            /* Check output terminals */
            if (raw_clk == 0) {
                for (uint8_t t = 0; t < out_info->num_output_terminals; ++t) {
                    if (out_info->output_terminals[t].terminal_id == alt->terminal_link) {
                        raw_clk = out_info->output_terminals[t].clock_source_id;
                        break;
                    }
                }
            }
            /* Check if terminal_link was directly a clock source or selector */
            if (raw_clk == 0) {
                raw_clk = alt->terminal_link;
            }
            alt->clock_source_id = resolve_clock_source_id(out_info, raw_clk, 0);
        }
    }

    /* Detect USB speed from endpoint max packet sizes, intervals, and rates */
    recompute_usb_speed(out_info);

    /* Resolve playback feature unit and playback clock source by topology tracing */
    const uac_feature_unit_t *playback_fu = NULL;
    uint8_t playback_clock_id = 0;

    /* 1. Try to match from Output Terminal (Headphones, Speaker: 0x0300..0x03FF, or Line Out: 0x0603) backwards */
    for (uint8_t o = 0; o < out_info->num_output_terminals; ++o) {
        uint16_t ttype = out_info->output_terminals[o].terminal_type;
        if ((ttype & 0xFF00) == 0x0300 || ttype == UAC_OUTPUT_TERMINAL_LINE_OUT || (ttype & 0xFF00) == 0x0600) {
            if (playback_clock_id == 0 && out_info->output_terminals[o].clock_source_id != 0) {
                playback_clock_id = resolve_clock_source_id(out_info, out_info->output_terminals[o].clock_source_id, 0);
            }
            const uac_feature_unit_t *fu = resolve_fu_backwards(out_info, out_info->output_terminals[o].source_id, 0);
            if (fu) {
                playback_fu = fu;
                LOGI("uac_parse_descriptors: resolved playback Feature Unit id=%u from Output Terminal 0x%04x (id=%u, clk=%u)",
                     playback_fu->unit_id, ttype, out_info->output_terminals[o].terminal_id, playback_clock_id);
                break;
            }
        }
    }

    /* 2. Try to match from USB Streaming Input Terminal (0x0101) forwards */
    if (!playback_fu || playback_clock_id == 0) {
        for (uint8_t i = 0; i < out_info->num_input_terminals; ++i) {
            if (out_info->input_terminals[i].terminal_type == UAC_TERMINAL_USB_STREAMING) {
                if (playback_clock_id == 0 && out_info->input_terminals[i].clock_source_id != 0) {
                    playback_clock_id = resolve_clock_source_id(out_info, out_info->input_terminals[i].clock_source_id, 0);
                }
                if (!playback_fu) {
                    const uac_feature_unit_t *fu = resolve_fu_forwards(out_info, out_info->input_terminals[i].terminal_id, 0);
                    if (fu) {
                        playback_fu = fu;
                        LOGI("uac_parse_descriptors: resolved playback Feature Unit id=%u from USB Streaming Input Terminal id=%u (clk=%u)",
                             playback_fu->unit_id, out_info->input_terminals[i].terminal_id, playback_clock_id);
                    }
                }
            }
        }
    }

    /* 3. Fallback: check alternate settings that have an OUT endpoint */
    if (playback_clock_id == 0) {
        for (uint8_t i = 0; i < out_info->num_alt_settings; ++i) {
            if (out_info->alt_settings[i].ep_out_addr != 0 && out_info->alt_settings[i].clock_source_id != 0) {
                playback_clock_id = out_info->alt_settings[i].clock_source_id;
                break;
            }
        }
    }

    if (playback_clock_id != 0) {
        out_info->primary_clock_id = playback_clock_id;
    } else if (out_info->num_clock_sources > 0) {
        out_info->primary_clock_id = out_info->clock_sources[0].clock_id;
    }

    /* Ensure every playback alt setting has a clock_source_id and find playback AS interface number */
    bool found_playback_as = false;
    for (uint8_t i = 0; i < out_info->num_alt_settings; ++i) {
        if (out_info->alt_settings[i].ep_out_addr != 0) {
            if (out_info->alt_settings[i].clock_source_id == 0) {
                out_info->alt_settings[i].clock_source_id = out_info->primary_clock_id;
            }
            if (!found_playback_as) {
                out_info->as_interface_num = out_info->alt_settings[i].interface_num;
                found_playback_as = true;
            }
        }
    }

    LOGI("uac_parse_descriptors: resolved playback primary_clock_id=%u, as_iface=%u",
         out_info->primary_clock_id, out_info->as_interface_num);

    /* 4. Fallback: select a non-capture feature unit that has volume control */
    if (!playback_fu) {
        for (uint8_t f = 0; f < out_info->num_feature_units; ++f) {
            const uac_feature_unit_t *fu = &out_info->feature_units[f];
            if ((fu->has_master_vol || fu->has_ch1_vol || fu->has_ch2_vol) &&
                !is_fu_feeding_capture_terminal(out_info, fu->unit_id)) {
                playback_fu = fu;
                LOGI("uac_parse_descriptors: fallback to non-capture Feature Unit id=%u with volume control",
                     playback_fu->unit_id);
                break;
            }
        }
    }

    if (!playback_fu && out_info->num_feature_units > 0) {
        /* Last-resort fallback: prefer any FU not feeding a USB streaming IN capture terminal */
        for (uint8_t f = 0; f < out_info->num_feature_units; ++f) {
            const uac_feature_unit_t *fu = &out_info->feature_units[f];
            if (!is_fu_feeding_capture_terminal(out_info, fu->unit_id)) {
                playback_fu = fu;
                LOGI("uac_parse_descriptors: fallback to non-capture Feature Unit id=%u",
                     playback_fu->unit_id);
                break;
            }
        }
    }

    if (playback_fu) {
        out_info->feature_unit_id = playback_fu->unit_id;
        out_info->playback_fu = *playback_fu;
        out_info->has_volume_control = playback_fu->has_master_vol || playback_fu->has_ch1_vol || playback_fu->has_ch2_vol;
        out_info->has_mute_control = playback_fu->has_master_mute || playback_fu->has_ch1_mute || playback_fu->has_ch2_mute;
    } else {
        out_info->feature_unit_id = 0;
        memset(&out_info->playback_fu, 0, sizeof(out_info->playback_fu));
        out_info->has_volume_control = false;
        out_info->has_mute_control = false;
    }

    LOGI("uac_parse_descriptors: done. altSettings=%u, UAC=0x%02x, clocks=%u, FUs=%u, inTerms=%u, outTerms=%u | Playback FU=%u (vol=%d, mute=%d)",
         out_info->num_alt_settings, out_info->uac_version, out_info->num_clock_sources,
         out_info->num_feature_units, out_info->num_input_terminals, out_info->num_output_terminals,
         out_info->feature_unit_id, out_info->has_volume_control, out_info->has_mute_control);

    return (out_info->num_alt_settings > 0) ? 0 : -2;
}

bool uac_is_sample_rate_supported(const uac_alt_setting_t *alt, uint32_t sample_rate) {
    if (!alt) return false;
    if (alt->is_continuous) {
        return (sample_rate >= alt->min_rate && sample_rate <= alt->max_rate);
    }
    for (uint8_t i = 0; i < alt->num_sample_rates; ++i) {
        if (alt->sample_rates[i] == sample_rate) {
            return true;
        }
    }
    return false;
}

const uac_alt_setting_t* uac_find_matching_alt_setting(
    const uac_device_info_t *info,
    uint32_t sample_rate,
    uint8_t bit_depth,
    uint8_t channels) {

    if (!info) return NULL;

    const uac_alt_setting_t *best_match = NULL;
    int best_score = -1;

    for (uint8_t i = 0; i < info->num_alt_settings; ++i) {
        const uac_alt_setting_t *alt = &info->alt_settings[i];

        /* Only consider PCM Playback alternate settings (must have Isochronous OUT endpoint and integer PCM format) */
        if (!alt_is_pcm_compatible(info, alt)) {
            continue;
        }

        if (channels != 0 && alt->num_channels != 0) {
            if (alt->num_channels < channels) {
                continue;
            }
        }

        int score = 0;

        /* Channel match scoring: exact match preferred, multichannel padded accepted */
        if (channels != 0 && alt->num_channels != 0) {
            if (alt->num_channels == channels) {
                score += 50;
            } else {
                score += 10;
            }
        }

        /* Rate match weighted higher than bit-depth to preserve native clock / avoid unnecessary resampling */
        if (uac_is_sample_rate_supported(alt, sample_rate)) {
            score += 300;
        }

        /* Bit depth & subslot match:
         * Prefer exact native bit resolution match; otherwise allow higher-resolution container. */
        if (alt->bit_resolution == bit_depth) {
            score += 150; /* Exact native match */
        } else if (alt->bit_resolution > bit_depth) {
            score += 50;  /* Higher resolution container */
        } else {
            score -= 50;  /* Lower bit depth */
        }

        if (score > best_score) {
            best_score = score;
            best_match = alt;
        }
    }

    if (best_match != NULL) {
        LOGI("uac_find_matching_alt: selected Alt %u (score=%d, subslot=%u, bit_res=%u, ep=0x%02x, max_pkt=%u)",
             best_match->alt_setting_idx, best_score, best_match->subslot_size,
             best_match->bit_resolution, best_match->ep_out_addr, best_match->ep_out_max_packet);
    } else if (info->num_alt_settings > 0) {
        for (uint8_t i = 0; i < info->num_alt_settings; ++i) {
            if (alt_is_pcm_compatible(info, &info->alt_settings[i])) {
                best_match = &info->alt_settings[i];
                break;
            }
        }
        if (best_match) {
            LOGI("uac_find_matching_alt: no score match, falling back to playback Alt %u (subslot=%u, bit_res=%u, ep=0x%02x, max_pkt=%u)",
                 best_match->alt_setting_idx, best_match->subslot_size, best_match->bit_resolution,
                 best_match->ep_out_addr, best_match->ep_out_max_packet);
        } else {
            LOGE("uac_find_matching_alt: no PCM-compatible playback alternate setting found!");
        }
    } else {
        LOGE("uac_find_matching_alt: no streaming alternate settings available!");
    }

    return best_match;
}

const uac_alt_setting_t* uac_find_best_alt_setting(
    const uac_device_info_t *info,
    uint32_t requested_rate,
    uint8_t bit_depth,
    uint8_t channels,
    uint32_t *out_actual_rate) {

    if (!info || !out_actual_rate) return NULL;

    /* 1. Check if requested_rate is natively supported by the DAC hardware */
    const uac_alt_setting_t *exact = uac_find_matching_alt_setting(info, requested_rate, bit_depth, channels);
    if (exact && uac_is_sample_rate_supported(exact, requested_rate)) {
        *out_actual_rate = requested_rate;
        return exact;
    }

    /* 2. DAC hardware does not support requested_rate natively.
     * Select the optimal target rate for resampler fallback.
     * Prioritize integer-multiple/divisor in the same clock oscillator family: */
    static const uint32_t family_441k[] = { 176400, 88200, 44100, 352800 };
    static const uint32_t family_48k[]  = { 192000, 96000, 48000, 384000 };
    static const uint32_t all_fallback_rates[] = { 192000, 96000, 48000, 44100, 88200, 176400 };

    const uint32_t *search_rates = NULL;
    size_t num_search_rates = 0;

    if (requested_rate % 44100 == 0) {
        search_rates = family_441k;
        num_search_rates = sizeof(family_441k) / sizeof(family_441k[0]);
    } else if (requested_rate % 48000 == 0) {
        search_rates = family_48k;
        num_search_rates = sizeof(family_48k) / sizeof(family_48k[0]);
    } else {
        search_rates = all_fallback_rates;
        num_search_rates = sizeof(all_fallback_rates) / sizeof(all_fallback_rates[0]);
    }

    for (size_t r = 0; r < num_search_rates; ++r) {
        uint32_t candidate = search_rates[r];
        const uac_alt_setting_t *alt = uac_find_matching_alt_setting(info, candidate, bit_depth, channels);
        if (alt && uac_is_sample_rate_supported(alt, candidate)) {
            *out_actual_rate = candidate;
            LOGI("uac_find_best_alt: requested rate %u Hz unsupported natively, using audiophile resampler fallback to %u Hz (Alt %u)",
                 requested_rate, candidate, alt->alt_setting_idx);
            return alt;
        }
    }

    /* 3. Cross-family fallback */
    for (size_t r = 0; r < sizeof(all_fallback_rates)/sizeof(all_fallback_rates[0]); ++r) {
        uint32_t candidate = all_fallback_rates[r];
        const uac_alt_setting_t *alt = uac_find_matching_alt_setting(info, candidate, bit_depth, channels);
        if (alt && uac_is_sample_rate_supported(alt, candidate)) {
            *out_actual_rate = candidate;
            LOGI("uac_find_best_alt: cross-family fallback from %u Hz to %u Hz (Alt %u)",
                 requested_rate, candidate, alt->alt_setting_idx);
            return alt;
        }
    }

    /* Fallback default: only return a PCM-compatible playback alt setting */
    *out_actual_rate = requested_rate;
    if (exact && alt_is_pcm_compatible(info, exact)) return exact;
    return NULL;
}

void uac_dump_info(const uac_device_info_t *info, char *buffer, size_t max_len) {
    if (!info || !buffer || max_len == 0) return;
    buffer[0] = '\0';
    size_t pos = 0;

    append_fmt(buffer, max_len, &pos,
        "UAC Version: %s\n"
        "Control Interface: %d\n"
        "Streaming Interface: %d\n"
        "USB Speed: %s\n"
        "Hardware Volume: %s (Playback FU ID: %u)\n"
        "  - Master Vol: %s, Ch1: %s, Ch2: %s\n"
        "  - Master Mute: %s, Ch1: %s, Ch2: %s\n"
        "Total Feature Units: %d | Terminals: %d in, %d out\n"
        "Total Alternate Settings: %d\n",
        (info->uac_version == UAC_VERSION_2) ? "UAC 2.0 (High-Resolution)" : "UAC 1.0 (Standard)",
        info->ac_interface_num,
        info->as_interface_num,
        info->is_high_speed ? "High-Speed (480 Mbps / 8000 microframes/s)" : "Full-Speed (12 Mbps / 1000 frames/s)",
        info->has_volume_control ? "Yes (Hardware Feature Unit)" : "None (Direct Bitstream)",
        info->feature_unit_id,
        info->playback_fu.has_master_vol ? "Yes" : "No",
        info->playback_fu.has_ch1_vol ? "Yes" : "No",
        info->playback_fu.has_ch2_vol ? "Yes" : "No",
        info->playback_fu.has_master_mute ? "Yes" : "No",
        info->playback_fu.has_ch1_mute ? "Yes" : "No",
        info->playback_fu.has_ch2_mute ? "Yes" : "No",
        info->num_feature_units,
        info->num_input_terminals,
        info->num_output_terminals,
        info->num_alt_settings
    );

    for (uint8_t i = 0; i < info->num_alt_settings && pos + 1 < max_len; ++i) {
        const uac_alt_setting_t *alt = &info->alt_settings[i];
        append_fmt(buffer, max_len, &pos,
            "\n  [Alt %d] Channels: %d, Subslot: %d bytes (%d-bit)\n"
            "    EP OUT: 0x%02X, MaxPacket: %d, Sync: 0x%02X\n"
            "    Supported Rates: ",
            alt->alt_setting_idx,
            alt->num_channels,
            alt->subslot_size,
            alt->bit_resolution,
            alt->ep_out_addr,
            alt->ep_out_max_packet,
            alt->ep_out_attr
        );

        if (alt->is_continuous) {
            append_fmt(buffer, max_len, &pos, "Continuous %u - %u Hz\n", alt->min_rate, alt->max_rate);
        } else {
            for (uint8_t r = 0; r < alt->num_sample_rates && pos + 1 < max_len; ++r) {
                append_fmt(buffer, max_len, &pos, "%u%s",
                           alt->sample_rates[r],
                           (r + 1 < alt->num_sample_rates) ? ", " : "\n");
            }
        }
    }
}

void uac_update_device_sample_rates(
    uac_device_info_t *info,
    const uint32_t *rates,
    uint8_t num_rates,
    bool is_continuous,
    uint32_t min_rate,
    uint32_t max_rate) {

    if (!info || (num_rates == 0 && !is_continuous) || (num_rates > 0 && !rates)) return;

    uint8_t updated = 0;
    for (uint8_t i = 0; i < info->num_alt_settings; ++i) {
        uac_alt_setting_t *alt = &info->alt_settings[i];
        if (alt->ep_out_addr == 0) continue;
        /* Do not overwrite alt settings driven by a different clock source */
        if (info->primary_clock_id != 0 && alt->clock_source_id != 0 &&
            alt->clock_source_id != info->primary_clock_id) {
            continue;
        }
        alt->is_continuous = is_continuous;
        alt->rates_are_fallback = false;
        alt->min_rate = min_rate;
        alt->max_rate = max_rate;

        if (num_rates > 0) {
            alt->num_sample_rates = 0;
            for (uint8_t r = 0; r < num_rates && alt->num_sample_rates < MAX_SAMPLE_RATES; ++r) {
                alt->sample_rates[alt->num_sample_rates++] = rates[r];
            }
        }
        updated++;
    }
    recompute_usb_speed(info);
    LOGI("uac_update_device_sample_rates: updated %u playback alt settings with %u hardware rates (continuous=%d, min=%u, max=%u, hs=%d)",
         updated, num_rates, is_continuous, min_rate, max_rate, info->is_high_speed);
}

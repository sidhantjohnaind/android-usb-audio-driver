#include "uac_parser.h"
#include <string.h>
#include <stdio.h>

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

int uac_parse_descriptors(const uint8_t *desc_data, size_t desc_len, uac_device_info_t *out_info) {
    if (!desc_data || desc_len < 9 || !out_info) {
        return -1;
    }

    memset(out_info, 0, sizeof(uac_device_info_t));

    LOGI("uac_parse_descriptors: RAW DESCRIPTORS (len=%zu):", desc_len);
    for (size_t d = 0; d < desc_len; ) {
        uint8_t len = desc_data[d];
        if (len == 0 || d + len > desc_len) break;
        uint8_t dtype = desc_data[d + 1];
        uint8_t subtype = (len >= 3) ? desc_data[d + 2] : 0;
        char hex[128] = {0};
        int pos = 0;
        for (size_t b = 0; b < len && b < 24; ++b) {
            pos += snprintf(hex + pos, sizeof(hex) - pos, "%02X ", desc_data[d + b]);
        }
        LOGI("  desc[%03zu]: len=%u type=0x%02X sub=0x%02X | %s", d, len, dtype, subtype, hex);
        d += len;
    }

    size_t offset = 0;
    int current_interface_num = -1;
    int current_alt_setting = -1;
    int current_subclass = -1;
    uac_alt_setting_t *curr_alt = NULL;

    while (offset + 2 <= desc_len) {
        uint8_t bLength = desc_data[offset];
        if (bLength < 2 || offset + bLength > desc_len) {
            break; /* Malformed descriptor or reached end */
        }
        uint8_t bDescriptorType = desc_data[offset + 1];
        const uint8_t *desc = &desc_data[offset];

        if (bDescriptorType == USB_DT_INTERFACE && bLength >= 9) {
            uint8_t iface_num = desc[2];
            uint8_t alt_num   = desc[3];
            uint8_t if_class  = desc[5];
            uint8_t if_subclass = desc[6];
            uint8_t if_protocol = desc[7];

            current_interface_num = iface_num;
            current_alt_setting = alt_num;
            current_subclass = if_subclass;
            curr_alt = NULL;

            if (if_class == USB_CLASS_AUDIO) {
                if (if_subclass == USB_SUBCLASS_AUDIOCONTROL) {
                    out_info->ac_interface_num = iface_num;
                    out_info->uac_version = if_protocol;
                } else if (if_subclass == USB_SUBCLASS_AUDIOSTREAMING) {
                    out_info->as_interface_num = iface_num;
                    if (alt_num > 0 && out_info->num_alt_settings < MAX_ALT_SETTINGS) {
                        curr_alt = &out_info->alt_settings[out_info->num_alt_settings++];
                        curr_alt->alt_setting_idx = alt_num;
                        curr_alt->interface_num = iface_num;
                    }
                }
            }
        }
        else if (bDescriptorType == USB_DT_CS_INTERFACE) {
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
                            fu->has_master_mute = (fu->num_channels > 0) && ((fu->bma_controls[0] & 0x03) != 0);
                            fu->has_master_vol  = (fu->num_channels > 0) && ((fu->bma_controls[0] & 0x0C) != 0);
                            fu->has_ch1_mute    = (fu->num_channels > 1) && ((fu->bma_controls[1] & 0x03) != 0);
                            fu->has_ch1_vol     = (fu->num_channels > 1) && ((fu->bma_controls[1] & 0x0C) != 0);
                            fu->has_ch2_mute    = (fu->num_channels > 2) && ((fu->bma_controls[2] & 0x03) != 0);
                            fu->has_ch2_vol     = (fu->num_channels > 2) && ((fu->bma_controls[2] & 0x0C) != 0);
                            LOGI("uac_parse_descriptors: UAC2 Feature Unit id=%u src=%u chCount=%u | vol: m=%d ch1=%d ch2=%d | mute: m=%d ch1=%d ch2=%d",
                                 fu->unit_id, fu->source_id, fu->num_channels,
                                 fu->has_master_vol, fu->has_ch1_vol, fu->has_ch2_vol,
                                 fu->has_master_mute, fu->has_ch1_mute, fu->has_ch2_mute);
                        }
                    }
                } else {
                    /* UAC 1.0 */
                    if (bDescriptorSubtype == UAC1_AC_INPUT_TERMINAL && bLength >= 12) {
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
                        curr_alt->pcm_format = (uint16_t)get_le32(&desc[6]);
                        curr_alt->num_channels = desc[10];
                    } else if (bDescriptorSubtype == UAC2_AS_FORMAT_TYPE && bLength >= 6) {
                        curr_alt->format_tag = desc[3];
                        curr_alt->subslot_size = desc[4];
                        curr_alt->bit_resolution = desc[5];

                        /* For UAC2, standard Hi-Res sample rates typically supported */
                        static const uint32_t standard_uac2_rates[] = {
                            44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 768000
                        };
                        size_t n_rates = sizeof(standard_uac2_rates)/sizeof(standard_uac2_rates[0]);
                        curr_alt->num_sample_rates = 0;
                        for (size_t r = 0; r < n_rates && curr_alt->num_sample_rates < MAX_SAMPLE_RATES; ++r) {
                            curr_alt->sample_rates[curr_alt->num_sample_rates++] = standard_uac2_rates[r];
                        }
                    }
                } else {
                    /* UAC 1.0 */
                    if (bDescriptorSubtype == UAC1_AS_GENERAL && bLength >= 7) {
                        curr_alt->terminal_link = desc[3]; /* bTerminalLink */
                        curr_alt->pcm_format = get_le16(&desc[5]);
                    } else if (bDescriptorSubtype == UAC1_AS_FORMAT_TYPE && bLength >= 8) {
                        curr_alt->format_tag = desc[3];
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
        else if (bDescriptorType == USB_DT_ENDPOINT && bLength >= 7 && curr_alt != NULL) {
            uint8_t ep_addr = desc[2];
            uint8_t ep_attr = desc[3];
            uint16_t raw_max_packet = get_le16(&desc[4]);
            uint8_t interval = desc[6];

            /* USB 2.0 High-Speed Isochronous Endpoint Multiplier (bits 11-12):
             * 00b = 1 transaction/microframe, 01b = 2, 10b = 3. Total microframe payload = base * mult */
            uint16_t base_size = raw_max_packet & 0x07FF;
            uint16_t mult = 1 + ((raw_max_packet >> 11) & 0x03);
            uint16_t max_packet = base_size * mult;

            uint8_t usage_type = (ep_attr >> 4) & 0x03;

            if (usage_type == 0x01) {
                /* Explicit Isochronous Async Feedback IN Endpoint (Usage Type 01b) */
                curr_alt->ep_sync_addr = ep_addr;
                curr_alt->ep_sync_max_packet = max_packet;
                curr_alt->ep_sync_refresh = (bLength >= 8) ? desc[7] : 0;
            } else if ((ep_addr & USB_DIR_IN) == USB_DIR_OUT) {
                /* Isochronous Audio Data OUT */
                curr_alt->ep_out_addr = ep_addr;
                curr_alt->ep_out_attr = ep_attr;
                curr_alt->ep_out_max_packet = max_packet;
                curr_alt->ep_out_interval = interval;
            } else if ((ep_addr & USB_DIR_IN) == USB_DIR_IN && curr_alt->ep_sync_addr == 0 && usage_type == 0x00 && (ep_attr & 0x0C) == 0x04) {
                /* Fallback for legacy UAC1 DACs with implicit feedback attribute */
                curr_alt->ep_sync_addr = ep_addr;
                curr_alt->ep_sync_max_packet = max_packet;
                curr_alt->ep_sync_refresh = (bLength >= 8) ? desc[7] : 0;
            }
        }

        offset += bLength;
    }

    /* 1. Resolve clock_source_id for each alternate setting via terminal_link */
    for (uint8_t i = 0; i < out_info->num_alt_settings; ++i) {
        uac_alt_setting_t *alt = &out_info->alt_settings[i];
        if (alt->terminal_link != 0) {
            /* Check input terminals */
            for (uint8_t t = 0; t < out_info->num_input_terminals; ++t) {
                if (out_info->input_terminals[t].terminal_id == alt->terminal_link) {
                    alt->clock_source_id = out_info->input_terminals[t].clock_source_id;
                    break;
                }
            }
            /* Check output terminals */
            if (alt->clock_source_id == 0) {
                for (uint8_t t = 0; t < out_info->num_output_terminals; ++t) {
                    if (out_info->output_terminals[t].terminal_id == alt->terminal_link) {
                        alt->clock_source_id = out_info->output_terminals[t].clock_source_id;
                        break;
                    }
                }
            }
            /* Check if terminal_link was directly a clock source */
            if (alt->clock_source_id == 0) {
                for (uint8_t c = 0; c < out_info->num_clock_sources; ++c) {
                    if (out_info->clock_sources[c].clock_id == alt->terminal_link) {
                        alt->clock_source_id = out_info->clock_sources[c].clock_id;
                        break;
                    }
                }
            }
        }
    }

    /* Guess USB speed from endpoint max packet size, interval, or UAC version */
    if (out_info->uac_version == UAC_VERSION_2) {
        out_info->is_high_speed = true;
    } else {
        for (uint8_t i = 0; i < out_info->num_alt_settings; ++i) {
            if (out_info->alt_settings[i].ep_out_max_packet > 1023 ||
                out_info->alt_settings[i].ep_out_interval == 1) {
                out_info->is_high_speed = true;
                break;
            }
        }
    }

    /* Resolve playback feature unit and playback clock source by topology tracing */
    const uac_feature_unit_t *playback_fu = NULL;
    uint8_t playback_clock_id = 0;

    /* 1. Try to match from Output Terminal (Headphones, Speaker, Line Out: 0x0300..0x03FF) backwards */
    for (uint8_t o = 0; o < out_info->num_output_terminals; ++o) {
        uint16_t ttype = out_info->output_terminals[o].terminal_type;
        /* Output terminal: 0x0300 - 0x03FF */
        if ((ttype & 0xFF00) == 0x0300) {
            if (playback_clock_id == 0 && out_info->output_terminals[o].clock_source_id != 0) {
                playback_clock_id = out_info->output_terminals[o].clock_source_id;
            }
            uint8_t src = out_info->output_terminals[o].source_id;
            for (uint8_t f = 0; f < out_info->num_feature_units; ++f) {
                if (out_info->feature_units[f].unit_id == src) {
                    playback_fu = &out_info->feature_units[f];
                    LOGI("uac_parse_descriptors: resolved playback Feature Unit id=%u from Output Terminal 0x%04x (id=%u, clk=%u)",
                         playback_fu->unit_id, ttype, out_info->output_terminals[o].terminal_id, playback_clock_id);
                    break;
                }
            }
        }
        if (playback_fu) break;
    }

    /* 2. Try to match from USB Streaming Input Terminal (0x0101) forwards */
    if (!playback_fu || playback_clock_id == 0) {
        for (uint8_t i = 0; i < out_info->num_input_terminals; ++i) {
            if (out_info->input_terminals[i].terminal_type == UAC_TERMINAL_USB_STREAMING) {
                if (playback_clock_id == 0 && out_info->input_terminals[i].clock_source_id != 0) {
                    playback_clock_id = out_info->input_terminals[i].clock_source_id;
                }
                if (!playback_fu) {
                    uint8_t in_id = out_info->input_terminals[i].terminal_id;
                    for (uint8_t f = 0; f < out_info->num_feature_units; ++f) {
                        if (out_info->feature_units[f].source_id == in_id) {
                            playback_fu = &out_info->feature_units[f];
                            LOGI("uac_parse_descriptors: resolved playback Feature Unit id=%u from USB Streaming Input Terminal id=%u (clk=%u)",
                                 playback_fu->unit_id, in_id, playback_clock_id);
                            break;
                        }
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
    uint8_t playback_as_iface = 0;
    for (uint8_t i = 0; i < out_info->num_alt_settings; ++i) {
        if (out_info->alt_settings[i].ep_out_addr != 0) {
            if (out_info->alt_settings[i].clock_source_id == 0) {
                out_info->alt_settings[i].clock_source_id = out_info->primary_clock_id;
            }
            if (playback_as_iface == 0) {
                playback_as_iface = out_info->alt_settings[i].interface_num;
            }
        }
    }
    if (playback_as_iface != 0) {
        out_info->as_interface_num = playback_as_iface;
    }

    LOGI("uac_parse_descriptors: resolved playback primary_clock_id=%u, as_iface=%u",
         out_info->primary_clock_id, out_info->as_interface_num);

    /* 4. Fallback: select any feature unit that has volume control */
    if (!playback_fu) {
        for (uint8_t f = 0; f < out_info->num_feature_units; ++f) {
            if (out_info->feature_units[f].has_master_vol ||
                out_info->feature_units[f].has_ch1_vol ||
                out_info->feature_units[f].has_ch2_vol) {
                playback_fu = &out_info->feature_units[f];
                LOGI("uac_parse_descriptors: fallback to Feature Unit id=%u with volume control",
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
    } else if (out_info->num_feature_units > 0) {
        out_info->feature_unit_id = out_info->feature_units[0].unit_id;
        out_info->playback_fu = out_info->feature_units[0];
        out_info->has_volume_control = out_info->feature_units[0].has_master_vol || out_info->feature_units[0].has_ch1_vol;
        out_info->has_mute_control = out_info->feature_units[0].has_master_mute || out_info->feature_units[0].has_ch1_mute;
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

        /* Only consider Playback alternate settings (must have Isochronous OUT endpoint) */
        if (alt->ep_out_addr == 0) {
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

        /* Rate match */
        if (uac_is_sample_rate_supported(alt, sample_rate)) {
            score += 100;
        }

        /* Bit depth & subslot match:
         * We strongly prefer the exact native bit resolution match (e.g. 24-bit audio to 24-bit Alt,
         * 16-bit to 16-bit, 32-bit to 32-bit). If exact is unavailable, allow higher-resolution container.
         */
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
            if (info->alt_settings[i].ep_out_addr != 0) {
                best_match = &info->alt_settings[i];
                break;
            }
        }
        if (!best_match) {
            best_match = &info->alt_settings[0];
        }
        LOGI("uac_find_matching_alt: no score match, falling back to first Alt %u (subslot=%u, bit_res=%u, ep=0x%02x, max_pkt=%u)",
             best_match->alt_setting_idx, best_match->subslot_size, best_match->bit_resolution,
             best_match->ep_out_addr, best_match->ep_out_max_packet);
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

    /* Fallback default */
    *out_actual_rate = requested_rate;
    return exact ? exact : ((info->num_alt_settings > 0) ? &info->alt_settings[0] : NULL);
}

void uac_dump_info(const uac_device_info_t *info, char *buffer, size_t max_len) {
    if (!info || !buffer || max_len == 0) return;

    int written = snprintf(buffer, max_len,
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

    for (uint8_t i = 0; i < info->num_alt_settings && written < (int)max_len; ++i) {
        const uac_alt_setting_t *alt = &info->alt_settings[i];
        int n = snprintf(buffer + written, max_len - written,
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
        written += n;

        if (alt->is_continuous) {
            n = snprintf(buffer + written, max_len - written, "Continuous %u - %u Hz\n", alt->min_rate, alt->max_rate);
            written += n;
        } else {
            for (uint8_t r = 0; r < alt->num_sample_rates && written < (int)max_len; ++r) {
                n = snprintf(buffer + written, max_len - written, "%u%s",
                             alt->sample_rates[r],
                             (r + 1 < alt->num_sample_rates) ? ", " : "\n");
                written += n;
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

    if (!info || (num_rates == 0 && !is_continuous)) return;

    for (uint8_t i = 0; i < info->num_alt_settings; ++i) {
        uac_alt_setting_t *alt = &info->alt_settings[i];
        if (alt->ep_out_addr == 0) continue;
        alt->is_continuous = is_continuous;
        alt->min_rate = min_rate;
        alt->max_rate = max_rate;

        if (num_rates > 0) {
            alt->num_sample_rates = 0;
            for (uint8_t r = 0; r < num_rates && alt->num_sample_rates < MAX_SAMPLE_RATES; ++r) {
                alt->sample_rates[alt->num_sample_rates++] = rates[r];
            }
        }
    }
    LOGI("uac_update_device_sample_rates: updated %u alt settings with %u hardware rates (continuous=%d, min=%u, max=%u)",
         info->num_alt_settings, num_rates, is_continuous, min_rate, max_rate);
}

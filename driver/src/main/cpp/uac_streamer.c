#include "uac_streamer.h"
#include "uac_control.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <errno.h>

#if defined(__linux__) || defined(__ANDROID__)
  #include <sys/ioctl.h>
  #include <unistd.h>
  #define HAS_USBFS 1
#else
  #define HAS_USBFS 0
  #if defined(_WIN32)
    #include <windows.h>
    #define usleep(us) Sleep((DWORD)((us) / 1000 ? (us) / 1000 : 1))
  #endif
#endif

#if defined(__ANDROID__)
  #include <android/log.h>
  #include <sys/resource.h>
  #define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "BitPerfectDriver", __VA_ARGS__)
  #define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "BitPerfectDriver", __VA_ARGS__)
  #define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "BitPerfectDriver", __VA_ARGS__)
  #define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, "BitPerfectDriver", __VA_ARGS__)
#else
  #define LOGI(...) do {} while (0)
  #define LOGW(...) do {} while (0)
  #define LOGE(...) do {} while (0)
  #define LOGD(...) do {} while (0)
#endif

uint32_t uac_streamer_next_packet_samples(uac_streamer_t *streamer) {
    if (!streamer) return 0;

    uint32_t samples = streamer->base_samples_per_pkt;
    streamer->frac_accumulator += streamer->frac_remainder;
    if (streamer->frac_accumulator >= streamer->packets_per_sec) {
        samples++;
        streamer->frac_accumulator -= streamer->packets_per_sec;
    }
    return samples;
}

static inline void scale_pcm_frame(uint8_t *frame_ptr, uint8_t subslot_size, uint8_t channels, float factor) {
    if (subslot_size == 2) {
        int16_t *s = (int16_t*)frame_ptr;
        for (uint8_t c = 0; c < channels; ++c) {
            s[c] = (int16_t)(s[c] * factor);
        }
    } else if (subslot_size == 3) {
        for (uint8_t c = 0; c < channels; ++c) {
            uint8_t *p = frame_ptr + c * 3;
            int32_t val = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (val & 0x800000) val |= 0xFF000000;
            val = (int32_t)(val * factor);
            p[0] = (uint8_t)(val & 0xFF);
            p[1] = (uint8_t)((val >> 8) & 0xFF);
            p[2] = (uint8_t)((val >> 16) & 0xFF);
        }
    } else if (subslot_size == 4) {
        int32_t *s = (int32_t*)frame_ptr;
        for (uint8_t c = 0; c < channels; ++c) {
            s[c] = (int32_t)(s[c] * factor);
        }
    }
}

static void fill_urb(uac_streamer_t *streamer, struct usbdevfs_urb *urb, uint8_t *buffer) {
    urb->type = USBDEVFS_URB_TYPE_ISO;
    urb->endpoint = streamer->alt_setting->ep_out_addr;
    urb->flags = USBDEVFS_URB_ISO_ASAP;
    urb->buffer = buffer;
    urb->number_of_packets = (int)streamer->packets_per_urb;
    urb->start_frame = 0;
    urb->error_count = 0;
    urb->status = 0;

    size_t offset = 0;
    for (int p = 0; p < (int)streamer->packets_per_urb; ++p) {
        uint32_t samples = uac_streamer_next_packet_samples(streamer);
        size_t pkt_bytes = samples * streamer->bytes_per_frame;

        if (streamer->alt_setting->ep_out_max_packet > 0 && pkt_bytes > streamer->alt_setting->ep_out_max_packet) {
            samples = streamer->alt_setting->ep_out_max_packet / streamer->bytes_per_frame;
            pkt_bytes = samples * streamer->bytes_per_frame;
        }

        uint8_t *audio_start = buffer + offset;
        size_t frames_read = 0;
        if (streamer->silent_preroll_remaining_frames > 0) {
            /* Silent preroll: feed pure digital zero PCM (0V) while DAC PLL locks onto the stream */
            size_t silent_frames = samples;
            if (silent_frames > streamer->silent_preroll_remaining_frames) {
                silent_frames = streamer->silent_preroll_remaining_frames;
            }
            streamer->silent_preroll_remaining_frames -= silent_frames;

            /* Zero out the silent preroll portion of this packet */
            memset(buffer + offset, 0, silent_frames * streamer->bytes_per_frame);

            /* If preroll ended inside this packet, read remaining frames from pcm_callback */
            if (silent_frames < samples && streamer->state == STREAMER_STATE_PLAYING && streamer->pcm_callback && !streamer->fadeout_complete) {
                size_t need = samples - silent_frames;
                audio_start = buffer + offset + silent_frames * streamer->bytes_per_frame;
                size_t actual = streamer->pcm_callback(streamer->user_data, audio_start, need);
                frames_read = actual;

                /* Multichannel DAC compatibility: pad stereo audio to multichannel frame */
                if (streamer->dac_channels > streamer->channels && actual > 0) {
                    size_t src_frame_bytes = (size_t)streamer->subslot_size * (size_t)streamer->channels;
                    size_t dst_frame_bytes = streamer->bytes_per_frame;
                    size_t pad_bytes = dst_frame_bytes - src_frame_bytes;
                    for (size_t f = actual; f > 0; --f) {
                        size_t idx = f - 1;
                        uint8_t *dst = audio_start + idx * dst_frame_bytes;
                        uint8_t *src = audio_start + idx * src_frame_bytes;
                        memmove(dst, src, src_frame_bytes);
                        memset(dst + src_frame_bytes, 0, pad_bytes);
                    }
                }

                if (actual < need) {
                    memset(audio_start + actual * streamer->bytes_per_frame, 0, (need - actual) * streamer->bytes_per_frame);
                    if (actual == 0) streamer->underrun_count++;
                }
            }
        } else {
            audio_start = buffer + offset;
            if (streamer->state == STREAMER_STATE_PLAYING && streamer->pcm_callback && !streamer->fadeout_complete) {
                frames_read = streamer->pcm_callback(streamer->user_data, audio_start, samples);

                /* Multichannel DAC compatibility: pad stereo audio to multichannel frame */
                if (streamer->dac_channels > streamer->channels && frames_read > 0) {
                    size_t src_frame_bytes = (size_t)streamer->subslot_size * (size_t)streamer->channels;
                    size_t dst_frame_bytes = streamer->bytes_per_frame;
                    size_t pad_bytes = dst_frame_bytes - src_frame_bytes;
                    for (size_t f = frames_read; f > 0; --f) {
                        size_t idx = f - 1;
                        uint8_t *dst = audio_start + idx * dst_frame_bytes;
                        uint8_t *src = audio_start + idx * src_frame_bytes;
                        memmove(dst, src, src_frame_bytes);
                        memset(dst + src_frame_bytes, 0, pad_bytes);
                    }
                }
            }

            if (frames_read < samples) {
                /* Zero-pad remainder (bit-perfect silence) */
                size_t valid_bytes = frames_read * streamer->bytes_per_frame;
                memset(audio_start + valid_bytes, 0, pkt_bytes - valid_bytes);
                if (frames_read == 0 && streamer->state == STREAMER_STATE_PLAYING && !streamer->fadeout_complete) {
                    streamer->underrun_count++;
                }
            }
        }

        /* Progressive sample-accurate fade in / fade out */
        if (frames_read > 0) {
            if (streamer->request_fadeout) {
                for (size_t f = 0; f < frames_read; ++f) {
                    if (streamer->fade_out_remaining_frames > 0) {
                        float factor = (float)streamer->fade_out_remaining_frames / (float)streamer->fade_out_total_frames;
                        uint8_t *frame_ptr = audio_start + f * streamer->bytes_per_frame;
                        scale_pcm_frame(frame_ptr, streamer->subslot_size, streamer->channels, factor);
                        streamer->fade_out_remaining_frames--;
                    } else {
                        streamer->fadeout_complete = true;
                        size_t zero_start = f * streamer->bytes_per_frame;
                        memset(audio_start + zero_start, 0, frames_read * streamer->bytes_per_frame - zero_start);
                        break;
                    }
                }
            } else if (streamer->fade_in_remaining_frames > 0) {
                for (size_t f = 0; f < frames_read; ++f) {
                    if (streamer->fade_in_remaining_frames > 0) {
                        size_t elapsed = streamer->fade_in_total_frames - streamer->fade_in_remaining_frames;
                        float factor = (float)elapsed / (float)streamer->fade_in_total_frames;
                        uint8_t *frame_ptr = audio_start + f * streamer->bytes_per_frame;
                        scale_pcm_frame(frame_ptr, streamer->subslot_size, streamer->channels, factor);
                        streamer->fade_in_remaining_frames--;
                    } else {
                        break;
                    }
                }
            }
        } else if (streamer->fadeout_complete) {
            memset(buffer + offset, 0, pkt_bytes);
        }

        urb->iso_frame_desc[p].length = (unsigned int)pkt_bytes;
        urb->iso_frame_desc[p].actual_length = 0;
        urb->iso_frame_desc[p].status = 0;
        offset += pkt_bytes;
        streamer->total_frames_streamed += frames_read;
    }
    urb->buffer_length = (int)offset;
}

static void* streamer_thread_func(void *arg) {
    uac_streamer_t *streamer = (uac_streamer_t*)arg;
    if (!streamer) return NULL;

    LOGI("streamer_thread: started, usb_fd=%d, ep=0x%02x, pps=%u, base_samples=%u, frac=%u",
         streamer->usb_fd, streamer->alt_setting->ep_out_addr, streamer->packets_per_sec,
         streamer->base_samples_per_pkt, streamer->frac_remainder);

#if defined(__ANDROID__)
    setpriority(PRIO_PROCESS, 0, -16);
#elif defined(__linux__)
    struct sched_param param;
    param.sched_priority = sched_get_priority_max(SCHED_RR);
    pthread_setschedparam(pthread_self(), SCHED_RR, &param);
#endif

    /* Submit initial pool of URBs */
    int active_urbs = 0;
    for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
        struct usbdevfs_urb *urb = (struct usbdevfs_urb*)streamer->urb_pool[i];
        uint8_t *buf = streamer->data_buffers[i];

        fill_urb(streamer, urb, buf);

#if HAS_USBFS
        int ret = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, urb);
        LOGI("streamer_thread: initial SUBMITURB %u (len=%d, pkts=%d, ep=0x%02x): ret=%d (errno=%d: %s)",
             i, urb->buffer_length, urb->number_of_packets, urb->endpoint, ret, errno, strerror(errno));
        if (ret == 0) {
            active_urbs++;
        } else {
            LOGE("streamer_thread: failed to submit initial URB %u: %s", i, strerror(errno));
        }
#else
        active_urbs++;
#endif
    }

    if (active_urbs == 0) {
        LOGE("streamer_thread: all initial URBs failed to submit! Aborting playback.");
        streamer->state = STREAMER_STATE_ERROR;
        return NULL;
    }

#if HAS_USBFS
    /* Submit Isochronous Async Feedback IN URB pair (double-buffering ping-pong) if present */
    if (streamer->ep_sync_addr != 0) {
        int submitted_fb = 0;
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            size_t fb_alloc = sizeof(struct usbdevfs_urb) + sizeof(struct usbdevfs_iso_packet_desc);
            struct usbdevfs_urb *fb_urb = (struct usbdevfs_urb*)calloc(1, fb_alloc);
            if (fb_urb) {
                fb_urb->type = USBDEVFS_URB_TYPE_ISO;
                fb_urb->endpoint = streamer->ep_sync_addr;
                fb_urb->flags = USBDEVFS_URB_ISO_ASAP;
                fb_urb->buffer = streamer->feedback_buffers[f];
                fb_urb->buffer_length = 4;
                fb_urb->number_of_packets = 1;
                fb_urb->iso_frame_desc[0].length = 4;
                fb_urb->iso_frame_desc[0].actual_length = 0;
                fb_urb->iso_frame_desc[0].status = 0;
                fb_urb->usercontext = (void*)(uintptr_t)(0xFEEDBACC + f);

                int fb_ret = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, fb_urb);
                if (fb_ret == 0) {
                    streamer->feedback_urbs[f] = fb_urb;
                    submitted_fb++;
                } else {
                    LOGW("streamer_thread: Feedback endpoint 0x%02x URB %d submission failed (%s).",
                         streamer->ep_sync_addr, f, strerror(errno));
                    free(fb_urb);
                    streamer->feedback_urbs[f] = NULL;
                }
            }
        }
        if (submitted_fb > 0) {
            LOGI("streamer_thread: Async feedback endpoint 0x%02x active with %d ping-pong URBs",
                 streamer->ep_sync_addr, submitted_fb);
            streamer->has_feedback = true;
        } else {
            LOGW("streamer_thread: Feedback endpoint submission failed. Using SOF accumulator.");
            streamer->has_feedback = false;
        }
    }
#endif

    LOGI("streamer_thread: %d initial URBs successfully submitted. Entering reap loop.", active_urbs);

    uint64_t reap_count = 0;

    /* Main isochronous streaming loop */
    while (streamer->state == STREAMER_STATE_PLAYING) {
#if HAS_USBFS
        struct usbdevfs_urb *reaped = NULL;
        int ret = ioctl(streamer->usb_fd, USBDEVFS_REAPURB, &reaped);
        if (streamer->state == STREAMER_STATE_STOPPED) {
            break;
        }
        if (ret < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                continue;
            }
            if (streamer->state != STREAMER_STATE_PLAYING) {
                break;
            }
            LOGE("streamer_thread: REAPURB failed: ret=%d (errno=%d: %s)", ret, errno, strerror(errno));
            break;
        }

        if (reaped) {
            /* 1. Distinguish between Feedback IN URB and Audio Data OUT URB */
            uintptr_t ctx_tag = (uintptr_t)reaped->usercontext;
            bool is_feedback = ((ctx_tag & ~1ULL) == 0xFEEDBACC) ||
                               (reaped == streamer->feedback_urbs[0]) ||
                               (reaped == streamer->feedback_urbs[1]);

            if (is_feedback) {
                if (reaped->status == 0 && reaped->iso_frame_desc[0].status == 0) {
                    uint32_t act_len = reaped->iso_frame_desc[0].actual_length;
                    uint8_t *fb = (uint8_t*)reaped->buffer;
                    uint32_t fb_val = 0;
                    if (act_len >= 4) {
                        fb_val = (uint32_t)fb[0] | ((uint32_t)fb[1] << 8) | ((uint32_t)fb[2] << 16) | ((uint32_t)fb[3] << 24);
                    } else if (act_len == 3) {
                        fb_val = ((uint32_t)fb[0] | ((uint32_t)fb[1] << 8) | ((uint32_t)fb[2] << 16)) << 2;
                    }

                    uint32_t expected_16_16 = (uint32_t)(((uint64_t)streamer->sample_rate << 16) / streamer->packets_per_sec);
                    uint32_t tol = expected_16_16 / 5; /* 20% tolerance */
                    if (fb_val < (expected_16_16 - tol) && (fb_val << 2) >= (expected_16_16 - tol) && (fb_val << 2) <= (expected_16_16 + tol)) {
                        fb_val <<= 2;
                    }

                    if (fb_val >= (expected_16_16 - tol) && fb_val <= (expected_16_16 + tol)) {
                        streamer->base_samples_per_pkt = fb_val >> 16;
                        streamer->frac_remainder = fb_val & 0xFFFF;
                        streamer->packets_per_sec = 65536;
                        streamer->last_feedback_16_16 = fb_val;
                        streamer->feedback_update_count++;
                        if (streamer->feedback_update_count % 1000 == 1) {
                            LOGD("streamer_thread: locked to DAC feedback=0x%08X (%.4f samples/pkt, updates=%llu)",
                                 fb_val, (double)fb_val / 65536.0, (unsigned long long)streamer->feedback_update_count);
                        }
                    }
                }

                reaped->iso_frame_desc[0].actual_length = 0;
                reaped->iso_frame_desc[0].status = 0;
                reaped->status = 0;
                int sub_fb = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, reaped);
                if (sub_fb < 0) {
                    LOGW("streamer_thread: re-SUBMITURB feedback failed: %s", strerror(errno));
                }
                continue;
            }

            reap_count++;
            if (!streamer->hw_unmute_done && reap_count >= 2) {
                streamer->hw_unmute_done = true;
                if (streamer->usb_fd >= 0 && streamer->device_info) {
                    uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, false);
                    LOGI("streamer_thread: isochronous stream established, DAC hardware unmuted");
                }
            }
            if (reap_count % 500 == 0) {
                LOGD("streamer_thread: reaped %llu URBs, total_frames=%llu, underruns=%u",
                     (unsigned long long)reap_count, (unsigned long long)streamer->total_frames_streamed,
                     streamer->underrun_count);
            }

            uint8_t *buf = (uint8_t*)reaped->buffer;
            fill_urb(streamer, reaped, buf);

            int sub_ret = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, reaped);
            if (sub_ret < 0) {
                LOGE("streamer_thread: re-SUBMITURB failed: ret=%d (errno=%d: %s)", sub_ret, errno, strerror(errno));
                break;
            }
        }
#else
        /* Simulation sleep on host */
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 2000000; /* 2ms */
        nanosleep(&ts, NULL);
        if (streamer->state == STREAMER_STATE_STOPPED) break;
#endif
    }

    LOGI("streamer_thread: exited loop (state=%d). Cleaning up active URBs.", streamer->state);

#if HAS_USBFS
    /* Discard feedback URBs */
    for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
        if (streamer->feedback_urbs[f]) {
            ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, (struct usbdevfs_urb*)streamer->feedback_urbs[f]);
            struct usbdevfs_urb *reaped_fb = NULL;
            ioctl(streamer->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped_fb);
        }
    }

    /* Discard remaining active audio URBs */
    for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
        struct usbdevfs_urb *urb = (struct usbdevfs_urb*)streamer->urb_pool[i];
        if (urb) {
            ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, urb);
        }
    }

    /* Reap discarded URBs to clean kernel queue */
    for (int i = 0; i < active_urbs; ++i) {
        struct usbdevfs_urb *reaped = NULL;
        ioctl(streamer->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped);
    }
#endif

    streamer->state = STREAMER_STATE_STOPPED;
    return NULL;
}

int uac_streamer_init(
    uac_streamer_t *streamer,
    int usb_fd,
    const uac_device_info_t *dev_info,
    const uac_alt_setting_t *alt,
    uint32_t sample_rate,
    uint8_t bit_depth,
    uint8_t channels,
    buffer_preset_t preset,
    streamer_pcm_callback_t callback,
    void *user_data) {

    if (!streamer || !dev_info || !alt) return -1;

    memset(streamer, 0, sizeof(uac_streamer_t));
    streamer->usb_fd = usb_fd;
    streamer->device_info = dev_info;
    streamer->alt_setting = alt;
    streamer->sample_rate = sample_rate;
    streamer->bit_depth = bit_depth;
    streamer->subslot_size = alt->subslot_size ? alt->subslot_size : ((bit_depth + 7) / 8);
    streamer->channels = channels;
    streamer->dac_channels = (alt->num_channels > channels) ? alt->num_channels : channels;
    streamer->bytes_per_frame = (size_t)streamer->subslot_size * (size_t)streamer->dac_channels;
    streamer->pcm_callback = callback;
    streamer->user_data = user_data;
    streamer->buffer_preset = preset;
    streamer->ep_sync_addr = alt->ep_sync_addr;

    /* Detect High-Speed (8000 microframes/s) vs Full-Speed (1000 frames/s) */
    streamer->is_high_speed = dev_info->is_high_speed ||
                              (dev_info->uac_version == UAC_VERSION_2) ||
                              (alt->ep_out_interval == 1 && alt->ep_out_max_packet > 1023);

    if (streamer->is_high_speed) {
        uint8_t interval = alt->ep_out_interval ? alt->ep_out_interval : 1;
        uint32_t microframes = 1 << (interval - 1);
        if (microframes == 0) microframes = 1;
        streamer->packets_per_sec = 8000 / microframes;
    } else {
        streamer->packets_per_sec = 1000;
    }

    streamer->base_samples_per_pkt = sample_rate / streamer->packets_per_sec;
    streamer->frac_remainder = sample_rate % streamer->packets_per_sec;
    streamer->frac_accumulator = 0;

    /* Configure buffer depth based on user preset */
    if (preset == BUFFER_PRESET_LOW_LATENCY) {
        streamer->num_urbs = 4;
        streamer->packets_per_urb = streamer->is_high_speed ? 8 : 4;
    } else if (preset == BUFFER_PRESET_HIGH_STABILITY) {
        streamer->num_urbs = 16;
        streamer->packets_per_urb = streamer->is_high_speed ? 32 : 16;
    } else {
        /* Balanced (default) */
        streamer->num_urbs = 8;
        streamer->packets_per_urb = streamer->is_high_speed ? 16 : 8;
    }

    LOGI("uac_streamer_init: rate=%u, ch=%u, subslot=%u, high_speed=%d, pps=%u, base_sp=%u, frac=%u, preset=%d (urbs=%u, pkts=%u), ep_sync=0x%02x",
         sample_rate, channels, streamer->subslot_size, streamer->is_high_speed,
         streamer->packets_per_sec, streamer->base_samples_per_pkt, streamer->frac_remainder,
         (int)preset, streamer->num_urbs, streamer->packets_per_urb, streamer->ep_sync_addr);

    /* Allocate URBs and buffers */
    uint32_t max_samples_per_pkt = streamer->base_samples_per_pkt + 2;
    size_t max_pkt_size = (size_t)max_samples_per_pkt * streamer->bytes_per_frame;
    if (alt->ep_out_max_packet > 0 && max_pkt_size > alt->ep_out_max_packet) {
        max_pkt_size = alt->ep_out_max_packet;
    }
    streamer->urb_buffer_size = max_pkt_size * streamer->packets_per_urb;

    size_t urb_alloc_size = sizeof(struct usbdevfs_urb) +
                            streamer->packets_per_urb * sizeof(struct usbdevfs_iso_packet_desc);

    for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
        struct usbdevfs_urb *urb = (struct usbdevfs_urb*)calloc(1, urb_alloc_size);
        uint8_t *buf = (uint8_t*)malloc(streamer->urb_buffer_size);

        if (!urb || !buf) {
            uac_streamer_destroy(streamer);
            return -ENOMEM;
        }

        urb->type = USBDEVFS_URB_TYPE_ISO;
        urb->endpoint = alt->ep_out_addr;
        urb->flags = USBDEVFS_URB_ISO_ASAP;
        urb->buffer = buf;
        urb->number_of_packets = (int)streamer->packets_per_urb;
        urb->usercontext = (void*)(uintptr_t)i;

        streamer->urb_pool[i] = urb;
        streamer->data_buffers[i] = buf;
    }

    streamer->request_fadeout = false;
    streamer->fadeout_complete = false;
    streamer->hw_unmute_done = false;
    streamer->silent_preroll_total_frames = (size_t)sample_rate * 50 / 1000; /* 50ms pure silence for PLL lock */
    if (streamer->silent_preroll_total_frames < 256) streamer->silent_preroll_total_frames = 256;
    streamer->silent_preroll_remaining_frames = streamer->silent_preroll_total_frames;

    streamer->fade_in_total_frames = (size_t)sample_rate * 50 / 1000; /* 50ms smooth fade-in */
    if (streamer->fade_in_total_frames < 256) streamer->fade_in_total_frames = 256;
    streamer->fade_in_remaining_frames = streamer->fade_in_total_frames;

    streamer->fade_out_total_frames = (size_t)sample_rate * 30 / 1000; /* 30ms smooth fade-out */
    if (streamer->fade_out_total_frames < 256) streamer->fade_out_total_frames = 256;
    streamer->fade_out_remaining_frames = streamer->fade_out_total_frames;

    streamer->state = STREAMER_STATE_STOPPED;
    return 0;
}

int uac_streamer_start(uac_streamer_t *streamer) {
    if (!streamer) return -1;
    if (streamer->state == STREAMER_STATE_PLAYING) return 0;

    LOGI("uac_streamer_start: switching to interface %u alt %u (silent preroll + soft fade-in enabled)",
         streamer->device_info->as_interface_num, streamer->alt_setting->alt_setting_idx);

    /* 1. Ensure DAC is hardware-muted BEFORE switching alternate setting */
    if (streamer->usb_fd >= 0 && streamer->device_info) {
        uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, true);
        usleep(10000); /* 10ms for analog mute relay / FET to engage */
    }

    /* 2. Switch interface to the selected streaming alternate setting while muted */
    uint8_t as_if = streamer->alt_setting->interface_num ? streamer->alt_setting->interface_num : streamer->device_info->as_interface_num;
    int alt_ret = uac_set_interface_alt(streamer->usb_fd, as_if, streamer->alt_setting->alt_setting_idx);
    if (alt_ret < 0) {
        LOGE("uac_streamer_start: uac_set_interface_alt failed for iface %u alt %u: %d, trying other alternate settings...",
             as_if, streamer->alt_setting->alt_setting_idx, alt_ret);
        bool found = false;
        for (uint8_t i = 0; i < streamer->device_info->num_alt_settings; ++i) {
            const uac_alt_setting_t *fb_alt = &streamer->device_info->alt_settings[i];
            if (fb_alt->alt_setting_idx == streamer->alt_setting->alt_setting_idx) continue;
            if (fb_alt->ep_out_addr == 0) continue;
            uint8_t fb_if = fb_alt->interface_num ? fb_alt->interface_num : as_if;
            LOGI("uac_streamer_start: trying fallback iface %u alt %u (subslot=%u, bit_res=%u)",
                 fb_if, fb_alt->alt_setting_idx, fb_alt->subslot_size, fb_alt->bit_resolution);
            alt_ret = uac_set_interface_alt(streamer->usb_fd, fb_if, fb_alt->alt_setting_idx);
            if (alt_ret == 0) {
                streamer->alt_setting = fb_alt;
                streamer->subslot_size = fb_alt->subslot_size ? fb_alt->subslot_size : streamer->subslot_size;
                streamer->bytes_per_frame = (size_t)streamer->subslot_size * (size_t)streamer->channels;
                found = true;
                break;
            }
        }
        if (!found) {
            LOGE("uac_streamer_start: all alternate settings failed");
            return alt_ret;
        }
    }

    streamer->hw_unmute_done = false;
    streamer->state = STREAMER_STATE_PLAYING;
    pthread_t tid;
    if (pthread_create(&tid, NULL, streamer_thread_func, streamer) != 0) {
        LOGE("uac_streamer_start: pthread_create failed: %s", strerror(errno));
        streamer->state = STREAMER_STATE_ERROR;
        return -1;
    }
    streamer->thread_handle = (void*)(uintptr_t)tid;
    return 0;
}

int uac_streamer_pause(uac_streamer_t *streamer) {
    if (!streamer) return -1;
    if (streamer->state == STREAMER_STATE_PLAYING) {
        streamer->state = STREAMER_STATE_PAUSED;
    }
    return 0;
}

int uac_streamer_resume(uac_streamer_t *streamer) {
    if (!streamer) return -1;
    if (streamer->state == STREAMER_STATE_PAUSED) {
        streamer->state = STREAMER_STATE_PLAYING;
    }
    return 0;
}

int uac_streamer_stop(uac_streamer_t *streamer) {
    if (!streamer) return -1;
    if (streamer->state == STREAMER_STATE_STOPPED) return 0;

    LOGI("uac_streamer_stop: initiating anti-pop stop sequence...");

    /* 1. If currently playing, request smooth micro-fadeout to zero PCM */
    if (streamer->state == STREAMER_STATE_PLAYING && streamer->thread_handle) {
        streamer->request_fadeout = true;
        /* Wait up to 50ms for streamer thread to output the faded buffer and silence */
        int wait_count = 0;
        while (!streamer->fadeout_complete && wait_count++ < 50 && streamer->state == STREAMER_STATE_PLAYING) {
            usleep(1000);
        }
        /* Allow 15ms of digital zero postroll so the DAC delta-sigma filter settles completely to 0.0V */
        usleep(15000);
    }

    /* 2. Hardware MUTE the DAC Feature Unit while digital silence is flowing! */
    if (streamer->usb_fd >= 0 && streamer->device_info) {
        uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, true);
        /* Wait 15ms for DAC analog mute FET/relay to ground the outputs */
        usleep(15000);
    }

    /* 3. Reset DAC clock back to host-native rate WHILE STILL AT ALT > 0 (MUTED).
     * The TTGK DAC (and many UAC2 DACs) only accepts clock SET_CUR when the AS interface
     * is at Alt > 0 (actively streaming). Once we switch to Alt 0, the clock control
     * transfers time out (ETIMEDOUT / -110). We reset here (while muted, before Alt 0)
     * so AudioFlinger/Samsung HAL sees the correct 192kHz clock on the very next open. */
    if (streamer->usb_fd >= 0 && streamer->device_info && streamer->native_sample_rate > 0) {
        int clk_ret = uac_reset_clock_to_rate(streamer->usb_fd, streamer->device_info, streamer->native_sample_rate);
        LOGI("uac_streamer_stop: reset DAC clock to native %u Hz while at Alt>0 (ret=%d)",
             streamer->native_sample_rate, clk_ret);
    }

    /* 4. Switch to Alternate Setting 0 (Zero-bandwidth / idle) WHILE HARDWARE MUTED */
    if (streamer->usb_fd >= 0 && streamer->device_info) {
        uint8_t stop_if = (streamer->alt_setting && streamer->alt_setting->interface_num != 0) ?
                          streamer->alt_setting->interface_num : streamer->device_info->as_interface_num;
        uac_set_interface_alt(streamer->usb_fd, stop_if, 0);
        /* Unmute DAC Feature Unit now that we are safely on Alt 0 (zero bandwidth) */
        uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, false);
    }

    /* 4. Discard in-flight URBs and stop streamer thread */
    streamer->state = STREAMER_STATE_STOPPED;

#if HAS_USBFS
    if (streamer->usb_fd >= 0) {
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            if (streamer->feedback_urbs[f]) {
                ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, (struct usbdevfs_urb*)streamer->feedback_urbs[f]);
            }
        }
        for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
            struct usbdevfs_urb *urb = (struct usbdevfs_urb*)streamer->urb_pool[i];
            if (urb) {
                ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, urb);
            }
        }
    }
#endif

    if (streamer->thread_handle) {
        pthread_t tid = (pthread_t)(uintptr_t)streamer->thread_handle;
        pthread_join(tid, NULL);
        streamer->thread_handle = NULL;
    }

#if HAS_USBFS
    /* Drain any reaped discarded URBs from kernel queue */
    if (streamer->usb_fd >= 0) {
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            if (streamer->feedback_urbs[f]) {
                struct usbdevfs_urb *reaped_fb = NULL;
                ioctl(streamer->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped_fb);
            }
        }
        for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
            struct usbdevfs_urb *reaped = NULL;
            ioctl(streamer->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped);
        }
    }
#endif

    LOGI("uac_streamer_stop: streamer cleanly and silently stopped (anti-pop complete)");
    return 0;
}

void uac_streamer_destroy(uac_streamer_t *streamer) {
    if (!streamer) return;
    uac_streamer_stop(streamer);

    for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
        if (streamer->feedback_urbs[f]) {
            free(streamer->feedback_urbs[f]);
            streamer->feedback_urbs[f] = NULL;
        }
    }

    for (int i = 0; i < MAX_STREAMER_URBS; ++i) {
        if (streamer->urb_pool[i]) {
            free(streamer->urb_pool[i]);
            streamer->urb_pool[i] = NULL;
        }
        if (streamer->data_buffers[i]) {
            free(streamer->data_buffers[i]);
            streamer->data_buffers[i] = NULL;
        }
    }
}

int uac_streamer_get_telemetry(const uac_streamer_t *streamer, uac_telemetry_t *out_telemetry) {
    if (!streamer || !out_telemetry) return -1;
    memset(out_telemetry, 0, sizeof(uac_telemetry_t));

    out_telemetry->nominal_rate_hz = streamer->sample_rate;
    out_telemetry->total_frames_streamed = streamer->total_frames_streamed;
    out_telemetry->underrun_count = streamer->underrun_count;
    out_telemetry->active_urbs = streamer->num_urbs;
    out_telemetry->packets_per_urb = streamer->packets_per_urb;
    out_telemetry->buffer_preset = (uint32_t)streamer->buffer_preset;
    out_telemetry->has_feedback = streamer->has_feedback ? 1 : 0;
    out_telemetry->ep_sync_addr = streamer->ep_sync_addr;
    out_telemetry->feedback_updates = streamer->feedback_update_count;

    if (streamer->has_feedback && streamer->last_feedback_16_16 > 0) {
        /* In UAC2 High-Speed, feedback is 16.16 samples per microframe (8000 microframes/sec) */
        double pps = streamer->is_high_speed ? 8000.0 : 1000.0;
        double actual_hz = ((double)streamer->last_feedback_16_16 / 65536.0) * pps;
        out_telemetry->actual_frequency_hz = actual_hz;
        if (streamer->sample_rate > 0) {
            out_telemetry->drift_ppm = ((actual_hz - (double)streamer->sample_rate) / (double)streamer->sample_rate) * 1000000.0;
        }
    } else {
        out_telemetry->actual_frequency_hz = (double)streamer->sample_rate;
        out_telemetry->drift_ppm = 0.0;
    }
    return 0;
}


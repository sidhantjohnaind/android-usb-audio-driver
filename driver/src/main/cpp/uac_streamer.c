#include "uac_streamer.h"
#include "uac_control.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <errno.h>
#include <limits.h>

#if defined(__linux__) || defined(__ANDROID__)
  #include <sys/ioctl.h>
  #include <unistd.h>
  #include <sched.h>
  #include <time.h>
  #define HAS_USBFS 1
#else
  #define HAS_USBFS 0
  #if defined(_WIN32)
    #include <windows.h>
    #define usleep(us) Sleep((DWORD)((us) / 1000 ? (us) / 1000 : 1))
  #else
    #include <sched.h>
    #include <time.h>
    #include <unistd.h>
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

    uint32_t denom = streamer->frac_denom ? streamer->frac_denom : streamer->packets_per_sec;
    if (denom == 0) return 0;

    uint32_t samples = streamer->base_samples_per_pkt;
    streamer->frac_accumulator += streamer->frac_remainder;
    if (streamer->frac_accumulator >= denom) {
        samples++;
        streamer->frac_accumulator -= denom;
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
            uint32_t uval = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
            if (uval & 0x800000U) uval |= 0xFF000000U;
            int32_t val = (int32_t)uval;
            val = (int32_t)(val * factor);
            uint32_t out = (uint32_t)val;
            p[0] = (uint8_t)(out & 0xFFU);
            p[1] = (uint8_t)((out >> 8) & 0xFFU);
            p[2] = (uint8_t)((out >> 16) & 0xFFU);
        }
    } else if (subslot_size == 4) {
        int32_t *s = (int32_t*)frame_ptr;
        for (uint8_t c = 0; c < channels; ++c) {
            double scaled = (double)s[c] * (double)factor;
            if (scaled > (double)INT32_MAX) scaled = (double)INT32_MAX;
            else if (scaled < (double)INT32_MIN) scaled = (double)INT32_MIN;
            s[c] = (int32_t)scaled;
        }
    }
}

static void fill_urb(uac_streamer_t *streamer, struct usbdevfs_urb *urb, uint8_t *buffer) {
    if (!streamer || !urb || !buffer || !streamer->alt_setting || streamer->bytes_per_frame == 0) {
        if (urb) urb->buffer_length = 0;
        return;
    }

    urb->type = USBDEVFS_URB_TYPE_ISO;
    urb->endpoint = streamer->alt_setting->ep_out_addr;
    urb->flags = USBDEVFS_URB_ISO_ASAP;
    urb->buffer = buffer;
    urb->number_of_packets = (int)streamer->packets_per_urb;
    urb->start_frame = 0;
    urb->error_count = 0;
    urb->status = 0;

    bool is_dop = atomic_load(&streamer->is_dop);
    bool is_silent = atomic_load(&streamer->silent_mode);
    int cur_state = atomic_load(&streamer->state);
    bool paused = (cur_state == STREAMER_STATE_PAUSED);
    bool req_fadeout = atomic_load(&streamer->request_fadeout);
    bool fadeout_done = atomic_load(&streamer->fadeout_complete);

    size_t offset = 0;
    for (int p = 0; p < (int)streamer->packets_per_urb; ++p) {
        uint32_t samples = uac_streamer_next_packet_samples(streamer);
        size_t pkt_bytes = (size_t)samples * streamer->bytes_per_frame;

        /* Strictly clamp pkt_bytes against endpoint max packet, allocated per-packet cap, and URB buffer remainder */
        size_t cap_bytes = streamer->max_packet_bytes;
        if (streamer->alt_setting->ep_out_max_packet > 0 && streamer->alt_setting->ep_out_max_packet < cap_bytes) {
            cap_bytes = streamer->alt_setting->ep_out_max_packet;
        }
        if (offset >= streamer->urb_buffer_size) {
            cap_bytes = 0;
        } else if (streamer->urb_buffer_size - offset < cap_bytes) {
            cap_bytes = streamer->urb_buffer_size - offset;
        }
        if (pkt_bytes > cap_bytes) {
            samples = (uint32_t)(cap_bytes / streamer->bytes_per_frame);
            pkt_bytes = (size_t)samples * streamer->bytes_per_frame;
        }

        if (is_silent || paused) {
            if (pkt_bytes > 0) memset(buffer + offset, 0, pkt_bytes);
            if (req_fadeout && !fadeout_done) {
                atomic_store(&streamer->fadeout_complete, true);
                fadeout_done = true;
            }
            urb->iso_frame_desc[p].length = (unsigned int)pkt_bytes;
            urb->iso_frame_desc[p].actual_length = 0;
            urb->iso_frame_desc[p].status = 0;
            offset += pkt_bytes;
            continue;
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
            if (silent_frames < samples && cur_state == STREAMER_STATE_PLAYING && streamer->pcm_callback && !fadeout_done) {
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
                    if (actual == 0) atomic_fetch_add(&streamer->underrun_count, 1);
                }
            }
        } else {
            audio_start = buffer + offset;
            if (cur_state == STREAMER_STATE_PLAYING && streamer->pcm_callback && !fadeout_done) {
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
                if (frames_read == 0 && cur_state == STREAMER_STATE_PLAYING && !fadeout_done) {
                    atomic_fetch_add(&streamer->underrun_count, 1);
                }
            }
        }

        /* Progressive sample-accurate fade in / fade out (bypassed for DSD/DoP to preserve 0x05/0xFA markers!) */
        if (is_dop) {
            if (atomic_load(&streamer->fade_in_remaining_frames) > 0) {
                atomic_store(&streamer->fade_in_remaining_frames, 0);
            }
            if (req_fadeout && !fadeout_done) {
                memset(buffer + offset, 0, pkt_bytes);
                atomic_store(&streamer->fadeout_complete, true);
                fadeout_done = true;
                frames_read = 0;
            }
        } else if (frames_read > 0) {
            if (req_fadeout) {
                size_t fo_rem = atomic_load(&streamer->fade_out_remaining_frames);
                for (size_t f = 0; f < frames_read; ++f) {
                    if (fo_rem > 0) {
                        float factor = (float)fo_rem / (float)streamer->fade_out_total_frames;
                        uint8_t *frame_ptr = audio_start + f * streamer->bytes_per_frame;
                        scale_pcm_frame(frame_ptr, streamer->subslot_size, streamer->channels, factor);
                        fo_rem--;
                    } else {
                        atomic_store(&streamer->fadeout_complete, true);
                        fadeout_done = true;
                        size_t zero_start = f * streamer->bytes_per_frame;
                        memset(audio_start + zero_start, 0, frames_read * streamer->bytes_per_frame - zero_start);
                        break;
                    }
                }
                atomic_store(&streamer->fade_out_remaining_frames, fo_rem);
                if (fo_rem == 0 && !fadeout_done) {
                    atomic_store(&streamer->fadeout_complete, true);
                    fadeout_done = true;
                }
            } else {
                size_t fi_rem = atomic_load(&streamer->fade_in_remaining_frames);
                if (fi_rem > 0) {
                    for (size_t f = 0; f < frames_read; ++f) {
                        if (fi_rem > 0) {
                            size_t elapsed = streamer->fade_in_total_frames - fi_rem;
                            float factor = (float)elapsed / (float)streamer->fade_in_total_frames;
                            uint8_t *frame_ptr = audio_start + f * streamer->bytes_per_frame;
                            scale_pcm_frame(frame_ptr, streamer->subslot_size, streamer->channels, factor);
                            fi_rem--;
                        } else {
                            break;
                        }
                    }
                    atomic_store(&streamer->fade_in_remaining_frames, fi_rem);
                }
            }
        } else if (req_fadeout && !fadeout_done) {
            /* Underrun/EOF/preroll-only while fading out: complete immediately instead of stalling 50ms */
            atomic_store(&streamer->fadeout_complete, true);
            fadeout_done = true;
            memset(buffer + offset, 0, pkt_bytes);
        } else if (fadeout_done) {
            memset(buffer + offset, 0, pkt_bytes);
        }

        urb->iso_frame_desc[p].length = (unsigned int)pkt_bytes;
        urb->iso_frame_desc[p].actual_length = 0;
        urb->iso_frame_desc[p].status = 0;
        offset += pkt_bytes;
        atomic_fetch_add(&streamer->total_frames_streamed, frames_read);
    }
    urb->buffer_length = (int)offset;
}

static void mark_reaped_urb_done(uac_streamer_t *streamer, struct usbdevfs_urb *reaped) {
    if (!streamer || !reaped) return;
    for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
        if (reaped == streamer->feedback_urbs[f]) {
            atomic_store(&streamer->feedback_urb_inflight[f], false);
            return;
        }
    }
    for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
        if (reaped == streamer->urb_pool[i]) {
            atomic_store(&streamer->data_urb_inflight[i], false);
            return;
        }
    }
}

static int count_inflight_urbs(const uac_streamer_t *streamer) {
    int n = 0;
    for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
        if (atomic_load(&streamer->feedback_urb_inflight[f])) n++;
    }
    for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
        if (atomic_load(&streamer->data_urb_inflight[i])) n++;
    }
    return n;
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
        int st_init = atomic_load(&streamer->state);
        if (st_init != STREAMER_STATE_PLAYING && st_init != STREAMER_STATE_PAUSED) {
            break;
        }
        atomic_store(&streamer->data_urb_inflight[i], true);
        int ret = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, urb);
        int err = (ret < 0) ? errno : 0;
        LOGI("streamer_thread: initial SUBMITURB %u (len=%d, pkts=%d, ep=0x%02x): ret=%d (errno=%d: %s)",
             i, urb->buffer_length, urb->number_of_packets, urb->endpoint, ret, err, err ? strerror(err) : "OK");
        if (ret == 0) {
            active_urbs++;
        } else {
            atomic_store(&streamer->data_urb_inflight[i], false);
            LOGE("streamer_thread: failed to submit initial URB %u: %s", i, strerror(err));
        }
#else
        active_urbs++;
#endif
    }

    if (active_urbs == 0) {
        LOGE("streamer_thread: all initial URBs failed to submit! Aborting playback.");
        atomic_store(&streamer->state, STREAMER_STATE_ERROR);
        return NULL;
    }

#if HAS_USBFS
    int fb_error_count[NUM_FEEDBACK_URBS] = {0};
    bool fb_retired[NUM_FEEDBACK_URBS] = {false};

    /* Submit pre-allocated Isochronous Async Feedback IN URB pair if present */
    if (streamer->ep_sync_addr != 0) {
        int submitted_fb = 0;
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            struct usbdevfs_urb *fb_urb = (struct usbdevfs_urb*)streamer->feedback_urbs[f];
            if (!fb_urb) {
                fb_retired[f] = true;
                continue;
            }
            fb_urb->endpoint = streamer->ep_sync_addr;
            fb_urb->buffer_length = (int)streamer->ep_sync_pkt_len;
            fb_urb->iso_frame_desc[0].length = (unsigned int)streamer->ep_sync_pkt_len;
            fb_urb->iso_frame_desc[0].actual_length = 0;
            fb_urb->iso_frame_desc[0].status = 0;
            fb_urb->status = 0;

            int st_fb_init = atomic_load(&streamer->state);
            if (st_fb_init != STREAMER_STATE_PLAYING && st_fb_init != STREAMER_STATE_PAUSED) {
                fb_retired[f] = true;
                break;
            }
            atomic_store(&streamer->feedback_urb_inflight[f], true);
            int fb_ret = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, fb_urb);
            if (fb_ret == 0) {
                submitted_fb++;
            } else {
                atomic_store(&streamer->feedback_urb_inflight[f], false);
                int err = errno;
                LOGW("streamer_thread: Feedback endpoint 0x%02x URB %d submission failed (%s).",
                     streamer->ep_sync_addr, f, strerror(err));
                fb_retired[f] = true;
            }
        }
        if (submitted_fb > 0) {
            LOGI("streamer_thread: Async feedback endpoint 0x%02x active with %d ping-pong URBs (pkt_len=%u)",
                 streamer->ep_sync_addr, submitted_fb, streamer->ep_sync_pkt_len);
            atomic_store(&streamer->has_feedback, true);
        } else {
            LOGW("streamer_thread: Feedback endpoint submission failed. Using SOF accumulator.");
            atomic_store(&streamer->has_feedback, false);
        }
    }
#endif

    LOGI("streamer_thread: %d initial URBs successfully submitted. Entering reap loop.", active_urbs);

    uint64_t reap_count = 0;

    /* Main isochronous streaming loop (continues streaming silence while PAUSED) */
    while (1) {
        int cur_state = atomic_load(&streamer->state);
        if (cur_state != STREAMER_STATE_PLAYING && cur_state != STREAMER_STATE_PAUSED) {
            break;
        }
#if HAS_USBFS
        struct usbdevfs_urb *reaped = NULL;
        int ret = ioctl(streamer->usb_fd, USBDEVFS_REAPURB, &reaped);
        cur_state = atomic_load(&streamer->state);
        if (reaped) {
            mark_reaped_urb_done(streamer, reaped);
        }
        if (cur_state != STREAMER_STATE_PLAYING && cur_state != STREAMER_STATE_PAUSED) {
            break;
        }
        if (ret < 0) {
            int err = errno;
            if (err == EAGAIN || err == EINTR) {
                continue;
            }
            LOGE("streamer_thread: REAPURB failed: ret=%d (errno=%d: %s)", ret, err, strerror(err));
            atomic_store(&streamer->state, STREAMER_STATE_ERROR);
            break;
        }

        if (reaped) {
            /* 1. Distinguish between Feedback IN URB and Audio Data OUT URB */
            int fb_idx = -1;
            for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
                if (reaped == streamer->feedback_urbs[f]) {
                    fb_idx = f;
                    break;
                }
            }

            if (fb_idx >= 0) {
                int st = reaped->status;
                int pkt_st = reaped->iso_frame_desc[0].status;
                if (st == 0 && pkt_st == 0) {
                    fb_error_count[fb_idx] = 0;
                    uint32_t act_len = reaped->iso_frame_desc[0].actual_length;
                    uint8_t *fb = (uint8_t*)reaped->buffer;
                    uint32_t fb_val = 0;
                    if (act_len >= 4) {
                        fb_val = (uint32_t)fb[0] | ((uint32_t)fb[1] << 8) | ((uint32_t)fb[2] << 16) | ((uint32_t)fb[3] << 24);
                    } else if (act_len == 3) {
                        fb_val = ((uint32_t)fb[0] | ((uint32_t)fb[1] << 8) | ((uint32_t)fb[2] << 16)) << 2;
                    }

                    uint32_t pps = streamer->packets_per_sec ? streamer->packets_per_sec : 1000;
                    uint32_t expected_16_16 = (uint32_t)(((uint64_t)streamer->sample_rate << 16) / pps);
                    uint32_t tol = expected_16_16 / 5; /* 20% tolerance */
                    uint32_t lo = (expected_16_16 > tol) ? (expected_16_16 - tol) : 0;
                    uint32_t hi = expected_16_16 + tol;

                    uint64_t fb_scaled = (uint64_t)fb_val;
                    if (streamer->is_high_speed && pps < 8000U && (8000U % pps) == 0) {
                        /* High-Speed feedback reports samples per 125us microframe; scale to samples per OUT packet */
                        uint64_t uf_per_pkt = (uint64_t)(8000U / pps);
                        uint64_t per_uf_scaled = fb_scaled * uf_per_pkt;
                        if (per_uf_scaled >= lo && per_uf_scaled <= hi) {
                            fb_scaled = per_uf_scaled;
                        } else if ((per_uf_scaled << 2) >= lo && (per_uf_scaled << 2) <= hi) {
                            fb_scaled = per_uf_scaled << 2;
                        } else if (fb_scaled < lo && (fb_scaled << 2) >= lo && (fb_scaled << 2) <= hi) {
                            fb_scaled <<= 2;
                        }
                    } else if (fb_scaled < lo && (fb_scaled << 2) >= lo && (fb_scaled << 2) <= hi) {
                        fb_scaled <<= 2;
                    }

                    if (fb_scaled >= lo && fb_scaled <= hi && fb_scaled <= UINT32_MAX) {
                        fb_val = (uint32_t)fb_scaled;
                        streamer->base_samples_per_pkt = fb_val >> 16;
                        streamer->frac_remainder = fb_val & 0xFFFF;
                        if (streamer->frac_denom != 65536) {
                            streamer->frac_accumulator = 0;
                            streamer->frac_denom = 65536;
                        }
                        atomic_store(&streamer->last_feedback_16_16, fb_val);
                        uint64_t upd = atomic_fetch_add(&streamer->feedback_update_count, 1) + 1;
                        if (upd % 1000 == 1) {
                            LOGD("streamer_thread: locked to DAC feedback=0x%08X (%.4f samples/pkt, updates=%llu)",
                                 fb_val, (double)fb_val / 65536.0, (unsigned long long)upd);
                        }
                    }
                } else {
                    bool fatal = (st == -ENODEV || st == -ESHUTDOWN || st == -ENOENT || st == -ECONNRESET ||
                                  pkt_st == -ENODEV || pkt_st == -ESHUTDOWN || pkt_st == -ENOENT || pkt_st == -ECONNRESET);
                    if (fatal || ++fb_error_count[fb_idx] >= 16) {
                        LOGW("streamer_thread: retiring feedback URB %d (status=%d, pkt_status=%d, errs=%d)",
                             fb_idx, st, pkt_st, fb_error_count[fb_idx]);
                        fb_retired[fb_idx] = true;
                        bool any_active = false;
                        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
                            if (!fb_retired[f]) any_active = true;
                        }
                        if (!any_active) {
                            atomic_store(&streamer->has_feedback, false);
                        }
                        continue;
                    }
                }

                if (!fb_retired[fb_idx]) {
                    int st_now = atomic_load(&streamer->state);
                    if (st_now != STREAMER_STATE_PLAYING && st_now != STREAMER_STATE_PAUSED) {
                        break;
                    }
                    reaped->iso_frame_desc[0].length = (unsigned int)streamer->ep_sync_pkt_len;
                    reaped->iso_frame_desc[0].actual_length = 0;
                    reaped->iso_frame_desc[0].status = 0;
                    reaped->status = 0;
                    atomic_store(&streamer->feedback_urb_inflight[fb_idx], true);
                    int sub_fb = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, reaped);
                    if (sub_fb != 0) {
                        atomic_store(&streamer->feedback_urb_inflight[fb_idx], false);
                        LOGW("streamer_thread: re-SUBMITURB feedback failed: %s", strerror(errno));
                        fb_retired[fb_idx] = true;
                        bool any_active = false;
                        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
                            if (!fb_retired[f]) any_active = true;
                        }
                        if (!any_active) {
                            atomic_store(&streamer->has_feedback, false);
                        }
                    }
                }
                continue;
            }

            /* Find audio URB index */
            int data_idx = -1;
            for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
                if (reaped == streamer->urb_pool[i]) {
                    data_idx = (int)i;
                    break;
                }
            }

            if (reaped->status == -ENODEV || reaped->status == -ESHUTDOWN) {
                LOGE("streamer_thread: device disconnected (URB status=%d)", reaped->status);
                atomic_store(&streamer->state, STREAMER_STATE_ERROR);
                break;
            }

            reap_count++;
            /* Wait for at least 4 URBs (~25-30ms) of pure digital silence frames to settle in the DAC's FIFO
             * before disengaging hardware mute — guarded against stopping, silent mode, or 0 volume */
            if (!atomic_load(&streamer->hw_unmute_done) && reap_count >= 4) {
                if (atomic_load(&streamer->state) == STREAMER_STATE_PLAYING &&
                    !atomic_load(&streamer->request_fadeout) &&
                    !atomic_load(&streamer->silent_mode) &&
                    !atomic_load(&streamer->suppress_hw_unmute)) {
                    bool exp_unmute = false;
                    if (atomic_compare_exchange_strong(&streamer->hw_unmute_done, &exp_unmute, true)) {
                        if (atomic_load(&streamer->state) == STREAMER_STATE_PLAYING &&
                            !atomic_load(&streamer->request_fadeout) &&
                            !atomic_load(&streamer->silent_mode) &&
                            !atomic_load(&streamer->suppress_hw_unmute) &&
                            streamer->usb_fd >= 0 && streamer->device_info) {
                            uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, false);
                            LOGI("streamer_thread: isochronous stream established with digital silence preroll, DAC hardware unmuted");
                        }
                    }
                }
            }
            if (reap_count % 500 == 0) {
                LOGD("streamer_thread: reaped %llu URBs, total_frames=%llu, underruns=%u",
                     (unsigned long long)reap_count,
                     (unsigned long long)atomic_load(&streamer->total_frames_streamed),
                     atomic_load(&streamer->underrun_count));
            }

            uint8_t *buf = (uint8_t*)reaped->buffer;
            fill_urb(streamer, reaped, buf);

            int st_now = atomic_load(&streamer->state);
            if (st_now != STREAMER_STATE_PLAYING && st_now != STREAMER_STATE_PAUSED) {
                break;
            }
            if (data_idx >= 0) atomic_store(&streamer->data_urb_inflight[data_idx], true);
            int sub_ret = ioctl(streamer->usb_fd, USBDEVFS_SUBMITURB, reaped);
            if (sub_ret != 0) {
                if (data_idx >= 0) atomic_store(&streamer->data_urb_inflight[data_idx], false);
                int err = errno;
                LOGE("streamer_thread: re-SUBMITURB failed: ret=%d (errno=%d: %s)", sub_ret, err, strerror(err));
                atomic_store(&streamer->state, STREAMER_STATE_ERROR);
                break;
            }
        }
#else
        /* Simulation sleep on host */
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 2000000; /* 2ms */
        nanosleep(&ts, NULL);
        cur_state = atomic_load(&streamer->state);
        if (cur_state != STREAMER_STATE_PLAYING && cur_state != STREAMER_STATE_PAUSED) break;
#endif
    }

    LOGI("streamer_thread: exited loop (state=%d). Discarding and reaping active URBs.", atomic_load(&streamer->state));

#if HAS_USBFS
    if (streamer->usb_fd >= 0) {
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            if (streamer->feedback_urbs[f] && atomic_load(&streamer->feedback_urb_inflight[f])) {
                ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, (struct usbdevfs_urb*)streamer->feedback_urbs[f]);
            }
        }
        for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
            if (streamer->urb_pool[i] && atomic_load(&streamer->data_urb_inflight[i])) {
                ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, (struct usbdevfs_urb*)streamer->urb_pool[i]);
            }
        }

        /* Reliably reap ALL in-flight URBs (waiting briefly across EAGAIN) before exit */
        int retries = 0;
        while (count_inflight_urbs(streamer) > 0 && retries < 500) {
            struct usbdevfs_urb *reaped = NULL;
            int r = ioctl(streamer->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped);
            if (r == 0 && reaped) {
                mark_reaped_urb_done(streamer, reaped);
                continue;
            }
            if (r < 0) {
                int err = errno;
                if (err == EINTR) continue;
                if (err == EAGAIN) {
                    usleep(1000);
                    retries++;
                    continue;
                }
                /* ENODEV/EBADF/ESHUTDOWN: kernel dropped all URBs on dead fd */
                if (err == ENODEV || err == EBADF || err == ESHUTDOWN) {
                    for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) atomic_store(&streamer->feedback_urb_inflight[f], false);
                    for (uint32_t i = 0; i < streamer->num_urbs; ++i) atomic_store(&streamer->data_urb_inflight[i], false);
                    break;
                }
                break;
            }
            retries++;
        }
    }
    atomic_store(&streamer->remaining_inflight_urbs, count_inflight_urbs(streamer));
#else
    atomic_store(&streamer->remaining_inflight_urbs, 0);
#endif

    int final_st = atomic_load(&streamer->state);
    if (final_st != STREAMER_STATE_ERROR) {
        atomic_store(&streamer->state, STREAMER_STATE_STOPPED);
    }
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

    if (!streamer || !dev_info || !alt || sample_rate == 0 || channels == 0) return -1;

    uint8_t subslot = alt->subslot_size ? alt->subslot_size : (uint8_t)((bit_depth + 7) / 8);
    if (subslot != 2 && subslot != 3 && subslot != 4) {
        LOGE("uac_streamer_init: unsupported subslot_size=%u", subslot);
        return -EINVAL;
    }

    uint8_t dac_ch = (alt->num_channels > channels) ? alt->num_channels : channels;
    size_t bpf = (size_t)subslot * (size_t)dac_ch;
    if (dac_ch == 0 || bpf == 0) {
        return -EINVAL;
    }

    memset(streamer, 0, sizeof(uac_streamer_t));
    streamer->usb_fd = usb_fd;
    streamer->device_info = dev_info;
    streamer->alt_setting = alt;
    streamer->sample_rate = sample_rate;
    streamer->bit_depth = bit_depth;
    streamer->subslot_size = subslot;
    streamer->channels = channels;
    streamer->dac_channels = dac_ch;
    streamer->bytes_per_frame = bpf;
    streamer->pcm_callback = callback;
    streamer->user_data = user_data;
    streamer->buffer_preset = preset;
    streamer->ep_sync_addr = alt->ep_sync_addr;

    /* Detect High-Speed (8000 microframes/s) vs Full-Speed (1000 frames/s) */
    streamer->is_high_speed = dev_info->is_high_speed ||
                              (alt->ep_out_interval == 1 && alt->ep_out_max_packet > 1023);

    uint8_t interval = alt->ep_out_interval ? alt->ep_out_interval : 1;
    if (interval < 1) interval = 1;
    if (interval > 4) interval = 4;

    if (streamer->is_high_speed) {
        uint32_t microframes = 1U << (interval - 1);
        streamer->packets_per_sec = 8000U / microframes;
    } else {
        streamer->packets_per_sec = 1000U;
    }
    streamer->frac_denom = streamer->packets_per_sec;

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

    LOGI("uac_streamer_init: rate=%u, ch=%u, dac_ch=%u, subslot=%u, high_speed=%d, pps=%u, base_sp=%u, frac=%u, preset=%d (urbs=%u, pkts=%u), ep_sync=0x%02x",
         sample_rate, channels, dac_ch, streamer->subslot_size, streamer->is_high_speed,
         streamer->packets_per_sec, streamer->base_samples_per_pkt, streamer->frac_remainder,
         (int)preset, streamer->num_urbs, streamer->packets_per_urb, streamer->ep_sync_addr);

    /* Allocate per-packet buffer with +20% async feedback headroom (clamped to ep_out_max_packet if set) */
    uint32_t nominal_max = streamer->base_samples_per_pkt + 2;
    uint32_t fb_max = (uint32_t)(((uint64_t)streamer->base_samples_per_pkt * 6ULL + 4ULL) / 5ULL) + 2;
    uint32_t max_samples_per_pkt = (fb_max > nominal_max) ? fb_max : nominal_max;
    size_t max_pkt_size = (size_t)max_samples_per_pkt * streamer->bytes_per_frame;
    if (alt->ep_out_max_packet > 0 && max_pkt_size > alt->ep_out_max_packet) {
        max_pkt_size = ((size_t)alt->ep_out_max_packet / streamer->bytes_per_frame) * streamer->bytes_per_frame;
    }
    if (max_pkt_size < streamer->bytes_per_frame) {
        LOGE("uac_streamer_init: max_pkt_size=%zu smaller than bytes_per_frame=%zu", max_pkt_size, streamer->bytes_per_frame);
        return -EINVAL;
    }
    streamer->max_packet_bytes = max_pkt_size;
    streamer->urb_buffer_size = max_pkt_size * streamer->packets_per_urb;

    size_t urb_alloc_size = sizeof(struct usbdevfs_urb) +
                            streamer->packets_per_urb * sizeof(struct usbdevfs_iso_packet_desc);

    for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
        struct usbdevfs_urb *urb = (struct usbdevfs_urb*)calloc(1, urb_alloc_size);
        uint8_t *buf = (uint8_t*)malloc(streamer->urb_buffer_size);

        if (!urb || !buf) {
            if (urb) free(urb);
            if (buf) free(buf);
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
        atomic_init(&streamer->data_urb_inflight[i], false);
    }

    /* Pre-allocate feedback URBs (never allocated inside worker thread) */
    uint32_t fb_pkt_len = alt->ep_sync_max_packet;
    if (fb_pkt_len == 0) fb_pkt_len = streamer->is_high_speed ? 4 : 3;
    else if (fb_pkt_len < 3) fb_pkt_len = 3;
    else if (fb_pkt_len > 4) fb_pkt_len = 4;
    streamer->ep_sync_pkt_len = fb_pkt_len;

    if (streamer->ep_sync_addr != 0) {
        size_t fb_alloc = sizeof(struct usbdevfs_urb) + sizeof(struct usbdevfs_iso_packet_desc);
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            struct usbdevfs_urb *fb_urb = (struct usbdevfs_urb*)calloc(1, fb_alloc);
            if (!fb_urb) {
                uac_streamer_destroy(streamer);
                return -ENOMEM;
            }
            fb_urb->type = USBDEVFS_URB_TYPE_ISO;
            fb_urb->endpoint = streamer->ep_sync_addr;
            fb_urb->flags = USBDEVFS_URB_ISO_ASAP;
            fb_urb->buffer = streamer->feedback_buffers[f];
            fb_urb->buffer_length = (int)fb_pkt_len;
            fb_urb->number_of_packets = 1;
            fb_urb->iso_frame_desc[0].length = (unsigned int)fb_pkt_len;
            fb_urb->usercontext = (void*)(uintptr_t)(0xFEEDBACC + f);
            streamer->feedback_urbs[f] = fb_urb;
            atomic_init(&streamer->feedback_urb_inflight[f], false);
        }
    }

    atomic_init(&streamer->is_dop, false);
    atomic_init(&streamer->suppress_hw_unmute, false);
    atomic_init(&streamer->request_fadeout, false);
    atomic_init(&streamer->fadeout_complete, false);
    atomic_init(&streamer->hw_unmute_done, false);
    atomic_init(&streamer->silent_mode, false);
    atomic_init(&streamer->has_feedback, false);
    atomic_init(&streamer->last_feedback_16_16, 0);
    atomic_init(&streamer->feedback_update_count, 0);
    atomic_init(&streamer->total_frames_streamed, 0);
    atomic_init(&streamer->underrun_count, 0);
    atomic_init(&streamer->remaining_inflight_urbs, 0);

    streamer->silent_preroll_total_frames = (size_t)sample_rate * 50 / 1000; /* 50ms pure silence for PLL lock */
    if (streamer->silent_preroll_total_frames < 256) streamer->silent_preroll_total_frames = 256;
    streamer->silent_preroll_remaining_frames = streamer->silent_preroll_total_frames;

    streamer->fade_in_total_frames = (size_t)sample_rate * 50 / 1000; /* 50ms smooth fade-in */
    if (streamer->fade_in_total_frames < 256) streamer->fade_in_total_frames = 256;
    atomic_init(&streamer->fade_in_remaining_frames, streamer->fade_in_total_frames);

    streamer->fade_out_total_frames = (size_t)sample_rate * 30 / 1000; /* 30ms smooth fade-out */
    if (streamer->fade_out_total_frames < 256) streamer->fade_out_total_frames = 256;
    atomic_init(&streamer->fade_out_remaining_frames, streamer->fade_out_total_frames);

    streamer->thread_created = false;
    streamer->thread_handle = NULL;
    atomic_init(&streamer->state, STREAMER_STATE_STOPPED);
    return 0;
}

int uac_streamer_start(uac_streamer_t *streamer) {
    if (!streamer || !streamer->device_info || !streamer->alt_setting) return -1;
    int cur_st = atomic_load(&streamer->state);
    if (cur_st == STREAMER_STATE_PLAYING && streamer->thread_created) return 0;

    LOGI("uac_streamer_start: switching to interface %u alt %u (silent preroll + soft fade-in enabled)",
         streamer->device_info->as_interface_num, streamer->alt_setting->alt_setting_idx);

    /* 1. Ensure DAC is hardware-muted BEFORE switching alternate setting */
    if (streamer->usb_fd >= 0 && streamer->device_info) {
        uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, true);
        usleep(15000); /* 15ms for analog mute relay / FET to engage */
    }

    /* 2. Switch interface to the selected streaming alternate setting while muted */
    uint8_t as_if = streamer->alt_setting->interface_num ? streamer->alt_setting->interface_num : streamer->device_info->as_interface_num;
    int alt_ret = uac_set_interface_alt(streamer->usb_fd, as_if, streamer->alt_setting->alt_setting_idx);
    if (alt_ret == 0) {
        usleep(10000); /* 10ms for isochronous endpoint to stabilize */
    } else {
        LOGE("uac_streamer_start: uac_set_interface_alt failed for iface %u alt %u: %d, trying compatible fallback alternate settings...",
             as_if, streamer->alt_setting->alt_setting_idx, alt_ret);
        bool found = false;
        for (uint8_t i = 0; i < streamer->device_info->num_alt_settings; ++i) {
            const uac_alt_setting_t *fb_alt = &streamer->device_info->alt_settings[i];
            if (fb_alt == streamer->alt_setting) continue;
            if (fb_alt->ep_out_addr == 0) continue;
            /* Only fall back to an alt setting compatible with the already-allocated URB buffers and sample format */
            uint8_t fb_sub = fb_alt->subslot_size ? fb_alt->subslot_size : streamer->subslot_size;
            uint8_t fb_ch = (fb_alt->num_channels > streamer->channels) ? fb_alt->num_channels : streamer->channels;
            if (fb_sub != streamer->subslot_size || fb_ch != streamer->dac_channels) continue;
            if (fb_alt->ep_out_interval != streamer->alt_setting->ep_out_interval) continue;
            if (fb_alt->ep_out_max_packet > 0 && fb_alt->ep_out_max_packet < streamer->max_packet_bytes) continue;
            /* Verify PCM format compatibility matches */
            if (fb_alt->format_tag != 0 && fb_alt->format_tag != UAC_FORMAT_TYPE_I) continue;
            if (streamer->device_info->uac_version == UAC_VERSION_2) {
                if (fb_alt->pcm_format != 0 && (fb_alt->pcm_format & UAC2_FORMAT_TYPE_I_PCM) == 0) continue;
            } else {
                if (fb_alt->pcm_format != 0 && fb_alt->pcm_format != UAC1_FORMAT_TYPE_I_PCM) continue;
            }
            if (atomic_load(&streamer->is_dop)) {
                if (fb_alt->bit_resolution < 24) continue;
            } else if (fb_alt->bit_resolution != 0 && streamer->alt_setting->bit_resolution != 0 &&
                       fb_alt->bit_resolution != streamer->alt_setting->bit_resolution) {
                continue;
            }
            if (!uac_is_sample_rate_supported(fb_alt, streamer->sample_rate)) continue;

            uint8_t fb_if = fb_alt->interface_num ? fb_alt->interface_num : as_if;
            if (fb_if != as_if) continue; /* Never switch an unclaimed streaming interface */
            LOGI("uac_streamer_start: trying compatible fallback iface %u alt %u (subslot=%u, bit_res=%u)",
                 fb_if, fb_alt->alt_setting_idx, fb_alt->subslot_size, fb_alt->bit_resolution);
            alt_ret = uac_set_interface_alt(streamer->usb_fd, fb_if, fb_alt->alt_setting_idx);
            if (alt_ret == 0) {
                bool need_rate = false;
                if (streamer->device_info->uac_version == UAC_VERSION_2) {
                    need_rate = (fb_alt->clock_source_id != streamer->alt_setting->clock_source_id);
                } else {
                    need_rate = (fb_alt->ep_out_addr != streamer->alt_setting->ep_out_addr);
                }
                if (need_rate) {
                    int sr_ret = uac_set_sample_rate(streamer->usb_fd, streamer->device_info, fb_alt, streamer->sample_rate);
                    if (sr_ret != 0) {
                        LOGW("uac_streamer_start: uac_set_sample_rate failed on fallback alt %u (ret=%d); skipping",
                             fb_alt->alt_setting_idx, sr_ret);
                        uac_set_interface_alt(streamer->usb_fd, fb_if, 0);
                        continue;
                    }
                }
                streamer->alt_setting = fb_alt;
                streamer->ep_sync_addr = fb_alt->ep_sync_addr;
                uint32_t fb_pkt_len = fb_alt->ep_sync_max_packet;
                if (fb_pkt_len == 0) fb_pkt_len = streamer->is_high_speed ? 4 : 3;
                else if (fb_pkt_len < 3) fb_pkt_len = 3;
                else if (fb_pkt_len > 4) fb_pkt_len = 4;
                streamer->ep_sync_pkt_len = fb_pkt_len;
                found = true;
                break;
            }
        }
        if (!found) {
            LOGE("uac_streamer_start: no compatible alternate setting succeeded");
            return alt_ret;
        }
    }

    atomic_store(&streamer->hw_unmute_done, false);
    atomic_store(&streamer->state, STREAMER_STATE_PLAYING);
    pthread_t tid;
    if (pthread_create(&tid, NULL, streamer_thread_func, streamer) != 0) {
        LOGE("uac_streamer_start: pthread_create failed: %s", strerror(errno));
        atomic_store(&streamer->state, STREAMER_STATE_ERROR);
        return -1;
    }
    streamer->thread_handle = (void*)(uintptr_t)tid;
    streamer->thread_created = true;
    return 0;
}

int uac_streamer_pause(uac_streamer_t *streamer) {
    if (!streamer) return -1;
    int expected = STREAMER_STATE_PLAYING;
    atomic_compare_exchange_strong(&streamer->state, &expected, STREAMER_STATE_PAUSED);
    return 0;
}

int uac_streamer_resume(uac_streamer_t *streamer) {
    if (!streamer) return -1;
    int expected = STREAMER_STATE_PAUSED;
    if (atomic_compare_exchange_strong(&streamer->state, &expected, STREAMER_STATE_PLAYING)) {
        atomic_store(&streamer->request_fadeout, false);
        atomic_store(&streamer->fadeout_complete, false);
        atomic_store(&streamer->fade_out_remaining_frames, streamer->fade_out_total_frames);
        atomic_store(&streamer->fade_in_remaining_frames,
                     atomic_load(&streamer->is_dop) ? 0 : streamer->fade_in_total_frames);
    }
    return 0;
}

void uac_streamer_set_silent_mode(uac_streamer_t *streamer, bool silent) {
    if (!streamer) return;
    atomic_store(&streamer->silent_mode, silent);
    if (!silent) {
        atomic_store(&streamer->fade_in_remaining_frames,
                     atomic_load(&streamer->is_dop) ? 0 : streamer->fade_in_total_frames);
        atomic_store(&streamer->fade_out_remaining_frames, streamer->fade_out_total_frames);
        atomic_store(&streamer->request_fadeout, false);
        atomic_store(&streamer->fadeout_complete, false);
    }
    LOGI("uac_streamer_set_silent_mode: silent_mode=%d", silent);
}

int uac_streamer_stop_custom(uac_streamer_t *streamer, bool switch_to_alt0) {
    if (!streamer) return -1;
    int cur_state = atomic_load(&streamer->state);
    if (cur_state == STREAMER_STATE_STOPPED && !streamer->thread_created) return 0;

    LOGI("uac_streamer_stop: initiating anti-pop stop sequence (state=%d, thread=%d, switch_to_alt0=%d)...",
         cur_state, streamer->thread_created ? 1 : 0, switch_to_alt0);

    /* 1. If currently playing (not silent/paused/DoP), request smooth micro-fadeout to zero PCM */
    if (cur_state == STREAMER_STATE_PLAYING && streamer->thread_created &&
        !atomic_load(&streamer->silent_mode) && !atomic_load(&streamer->is_dop)) {
        atomic_store(&streamer->request_fadeout, true);
        int wait_count = 0;
        while (!atomic_load(&streamer->fadeout_complete) && wait_count++ < 50 &&
               atomic_load(&streamer->state) == STREAMER_STATE_PLAYING) {
            usleep(1000);
        }
        /* Allow 15ms of digital zero postroll so the DAC delta-sigma filter settles completely to 0.0V */
        usleep(15000);
    }

    /* 2. Suppress worker unmute and Hardware MUTE the DAC Feature Unit while digital silence is flowing! */
    atomic_store(&streamer->suppress_hw_unmute, true);
    bool prev_unmute_done = atomic_exchange(&streamer->hw_unmute_done, true);
    if (streamer->usb_fd >= 0 && streamer->device_info) {
        uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, true);
        usleep(15000);
    }

    /* 3. Signal thread to stop and discard in-flight URBs BEFORE Alt 0 switch so kernel stops cleanly */
    atomic_store(&streamer->state, STREAMER_STATE_STOPPED);

#if HAS_USBFS
    if (streamer->usb_fd >= 0) {
        for (int f = 0; f < NUM_FEEDBACK_URBS; ++f) {
            if (streamer->feedback_urbs[f] && atomic_load(&streamer->feedback_urb_inflight[f])) {
                ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, (struct usbdevfs_urb*)streamer->feedback_urbs[f]);
            }
        }
        for (uint32_t i = 0; i < streamer->num_urbs; ++i) {
            if (streamer->urb_pool[i] && atomic_load(&streamer->data_urb_inflight[i])) {
                ioctl(streamer->usb_fd, USBDEVFS_DISCARDURB, (struct usbdevfs_urb*)streamer->urb_pool[i]);
            }
        }
    }
#endif

    /* 4. ALWAYS join the worker thread if it was created, regardless of state! */
    if (streamer->thread_created) {
        pthread_t tid = (pthread_t)(uintptr_t)streamer->thread_handle;
        pthread_join(tid, NULL);
        streamer->thread_handle = NULL;
        streamer->thread_created = false;
    }

    /* Ensure DAC stays muted if the worker thread was mid-flight unmuting before stopping */
    if (prev_unmute_done && streamer->usb_fd >= 0 && streamer->device_info) {
        uac_set_hardware_mute(streamer->usb_fd, streamer->device_info, true);
    }

    /* 5. Switch to Alternate Setting 0 (Zero-bandwidth / idle) only if requested. */
    if (switch_to_alt0 && streamer->usb_fd >= 0 && streamer->device_info) {
        uint8_t stop_if = (streamer->alt_setting && streamer->alt_setting->interface_num != 0) ?
                          streamer->alt_setting->interface_num : streamer->device_info->as_interface_num;
        uac_set_interface_alt(streamer->usb_fd, stop_if, 0);
    }

    LOGI("uac_streamer_stop_custom: streamer cleanly stopped (anti-pop complete, alt0=%d, un_reaped=%d)",
         switch_to_alt0, atomic_load(&streamer->remaining_inflight_urbs));
    return 0;
}

int uac_streamer_stop(uac_streamer_t *streamer) {
    return uac_streamer_stop_custom(streamer, true);
}

void uac_streamer_destroy(uac_streamer_t *streamer) {
    if (!streamer) return;
    uac_streamer_stop(streamer);

    /* Never free URBs/buffers the kernel still owns on a live fd (avoids kernel->userspace UAF) */
    if (atomic_load(&streamer->remaining_inflight_urbs) > 0) {
        LOGE("uac_streamer_destroy: %d URBs still in-flight; skipping free to prevent UAF",
             atomic_load(&streamer->remaining_inflight_urbs));
        return;
    }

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
    out_telemetry->total_frames_streamed = atomic_load(&streamer->total_frames_streamed);
    out_telemetry->underrun_count = atomic_load(&streamer->underrun_count);
    out_telemetry->active_urbs = streamer->num_urbs;
    out_telemetry->packets_per_urb = streamer->packets_per_urb;
    out_telemetry->buffer_preset = (uint32_t)streamer->buffer_preset;
    bool has_fb = atomic_load(&streamer->has_feedback);
    out_telemetry->has_feedback = has_fb ? 1 : 0;
    out_telemetry->ep_sync_addr = streamer->ep_sync_addr;
    out_telemetry->feedback_updates = atomic_load(&streamer->feedback_update_count);

    uint32_t last_fb = atomic_load(&streamer->last_feedback_16_16);
    if (has_fb && last_fb > 0) {
        double pps = (streamer->packets_per_sec > 0) ? (double)streamer->packets_per_sec :
                     (streamer->is_high_speed ? 8000.0 : 1000.0);
        double actual_hz = ((double)last_fb / 65536.0) * pps;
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


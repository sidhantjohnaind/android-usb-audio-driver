#ifndef UAC_STREAMER_H
#define UAC_STREAMER_H

#include "uac_defs.h"
#include "uac_parser.h"
#include <stdbool.h>

#ifndef __cplusplus
  #include <stdatomic.h>
  #define UAC_ATOMIC(T) _Atomic T
#else
  #include <atomic>
  #define UAC_ATOMIC(T) std::atomic<T>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_STREAMER_URBS           24
#define DEFAULT_STREAMER_URBS       12
#define DEFAULT_PACKETS_PER_URB     32
#define NUM_FEEDBACK_URBS           2

typedef enum {
    BUFFER_PRESET_LOW_LATENCY    = 0, /* 4 URBs, 8 pkts/URB  (~4ms High-Speed) - Ultra low latency */
    BUFFER_PRESET_BALANCED       = 1, /* 8 URBs, 16 pkts/URB (~16ms High-Speed) - Balanced audiophile */
    BUFFER_PRESET_HIGH_STABILITY = 2  /* 16 URBs, 32 pkts/URB (~64ms High-Speed) - Maximum underrun immunity */
} buffer_preset_t;

typedef enum {
    STREAMER_STATE_STOPPED = 0,
    STREAMER_STATE_STARTING,
    STREAMER_STATE_PLAYING,
    STREAMER_STATE_PAUSED,
    STREAMER_STATE_DRAINING,
    STREAMER_STATE_ERROR
} streamer_state_t;

/**
 * Callback invoked by the streamer thread whenever it needs more bit-perfect PCM data.
 * @param user_data User pointer.
 * @param out_buffer Destination buffer for raw packed PCM bytes.
 * @param num_frames Number of audio frames requested.
 * @return Actual number of audio frames written (0 = EOF or underrun).
 */
typedef size_t (*streamer_pcm_callback_t)(void *user_data, uint8_t *out_buffer, size_t num_frames);

typedef struct {
    int                     usb_fd;
    const uac_device_info_t *device_info;
    const uac_alt_setting_t *alt_setting;

    uint32_t                sample_rate;
    uint32_t                native_sample_rate; /* Host-native rate (e.g. 192000 Hz for Samsung); clock is reset to this on stop */
    uint8_t                 bit_depth;
    uint8_t                 subslot_size;
    uint8_t                 channels;
    uint8_t                 dac_channels;
    size_t                  bytes_per_frame;

    /* Fractional packet sizing accumulator (packets_per_sec stays immutable!) */
    uint32_t                packets_per_sec;
    uint32_t                frac_denom;
    uint32_t                base_samples_per_pkt;
    uint32_t                frac_remainder;
    uint32_t                frac_accumulator;

    /* Asynchronous Feedback Rate Tracking (Pre-allocated double-buffered ping-pong) */
    UAC_ATOMIC(bool)        has_feedback;
    uint8_t                 ep_sync_addr;
    uint32_t                ep_sync_pkt_len;
    void                   *feedback_urbs[NUM_FEEDBACK_URBS];
    uint8_t                 feedback_buffers[NUM_FEEDBACK_URBS][16];
    UAC_ATOMIC(bool)        feedback_urb_inflight[NUM_FEEDBACK_URBS];
    UAC_ATOMIC(uint32_t)    last_feedback_16_16;
    UAC_ATOMIC(uint64_t)    feedback_update_count;

    /* Streaming State & Threading */
    UAC_ATOMIC(int)         state; /* streamer_state_t */
    bool                    is_high_speed;
    bool                    thread_created;
    void                   *thread_handle;
    UAC_ATOMIC(int)         remaining_inflight_urbs;

    /* Anti-pop progressive soft fade, silent preroll, and hardware mute sync */
    UAC_ATOMIC(bool)        is_dop;
    UAC_ATOMIC(bool)        suppress_hw_unmute;
    UAC_ATOMIC(bool)        request_fadeout;
    UAC_ATOMIC(bool)        fadeout_complete;
    UAC_ATOMIC(bool)        hw_unmute_done;
    UAC_ATOMIC(bool)        silent_mode; /* When true, streams continuous digital silence (zeros) without underruns */
    size_t                  silent_preroll_total_frames;
    size_t                  silent_preroll_remaining_frames;
    size_t                  fade_in_total_frames;
    UAC_ATOMIC(size_t)      fade_in_remaining_frames;
    size_t                  fade_out_total_frames;
    UAC_ATOMIC(size_t)      fade_out_remaining_frames;

    /* Audio Callback */
    streamer_pcm_callback_t pcm_callback;
    void                   *user_data;

    /* Statistics */
    UAC_ATOMIC(uint64_t)    total_frames_streamed;
    UAC_ATOMIC(uint32_t)    underrun_count;

    /* Internal URB buffers */
    buffer_preset_t         buffer_preset;
    uint32_t                num_urbs;
    uint32_t                packets_per_urb;
    void                   *urb_pool[MAX_STREAMER_URBS];
    uint8_t                *data_buffers[MAX_STREAMER_URBS];
    UAC_ATOMIC(bool)        data_urb_inflight[MAX_STREAMER_URBS];
    size_t                  max_packet_bytes;
    size_t                  urb_buffer_size;
} uac_streamer_t;

/**
 * Initializes the streamer structure.
 */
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
    void *user_data);

/**
 * Calculates the exact number of PCM samples for a given microframe/frame index.
 */
uint32_t uac_streamer_next_packet_samples(uac_streamer_t *streamer);

/**
 * Starts the real-time isochronous streaming thread.
 */
int uac_streamer_start(uac_streamer_t *streamer);

/**
 * Pauses playback (outputs silence or holds URB queue).
 */
int uac_streamer_pause(uac_streamer_t *streamer);

/**
 * Resumes playback from pause.
 */
int uac_streamer_resume(uac_streamer_t *streamer);

/**
 * Sets silent streaming mode (streams zero-filled URBs without underrun counts or stopping endpoint).
 */
void uac_streamer_set_silent_mode(uac_streamer_t *streamer, bool silent);

/**
 * Stops the streaming thread, discards URBs, and switches interface to Alt 0.
 */
int uac_streamer_stop(uac_streamer_t *streamer);

/**
 * Stops the streaming thread with option to keep alternate setting intact.
 */
int uac_streamer_stop_custom(uac_streamer_t *streamer, bool switch_to_alt0);

/**
 * Cleans up and frees streamer memory.
 */
void uac_streamer_destroy(uac_streamer_t *streamer);

typedef struct {
    uint32_t nominal_rate_hz;
    double   actual_frequency_hz;
    double   drift_ppm;
    uint64_t feedback_updates;
    uint64_t total_frames_streamed;
    uint32_t underrun_count;
    uint32_t active_urbs;
    uint32_t packets_per_urb;
    uint32_t buffer_preset;
    uint8_t  has_feedback;
    uint8_t  ep_sync_addr;
} uac_telemetry_t;

/**
 * Retrieves real-time driver & oscillator telemetry.
 */
int uac_streamer_get_telemetry(const uac_streamer_t *streamer, uac_telemetry_t *out_telemetry);

#ifdef __cplusplus
}
#endif

#endif /* UAC_STREAMER_H */

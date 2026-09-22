#ifndef AUDIO_RING_BUFFER_H
#define AUDIO_RING_BUFFER_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t        *buffer;
    size_t          capacity;
    size_t          frame_bytes;
    size_t          read_idx;
    size_t          write_idx;
    size_t          available_bytes;
    pthread_mutex_t mutex;
    pthread_cond_t  can_read;
    pthread_cond_t  can_write;
    bool            stopped;
    bool            eof;
} audio_ring_buffer_t;

int audio_ring_buffer_init(audio_ring_buffer_t *rb, size_t capacity, size_t frame_bytes);
void audio_ring_buffer_destroy(audio_ring_buffer_t *rb);

/**
 * Writes data into ring buffer, blocking if full until space is freed or stopped.
 * @return Number of bytes written (0 if stopped).
 */
size_t audio_ring_buffer_write_blocking(audio_ring_buffer_t *rb, const uint8_t *data, size_t bytes);

/**
 * Reads data from ring buffer without blocking.
 * If fewer bytes are available, remainder of out_data is zero-filled (clean silence).
 * @return Number of actual valid bytes read into out_data.
 */
size_t audio_ring_buffer_read_nonblocking(audio_ring_buffer_t *rb, uint8_t *out_data, size_t bytes);

/**
 * Flushes all data from the ring buffer.
 */
void audio_ring_buffer_flush(audio_ring_buffer_t *rb);

/**
 * Sets stop state to unblock waiting threads.
 */
void audio_ring_buffer_set_stopped(audio_ring_buffer_t *rb, bool stopped);

/**
 * Flags EOF from decoder.
 */
void audio_ring_buffer_set_eof(audio_ring_buffer_t *rb, bool eof);
bool audio_ring_buffer_is_eof(audio_ring_buffer_t *rb);

/**
 * Current bytes available to read.
 */
size_t audio_ring_buffer_available_read(audio_ring_buffer_t *rb);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_RING_BUFFER_H */

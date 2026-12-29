#include "audio_ring_buffer.h"
#include <stdlib.h>
#include <string.h>

int audio_ring_buffer_init(audio_ring_buffer_t *rb, size_t capacity, size_t frame_bytes) {
    if (!rb || capacity == 0) return -1;
    if (atomic_load(&rb->initialized)) {
        audio_ring_buffer_destroy(rb);
    }
    memset(rb, 0, sizeof(audio_ring_buffer_t));
    atomic_init(&rb->initialized, false);

    rb->frame_bytes = (frame_bytes > 0) ? frame_bytes : 1;
    /* Capacity MUST be an exact multiple of frame_bytes to prevent phase shift on circular wrap */
    rb->capacity = (capacity / rb->frame_bytes) * rb->frame_bytes;
    if (rb->capacity == 0) rb->capacity = rb->frame_bytes;

    rb->buffer = (uint8_t*)malloc(rb->capacity);
    if (!rb->buffer) {
        rb->capacity = 0;
        return -1;
    }

    if (pthread_mutex_init(&rb->mutex, NULL) != 0) {
        free(rb->buffer);
        rb->buffer = NULL;
        rb->capacity = 0;
        return -1;
    }
    if (pthread_cond_init(&rb->can_read, NULL) != 0) {
        pthread_mutex_destroy(&rb->mutex);
        free(rb->buffer);
        rb->buffer = NULL;
        rb->capacity = 0;
        return -1;
    }
    if (pthread_cond_init(&rb->can_write, NULL) != 0) {
        pthread_cond_destroy(&rb->can_read);
        pthread_mutex_destroy(&rb->mutex);
        free(rb->buffer);
        rb->buffer = NULL;
        rb->capacity = 0;
        return -1;
    }

    rb->read_idx = 0;
    rb->write_idx = 0;
    rb->available_bytes = 0;
    rb->stopped = false;
    rb->eof = false;
    atomic_store(&rb->initialized, true);

    return 0;
}

void audio_ring_buffer_destroy(audio_ring_buffer_t *rb) {
    if (!rb || !atomic_load(&rb->initialized)) return;

    pthread_mutex_lock(&rb->mutex);
    rb->stopped = true;
    pthread_cond_broadcast(&rb->can_read);
    pthread_cond_broadcast(&rb->can_write);
    if (rb->buffer) {
        free(rb->buffer);
        rb->buffer = NULL;
    }
    rb->capacity = 0;
    rb->read_idx = 0;
    rb->write_idx = 0;
    rb->available_bytes = 0;
    rb->eof = true;
    atomic_store(&rb->initialized, false);
    pthread_mutex_unlock(&rb->mutex);

    pthread_mutex_destroy(&rb->mutex);
    pthread_cond_destroy(&rb->can_read);
    pthread_cond_destroy(&rb->can_write);
}

size_t audio_ring_buffer_write_blocking(audio_ring_buffer_t *rb, const uint8_t *data, size_t bytes) {
    if (!rb || !atomic_load(&rb->initialized) || !data || bytes == 0) return 0;

    pthread_mutex_lock(&rb->mutex);
    if (!rb->buffer || rb->capacity == 0 || rb->stopped) {
        pthread_mutex_unlock(&rb->mutex);
        return 0;
    }

    size_t frame_bytes = (rb->frame_bytes > 0) ? rb->frame_bytes : 1;
    size_t total_to_write = (bytes / frame_bytes) * frame_bytes;
    size_t bytes_written = 0;

    while (bytes_written < total_to_write) {
        /* Wait until there is free space for at least 1 full audio frame */
        while (rb->buffer != NULL && rb->capacity > 0 &&
               (rb->capacity - rb->available_bytes) < frame_bytes && !rb->stopped) {
            pthread_cond_wait(&rb->can_write, &rb->mutex);
        }

        if (rb->stopped || !rb->buffer || rb->capacity == 0) {
            pthread_mutex_unlock(&rb->mutex);
            return bytes_written;
        }

        size_t free_frames = (rb->capacity - rb->available_bytes) / frame_bytes;
        size_t rem_frames = (total_to_write - bytes_written) / frame_bytes;
        size_t chunk_frames = (rem_frames < free_frames) ? rem_frames : free_frames;
        size_t to_write = chunk_frames * frame_bytes;

        if (to_write > 0) {
            size_t first_chunk = (to_write < rb->capacity - rb->write_idx) ? to_write : (rb->capacity - rb->write_idx);
            memcpy(rb->buffer + rb->write_idx, data + bytes_written, first_chunk);

            size_t second_chunk = to_write - first_chunk;
            if (second_chunk > 0) {
                memcpy(rb->buffer, data + bytes_written + first_chunk, second_chunk);
            }

            rb->write_idx = (rb->write_idx + to_write) % rb->capacity;
            rb->available_bytes += to_write;
            bytes_written += to_write;

            pthread_cond_signal(&rb->can_read);
        }
    }

    pthread_mutex_unlock(&rb->mutex);
    return bytes_written;
}

size_t audio_ring_buffer_read_nonblocking(audio_ring_buffer_t *rb, uint8_t *out_data, size_t bytes) {
    if (!rb || !out_data || bytes == 0) return 0;
    if (!atomic_load(&rb->initialized)) {
        memset(out_data, 0, bytes);
        return 0;
    }

    pthread_mutex_lock(&rb->mutex);
    if (!rb->buffer || rb->capacity == 0) {
        pthread_mutex_unlock(&rb->mutex);
        memset(out_data, 0, bytes);
        return 0;
    }

    size_t frame_bytes = (rb->frame_bytes > 0) ? rb->frame_bytes : 1;

    /* Enforce strict frame-alignment: NEVER read or advance by a fractional frame! */
    size_t req_frames = bytes / frame_bytes;
    size_t avail_frames = rb->available_bytes / frame_bytes;
    size_t chunk_frames = (req_frames < avail_frames) ? req_frames : avail_frames;
    size_t to_read = chunk_frames * frame_bytes;

    if (to_read > 0) {
        size_t first_chunk = (to_read < rb->capacity - rb->read_idx) ? to_read : (rb->capacity - rb->read_idx);
        memcpy(out_data, rb->buffer + rb->read_idx, first_chunk);

        size_t second_chunk = to_read - first_chunk;
        if (second_chunk > 0) {
            memcpy(out_data + first_chunk, rb->buffer, second_chunk);
        }

        rb->read_idx = (rb->read_idx + to_read) % rb->capacity;
        rb->available_bytes -= to_read;

        pthread_cond_signal(&rb->can_write);
    }

    /* Zero-fill any starved frames to ensure clean silence (no pops/clicks) */
    if (to_read < bytes) {
        memset(out_data + to_read, 0, bytes - to_read);
    }

    pthread_mutex_unlock(&rb->mutex);
    return to_read;
}

void audio_ring_buffer_flush(audio_ring_buffer_t *rb) {
    if (!rb || !atomic_load(&rb->initialized)) return;
    pthread_mutex_lock(&rb->mutex);
    if (!rb->buffer || rb->capacity == 0) {
        pthread_mutex_unlock(&rb->mutex);
        return;
    }
    rb->read_idx = 0;
    rb->write_idx = 0;
    rb->available_bytes = 0;
    rb->eof = false;
    pthread_cond_broadcast(&rb->can_write);
    pthread_mutex_unlock(&rb->mutex);
}

void audio_ring_buffer_set_stopped(audio_ring_buffer_t *rb, bool stopped) {
    if (!rb || !atomic_load(&rb->initialized)) return;
    pthread_mutex_lock(&rb->mutex);
    rb->stopped = stopped;
    pthread_cond_broadcast(&rb->can_read);
    pthread_cond_broadcast(&rb->can_write);
    pthread_mutex_unlock(&rb->mutex);
}

void audio_ring_buffer_reset_stopped(audio_ring_buffer_t *rb) {
    audio_ring_buffer_set_stopped(rb, false);
}

void audio_ring_buffer_set_eof(audio_ring_buffer_t *rb, bool eof) {
    if (!rb || !atomic_load(&rb->initialized)) return;
    pthread_mutex_lock(&rb->mutex);
    rb->eof = eof;
    pthread_cond_broadcast(&rb->can_read);
    pthread_mutex_unlock(&rb->mutex);
}

bool audio_ring_buffer_is_eof(audio_ring_buffer_t *rb) {
    if (!rb || !atomic_load(&rb->initialized)) return true;
    pthread_mutex_lock(&rb->mutex);
    if (!rb->buffer || rb->capacity == 0) {
        pthread_mutex_unlock(&rb->mutex);
        return true;
    }
    bool eof = rb->eof && (rb->available_bytes == 0);
    pthread_mutex_unlock(&rb->mutex);
    return eof;
}

size_t audio_ring_buffer_available_read(audio_ring_buffer_t *rb) {
    if (!rb || !atomic_load(&rb->initialized)) return 0;
    pthread_mutex_lock(&rb->mutex);
    size_t avail = (rb->buffer && rb->capacity > 0) ? rb->available_bytes : 0;
    pthread_mutex_unlock(&rb->mutex);
    return avail;
}

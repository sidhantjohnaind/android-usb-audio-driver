#ifndef AIFF_ENGINE_H
#define AIFF_ENGINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t sample_rate;
    uint8_t  bits_per_sample;
    uint8_t  channels;
    uint64_t total_frames;
    uint64_t current_frame;
    char     title[256];
    char     artist[256];
    char     album[256];
} aiff_file_info_t;

typedef struct aiff_engine_t aiff_engine_t;

aiff_engine_t* aiff_engine_create(void);
int aiff_engine_open_file(aiff_engine_t *engine, const char *path);
int aiff_engine_open_fd(aiff_engine_t *engine, int fd);
int aiff_engine_get_info(const aiff_engine_t *engine, aiff_file_info_t *out_info);
void aiff_engine_set_dac_format(aiff_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth);
size_t aiff_engine_read_frames(aiff_engine_t *engine, uint8_t *out_buffer, size_t num_frames);
int aiff_engine_seek(aiff_engine_t *engine, uint64_t frame_index);
void aiff_engine_close(aiff_engine_t *engine);
void aiff_engine_destroy(aiff_engine_t *engine);

#ifdef __cplusplus
}
#endif

#endif /* AIFF_ENGINE_H */

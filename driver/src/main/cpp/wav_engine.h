#ifndef WAV_ENGINE_H
#define WAV_ENGINE_H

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
} wav_file_info_t;

typedef struct wav_engine_t wav_engine_t;

wav_engine_t* wav_engine_create(void);
int wav_engine_open_file(wav_engine_t *engine, const char *path);
int wav_engine_open_fd(wav_engine_t *engine, int fd);
int wav_engine_get_info(const wav_engine_t *engine, wav_file_info_t *out_info);
void wav_engine_set_dac_format(wav_engine_t *engine, uint8_t dac_subslot_size, uint8_t dac_bit_depth);
size_t wav_engine_read_frames(wav_engine_t *engine, uint8_t *out_buffer, size_t num_frames);
void wav_engine_set_volume(wav_engine_t *engine, float volume_0_to_1);
int wav_engine_seek(wav_engine_t *engine, uint64_t frame_index);
void wav_engine_close(wav_engine_t *engine);
void wav_engine_destroy(wav_engine_t *engine);

#ifdef __cplusplus
}
#endif

#endif /* WAV_ENGINE_H */

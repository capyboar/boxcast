#ifndef BC_AUDIO_H
#define BC_AUDIO_H

#include <stdbool.h>
#include <stdint.h>

typedef struct bc_audio bc_audio;

typedef void (*bc_audio_packet_fn)(const uint8_t *data, int len, void *user);

bc_audio *bc_audio_create(const char *monitor, const char *mic_sink, int silent_rms);
void bc_audio_destroy(bc_audio *a);
int bc_audio_start(bc_audio *a, bc_audio_packet_fn cb, void *user);
void bc_audio_stop(bc_audio *a);
int bc_audio_play_pcm(bc_audio *a, const uint8_t *pcm, int len);
int bc_audio_output_rms(const bc_audio *a);
bool bc_audio_mic_active(const bc_audio *a);
void bc_audio_set_mic_active(bc_audio *a, bool on);
bool bc_audio_available(const bc_audio *a);

#endif

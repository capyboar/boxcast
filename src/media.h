#ifndef BC_MEDIA_H
#define BC_MEDIA_H

#include "audio.h"
#include "boxcast.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct bc_media bc_media;

typedef void (*bc_tile_fn)(const uint8_t *frame, int len, void *user);
typedef void (*bc_pcm_fn)(const uint8_t *pcm, int len, void *user);

bc_media *bc_media_create(const bc_config *cfg);
void bc_media_destroy(bc_media *m);
int bc_media_start(bc_media *m, bc_tile_fn tile_cb, bc_pcm_fn pcm_cb, void *user);
void bc_media_stop(bc_media *m);
void bc_media_force_full(bc_media *m);
int bc_media_width(const bc_media *m);
int bc_media_height(const bc_media *m);
int bc_media_audio_rms(const bc_media *m);
bool bc_media_running(const bc_media *m);
bc_audio *bc_media_audio(bc_media *m);
void bc_media_on_mic_pcm(bc_media *m, const uint8_t *pcm, int len);

#endif

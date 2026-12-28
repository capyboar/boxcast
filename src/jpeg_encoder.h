#ifndef BC_JPEG_ENCODER_H
#define BC_JPEG_ENCODER_H

#include <stdint.h>

typedef struct bc_jpeg bc_jpeg;

bc_jpeg *bc_jpeg_open(int quality);
void bc_jpeg_close(bc_jpeg *enc);
/* Encode packed BGRA (pitch = width*4). samp is TJSAMP_444 or TJSAMP_420.
 * quality <= 0 uses the encoder default. *out is owned by the encoder until the next call. */
int bc_jpeg_encode_bgra(bc_jpeg *enc, const uint8_t *bgra, int width, int height,
			uint8_t **out, int *out_len);
int bc_jpeg_encode_bgra_ex(bc_jpeg *enc, const uint8_t *bgra, int width, int height,
			   int samp, int quality, uint8_t **out, int *out_len);

#endif

#ifndef BC_WEBCAM_H
#define BC_WEBCAM_H

#include "boxcast.h"

#include <stdbool.h>

typedef struct bc_webcam bc_webcam;

bc_webcam *bc_webcam_create(const bc_config *cfg);
void bc_webcam_destroy(bc_webcam *cam);
/* Open or close the V4L2 output device. Missing devices warn and stay disabled. */
void bc_webcam_set_enabled(bc_webcam *cam, bool on);
/* Decode one JPEG and write a packed YUYV frame. No-op when disabled. */
int bc_webcam_push_jpeg(bc_webcam *cam, const uint8_t *jpeg, int len);
void bc_webcam_close(bc_webcam *cam);

#endif

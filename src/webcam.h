#ifndef BC_WEBCAM_H
#define BC_WEBCAM_H

#include "boxcast.h"

#include <stdbool.h>

typedef struct bc_webcam bc_webcam;

/* Opens and locks the V4L2 output device to YUYV immediately when configured. */
bc_webcam *bc_webcam_create(const bc_config *cfg);
void bc_webcam_destroy(bc_webcam *cam);
/* Enable or disable writing browser frames. The device stays open and locked to YUYV. */
void bc_webcam_set_enabled(bc_webcam *cam, bool on);
/* Decode one JPEG and write a packed YUYV frame. No-op when disabled. */
int bc_webcam_push_jpeg(bc_webcam *cam, const uint8_t *jpeg, int len);
/* Stop browser frames and write one black frame; keeps the device open and locked. */
void bc_webcam_close(bc_webcam *cam);
/* Retry locking the device (1 s backoff) if the startup lock has not succeeded. */
void bc_webcam_maintain(bc_webcam *cam);

#endif

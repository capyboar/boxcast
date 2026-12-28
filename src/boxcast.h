#ifndef BOXCAST_H
#define BOXCAST_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define BOXCAST_VERSION "1.0.0"

#define BC_MAX_JSON 131072
#define BC_MAX_WS_BIN (2 * 1024 * 1024)
#define BC_MAX_CLIP 262144

typedef struct bc_config {
	char bind_addr[64];
	int port;
	bool http_only;
	char cert_path[512];
	char key_path[512];
	char display[64];
	char web_root[512];
	int width;   /* 0 = detect from X11 */
	int height;
	int fps;
	int quality;
	char pulse_monitor[128];
	char mic_sink[64];
	char webcam_device[256];
	int webcam_width;
	int webcam_height;
	int heartbeat_timeout_ms;
	int hidden_timeout_ms;
	int silent_rms;
	bool verbose;
	bool allow_escape;
} bc_config;

#endif

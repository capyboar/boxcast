#include "config.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *env_or(const char *name, const char *fallback)
{
	const char *v = getenv(name);
	return (v && v[0]) ? v : fallback;
}

static int env_int(const char *name, int fallback)
{
	const char *v = getenv(name);
	if (!v || !v[0])
		return fallback;
	return atoi(v);
}

void bc_config_defaults(bc_config *cfg)
{
	memset(cfg, 0, sizeof *cfg);
	snprintf(cfg->bind_addr, sizeof cfg->bind_addr, "%s", env_or("BOXCAST_BIND", "0.0.0.0"));
	cfg->port = env_int("BOXCAST_PORT", 8443);
	snprintf(cfg->cert_path, sizeof cfg->cert_path, "%s", env_or("BOXCAST_CERT", ""));
	snprintf(cfg->key_path, sizeof cfg->key_path, "%s", env_or("BOXCAST_KEY", ""));
	snprintf(cfg->display, sizeof cfg->display, "%s", env_or("BOXCAST_DISPLAY", env_or("DISPLAY", ":0")));
	snprintf(cfg->web_root, sizeof cfg->web_root, "%s", env_or("BOXCAST_WEB_ROOT", ""));
	cfg->width = env_int("BOXCAST_WIDTH", 0);
	cfg->height = env_int("BOXCAST_HEIGHT", 0);
	cfg->fps = env_int("BOXCAST_FPS", 30);
	cfg->quality = env_int("BOXCAST_QUALITY", 88);
	snprintf(cfg->pulse_monitor, sizeof cfg->pulse_monitor, "%s", env_or("BOXCAST_PULSE_MONITOR", ""));
	snprintf(cfg->mic_sink, sizeof cfg->mic_sink, "%s", env_or("BOXCAST_MIC_SINK", "boxcast_mic"));
	snprintf(cfg->webcam_device, sizeof cfg->webcam_device, "%s", env_or("BOXCAST_WEBCAM_DEVICE", ""));
	cfg->webcam_width = env_int("BOXCAST_WEBCAM_WIDTH", 1280);
	cfg->webcam_height = env_int("BOXCAST_WEBCAM_HEIGHT", 720);
	cfg->heartbeat_timeout_ms = env_int("BOXCAST_HEARTBEAT_TIMEOUT_MS", 10000);
	cfg->hidden_timeout_ms = env_int("BOXCAST_HIDDEN_TIMEOUT_MS", 15000);
	cfg->silent_rms = env_int("BOXCAST_SILENT_RMS", 80);
	cfg->http_only = getenv("BOXCAST_HTTP") && getenv("BOXCAST_HTTP")[0] == '1';
	cfg->verbose = false;
}

void bc_config_usage(const char *argv0)
{
	fprintf(stderr,
		"boxcast %s — X11 dirty-tile remote desktop for a single Linux display\n\n"
		"Usage: %s [options]\n"
		"  --bind ADDR                 Listen address (default 0.0.0.0)\n"
		"  --port N                    Listen port (default 8443)\n"
		"  --http                      Plain HTTP/WS (local testing)\n"
		"  --cert PATH                 TLS certificate PEM\n"
		"  --key PATH                  TLS private key PEM\n"
		"  --display NAME              X11 display (default $DISPLAY or :0)\n"
		"  --web-root DIR              Serve frontend from DIR instead of embedded files\n"
		"  --width N --height N        Capture size (default: X11 root size)\n"
		"  --fps N                     Active tile rate (default 30, max 60)\n"
		"  --quality N                 JPEG 4:4:4 quality (default 88)\n"
		"  --pulse-monitor NAME        Pulse monitor source (default: default sink monitor)\n"
		"  --mic-sink NAME             Pulse sink for the browser mic (default boxcast_mic)\n"
		"  --webcam-device PATH        V4L2 output for the browser camera (default: disabled)\n"
		"  --webcam-width N            Webcam frame width (default 1280)\n"
		"  --webcam-height N           Webcam frame height (default 720)\n"
		"  --heartbeat-timeout-ms N    Drop session after missing heartbeats (default 10000)\n"
		"  --hidden-timeout-ms N       Drop hidden+silent session (default 15000)\n"
		"  --silent-rms N              RMS threshold for silence (default 80)\n"
		"  --verbose                   Debug logging\n"
		"  --help                      Show this help\n",
		BOXCAST_VERSION, argv0);
}

int bc_config_parse(bc_config *cfg, int argc, char **argv)
{
	int i;
	bc_config_defaults(cfg);
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
#define NEED()                                                                 \
	do {                                                                   \
		if (!v) {                                                      \
			bc_log_error("missing value for %s", a);               \
			return -1;                                             \
		}                                                              \
		i++;                                                           \
	} while (0)
		if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			bc_config_usage(argv[0]);
			return 1;
		} else if (!strcmp(a, "--bind")) {
			NEED();
			snprintf(cfg->bind_addr, sizeof cfg->bind_addr, "%s", v);
		} else if (!strcmp(a, "--port")) {
			NEED();
			cfg->port = atoi(v);
		} else if (!strcmp(a, "--http")) {
			cfg->http_only = true;
		} else if (!strcmp(a, "--cert")) {
			NEED();
			snprintf(cfg->cert_path, sizeof cfg->cert_path, "%s", v);
		} else if (!strcmp(a, "--key")) {
			NEED();
			snprintf(cfg->key_path, sizeof cfg->key_path, "%s", v);
		} else if (!strcmp(a, "--display")) {
			NEED();
			snprintf(cfg->display, sizeof cfg->display, "%s", v);
		} else if (!strcmp(a, "--web-root")) {
			NEED();
			snprintf(cfg->web_root, sizeof cfg->web_root, "%s", v);
		} else if (!strcmp(a, "--width")) {
			NEED();
			cfg->width = atoi(v);
		} else if (!strcmp(a, "--height")) {
			NEED();
			cfg->height = atoi(v);
		} else if (!strcmp(a, "--fps")) {
			NEED();
			cfg->fps = atoi(v);
		} else if (!strcmp(a, "--quality")) {
			NEED();
			cfg->quality = atoi(v);
		} else if (!strcmp(a, "--pulse-monitor")) {
			NEED();
			snprintf(cfg->pulse_monitor, sizeof cfg->pulse_monitor, "%s", v);
		} else if (!strcmp(a, "--mic-sink")) {
			NEED();
			snprintf(cfg->mic_sink, sizeof cfg->mic_sink, "%s", v);
		} else if (!strcmp(a, "--webcam-device")) {
			NEED();
			snprintf(cfg->webcam_device, sizeof cfg->webcam_device, "%s", v);
		} else if (!strcmp(a, "--webcam-width")) {
			NEED();
			cfg->webcam_width = atoi(v);
		} else if (!strcmp(a, "--webcam-height")) {
			NEED();
			cfg->webcam_height = atoi(v);
		} else if (!strcmp(a, "--heartbeat-timeout-ms")) {
			NEED();
			cfg->heartbeat_timeout_ms = atoi(v);
		} else if (!strcmp(a, "--hidden-timeout-ms")) {
			NEED();
			cfg->hidden_timeout_ms = atoi(v);
		} else if (!strcmp(a, "--silent-rms")) {
			NEED();
			cfg->silent_rms = atoi(v);
		} else if (!strcmp(a, "--verbose")) {
			cfg->verbose = true;
		} else {
			bc_log_error("unknown option %s", a);
			return -1;
		}
#undef NEED
	}
	if (cfg->fps < 1)
		cfg->fps = 1;
	if (cfg->fps > 60)
		cfg->fps = 60;
	if (cfg->quality < 40)
		cfg->quality = 40;
	if (cfg->quality > 95)
		cfg->quality = 95;
	if (cfg->webcam_width < 2)
		cfg->webcam_width = 2;
	if (cfg->webcam_height < 2)
		cfg->webcam_height = 2;
	if (cfg->webcam_width > 3840)
		cfg->webcam_width = 3840;
	if (cfg->webcam_height > 2160)
		cfg->webcam_height = 2160;
	if (cfg->port <= 0 || cfg->port > 65535)
		return -1;
	if (!cfg->http_only && (!cfg->cert_path[0] || !cfg->key_path[0])) {
		bc_log_error("HTTPS requires --cert and --key (or pass --http for local testing)");
		return -1;
	}
	return 0;
}

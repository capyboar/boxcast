#include "config.h"
#include "http_server.h"
#include "log.h"
#include "session.h"
#include "util.h"
#include "boxcast.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static bc_session_mgr *g_session;

static void cb_open(bc_http *http, bc_conn *conn, void *user)
{
	(void)http;
	(void)user;
	bc_session_on_ws_open(g_session, conn);
}

static void cb_msg(bc_http *http, bc_conn *conn, const char *data, int len, int opcode, void *user)
{
	(void)http;
	(void)user;
	bc_session_on_ws_msg(g_session, conn, data, len, opcode);
}

static void cb_close(bc_http *http, bc_conn *conn, void *user)
{
	(void)http;
	(void)user;
	bc_session_on_ws_close(g_session, conn);
}

int main(int argc, char **argv)
{
	bc_config cfg;
	bc_http_callbacks cb;
	bc_http *http;
	int rc;

	rc = bc_config_parse(&cfg, argc, argv);
	if (rc != 0)
		return rc < 0 ? 1 : 0;
	bc_log_init(cfg.verbose);
	XInitThreads();
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	memset(&cb, 0, sizeof cb);
	cb.on_ws_open = cb_open;
	cb.on_ws_msg = cb_msg;
	cb.on_ws_close = cb_close;

	http = bc_http_create(&cfg, &cb);
	if (!http)
		return 1;
	g_session = bc_session_create(&cfg, http);
	if (!g_session) {
		bc_http_destroy(http);
		return 1;
	}

	#ifdef WXCAST
	bc_log_info("wxcast %s ready (idle, no capture until a client connects)", BOXCAST_VERSION);
#else
	bc_log_info("boxcast %s ready (idle, no capture until a client connects)", BOXCAST_VERSION);
#endif
	while (!g_stop) {
		bc_http_poll(http, 200);
		bc_session_flush(g_session);
		bc_session_tick(g_session);
	}

	bc_session_destroy(g_session);
	bc_http_destroy(http);
	return 0;
}

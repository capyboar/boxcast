#ifndef BC_HTTP_SERVER_H
#define BC_HTTP_SERVER_H

#include "boxcast.h"

#include <openssl/ssl.h>
#include <stdbool.h>

typedef struct bc_http bc_http;
typedef struct bc_conn bc_conn;

typedef void (*bc_ws_open_fn)(bc_http *http, bc_conn *conn, void *user);
typedef void (*bc_ws_msg_fn)(bc_http *http, bc_conn *conn, const char *data, int len, int opcode, void *user);
typedef void (*bc_ws_close_fn)(bc_http *http, bc_conn *conn, void *user);

typedef struct bc_http_callbacks {
	bc_ws_open_fn on_ws_open;
	bc_ws_msg_fn on_ws_msg;
	bc_ws_close_fn on_ws_close;
	void *user;
} bc_http_callbacks;

bc_http *bc_http_create(const bc_config *cfg, const bc_http_callbacks *cb);
void bc_http_destroy(bc_http *http);
int bc_http_fd(const bc_http *http);
int bc_http_poll(bc_http *http, int timeout_ms);
int bc_http_ws_send(bc_conn *conn, const char *data, int len);
int bc_http_ws_send_bin(bc_conn *conn, const char *data, int len);
void bc_http_ws_close(bc_conn *conn);
int bc_http_wakeup_fd(const bc_http *http);
void bc_http_wakeup(bc_http *http);
SSL_CTX *bc_http_ssl_ctx(bc_http *http);

#endif

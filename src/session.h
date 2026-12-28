#ifndef BC_SESSION_H
#define BC_SESSION_H

#include "http_server.h"
#include "boxcast.h"

typedef struct bc_session_mgr bc_session_mgr;

bc_session_mgr *bc_session_create(const bc_config *cfg, bc_http *http);
void bc_session_destroy(bc_session_mgr *s);
void bc_session_on_ws_open(bc_session_mgr *s, bc_conn *conn);
void bc_session_on_ws_msg(bc_session_mgr *s, bc_conn *conn, const char *data, int len, int opcode);
void bc_session_on_ws_close(bc_session_mgr *s, bc_conn *conn);
void bc_session_tick(bc_session_mgr *s);
void bc_session_flush(bc_session_mgr *s);

#endif

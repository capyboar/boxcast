#include "http_server.h"
#include "log.h"
#include "util.h"
#include "web_assets.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define BC_MAX_CONNS 32
#define BC_READ_CAP (BC_MAX_WS_BIN + 8192)
#define BC_WRITE_CAP (4 * 1024 * 1024)

typedef enum { CONN_FREE = 0, CONN_HTTP, CONN_WS } conn_state;

struct bc_conn {
	int fd;
	SSL *ssl;
	conn_state state;
	bool handshake_done;
	bool closing;
	char *rbuf;
	int rlen;
	int rcap;
	char *wbuf;
	int wlen;
	int wcap;
	int woff;
};

struct bc_http {
	bc_config cfg;
	bc_http_callbacks cb;
	int listen_fd;
	int wake_pipe[2];
	SSL_CTX *ssl_ctx;
	bc_conn conns[BC_MAX_CONNS];
};

static int conn_read(bc_conn *c, void *buf, int n)
{
	if (c->ssl)
		return SSL_read(c->ssl, buf, n);
	return (int)read(c->fd, buf, (size_t)n);
}

static int conn_write(bc_conn *c, const void *buf, int n)
{
	if (c->ssl)
		return SSL_write(c->ssl, buf, n);
	return (int)write(c->fd, buf, (size_t)n);
}

static void conn_close_fd(bc_conn *c)
{
	if (c->ssl) {
		SSL_shutdown(c->ssl);
		SSL_free(c->ssl);
		c->ssl = NULL;
	}
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
}

static void conn_reset(bc_conn *c)
{
	conn_close_fd(c);
	free(c->rbuf);
	free(c->wbuf);
	memset(c, 0, sizeof *c);
	c->fd = -1;
}

static int buf_reserve(char **buf, int *cap, int need)
{
	char *nbuf;
	int ncap;
	if (need <= *cap)
		return 0;
	ncap = *cap ? *cap : 4096;
	while (ncap < need)
		ncap *= 2;
	nbuf = realloc(*buf, (size_t)ncap);
	if (!nbuf)
		return -1;
	*buf = nbuf;
	*cap = ncap;
	return 0;
}

static int queue_write(bc_conn *c, const void *data, int len)
{
	if (len <= 0)
		return 0;
	if (c->wlen + len > BC_WRITE_CAP)
		return -1;
	if (buf_reserve(&c->wbuf, &c->wcap, c->wlen + len) < 0)
		return -1;
	memcpy(c->wbuf + c->wlen, data, (size_t)len);
	c->wlen += len;
	return 0;
}

static int flush_write(bc_conn *c)
{
	while (c->woff < c->wlen) {
		int n = conn_write(c, c->wbuf + c->woff, c->wlen - c->woff);
		if (n > 0) {
			c->woff += n;
			continue;
		}
		if (c->ssl) {
			int err = SSL_get_error(c->ssl, n);
			if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
				return 0;
		} else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			return 0;
		}
		return -1;
	}
	c->wlen = 0;
	c->woff = 0;
	return 0;
}

static int send_http(bc_conn *c, int code, const char *status, const char *mime,
		     const void *body, int body_len, const char *extra)
{
	char hdr[1024];
	int n = snprintf(hdr, sizeof hdr,
			 "HTTP/1.1 %d %s\r\n"
			 "Content-Type: %s\r\n"
			 "Content-Length: %d\r\n"
			 "Cache-Control: no-cache\r\n"
			 "Connection: close\r\n"
			 "X-Content-Type-Options: nosniff\r\n"
			 "%s"
			 "\r\n",
			 code, status, mime, body_len, extra ? extra : "");
	if (n < 0 || n >= (int)sizeof hdr)
		return -1;
	if (queue_write(c, hdr, n) < 0)
		return -1;
	if (body_len > 0 && queue_write(c, body, body_len) < 0)
		return -1;
	c->closing = true;
	return 0;
}

static int load_file(const char *root, const char *url, unsigned char **out, int *out_len,
		     const char **mime)
{
	char path[1024];
	FILE *fp;
	long sz;
	unsigned char *buf;
	const char *rel = url;
	if (!bc_path_safe(url))
		return -1;
	if (!strcmp(url, "/"))
		rel = "/index.html";
	if (snprintf(path, sizeof path, "%s%s", root, rel) >= (int)sizeof path)
		return -1;
	fp = fopen(path, "rb");
	if (!fp)
		return -1;
	if (fseek(fp, 0, SEEK_END) != 0) {
		fclose(fp);
		return -1;
	}
	sz = ftell(fp);
	if (sz < 0 || sz > 8 * 1024 * 1024) {
		fclose(fp);
		return -1;
	}
	rewind(fp);
	buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(fp);
		return -1;
	}
	if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
		free(buf);
		fclose(fp);
		return -1;
	}
	fclose(fp);
	*out = buf;
	*out_len = (int)sz;
	*mime = bc_mime_for(rel);
	return 0;
}

static void handle_http_request(bc_http *http, bc_conn *c)
{
	char *req = c->rbuf;
	char method[16], url[512], version[16];
	char *hdr_end;
	char *line;
	char ws_key[128] = {0};
	int is_upgrade = 0;
	unsigned char *file_buf = NULL;
	int file_len = 0;
	const char *mime = "text/plain";

	hdr_end = strstr(req, "\r\n\r\n");
	if (!hdr_end)
		return;
	if (sscanf(req, "%15s %511s %15s", method, url, version) != 3) {
		send_http(c, 400, "Bad Request", "text/plain", "bad request", 11, NULL);
		c->rlen = 0;
		return;
	}
	{
		char *q = strchr(url, '?');
		if (q)
			*q = '\0';
	}

	line = strstr(req, "\r\n");
	while (line && line < hdr_end) {
		char *next = strstr(line + 2, "\r\n");
		char *colon;
		line += 2;
		if (line >= hdr_end)
			break;
		colon = strchr(line, ':');
		if (colon && colon < hdr_end) {
			*colon = '\0';
			if (!strcasecmp(line, "Upgrade") && strstr(colon + 1, "websocket"))
				is_upgrade = 1;
			if (!strcasecmp(line, "Sec-WebSocket-Key")) {
				const char *v = colon + 1;
				while (*v == ' ')
					v++;
				snprintf(ws_key, sizeof ws_key, "%s", v);
				{
					char *cr = strchr(ws_key, '\r');
					if (cr)
						*cr = '\0';
				}
			}
			*colon = ':';
		}
		line = next;
	}

	if (is_upgrade && !strcmp(url, "/ws")) {
		char accept[64];
		char resp[512];
		int n;
		if (!ws_key[0] || bc_ws_accept_key(ws_key, accept, sizeof accept) < 0) {
			send_http(c, 400, "Bad Request", "text/plain", "bad ws", 6, NULL);
			c->rlen = 0;
			return;
		}
		n = snprintf(resp, sizeof resp,
			     "HTTP/1.1 101 Switching Protocols\r\n"
			     "Upgrade: websocket\r\n"
			     "Connection: Upgrade\r\n"
			     "Sec-WebSocket-Accept: %s\r\n"
			     "\r\n",
			     accept);
		queue_write(c, resp, n);
		c->state = CONN_WS;
		c->rlen = 0;
		{
			int one = 1;
			setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		}
		if (http->cb.on_ws_open)
			http->cb.on_ws_open(http, c, http->cb.user);
		return;
	}

	if (strcmp(method, "GET") && strcmp(method, "HEAD")) {
		send_http(c, 405, "Method Not Allowed", "text/plain", "method", 6, NULL);
		c->rlen = 0;
		return;
	}

	if (http->cfg.web_root[0]) {
		if (load_file(http->cfg.web_root, url, &file_buf, &file_len, &mime) == 0) {
			send_http(c, 200, "OK", mime, file_buf, file_len, NULL);
			free(file_buf);
			c->rlen = 0;
			return;
		}
	} else {
		const bc_asset *a = bc_asset_find(url);
		if (a) {
			send_http(c, 200, "OK", a->mime, a->data, (int)a->len, NULL);
			c->rlen = 0;
			return;
		}
	}
	send_http(c, 404, "Not Found", "text/plain", "not found", 9, NULL);
	c->rlen = 0;
}

static int ws_send_frame(bc_conn *c, int opcode, const char *data, int len)
{
	unsigned char hdr[14];
	int hlen = 2;
	hdr[0] = (unsigned char)(0x80 | (opcode & 0x0f));
	if (len < 126) {
		hdr[1] = (unsigned char)len;
	} else if (len < 65536) {
		hdr[1] = 126;
		hdr[2] = (unsigned char)((len >> 8) & 0xff);
		hdr[3] = (unsigned char)(len & 0xff);
		hlen = 4;
	} else {
		hdr[1] = 127;
		memset(hdr + 2, 0, 4);
		hdr[6] = (unsigned char)((len >> 24) & 0xff);
		hdr[7] = (unsigned char)((len >> 16) & 0xff);
		hdr[8] = (unsigned char)((len >> 8) & 0xff);
		hdr[9] = (unsigned char)(len & 0xff);
		hlen = 10;
	}
	if (queue_write(c, hdr, hlen) < 0)
		return -1;
	if (len > 0 && queue_write(c, data, len) < 0)
		return -1;
	return 0;
}

static void handle_ws_frames(bc_http *http, bc_conn *c)
{
	while (c->rlen >= 2) {
		unsigned char *p = (unsigned char *)c->rbuf;
		int opcode = p[0] & 0x0f;
		int masked = p[1] & 0x80;
		uint64_t plen = p[1] & 0x7f;
		int hlen = 2;
		unsigned char mask[4] = {0};
		int i;
		if (plen == 126) {
			if (c->rlen < 4)
				return;
			plen = ((uint64_t)p[2] << 8) | p[3];
			hlen = 4;
		} else if (plen == 127) {
			if (c->rlen < 10)
				return;
			plen = 0;
			for (i = 0; i < 8; i++)
				plen = (plen << 8) | p[2 + i];
			hlen = 10;
		}
		if (!masked) {
			c->closing = true;
			return;
		}
		if (c->rlen < hlen + 4)
			return;
		memcpy(mask, p + hlen, 4);
		hlen += 4;
		if ((opcode == 0x1 && plen > BC_MAX_JSON) ||
		    (opcode == 0x2 && plen > BC_MAX_WS_BIN) ||
		    (opcode != 0x1 && opcode != 0x2 && plen > BC_MAX_JSON)) {
			c->closing = true;
			return;
		}
		if (c->rlen < hlen + (int)plen)
			return;
		for (i = 0; i < (int)plen; i++)
			p[hlen + i] ^= mask[i % 4];
		if (opcode == 0x8) {
			ws_send_frame(c, 0x8, (char *)p + hlen, (int)plen);
			c->closing = true;
		} else if (opcode == 0x9) {
			ws_send_frame(c, 0xA, (char *)p + hlen, (int)plen);
		} else if (opcode == 0x1 || opcode == 0x2) {
			if (http->cb.on_ws_msg)
				http->cb.on_ws_msg(http, c, (char *)p + hlen, (int)plen,
						   opcode, http->cb.user);
		}
		memmove(c->rbuf, c->rbuf + hlen + (int)plen,
			(size_t)(c->rlen - hlen - (int)plen));
		c->rlen -= hlen + (int)plen;
		if (c->closing)
			return;
	}
}

static bc_conn *alloc_conn(bc_http *http)
{
	int i;
	for (i = 0; i < BC_MAX_CONNS; i++) {
		if (http->conns[i].state == CONN_FREE && http->conns[i].fd < 0)
			return &http->conns[i];
	}
	return NULL;
}

static void drop_conn(bc_http *http, bc_conn *c)
{
	if (c->state == CONN_WS && http->cb.on_ws_close)
		http->cb.on_ws_close(http, c, http->cb.user);
	conn_reset(c);
}

static int tls_handshake(bc_http *http, bc_conn *c)
{
	int rc;
	if (!http->ssl_ctx)
		return 0;
	if (!c->ssl) {
		c->ssl = SSL_new(http->ssl_ctx);
		if (!c->ssl)
			return -1;
		SSL_set_fd(c->ssl, c->fd);
		SSL_set_accept_state(c->ssl);
	}
	rc = SSL_accept(c->ssl);
	if (rc == 1) {
		c->handshake_done = true;
		return 0;
	}
	{
		int err = SSL_get_error(c->ssl, rc);
		if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
			return 1;
	}
	return -1;
}

bc_http *bc_http_create(const bc_config *cfg, const bc_http_callbacks *cb)
{
	bc_http *http = calloc(1, sizeof *http);
	struct sockaddr_in addr;
	int yes = 1;
	int i;
	if (!http)
		return NULL;
	http->cfg = *cfg;
	http->cb = *cb;
	http->listen_fd = -1;
	http->wake_pipe[0] = http->wake_pipe[1] = -1;
	for (i = 0; i < BC_MAX_CONNS; i++)
		http->conns[i].fd = -1;

	if (!cfg->http_only) {
		http->ssl_ctx = SSL_CTX_new(TLS_server_method());
		if (!http->ssl_ctx) {
			bc_log_error("SSL_CTX_new failed");
			free(http);
			return NULL;
		}
		SSL_CTX_set_min_proto_version(http->ssl_ctx, TLS1_2_VERSION);
		if (SSL_CTX_use_certificate_file(http->ssl_ctx, cfg->cert_path, SSL_FILETYPE_PEM) != 1 ||
		    SSL_CTX_use_PrivateKey_file(http->ssl_ctx, cfg->key_path, SSL_FILETYPE_PEM) != 1) {
			bc_log_error("failed to load TLS cert/key");
			SSL_CTX_free(http->ssl_ctx);
			free(http);
			return NULL;
		}
	}

	http->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (http->listen_fd < 0)
		goto fail;
	setsockopt(http->listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
	memset(&addr, 0, sizeof addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)cfg->port);
	if (inet_pton(AF_INET, cfg->bind_addr, &addr.sin_addr) != 1)
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(http->listen_fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
		bc_log_error("bind %s:%d failed: %s", cfg->bind_addr, cfg->port, strerror(errno));
		goto fail;
	}
	if (listen(http->listen_fd, 16) < 0)
		goto fail;
	bc_set_nonblock(http->listen_fd);
	if (pipe(http->wake_pipe) < 0)
		goto fail;
	bc_set_nonblock(http->wake_pipe[0]);
	bc_set_nonblock(http->wake_pipe[1]);
	bc_log_info("listening on %s://%s:%d", cfg->http_only ? "http" : "https",
		    cfg->bind_addr, cfg->port);
	return http;
fail:
	bc_http_destroy(http);
	return NULL;
}

void bc_http_destroy(bc_http *http)
{
	int i;
	if (!http)
		return;
	for (i = 0; i < BC_MAX_CONNS; i++) {
		if (http->conns[i].fd >= 0)
			conn_reset(&http->conns[i]);
	}
	if (http->listen_fd >= 0)
		close(http->listen_fd);
	if (http->wake_pipe[0] >= 0)
		close(http->wake_pipe[0]);
	if (http->wake_pipe[1] >= 0)
		close(http->wake_pipe[1]);
	if (http->ssl_ctx)
		SSL_CTX_free(http->ssl_ctx);
	free(http);
}

int bc_http_fd(const bc_http *http)
{
	return http->listen_fd;
}

int bc_http_wakeup_fd(const bc_http *http)
{
	return http->wake_pipe[0];
}

void bc_http_wakeup(bc_http *http)
{
	char b = 1;
	if (http && http->wake_pipe[1] >= 0) {
		ssize_t n = write(http->wake_pipe[1], &b, 1);
		(void)n;
	}
}

SSL_CTX *bc_http_ssl_ctx(bc_http *http)
{
	return http ? http->ssl_ctx : NULL;
}

int bc_http_ws_send(bc_conn *conn, const char *data, int len)
{
	if (!conn || conn->state != CONN_WS || conn->closing)
		return -1;
	return ws_send_frame(conn, 0x1, data, len);
}

int bc_http_ws_send_bin(bc_conn *conn, const char *data, int len)
{
	if (!conn || conn->state != CONN_WS || conn->closing)
		return -1;
	return ws_send_frame(conn, 0x2, data, len);
}

void bc_http_ws_close(bc_conn *conn)
{
	if (!conn)
		return;
	if (conn->state == CONN_WS)
		ws_send_frame(conn, 0x8, "", 0);
	conn->closing = true;
}

int bc_http_poll(bc_http *http, int timeout_ms)
{
	struct pollfd pfds[BC_MAX_CONNS + 2];
	bc_conn *map[BC_MAX_CONNS + 2];
	int n = 0;
	int i, rc;

	pfds[n].fd = http->listen_fd;
	pfds[n].events = POLLIN;
	map[n] = NULL;
	n++;
	pfds[n].fd = http->wake_pipe[0];
	pfds[n].events = POLLIN;
	map[n] = NULL;
	n++;

	for (i = 0; i < BC_MAX_CONNS; i++) {
		bc_conn *c = &http->conns[i];
		if (c->fd < 0)
			continue;
		pfds[n].fd = c->fd;
		pfds[n].events = POLLIN;
		if (c->wlen > c->woff)
			pfds[n].events |= POLLOUT;
		map[n] = c;
		n++;
	}

	rc = poll(pfds, (nfds_t)n, timeout_ms);
	if (rc < 0 && errno != EINTR)
		return -1;

	if (pfds[1].revents & POLLIN) {
		char tmp[64];
		while (read(http->wake_pipe[0], tmp, sizeof tmp) > 0) {
		}
	}

	if (pfds[0].revents & POLLIN) {
		for (;;) {
			int fd = accept(http->listen_fd, NULL, NULL);
			bc_conn *c;
			if (fd < 0)
				break;
			c = alloc_conn(http);
			if (!c) {
				close(fd);
				continue;
			}
			memset(c, 0, sizeof *c);
			c->fd = fd;
			c->state = CONN_HTTP;
			bc_set_nonblock(fd);
			{
				int one = 1;
				setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
			}
			if (!http->ssl_ctx)
				c->handshake_done = true;
		}
	}

	for (i = 2; i < n; i++) {
		bc_conn *c = map[i];
		short rev;
		if (!c || c->fd < 0)
			continue;
		rev = pfds[i].revents;
		if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
			drop_conn(http, c);
			continue;
		}
		if (!c->handshake_done) {
			int hs = tls_handshake(http, c);
			if (hs < 0) {
				drop_conn(http, c);
				continue;
			}
			if (hs > 0)
				continue;
		}
		if (rev & POLLOUT || c->wlen > c->woff) {
			if (flush_write(c) < 0) {
				drop_conn(http, c);
				continue;
			}
		}
		if (rev & POLLIN || (c->ssl && SSL_pending(c->ssl))) {
			for (;;) {
				int space;
				int got;
				if (c->rlen + 4096 > BC_READ_CAP) {
					drop_conn(http, c);
					break;
				}
				if (buf_reserve(&c->rbuf, &c->rcap, c->rlen + 4096) < 0) {
					drop_conn(http, c);
					break;
				}
				space = c->rcap - c->rlen;
				got = conn_read(c, c->rbuf + c->rlen, space);
				if (got > 0) {
					c->rlen += got;
					continue;
				}
				if (got == 0) {
					drop_conn(http, c);
					break;
				}
				if (c->ssl) {
					int err = SSL_get_error(c->ssl, got);
					if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
						break;
				} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
					break;
				}
				drop_conn(http, c);
				break;
			}
			if (c->fd < 0)
				continue;
			if (c->state == CONN_HTTP && c->rbuf) {
				c->rbuf[c->rlen < c->rcap ? c->rlen : c->rcap - 1] = '\0';
				if (c->rlen < c->rcap)
					c->rbuf[c->rlen] = '\0';
				if (strstr(c->rbuf, "\r\n\r\n"))
					handle_http_request(http, c);
			} else if (c->state == CONN_WS) {
				handle_ws_frames(http, c);
			}
		}
		if (c->fd >= 0 && c->wlen > c->woff)
			flush_write(c);
		if (c->fd >= 0 && c->closing && c->wlen == c->woff)
			drop_conn(http, c);
	}
	return 0;
}

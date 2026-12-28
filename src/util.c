#include "util.h"

#include <ctype.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int64_t bc_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void bc_sleep_ms(int ms)
{
	struct timespec ts;
	if (ms < 0)
		ms = 0;
	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (long)(ms % 1000) * 1000000L;
	nanosleep(&ts, NULL);
}

int bc_set_nonblock(int fd)
{
	int fl = fcntl(fd, F_GETFL, 0);
	if (fl < 0)
		return -1;
	return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

char *bc_strdup(const char *s)
{
	size_t n;
	char *d;
	if (!s)
		return NULL;
	n = strlen(s) + 1;
	d = malloc(n);
	if (d)
		memcpy(d, s, n);
	return d;
}

int bc_b64_encode(const unsigned char *in, int in_len, char *out, int out_cap)
{
	int n = EVP_EncodeBlock((unsigned char *)out, in, in_len);
	if (n < 0 || n + 1 > out_cap)
		return -1;
	out[n] = '\0';
	return n;
}

void bc_sha1(const unsigned char *in, size_t n, unsigned char out[20])
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int len = 20;
	if (!ctx)
		return;
	EVP_DigestInit_ex(ctx, EVP_sha1(), NULL);
	EVP_DigestUpdate(ctx, in, n);
	EVP_DigestFinal_ex(ctx, out, &len);
	EVP_MD_CTX_free(ctx);
}

int bc_ws_accept_key(const char *client_key, char *out, int out_cap)
{
	char buf[256];
	unsigned char hash[20];
	int n = snprintf(buf, sizeof buf, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
			 client_key);
	if (n < 0 || (size_t)n >= sizeof buf)
		return -1;
	bc_sha1((unsigned char *)buf, (size_t)n, hash);
	return bc_b64_encode(hash, 20, out, out_cap);
}

const char *bc_mime_for(const char *path)
{
	const char *dot = strrchr(path, '.');
	if (!dot)
		return "application/octet-stream";
	if (!strcmp(dot, ".html"))
		return "text/html; charset=utf-8";
	if (!strcmp(dot, ".js"))
		return "application/javascript; charset=utf-8";
	if (!strcmp(dot, ".css"))
		return "text/css; charset=utf-8";
	if (!strcmp(dot, ".json") || !strcmp(dot, ".webmanifest"))
		return "application/manifest+json";
	if (!strcmp(dot, ".svg"))
		return "image/svg+xml";
	if (!strcmp(dot, ".png"))
		return "image/png";
	if (!strcmp(dot, ".ico"))
		return "image/x-icon";
	if (!strcmp(dot, ".txt"))
		return "text/plain; charset=utf-8";
	return "application/octet-stream";
}

bool bc_path_safe(const char *path)
{
	if (!path || path[0] != '/')
		return false;
	if (strstr(path, ".."))
		return false;
	return true;
}

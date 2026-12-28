#ifndef BC_UTIL_H
#define BC_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

int64_t bc_now_ms(void);
void bc_sleep_ms(int ms);
int bc_set_nonblock(int fd);
char *bc_strdup(const char *s);
int bc_b64_encode(const unsigned char *in, int in_len, char *out, int out_cap);
void bc_sha1(const unsigned char *in, size_t n, unsigned char out[20]);
int bc_ws_accept_key(const char *client_key, char *out, int out_cap);
const char *bc_mime_for(const char *path);
bool bc_path_safe(const char *path);

#endif

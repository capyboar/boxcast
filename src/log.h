#ifndef BC_LOG_H
#define BC_LOG_H

#include <stdbool.h>

void bc_log_init(bool verbose);
void bc_log_info(const char *fmt, ...);
void bc_log_warn(const char *fmt, ...);
void bc_log_error(const char *fmt, ...);
void bc_log_debug(const char *fmt, ...);

#endif

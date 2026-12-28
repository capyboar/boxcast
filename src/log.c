#include "log.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>

static bool g_verbose;

static void stamp(char *buf, size_t n)
{
	struct timespec ts;
	struct tm tm;
	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	snprintf(buf, n, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec,
		 (int)(ts.tv_nsec / 1000000));
}

static void vlog(const char *level, const char *fmt, va_list ap)
{
	char t[32];
	stamp(t, sizeof t);
	fprintf(stderr, "%s [%s] ", t, level);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
}

void bc_log_init(bool verbose)
{
	g_verbose = verbose;
}

void bc_log_info(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vlog("info", fmt, ap);
	va_end(ap);
}

void bc_log_warn(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vlog("warn", fmt, ap);
	va_end(ap);
}

void bc_log_error(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vlog("error", fmt, ap);
	va_end(ap);
}

void bc_log_debug(const char *fmt, ...)
{
	va_list ap;
	if (!g_verbose)
		return;
	va_start(ap, fmt);
	vlog("debug", fmt, ap);
	va_end(ap);
}

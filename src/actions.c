#include "actions.h"
#include "log.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

void wx_action_spawn(const char *name, const char *display)
{
	const char *path;
	pid_t pid;
	int status;

	if (!name) {
		bc_log_warn("ignored unknown action");
		return;
	}
	if (!strcmp(name, "focus"))
		path = "/usr/local/bin/wx-focus-wechat";
	else if (!strcmp(name, "browser"))
		path = "/usr/local/bin/wx-incognito-browser";
	else if (!strcmp(name, "tile"))
		path = "/usr/local/bin/wx-tile-windows";
	else {
		bc_log_warn("ignored unknown action");
		return;
	}
	if (access(path, X_OK) != 0) {
		bc_log_warn("action helper missing: %s", path);
		return;
	}
	pid = fork();
	if (pid < 0) {
		bc_log_warn("action fork failed: %s", strerror(errno));
		return;
	}
	if (pid == 0) {
		pid_t child = fork();
		if (child < 0)
			_exit(127);
		if (child == 0) {
			setsid();
			if (display && display[0])
				setenv("DISPLAY", display, 1);
			execl(path, path, (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	bc_log_info("action %s spawned", name);
}

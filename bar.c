/*
 * bar.c - status line handling functions
 * Copyright (C) 2014-2019  Vivien Didelot
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bar.h"
#include "block.h"
#include "config.h"
#include "json.h"
#include "line.h"
#include "log.h"
#include "map.h"
#include "sched.h"
#include "sys.h"
#include "term.h"
#include "xres.h"

static void bar_read(struct bar *bar)
{
	int err;

	err = i3bar_click(bar);
	if (err)
		bar_error(bar, "failed to read bar");
}

static void bar_print(struct bar *bar)
{
	int err;

	err = i3bar_print(bar);
	if (err)
		fatal("failed to print bar!");
}

static int bar_start(struct bar *bar)
{
	int err;

	err = i3bar_start(bar);
	if (err)
		return err;

	debug("bar started");

	return 0;
}

static void bar_stop(struct bar *bar)
{
	i3bar_stop(bar);

	debug("bar stopped");
}

static void bar_poll_timed(struct bar *bar)
{
	struct block *block = bar->blocks;

	while (block) {
		/* spawn unless it is only meant for click or signal */
		if (block->interval != 0) {
			if (block->interval == INTERVAL_REPEAT)
				block_restart(block);
			else
				block_spawn(block);
			block_touch(block);
		}

		block = block->next;
	}
}

static void bar_poll_expired(struct bar *bar)
{
	struct block *block = bar->blocks;

	while (block) {
		if (block->interval > 0) {
			const unsigned long next_update = block->timestamp + block->interval;
			unsigned long now;
			int err;

			err = sys_gettime(&now);
			if (err)
				return;

			if (((long) (next_update - now)) <= 0) {
				block_debug(block, "expired");
				block_spawn(block);
				block_touch(block);
			}
		}

		block = block->next;
	}
}

static void bar_poll_signaled(struct bar *bar, int sig)
{
	struct block *block = bar->blocks;

	while (block) {
		if (block->signal == sig) {
			block_debug(block, "signaled");
			block_spawn(block);
			block_touch(block);
		}

		block = block->next;
	}
}

static void bar_poll_exited(struct bar *bar)
{
	struct block *block;
	pid_t pid;
	int err;

	for (;;) {
		err = sys_waitid(&pid);
		if (err)
			break;

		/* Find the dead process */
		block = bar->blocks;
		while (block) {
			if (block->pid == pid)
				break;

			block = block->next;
		}

		if (block) {
			block_debug(block, "exited");
			block_reap(block);
			if (block->interval == INTERVAL_PERSIST) {
				block_debug(block, "unexpected exit?");
				block_read(block);
			} else {
				block_update(block);
			}
			block_close(block);
			if (block->interval == INTERVAL_REPEAT)
				block_respawn(block);
		} else {
			error("unknown child process %d", pid);
			err = sys_waitpid(pid, NULL);
			if (err)
				break;
		}
	}
}

/* Start the repeated blocks whose deferred start is due */
static void bar_poll_deferred(struct bar *bar)
{
	struct block *block = bar->blocks;
	unsigned long long now;
	int err;

	err = sys_gettime_ms(&now);
	if (err)
		return;

	while (block) {
		if (block->deferred && block->deferred <= now) {
			block_debug(block, "deferred start");
			block->deferred = 0;
			block_restart(block);
		}

		block = block->next;
	}
}

/* Milliseconds until the next deferred start, or -1 if there is none */
static long bar_poll_timeout(struct bar *bar)
{
	struct block *block = bar->blocks;
	unsigned long long now, next = 0;
	int err;

	while (block) {
		if (block->deferred && (!next || block->deferred < next))
			next = block->deferred;

		block = block->next;
	}

	if (!next)
		return -1;

	err = sys_gettime_ms(&now);
	if (err || next <= now)
		return 0;

	/* Wake up early on a 32-bit long, the timeout is computed again */
	if (next - now > LONG_MAX)
		return LONG_MAX;

	return next - now;
}

static void bar_poll_readable(struct bar *bar, const int fd)
{
	struct block *block = bar->blocks;

	while (block) {
		if (block->pid > 0 && block->out[0] == fd) {
			block_debug(block, "readable");
			if (block_read(block) != -EAGAIN)
				bar_print(bar);
			break;
		}

		block = block->next;
	}
}

/* The kernel falls back to SIGIO when real-time signals cannot be queued */
static void bar_poll_outputs(struct bar *bar)
{
	struct block *block = bar->blocks;
	bool updated = false;

	while (block) {
		if (block->pid > 0 && block_read(block) != -EAGAIN)
			updated = true;

		block = block->next;
	}

	if (updated)
		bar_print(bar);
}

static int gcd(int a, int b)
{
	while (b != 0)
		a %= b, a ^= b, b ^= a, a ^= b;

	return a;
}

/* The maximum sleep time is actually the GCD between all positive block intervals */
static unsigned long bar_sleeptime(struct bar *bar)
{
	struct block *block = bar->blocks;
	unsigned long sleeptime = 0;

	while (block) {
		if (block->interval > 0) {
			if (sleeptime > 0)
				sleeptime = gcd(sleeptime, block->interval);
			else
				sleeptime = block->interval;
		}

		block = block->next;
	}

	return sleeptime;
}

static int bar_setup_blocks(struct block *block)
{
	int err;

	while (block) {
		err = block_setup(block);
		if (err)
			return err;

		block = block->next;
	}

	return 0;
}

/* Block the signals waited for, before the bar announces itself */
static int bar_sigsetup(struct bar *bar)
{
	sigset_t *set = &bar->sigset;
	int sig;
	int err;

	err = sys_sigemptyset(set);
	if (err)
		return err;

	/* Control signals */
	err = sys_sigaddset(set, SIGTERM);
	if (err)
		return err;

	err = sys_sigaddset(set, SIGINT);
	if (err)
		return err;

	/* Configuration reload */
	err = sys_sigaddset(set, SIGHUP);
	if (err)
		return err;

	/* Timer signal */
	err = sys_sigaddset(set, SIGALRM);
	if (err)
		return err;

	/* Block updates (forks) */
	err = sys_sigaddset(set, SIGCHLD);
	if (err)
		return err;

	/* Deprecated signals */
	err = sys_sigaddset(set, SIGUSR1);
	if (err)
		return err;

	err = sys_sigaddset(set, SIGUSR2);
	if (err)
		return err;

	/* Click signal */
	err = sys_sigaddset(set, SIGIO);
	if (err)
		return err;

	/* I/O Possible signal for block outputs */
	err = sys_sigaddset(set, SIGRTMIN);
	if (err)
		return err;

	/* Real-time signals for blocks */
	for (sig = SIGRTMIN + 1; sig <= SIGRTMAX; sig++) {
		err = sys_sigaddset(set, sig);
		if (err)
			return err;
	}

	/* Block signals for which we are interested in waiting */
	err = sys_sigsetmask(set);
	if (err)
		return err;

	return 0;
}

static int bar_setup(struct bar *bar)
{
	unsigned long sleeptime;
	int err;

	err = bar_setup_blocks(bar->blocks);
	if (err)
		return err;

	sleeptime = bar_sleeptime(bar);
	bar->sleeptime = sleeptime;

	if (sleeptime) {
		err = sys_setitimer(sleeptime);
		if (err)
			return err;
	}

	err = sys_cloexec(STDIN_FILENO);
	if (err)
		return err;

	/* Setup event I/O for stdin (clicks) */
	err = sys_async(STDIN_FILENO, SIGIO);
	if (err)
		return err;

	debug("bar set up");

	return 0;
}

static void bar_teardown(struct bar *bar)
{
	struct block *block = bar->blocks;
	int err;

	/* Disable event I/O for blocks (running commands) */
	while (block) {
		if (block->pid > 0) {
			err = sys_async(block->out[0], 0);
			if (err)
				block_error(block, "failed to disable event I/O");
		}

		block = block->next;
	}

	/* Disable event I/O for the X resources of a late display */
	if (bar->xres_fd >= 0) {
		err = sys_async(bar->xres_fd, 0);
		if (err)
			error("failed to disable event I/O for Xresources");
	}

	/* Disable event I/O for stdin (clicks) */
	err = sys_async(STDIN_FILENO, 0);
	if (err)
		error("failed to disable event I/O on stdin");

	/*
	 * Unblock signals (so subsequent syscall can be interrupted)
	 * and wait for child processes termination.
	 */
	err = sys_sigunblock(&bar->sigset);
	if (err)
		error("failed to unblock signals");

	err = sys_waitanychild();
	if (err)
		error("failed to wait for any child");

	debug("bar tear down");
}

/* Resolve the properties set from X resources again, with a late display */
static void bar_adopt(struct bar *bar)
{
	struct block *block = bar->blocks;
	unsigned long sleeptime;
	int err;

	if (!xres_update())
		return;

	while (block) {
		err = block_adopt(block);
		if (err)
			block_error(block, "failed to apply Xresources");

		block = block->next;
	}

	sleeptime = bar_sleeptime(bar);
	if (sleeptime != bar->sleeptime) {
		err = sys_setitimer(sleeptime);
		if (!err)
			bar->sleeptime = sleeptime;
	}

	bar_print(bar);
}

static int bar_load(struct bar *bar);

/* Stop and free the configured blocks; the first block belongs to the bar */
static void bar_unload(struct bar *bar)
{
	struct block *block = bar->blocks->next;
	struct block *next;

	while (block) {
		next = block->next;
		block_stop(block);
		block_destroy(block);
		block = next;
	}

	bar->blocks->next = NULL;
}

static void bar_reload(struct bar *bar)
{
	struct block *status = bar->blocks;
	unsigned long sleeptime;
	int err;

	debug("reloading configuration");

	bar_unload(bar);

	/* Drop I/O notifications queued for the closed blocks */
	err = sys_sigflush(SIGRTMIN);
	if (err)
		error("failed to discard pending I/O signals");

	/* Clear a previous message, such as a configuration error */
	map_clear(status->config);
	err = block_reset(status);
	if (err)
		error("failed to reset the bar");
	status->tainted = false;
	free(bar->skipped);
	bar->skipped = NULL;

	/* A load error is reported by bar_load() */
	err = bar_load(bar);
	if (!err) {
		err = bar_setup_blocks(status->next);
		if (err)
			bar_fatal(bar, "Failed to load configuration");
	}

	/* Show the error alone, without the blocks read before it */
	if (err)
		bar_unload(bar);

	/* Also disarm the timer when no block has a positive interval */
	sleeptime = bar_sleeptime(bar);
	if (sys_setitimer(sleeptime))
		error("failed to set the timer");
	else
		bar->sleeptime = sleeptime;

	/* X resources announced meanwhile, their notification was dropped above */
	if (bar->xres_fd >= 0)
		bar_adopt(bar);

	bar_print(bar);

	if (!err)
		bar_poll_timed(bar);
}

static int bar_poll(struct bar *bar)
{
	int sig, fd;
	int err;

	err = bar_setup(bar);
	if (err)
		return err;

	/* Keep looking for a display, if none was usable at startup */
	bar->xres_fd = xres_watch();
	if (bar->xres_fd >= 0) {
		err = sys_async(bar->xres_fd, SIGRTMIN);
		if (err)
			return err;

		/* Found while the configuration was loading */
		bar_adopt(bar);
	}

	/* Initial display (for static blocks and loading labels) */
	bar_print(bar);

	/* First forks (for commands with an interval) */
	bar_poll_timed(bar);

	while (1) {
		err = sys_sigtimedwait(&bar->sigset, &sig, &fd,
				       bar_poll_timeout(bar));
		if (err) {
			/* Hiding the bar may interrupt this system call */
			if (err == -EINTR)
				continue;

			/* No signal before the next deferred start */
			if (err == -EAGAIN) {
				bar_poll_deferred(bar);
				continue;
			}

			break;
		}

		if (sig == SIGTERM || sig == SIGINT)
			break;

		/* Keep deferred starts on time however busy the bar is */
		bar_poll_deferred(bar);

		if (sig == SIGHUP) {
			bar_reload(bar);
			continue;
		}

		if (sig == SIGALRM) {
			bar_poll_expired(bar);
			continue;
		}

		if (sig == SIGCHLD) {
			bar_poll_exited(bar);
			bar_print(bar);
			continue;
		}

		if (sig == SIGIO) {
			bar_read(bar);
			bar_poll_outputs(bar);
			continue;
		}

		if (sig == SIGRTMIN && fd == bar->xres_fd) {
			bar_adopt(bar);
			continue;
		}

		if (sig == SIGRTMIN) {
			bar_poll_readable(bar, fd);
			continue;
		}

		if (sig > SIGRTMIN && sig <= SIGRTMAX) {
			bar_poll_signaled(bar, sig - SIGRTMIN);
			continue;
		}

		if (sig == SIGUSR1 || sig == SIGUSR2) {
			error("SIGUSR{1,2} are deprecated, ignoring.");
			continue;
		}

		debug("unhandled signal %d", sig);
	}

	bar_teardown(bar);

	return err;
}

static void bar_destroy(struct bar *bar)
{
	struct block *block = bar->blocks;
	struct block *next;

	bar_stop(bar);

	while (block) {
		next = block->next;
		block_destroy(block);
		block = next;
	}

	free(bar->skipped);
	line_clear(&bar->clicks);
	free(bar);
}

static struct bar *bar_create(bool term)
{
	struct bar *bar;
	int err;

	bar = calloc(1, sizeof(struct bar));
	if (!bar)
		return NULL;

	bar->blocks = block_create(bar, NULL, NULL, NULL);
	if (!bar->blocks) {
		bar_destroy(bar);
		return NULL;
	}

	bar->term = term;
	bar->xres_fd = -1;

	err = bar_sigsetup(bar);
	if (err) {
		bar_destroy(bar);
		return NULL;
	}

	err = bar_start(bar);
	if (err) {
		bar_destroy(bar);
		return NULL;
	}

	return bar;
}

static int bar_config_cb(struct map *map, struct map *xres, const char *dir,
			 void *data)
{
	struct bar *bar = data;
	struct block *block = bar->blocks;

	while (block->next)
		block = block->next;

	block->next = block_create(bar, map, xres, dir);

	map_destroy(map);
	if (xres)
		map_destroy(xres);

	if (!block->next)
		return -ENOMEM;

	return 0;
}

/* Collect the base names of the files which were skipped or partially loaded */
static int bar_skip_cb(const char *path, void *data)
{
	struct bar *bar = data;
	const char *name = strrchr(path, '/');
	size_t len = bar->skipped ? strlen(bar->skipped) : 0;
	char *skipped;

	name = name ? name + 1 : path;

	skipped = realloc(bar->skipped, len + strlen(", ") + strlen(name) + 1);
	if (!skipped)
		return -ENOMEM;

	sprintf(skipped + len, "%s%s", len ? ", " : "", name);
	bar->skipped = skipped;

	return 0;
}

static int bar_load(struct bar *bar)
{
	const char *path = bar->path;
	const char *conf_dir = bar->conf_dir;
	const char *user_conf_dir = bar->user_conf_dir;
	struct block *status = bar->blocks;
	int err;

	if (path) {
		debug("Loading config from file %s", path);
		err = config_load(path, bar_config_cb, bar_skip_cb, bar);
	} else if (conf_dir || user_conf_dir) {
		/* user files take precedence over the package files */
		debug("Loading config from user directory %s and directory %s",
		      user_conf_dir ? user_conf_dir : "(none)",
		      conf_dir ? conf_dir : "(none)");
		err = config_layers_load(user_conf_dir, conf_dir, bar_config_cb,
					 bar_skip_cb, bar);
	} else {
		err = config_load(NULL, bar_config_cb, bar_skip_cb, bar);
	}

	if (err)
		bar_fatal(bar, "Failed to load configuration");
	else if (bar->skipped)
		bar_fatal(bar, "Configuration errors in %s", bar->skipped);
	else
		return 0;

	/* Keep the message for the whole run: the setup resets the blocks */
	if (map_copy(status->config, status->env))
		error("failed to keep the configuration message");

	return err;
}

int bar_init(bool term, const char *path, const char *conf_dir, const char *user_conf_dir)
{
	struct bar *bar;
	int err;

	err = xres_init();
	if (err)
		return err;

	bar = bar_create(term);
	if (!bar)
		return -ENOMEM;

	bar->path = path;
	bar->conf_dir = conf_dir;
	bar->user_conf_dir = user_conf_dir;

	bar_load(bar);

	err = bar_poll(bar);

	bar_destroy(bar);
	xres_free();

	return err;
}

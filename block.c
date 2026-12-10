/*
 * block.c - update of a single status line block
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

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bar.h"
#include "block.h"
#include "config.h"
#include "json.h"
#include "line.h"
#include "log.h"
#include "sys.h"

const char *block_get(const struct block *block, const char *key)
{
	return map_get(block->env, key);
}

int block_set(struct block *block, const char *key, const char *value)
{
	return map_set(block->env, key, value);
}

int block_reset(struct block *block)
{
	map_clear(block->env);

	return map_copy(block->env, block->config);
}

int block_for_each(const struct block *block,
		   map_func_t *func, void *data)
{
	return map_for_each(block->env, func, data);
}

static bool block_is_spawned(struct block *block)
{
	return block->pid > 0;
}

static int block_setenv(const char *name, const char *value, size_t len,
			void *data)
{
	int err;

	if (!value)
		value = "";

	err = sys_setenv(name, value);
	if (err)
		return err;

	/* Legacy env variables */
	if (strcmp(name, "name") == 0)
		return sys_setenv("BLOCK_NAME", value);
	if (strcmp(name, "instance") == 0)
		return sys_setenv("BLOCK_INSTANCE", value);
	if (strcmp(name, "interval") == 0)
		return sys_setenv("BLOCK_INTERVAL", value);
	if (strcmp(name, "button") == 0)
		return sys_setenv("BLOCK_BUTTON", value);
	if (strcmp(name, "x") == 0)
		return sys_setenv("BLOCK_X", value);
	if (strcmp(name, "y") == 0)
		return sys_setenv("BLOCK_Y", value);

	return 0;
}

static int block_child_env(struct block *block)
{
	return block_for_each(block, block_setenv, NULL);
}

/* Lay the last output of the command over the configuration */
static int block_compose(struct block *block)
{
	size_t label_len, full_text_len;
	const char *label, *full_text;
	char *buf;
	int err;

	err = block_reset(block);
	if (err)
		return err;

	/* Not updated yet */
	if (!block->output)
		return 0;

	err = map_copy(block->env, block->output);
	if (err)
		return err;

	/* Deprecated label */
	label = map_getn(block->env, "label", &label_len);
	full_text = map_getn(block->env, "full_text", &full_text_len);
	if (label && full_text) {
		buf = malloc(label_len + full_text_len + 1);
		if (!buf)
			return -ENOMEM;

		memcpy(buf, label, label_len);
		memcpy(buf + label_len, full_text, full_text_len);
		err = map_setn(block->env, "full_text", buf,
			       label_len + full_text_len);
		free(buf);
		if (err)
			return err;
	}

	/* Exit code takes precedence over the output */
	if (block->code == EXIT_URGENT) {
		err = block_set(block, "urgent", "true");
		if (err)
			return err;
	}

	return 0;
}

/* Parse up to count complete lines of buffered output */
static int block_stdout(struct block *block, size_t count)
{
	int err;

	if (!block->output) {
		block->output = map_create();
		if (!block->output)
			return -ENOMEM;
	}

	map_clear(block->output);

	if (block->format == FORMAT_JSON)
		err = json_read(&block->outbuf, count, block->output);
	else
		err = i3bar_read(&block->outbuf, count, block->output);

	if (err && err != -EAGAIN)
		return err;

	return 0;
}

static int block_update_lines(struct block *block, size_t count)
{
	int err;

	err = block_stdout(block, count);

	/* Properties back to their defaults, under what could be read */
	if (!err)
		err = block_compose(block);
	else if (block->output && !block_reset(block))
		map_copy(block->env, block->output);

	if (err)
		return err;

	block_debug(block, "updated successfully");

	return 0;
}

/* A command writing that much without a status to show is not read further:
 * it then blocks on its full pipe, rather than the bar exhausting memory.
 */
static int block_overflow(struct block *block)
{
	/* Report it once, not on each signal still queued for the output */
	if (!block->overflow) {
		block_error(block, "Command '%s' wrote over %d MiB without a status",
			    block->command, LINE_SIZE_MAX / (1024 * 1024));
		block->overflow = true;
	}

	return -ENOBUFS;
}

/* Read the output available so far, so that the command never blocks on a
 * full pipe. A persistent block is updated from each complete line, a partial
 * line is kept until its end arrives. Return -EAGAIN if nothing changed.
 */
int block_read(struct block *block)
{
	bool updated = false;
	int err, ret;

	do {
		err = line_fill(&block->outbuf, block->out[0]);

		while (block->interval == INTERVAL_PERSIST &&
		       line_complete(&block->outbuf)) {
			updated = true;

			/* An invalid line is consumed, other errors are not */
			ret = block_update_lines(block, 1);
			if (ret && ret != -EINVAL)
				return ret;
		}
	} while (!err);

	if (err == -ENOBUFS)
		return block_overflow(block);

	if (err != -EAGAIN)
		return err;

	return updated ? 0 : -EAGAIN;
}

/* Update a block from the whole output of its exited command */
int block_update(struct block *block)
{
	int err;

	/* Collect what was not read yet */
	do {
		err = line_fill(&block->outbuf, block->out[0]);
	} while (!err);

	/* Past the limit, show the complete lines read before it */
	if (err == -ENOBUFS)
		block_overflow(block);
	else if (err != -EAGAIN)
		return err;

	return block_update_lines(block, -1); /* SIZE_MAX */
}

static int block_send_key(const char *key, const char *value, size_t len,
			  void *data)
{
	FILE *stream = data;

	fprintf(stream, ",\"%s\":", key);

	if (!json_is_valid(value, len))
		return json_escape(stream, value, len);

	fwrite(value, 1, len, stream);

	return 0;
}

static int block_send_json(struct block *block)
{
	char *buf = NULL;
	size_t len = 0;
	FILE *stream;
	int err;

	/* Compose the whole object first, then write it as a single line */
	stream = open_memstream(&buf, &len);
	if (!stream)
		return -ENOMEM;

	fprintf(stream, "{\"\":\"\"");
	err = block_for_each(block, block_send_key, stream);
	fprintf(stream, "}\n");

	if (fclose(stream) && !err)
		err = -ENOMEM;

	if (!err)
		err = sys_write(block->in[1], buf, len);

	free(buf);

	return err;
}

/* Push data to forked process through the open stdin pipe */
static int block_send(struct block *block)
{
	const char *button = block_get(block, "button");

	if (!button) {
		block_error(block, "no click data to send");
		return -EINVAL;
	}

	if (!block_is_spawned(block)) {
		block_error(block, "persistent block not spawned");
		return 0;
	}

	if (block->format == FORMAT_JSON)
		return block_send_json(block);

	dprintf(block->in[1], "%s\n", button);

	return 0;
}

int block_click(struct block *block)
{
	block_debug(block, "clicked");

	if (block->interval == INTERVAL_PERSIST)
		return block_send(block);

	return block_spawn(block);
}

void block_touch(struct block *block)
{
	unsigned long now;
	int err;

	err = sys_gettime(&now);
	if (err) {
		block_error(block, "failed to touch block");
		return;
	}

	if (block->timestamp == now) {
		block_debug(block, "looping too fast");
		return;
	}

	block->timestamp = now;
}

static int block_child_sig(struct block *block)
{
	sigset_t set;
	int err;

	/* It'd be safe to assume that all signals are unblocked by default */
	err = sys_sigfillset(&set);
	if (err)
		return err;

	return sys_sigunblock(&set);
}

static int block_child_stdin(struct block *block)
{
	int err;

	if (block->interval == INTERVAL_PERSIST) {
		err = sys_close(block->in[1]);
		if (err)
			return err;
	} else {
		err = sys_open("/dev/null", &block->in[0]);
		if (err)
			return err;
	}

	err = sys_dup(block->in[0], STDIN_FILENO);
	if (err)
		return err;

	return sys_close(block->in[0]);
}

static int block_child_stdout(struct block *block)
{
	int err;

	err = sys_close(block->out[0]);
	if (err)
		return err;

	err = sys_dup(block->out[1], STDOUT_FILENO);
	if (err)
		return err;

	return sys_close(block->out[1]);
}

static int block_child_exec(struct block *block)
{
	return sys_execsh(block->command);
}

static int block_child(struct block *block)
{
	int err;

	err = block_child_env(block);
	if (err)
		return err;

	err = block_child_sig(block);
	if (err)
		return err;

	err = block_child_stdin(block);
	if (err)
		return err;

	err = block_child_stdout(block);
	if (err)
		return err;

	return block_child_exec(block);
}

static int block_parent_stdin(struct block *block)
{
	/* Close read end of stdin pipe */
	if (block->interval == INTERVAL_PERSIST)
		return sys_close(block->in[0]);

	return 0;
}

static int block_parent_stdout(struct block *block)
{
	/* Close write end of stdout pipe */
	return sys_close(block->out[1]);
}

static int block_parent(struct block *block)
{
	int err;

	err = block_parent_stdin(block);
	if (err)
		return err;

	err = block_parent_stdout(block);
	if (err)
		return err;

	block_debug(block, "forked child %d", block->pid);

	return 0;
}

static int block_fork(struct block *block)
{
	int err;

	err = sys_fork(&block->pid);
	if (err)
		return err;

	if (block->pid == 0) {
		err = block_child(block);
		if (err)
			sys_exit(EXIT_ERR_INTERNAL);
	}

	return block_parent(block);
}

static int block_open(struct block *block)
{
	int err;

	err = sys_pipe(block->out);
	if (err)
		return err;

	/* Read output as it arrives, whatever its size. This is set up before
	 * forking, so that output written right away is noticed as well.
	 */
	err = sys_async(block->out[0], SIGRTMIN);
	if (err)
		return err;

	if (block->interval == INTERVAL_PERSIST)
		return sys_pipe(block->in);

	return 0;
}

int block_spawn(struct block *block)
{
	int err;

	if (!block->command) {
		block_debug(block, "no command, skipping");
		return 0;
	}

	if (block_is_spawned(block)) {
		block_debug(block, "process already spawned");
		return 0;
	}

	err = block_open(block);
	if (err)
		return err;

	return block_fork(block);
}

static int block_wait(struct block *block)
{
	int err;

	if (block->pid <= 0) {
		block_debug(block, "not spawned yet");
		return -EAGAIN;
	}

	err = sys_waitpid(block->pid, &block->code);
	if (err)
		return err;

	block_debug(block, "process %d exited with %d", block->pid, block->code);

	/* Process successfully reaped, reset the block PID */
	block->pid = 0;

	if (block->code == EXIT_ERR_INTERNAL)
		return -ECHILD;

	return 0;
}

void block_close(struct block *block)
{
	int err;

	/* Invalidate descriptors to avoid misdetection after reassignment */
	if (block->interval == INTERVAL_PERSIST) {
		err = sys_close(block->in[1]);
		if (err)
			block_error(block, "failed to close stdin");

		block->in[1] = -1;
	}

	err = sys_close(block->out[0]);
	if (err)
		block_error(block, "failed to close stdout");

	block->out[0] = -1;

	line_clear(&block->outbuf);
	block->overflow = false;
}

int block_reap(struct block *block)
{
	int err;

	err = block_wait(block);
	if (err) {
		if (err == -EAGAIN)
			return 0;

		block_error(block, "Internal error");
		return err;
	}

	switch (block->code) {
	case 0:
	case EXIT_URGENT:
		break;
	case 126:
		block_error(block, "Command '%s' not executable",
			    block->command);
		break;
	case 127:
		block_error(block, "Command '%s' not found or missing dependency",
			    block->command);
		break;
	default:
		block_error(block, "Command '%s' exited unexpectedly with code %d",
			    block->command, block->code);
		break;
	}

	return 0;
}

static int i3blocks_setup(struct block *block)
{
	const char *value;

	block->command = NULL;
	value = map_get(block->config, "command");
	if (value && *value != '\0')
		block->command = value;

	value = map_get(block->config, "interval");
	if (!value)
		block->interval = 0;
	else if (strcmp(value, "once") == 0)
		block->interval = INTERVAL_ONCE;
	else if (strcmp(value, "repeat") == 0)
		block->interval = INTERVAL_REPEAT;
	else if (strcmp(value, "persist") == 0)
		block->interval = INTERVAL_PERSIST;
	else
		block->interval = atoi(value);

	value = map_get(block->config, "format");
	if (value && strcmp(value, "json") == 0)
		block->format = FORMAT_JSON;
	else
		block->format = FORMAT_RAW;

	value = map_get(block->config, "signal");
	if (!value)
		block->signal = 0;
	else
		block->signal = atoi(value);

	return 0;
}

int block_setup(struct block *block)
{
	int err;

	err = i3bar_setup(block);
	if (err)
		return err;

	err = i3blocks_setup(block);
	if (err)
		return err;

	err = block_reset(block);
	if (err)
		return err;

	block_debug(block, "new block");

	return 0;
}

struct block_resolve {
	struct block *block;
	bool changed;
};

/* Resolve a property set from X resources again */
static int block_resolve(const char *key, const char *lines, size_t len,
			 void *data)
{
	struct block_resolve *resolve = data;
	struct block *block = resolve->block;
	const char *prev;
	char *value;
	int err;

	/* Replaced by a plain value */
	if (!lines)
		return 0;

	err = config_xresource(lines, &value);
	if (err || !value)
		return err;

	prev = map_get(block->config, key);
	if (!prev || strcmp(prev, value) != 0) {
		block_debug(block, "%s=%s from Xresources", key, value);
		err = map_set(block->config, key, value);
		resolve->changed = true;
	}

	free(value);

	return err;
}

int block_adopt(struct block *block)
{
	struct block_resolve resolve = { .block = block };
	int interval = block->interval;
	int err;

	if (!block->xres)
		return 0;

	err = map_for_each(block->xres, block_resolve, &resolve);
	if (err || !resolve.changed)
		return err;

	/* The shortcuts point to the former values */
	err = i3blocks_setup(block);
	if (err)
		return err;

	/* A running command keeps the way it was spawned */
	if (block_is_spawned(block) && interval != block->interval &&
	    (interval == INTERVAL_PERSIST || block->interval == INTERVAL_PERSIST))
		block->interval = interval;

	/* A message stays until the next update or click */
	if (!block->tainted) {
		err = block_compose(block);
		if (err)
			return err;
	}

	/* Like the first forks, for a block which was not meant to run */
	if (interval != block->interval && block->interval != 0 &&
	    (interval == 0 || block->interval == INTERVAL_REPEAT ||
	     block->interval == INTERVAL_PERSIST)) {
		err = block_spawn(block);
		if (err)
			return err;

		block_touch(block);
	}

	return 0;
}

void block_destroy(struct block *block)
{
	line_clear(&block->outbuf);
	map_destroy(block->config);
	map_destroy(block->env);
	if (block->xres)
		map_destroy(block->xres);
	if (block->output)
		map_destroy(block->output);
	free(block->name);
	free(block);
}

struct block *block_create(struct bar *bar, const struct map *config,
			   const struct map *xres)
{
	struct block *block;
	int err;

	block = calloc(1, sizeof(struct block));
	if (!block)
		return NULL;

	block->bar = bar;

	block->config = map_create();
	if (!block->config) {
		block_destroy(block);
		return NULL;
	}

	if (config) {
		err = map_copy(block->config, config);
		if (err) {
			block_destroy(block);
			return NULL;
		}
	}

	block->env = map_create();
	if (!block->env) {
		block_destroy(block);
		return NULL;
	}

	if (xres) {
		block->xres = map_create();
		if (!block->xres || map_copy(block->xres, xres)) {
			block_destroy(block);
			return NULL;
		}
	}

	return block;
}

void block_printf(struct block *block, int lvl, const char *fmt, ...)
{
	char buf[BUFSIZ];
	va_list ap;
	int err;

	if (lvl > log_level)
		return;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	err = i3bar_printf(block, lvl, buf);
	if (err)
		fatal("failed to format message for block %s: %s", block->name, buf);
}

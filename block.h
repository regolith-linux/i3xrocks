/*
 * block.h - definition of a block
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

#ifndef BLOCK_H
#define BLOCK_H

#include <sys/types.h>

#include "bar.h"
#include "line.h"
#include "log.h"
#include "map.h"

#define INTERVAL_ONCE		-1
#define INTERVAL_REPEAT		-2
#define INTERVAL_PERSIST	-3

/*
 * Minimum time in milliseconds between two automatic starts of a repeated
 * command, unless the block sets "restart_spacing" (in seconds)
 */
#define REPEAT_SPACING		1000

/* Upper bound of "restart_spacing" (about a year), to avoid any overflow */
#define REPEAT_SPACING_MAX	(365ULL * 24 * 3600 * 1000)

/* Consecutive fast failures stretch the wait up to this many spacings */
#define REPEAT_BACKOFF_CAP	30

#define FORMAT_RAW	0
#define FORMAT_JSON	1

/* Block command exit codes */
#define EXIT_URGENT	'!' /* 33 */
#define EXIT_ERR_INTERNAL	66

struct block {
	struct bar *bar;

	struct map *config;
	struct map *env;

	/* What the properties set from X resources are made of */
	struct map *xres;

	/* Last output of the command, laid over the configuration */
	struct map *output;

	bool tainted;

	/* Pretty name for log messages */
	char *name;

	/* Shortcuts */
	const char *command;
	char *dir;
	int interval;
	int signal;
	unsigned format;
	unsigned long long spacing;	/* repeat spacing, in milliseconds */

	/* Runtime info */
	unsigned long timestamp;
	unsigned long long started;	/* last start, in milliseconds */
	unsigned long long deferred;	/* pending start, 0 if none */
	unsigned int failures;		/* consecutive fast failures */
	int in[2];
	int out[2];
	struct line outbuf;	/* read from the command, not parsed yet */
	bool overflow;
	int code;
	pid_t pid;

	struct block *next;
};

struct block *block_create(struct bar *bar, const struct map *config,
			   const struct map *xres, const char *dir);
void block_destroy(struct block *block);

int block_reset(struct block *block);
int block_adopt(struct block *block);

const char *block_get(const struct block *block, const char *key);
int block_set(struct block *block, const char *key, const char *value);

int block_for_each(const struct block *block,
		   map_func_t *func, void *data);

void block_printf(struct block *block, int lvl, const char *fmt, ...);

#define block_fatal(block, fmt, ...) \
	do { \
		fatal("[%s] " fmt, block->name, ##__VA_ARGS__); \
		block_printf(block, LOG_FATAL, "Oops! " fmt, ##__VA_ARGS__); \
	} while (0)

#define block_error(block, fmt, ...) \
	do { \
		error("[%s] " fmt, block->name, ##__VA_ARGS__); \
		block_printf(block, LOG_ERROR, "Error: " fmt, ##__VA_ARGS__); \
	} while (0)

#define block_trace(block, fmt, ...) \
	do { \
		trace("[%s] " fmt, block->name, ##__VA_ARGS__); \
		block_printf(block, LOG_TRACE, fmt, ##__VA_ARGS__); \
	} while (0)

#define block_debug(block, fmt, ...) \
	do { \
		debug("[%s] " fmt, block->name, ##__VA_ARGS__); \
		block_printf(block, LOG_DEBUG, fmt, ##__VA_ARGS__); \
	} while (0)

int block_setup(struct block *block);
int block_click(struct block *block);
int block_spawn(struct block *block);
int block_restart(struct block *block);
int block_respawn(struct block *block);
void block_touch(struct block *block);
int block_reap(struct block *block);
int block_read(struct block *block);
int block_update(struct block *block);
void block_close(struct block *block);
void block_stop(struct block *block);

#endif /* BLOCK_H */

/* lc-world-lock.c - one writer per world directory
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A server and the bulk editor (LcWorldEdit, the lrgeditor module) both
 * write region files, so only one of them may hold a world at a time:
 * an exclusive flock() on <world>/session.lock.  flock belongs to the open
 * file, so a second holder in the same process is refused too (fcntl
 * record locks would not be), and the kernel drops it when the process
 * exits, even if it crashes.
 */

#include "librecraft.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

/**
 * lc_world_lock_acquire:
 * @world_dir: the world directory (must exist)
 * @error: return location for a #GError
 *
 * Returns: a file descriptor to pass to lc_world_lock_release(), or -1
 *   with %LC_ERROR_WORLD when another server or editor holds the world
 */
gint
lc_world_lock_acquire(
	const gchar  *world_dir,
	GError      **error
){
	g_autofree gchar *path = NULL;
	gint fd;

	g_return_val_if_fail(world_dir != NULL, -1);

	path = g_build_filename(world_dir, "session.lock", NULL);
	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0)
	{
		g_set_error(error, LC_ERROR, LC_ERROR_IO, "%s: %s", path, g_strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		close(fd);
		g_set_error(error, LC_ERROR, LC_ERROR_WORLD,
		            "%s is in use (a server or an editor has it open)", world_dir);
		return -1;
	}
	return fd;
}

/**
 * lc_world_lock_release:
 * @fd: a descriptor from lc_world_lock_acquire(), or -1
 */
void
lc_world_lock_release(
	gint fd
){
	if (fd >= 0)
		close(fd);
}

/* lc-world-lock.h - one writer per world directory
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_WORLD_LOCK_H
#define LC_WORLD_LOCK_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gint
lc_world_lock_acquire(
	const gchar  *world_dir,
	GError      **error
);

void
lc_world_lock_release(
	gint fd
);

G_END_DECLS

#endif /* LC_WORLD_LOCK_H */

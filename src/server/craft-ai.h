/* craft-ai.h - AI in the game's computers: the server's side (0.87)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#pragma once

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

gboolean
craft_ai_is_built_in(void);

gboolean
craft_ai_check_provider(
	const gchar  *provider,
	GError      **error
);

gboolean
craft_ai_bridge(
	gint    argc,
	gchar **argv,
	gint   *status
);

G_END_DECLS

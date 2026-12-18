/* craft-mod.h - mods: discovery, sides, crispy compilation, loading
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_MOD_H
#define CRAFT_MOD_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_MOD_API_VERSION:
 *
 * The mod API this build offers; a mod's `api` must not be newer.
 */
#define CRAFT_MOD_API_VERSION (1)

/**
 * CraftModSide:
 * @CRAFT_MOD_SIDE_CLIENT: loaded by clients only (HUD, rendering)
 * @CRAFT_MOD_SIDE_SERVER: loaded by servers only (commands, rules,
 *   recipes); clients need nothing
 * @CRAFT_MOD_SIDE_BOTH: loaded by both; a client joining a server must
 *   have the same version
 *
 * Where a mod runs.  The single-player game loads the client side in the
 * client and the server side in its integrated server.
 */
typedef enum
{
	CRAFT_MOD_SIDE_CLIENT = 1 << 0,
	CRAFT_MOD_SIDE_SERVER = 1 << 1,
	CRAFT_MOD_SIDE_BOTH   = CRAFT_MOD_SIDE_CLIENT | CRAFT_MOD_SIDE_SERVER
} CraftModSide;

GType
craft_mod_side_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_MOD_SIDE (craft_mod_side_get_type())

#define CRAFT_TYPE_MOD (craft_mod_get_type())
G_DECLARE_FINAL_TYPE(CraftMod, craft_mod, CRAFT, MOD, GObject)

const gchar *
craft_mod_get_id(
	CraftMod *self
);

const gchar *
craft_mod_get_version(
	CraftMod *self
);

const gchar *
craft_mod_get_name(
	CraftMod *self
);

CraftModSide
craft_mod_get_side(
	CraftMod *self
);

CraftModSide
craft_mod_get_running_side(
	CraftMod *self
);

const gchar *
craft_mod_get_directory(
	CraftMod *self
);

GObject *
craft_mod_get_host(
	CraftMod *self
);

/**
 * CraftModInitFunc:
 * @mod: the mod being loaded (its manifest, side and host)
 * @error: return location for a #GError
 *
 * What a code mod exports as `craft_mod_init`.  The host is a
 * #CraftServer on the server side and a CraftClient on the client side
 * (craft_mod_get_host()).
 *
 * Returns: %TRUE when the mod is ready
 */
typedef gboolean (*CraftModInitFunc) (CraftMod  *mod,
                                      GError   **error);

/**
 * CraftModShutdownFunc:
 * @mod: the mod being unloaded
 *
 * What a code mod may export as `craft_mod_shutdown`.
 */
typedef void (*CraftModShutdownFunc) (CraftMod *mod);

#define CRAFT_TYPE_MOD_HOST (craft_mod_host_get_type())
G_DECLARE_FINAL_TYPE(CraftModHost, craft_mod_host, CRAFT, MOD_HOST, GObject)

CraftModHost *
craft_mod_host_new(
	CraftModSide  side,
	GObject      *host,
	const gchar  *cache_dir
);

guint
craft_mod_host_load(
	CraftModHost        *self,
	const gchar * const *paths,
	const gchar * const *disabled,
	GError             **error
);

GPtrArray *
craft_mod_host_get_mods(
	CraftModHost *self
);

GVariant *
craft_mod_host_describe_shared(
	CraftModHost *self
);

gchar *
craft_mod_host_check_shared(
	CraftModHost *self,
	GVariant     *server_mods
);

void
craft_mod_host_unload(
	CraftModHost *self
);

G_END_DECLS

#endif /* CRAFT_MOD_H */

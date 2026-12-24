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

/**
 * CraftModStatus:
 * @CRAFT_MOD_STATUS_FOUND: on disk, not started (yet)
 * @CRAFT_MOD_STATUS_RUNNING: loaded
 * @CRAFT_MOD_STATUS_DISABLED: switched off
 * @CRAFT_MOD_STATUS_OTHER_SIDE: for the other side (a client mod, seen by
 *   a server)
 * @CRAFT_MOD_STATUS_FAILED: it did not load; craft_mod_get_error() says why
 *
 * What became of a mod that was found.
 */
typedef enum
{
	CRAFT_MOD_STATUS_FOUND,
	CRAFT_MOD_STATUS_RUNNING,
	CRAFT_MOD_STATUS_DISABLED,
	CRAFT_MOD_STATUS_OTHER_SIDE,
	CRAFT_MOD_STATUS_FAILED
} CraftModStatus;

GType
craft_mod_status_get_type(void) G_GNUC_CONST;

#define CRAFT_TYPE_MOD_STATUS (craft_mod_status_get_type())

const gchar *
craft_mod_status_to_string(
	CraftModStatus status
);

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

CraftMod *
craft_mod_new_from_directory(
	const gchar  *dir,
	GError      **error
);

const gchar *
craft_mod_get_author(
	CraftMod *self
);

const gchar *
craft_mod_get_description(
	CraftMod *self
);

CraftModStatus
craft_mod_get_status(
	CraftMod *self
);

const gchar *
craft_mod_get_error(
	CraftMod *self
);

gboolean
craft_mod_has_code(
	CraftMod *self
);

gchar *
craft_mod_dup_contents(
	CraftMod *self
);

gchar *
craft_mod_dup_fixed_fingerprint(
	CraftMod *self
);

gulong
craft_mod_connect(
	CraftMod    *self,
	gpointer     instance,
	const gchar *signal,
	GCallback    callback,
	gpointer     user_data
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

/**
 * CraftModStoppedFunc:
 * @host: the mod host
 * @mod: the mod that just stopped
 * @user_data: (closure): what was given with the function
 *
 * Called whenever a mod stops (switched off, reloaded, or its start
 * failed half way), so that the program can drop what the mod gave it.
 */
typedef void (*CraftModStoppedFunc) (CraftModHost *host,
                                     CraftMod     *mod,
                                     gpointer      user_data);

void
craft_mod_host_set_stopped_func(
	CraftModHost        *self,
	CraftModStoppedFunc  func,
	gpointer             user_data
);

void
craft_mod_host_discover(
	CraftModHost        *self,
	const gchar * const *paths,
	const gchar * const *disabled
);

guint
craft_mod_host_start_found(
	CraftModHost *self
);

GPtrArray *
craft_mod_host_get_found(
	CraftModHost *self
);

CraftMod *
craft_mod_host_find(
	CraftModHost *self,
	const gchar  *id
);

CraftMod *
craft_mod_host_get_starting(
	CraftModHost *self
);

void
craft_mod_host_set_failed(
	CraftModHost *self,
	CraftMod     *mod,
	const GError *error
);

gboolean
craft_mod_host_prepare(
	CraftModHost  *self,
	CraftMod      *mod,
	GError       **error
);

gboolean
craft_mod_host_reload(
	CraftModHost  *self,
	const gchar   *id,
	GError       **error
);

gboolean
craft_mod_host_set_enabled(
	CraftModHost  *self,
	const gchar   *id,
	gboolean       enabled,
	GError       **error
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

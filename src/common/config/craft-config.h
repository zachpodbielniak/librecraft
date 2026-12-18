/* craft-config.h - comment-preserving YAML configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CONFIG_H
#define CRAFT_CONFIG_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * CraftConfigRole:
 * @CRAFT_CONFIG_ROLE_CLIENT: the game client: ~/.config/librecraft/config.yaml
 * @CRAFT_CONFIG_ROLE_SERVER: a dedicated server: ./server.yaml
 *
 * Which program a configuration belongs to; it decides the default path.
 */
typedef enum
{
	CRAFT_CONFIG_ROLE_CLIENT,
	CRAFT_CONFIG_ROLE_SERVER
} CraftConfigRole;

GType
craft_config_role_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CONFIG_ROLE (craft_config_role_get_type())

#define CRAFT_TYPE_CONFIG (craft_config_get_type())
G_DECLARE_FINAL_TYPE(CraftConfig, craft_config, CRAFT, CONFIG, GObject)

const gchar *
craft_config_get_default_yaml(void);

gchar *
craft_config_get_default_path(
	CraftConfigRole role
);

CraftConfig *
craft_config_new(void);

CraftConfig *
craft_config_new_from_data(
	const gchar  *text,
	GError      **error
);

CraftConfig *
craft_config_new_from_file(
	const gchar  *path,
	GError      **error
);

CraftConfig *
craft_config_load(
	CraftConfigRole   role,
	const gchar   *explicit_path,
	GError       **error
);

const gchar *
craft_config_get_path(
	CraftConfig *self
);

void
craft_config_set_path(
	CraftConfig    *self,
	const gchar *path
);

GPtrArray *
craft_config_get_warnings(
	CraftConfig *self
);

gboolean
craft_config_is_set(
	CraftConfig    *self,
	const gchar *key
);

gchar *
craft_config_get_string(
	CraftConfig    *self,
	const gchar *key
);

gint64
craft_config_get_int(
	CraftConfig    *self,
	const gchar *key
);

gdouble
craft_config_get_double(
	CraftConfig    *self,
	const gchar *key
);

gboolean
craft_config_get_boolean(
	CraftConfig    *self,
	const gchar *key
);

gchar **
craft_config_get_string_list(
	CraftConfig    *self,
	const gchar *key
);

gboolean
craft_config_set_string(
	CraftConfig     *self,
	const gchar  *key,
	const gchar  *value,
	GError      **error
);

gboolean
craft_config_set_int(
	CraftConfig     *self,
	const gchar  *key,
	gint64        value,
	GError      **error
);

gboolean
craft_config_set_double(
	CraftConfig     *self,
	const gchar  *key,
	gdouble       value,
	GError      **error
);

gboolean
craft_config_set_boolean(
	CraftConfig     *self,
	const gchar  *key,
	gboolean      value,
	GError      **error
);

gboolean
craft_config_set_string_list(
	CraftConfig            *self,
	const gchar         *key,
	const gchar * const *value,
	GError             **error
);

gchar *
craft_config_to_string(
	CraftConfig  *self,
	GError   **error
);

gboolean
craft_config_save(
	CraftConfig  *self,
	GError   **error
);

void
craft_config_save_async(
	CraftConfig            *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
craft_config_save_finish(
	CraftConfig      *self,
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* CRAFT_CONFIG_H */

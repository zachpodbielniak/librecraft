/* lc-config.h - comment-preserving YAML configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_CONFIG_H
#define LC_CONFIG_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LcConfigRole:
 * @LC_CONFIG_ROLE_CLIENT: the game client: ~/.config/librecraft/config.yaml
 * @LC_CONFIG_ROLE_SERVER: a dedicated server: ./server.yaml
 *
 * Which program a configuration belongs to; it decides the default path.
 */
typedef enum
{
	LC_CONFIG_ROLE_CLIENT,
	LC_CONFIG_ROLE_SERVER
} LcConfigRole;

GType
lc_config_role_get_type(void) G_GNUC_CONST;
#define LC_TYPE_CONFIG_ROLE (lc_config_role_get_type())

#define LC_TYPE_CONFIG (lc_config_get_type())
G_DECLARE_FINAL_TYPE(LcConfig, lc_config, LC, CONFIG, GObject)

const gchar *
lc_config_get_default_yaml(void);

gchar *
lc_config_get_default_path(
	LcConfigRole role
);

LcConfig *
lc_config_new(void);

LcConfig *
lc_config_new_from_data(
	const gchar  *text,
	GError      **error
);

LcConfig *
lc_config_new_from_file(
	const gchar  *path,
	GError      **error
);

LcConfig *
lc_config_load(
	LcConfigRole   role,
	const gchar   *explicit_path,
	GError       **error
);

const gchar *
lc_config_get_path(
	LcConfig *self
);

void
lc_config_set_path(
	LcConfig    *self,
	const gchar *path
);

GPtrArray *
lc_config_get_warnings(
	LcConfig *self
);

gboolean
lc_config_is_set(
	LcConfig    *self,
	const gchar *key
);

gchar *
lc_config_get_string(
	LcConfig    *self,
	const gchar *key
);

gint64
lc_config_get_int(
	LcConfig    *self,
	const gchar *key
);

gdouble
lc_config_get_double(
	LcConfig    *self,
	const gchar *key
);

gboolean
lc_config_get_boolean(
	LcConfig    *self,
	const gchar *key
);

gchar **
lc_config_get_string_list(
	LcConfig    *self,
	const gchar *key
);

gboolean
lc_config_set_string(
	LcConfig     *self,
	const gchar  *key,
	const gchar  *value,
	GError      **error
);

gboolean
lc_config_set_int(
	LcConfig     *self,
	const gchar  *key,
	gint64        value,
	GError      **error
);

gboolean
lc_config_set_double(
	LcConfig     *self,
	const gchar  *key,
	gdouble       value,
	GError      **error
);

gboolean
lc_config_set_boolean(
	LcConfig     *self,
	const gchar  *key,
	gboolean      value,
	GError      **error
);

gboolean
lc_config_set_string_list(
	LcConfig            *self,
	const gchar         *key,
	const gchar * const *value,
	GError             **error
);

gchar *
lc_config_to_string(
	LcConfig  *self,
	GError   **error
);

gboolean
lc_config_save(
	LcConfig  *self,
	GError   **error
);

void
lc_config_save_async(
	LcConfig            *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lc_config_save_finish(
	LcConfig      *self,
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS

#endif /* LC_CONFIG_H */

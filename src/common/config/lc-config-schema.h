/* lc-config-schema.h - the table every configuration option is declared in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The schema is the single source of truth for configuration.  The loader
 * validates against it, getters fall back to its defaults, settings UIs
 * write through it, and tools/lc-genconfig renders data/default-config.yaml
 * and docs/configuration/options.org from it.  test-config-schema fails
 * when the checked-in files differ from what the schema renders.
 */

#ifndef LC_CONFIG_SCHEMA_H
#define LC_CONFIG_SCHEMA_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LcConfigType:
 * @LC_CONFIG_TYPE_SECTION: a mapping that groups options (no value)
 * @LC_CONFIG_TYPE_BOOLEAN: `true` or `false`
 * @LC_CONFIG_TYPE_INT: an integer within the entry's min/max
 * @LC_CONFIG_TYPE_DOUBLE: a real number within the entry's min/max
 * @LC_CONFIG_TYPE_STRING: free text
 * @LC_CONFIG_TYPE_ENUM: one of the entry's `|`-separated choices
 * @LC_CONFIG_TYPE_STRING_LIST: a sequence of strings
 *
 * Value kinds an option can have.
 */
typedef enum
{
	LC_CONFIG_TYPE_SECTION,
	LC_CONFIG_TYPE_BOOLEAN,
	LC_CONFIG_TYPE_INT,
	LC_CONFIG_TYPE_DOUBLE,
	LC_CONFIG_TYPE_STRING,
	LC_CONFIG_TYPE_ENUM,
	LC_CONFIG_TYPE_STRING_LIST
} LcConfigType;

GType
lc_config_type_get_type(void) G_GNUC_CONST;
#define LC_TYPE_CONFIG_TYPE (lc_config_type_get_type())

/**
 * LcConfigFlags:
 * @LC_CONFIG_FLAG_NONE: no flags
 * @LC_CONFIG_FLAG_COMMENTED: rendered commented-out in the default config
 *   (an optional setting; the schema default applies while it is absent)
 * @LC_CONFIG_FLAG_RESTART: takes effect after a restart
 * @LC_CONFIG_FLAG_SECURITY: weakens a security default when changed; UIs
 *   ask for confirmation before writing it
 *
 * Per-option flags.
 */
typedef enum /*< flags >*/
{
	LC_CONFIG_FLAG_NONE      = 0,
	LC_CONFIG_FLAG_COMMENTED = 1 << 0,
	LC_CONFIG_FLAG_RESTART   = 1 << 1,
	LC_CONFIG_FLAG_SECURITY  = 1 << 2
} LcConfigFlags;

GType
lc_config_flags_get_type(void) G_GNUC_CONST;
#define LC_TYPE_CONFIG_FLAGS (lc_config_flags_get_type())

/**
 * LcConfigOption:
 * @key: dotted path, e.g. "client.graphics.fov"
 * @type: the #LcConfigType
 * @flags: #LcConfigFlags
 * @default_value: the default as YAML scalar text ("true", "42", "normal");
 *   for string lists a comma-separated list; %NULL for sections
 * @choices: for enums, the allowed values separated by `|`
 * @min: minimum for ints and doubles
 * @max: maximum for ints and doubles
 * @example: for commented options, the example value shown (may differ
 *   from the default); %NULL shows the default
 * @doc: the documentation, one paragraph per line
 *
 * One schema entry.  Instances are static and owned by the library; the
 * boxed type copies by identity.
 */
typedef struct
{
	const gchar   *key;
	LcConfigType   type;
	LcConfigFlags  flags;
	const gchar   *default_value;
	const gchar   *choices;
	gdouble        min;
	gdouble        max;
	const gchar   *example;
	const gchar   *doc;
} LcConfigOption;

GType
lc_config_option_get_type(void) G_GNUC_CONST;
#define LC_TYPE_CONFIG_OPTION (lc_config_option_get_type())

guint
lc_config_schema_get_n_options(void);

const LcConfigOption *
lc_config_schema_get_option(
	guint index
);

const LcConfigOption *
lc_config_schema_lookup(
	const gchar *key
);

gboolean
lc_config_option_validate(
	const LcConfigOption  *option,
	const gchar           *value,
	GError               **error
);

gchar **
lc_config_option_get_choices(
	const LcConfigOption *option
);

gchar *
lc_config_option_get_title(
	const LcConfigOption *option
);

gchar *
lc_config_schema_render_yaml(void);

gchar *
lc_config_schema_render_org(void);

G_END_DECLS

#endif /* LC_CONFIG_SCHEMA_H */

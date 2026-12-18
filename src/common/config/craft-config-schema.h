/* craft-config-schema.h - the table every configuration option is declared in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The schema is the single source of truth for configuration.  The loader
 * validates against it, getters fall back to its defaults, settings UIs
 * write through it, and tools/craft-genconfig renders data/default-config.yaml
 * and docs/configuration/options.org from it.  test-config-schema fails
 * when the checked-in files differ from what the schema renders.
 */

#ifndef CRAFT_CONFIG_SCHEMA_H
#define CRAFT_CONFIG_SCHEMA_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CraftConfigType:
 * @CRAFT_CONFIG_TYPE_SECTION: a mapping that groups options (no value)
 * @CRAFT_CONFIG_TYPE_BOOLEAN: `true` or `false`
 * @CRAFT_CONFIG_TYPE_INT: an integer within the entry's min/max
 * @CRAFT_CONFIG_TYPE_DOUBLE: a real number within the entry's min/max
 * @CRAFT_CONFIG_TYPE_STRING: free text
 * @CRAFT_CONFIG_TYPE_ENUM: one of the entry's `|`-separated choices
 * @CRAFT_CONFIG_TYPE_STRING_LIST: a sequence of strings
 *
 * Value kinds an option can have.
 */
typedef enum
{
	CRAFT_CONFIG_TYPE_SECTION,
	CRAFT_CONFIG_TYPE_BOOLEAN,
	CRAFT_CONFIG_TYPE_INT,
	CRAFT_CONFIG_TYPE_DOUBLE,
	CRAFT_CONFIG_TYPE_STRING,
	CRAFT_CONFIG_TYPE_ENUM,
	CRAFT_CONFIG_TYPE_STRING_LIST
} CraftConfigType;

GType
craft_config_type_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CONFIG_TYPE (craft_config_type_get_type())

/**
 * CraftConfigFlags:
 * @CRAFT_CONFIG_FLAG_NONE: no flags
 * @CRAFT_CONFIG_FLAG_COMMENTED: rendered commented-out in the default config
 *   (an optional setting; the schema default applies while it is absent)
 * @CRAFT_CONFIG_FLAG_RESTART: takes effect after a restart
 * @CRAFT_CONFIG_FLAG_SECURITY: weakens a security default when changed; UIs
 *   ask for confirmation before writing it
 *
 * Per-option flags.
 */
typedef enum /*< flags >*/
{
	CRAFT_CONFIG_FLAG_NONE      = 0,
	CRAFT_CONFIG_FLAG_COMMENTED = 1 << 0,
	CRAFT_CONFIG_FLAG_RESTART   = 1 << 1,
	CRAFT_CONFIG_FLAG_SECURITY  = 1 << 2
} CraftConfigFlags;

GType
craft_config_flags_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CONFIG_FLAGS (craft_config_flags_get_type())

/**
 * CraftConfigOption:
 * @key: dotted path, e.g. "client.graphics.fov"
 * @type: the #CraftConfigType
 * @flags: #CraftConfigFlags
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
	CraftConfigType   type;
	CraftConfigFlags  flags;
	const gchar   *default_value;
	const gchar   *choices;
	gdouble        min;
	gdouble        max;
	const gchar   *example;
	const gchar   *doc;
} CraftConfigOption;

GType
craft_config_option_get_type(void) G_GNUC_CONST;
#define CRAFT_TYPE_CONFIG_OPTION (craft_config_option_get_type())

guint
craft_config_schema_get_n_options(void);

const CraftConfigOption *
craft_config_schema_get_option(
	guint index
);

const CraftConfigOption *
craft_config_schema_lookup(
	const gchar *key
);

gboolean
craft_config_option_validate(
	const CraftConfigOption  *option,
	const gchar           *value,
	GError               **error
);

gchar **
craft_config_option_get_choices(
	const CraftConfigOption *option
);

gchar *
craft_config_option_get_title(
	const CraftConfigOption *option
);

gchar *
craft_config_schema_render_yaml(void);

gchar *
craft_config_schema_render_org(void);

G_END_DECLS

#endif /* CRAFT_CONFIG_SCHEMA_H */

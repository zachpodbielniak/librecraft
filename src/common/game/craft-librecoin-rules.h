/* craft-librecoin-rules.h - what mining pays, what the exchange asks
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

/**
 * CraftLibrecoinRules: (skip)
 *
 * data/librecoin.yaml.
 */
typedef struct
{
	gdouble reward;      /* a game day */
	guint   hours;       /* parts of a day it is paid in */
	gdouble halving;     /* game days */
	gdouble least;       /* a game day */
	gdouble tf;          /* the others', on the first day */
	gdouble growth;      /* a day */
	gdouble most_tf;
	gdouble start;       /* coins for one */
	gdouble depth;
	gdouble back;        /* a day */
	gdouble spread;
	gdouble least_rate;
	gdouble most_rate;
} CraftLibrecoinRules;

gboolean
craft_librecoin_rules_load(
	CraftLibrecoinRules  *rules,
	const gchar          *data_dir,
	GError              **error
);

gdouble
craft_librecoin_rules_reward(
	const CraftLibrecoinRules *rules,
	guint64                    hour
);

gdouble
craft_librecoin_rules_network(
	const CraftLibrecoinRules *rules,
	guint64                    hour
);

gdouble
craft_librecoin_rules_rate(
	const CraftLibrecoinRules *rules,
	gdouble                    moved
);

gint64
craft_librecoin_rules_cost(
	const CraftLibrecoinRules *rules,
	gdouble                    moved,
	gint64                     count
);

gint64
craft_librecoin_rules_worth(
	const CraftLibrecoinRules *rules,
	gdouble                    moved,
	gint64                     count
);

gdouble
craft_librecoin_rules_settle(
	const CraftLibrecoinRules *rules,
	gdouble                    moved
);

G_END_DECLS

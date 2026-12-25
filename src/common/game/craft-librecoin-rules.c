/* craft-librecoin-rules.c - what mining pays, what the exchange asks (0.91)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Pure arithmetic over data/librecoin.yaml.  Time is counted in the hours
 * that were paid out, not on the world's clock, so that /time and sleeping
 * change nothing.
 *
 * The price is start * e^(moved / depth), where "moved" is what was bought
 * less what was sold.  A trade costs the area under that curve: a big one
 * costs exactly what many small ones do, and buying and selling back always
 * loses the spread.
 */
#include "librecraft.h"

#include <math.h>
#include <yaml-glib.h>

/* a number of a section, within bounds; FALSE when it is not there or not one */
static gboolean
number(
	YamlMapping *top,
	const gchar *section,
	const gchar *key,
	gdouble      least,
	gdouble      most,
	gdouble     *out
){
	YamlMapping *m = yaml_mapping_has_member(top, section) ? yaml_mapping_get_mapping_member(top, section) : NULL;
	gdouble d = (m != NULL && yaml_mapping_has_member(m, key)) ? yaml_mapping_get_double_member(m, key) : NAN;

	if (!isfinite(d) || d < least || d > most)
		return FALSE;
	*out = d;
	return TRUE;
}

/**
 * craft_librecoin_rules_load: (skip)
 * @rules: (out caller-allocates): filled in
 * @data_dir: the data directory
 * @error: return location for a #GError
 *
 * Reads librecoin.yaml.
 *
 * Returns: %FALSE when it is missing or makes no sense
 */
gboolean
craft_librecoin_rules_load(
	CraftLibrecoinRules  *rules,
	const gchar          *data_dir,
	GError              **error
){
	g_autofree gchar *path = g_build_filename(data_dir, "librecoin.yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	YamlNode *root;
	YamlMapping *top;
	gdouble hours = 0.0;

	g_return_val_if_fail(rules != NULL, FALSE);
	memset(rules, 0, sizeof(*rules));
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	if (top == NULL || !number(top, "mining", "reward", 0.0, 1e9, &rules->reward) ||
	    !number(top, "mining", "hours", 1.0, 1200.0, &hours) || !number(top, "mining", "halving", 1.0, 1e6, &rules->halving) ||
	    !number(top, "mining", "least", 0.0, 1e9, &rules->least) || !number(top, "network", "tf", 0.0, 1e12, &rules->tf) ||
	    !number(top, "network", "growth", 0.0, 10.0, &rules->growth) || !number(top, "network", "most", 0.0, 1e12, &rules->most_tf) ||
	    !number(top, "exchange", "start", 0.001, 1e6, &rules->start) || !number(top, "exchange", "depth", 1.0, 1e9, &rules->depth) ||
	    !number(top, "exchange", "back", 0.0, 1.0, &rules->back) || !number(top, "exchange", "spread", 0.0, 0.9, &rules->spread) ||
	    !number(top, "exchange", "least", 0.001, rules->start, &rules->least_rate) ||
	    !number(top, "exchange", "most", rules->start, 1e6, &rules->most_rate))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY,
		            "%s: mining, network and exchange need all their numbers, the exchange's start between its least and most", path);
		return FALSE;
	}
	rules->hours = (guint)hours;
	return TRUE;
}

/**
 * craft_librecoin_rules_reward: (skip)
 * @rules: the rules
 * @hour: hours paid out so far
 *
 * Returns: librecoin shared out for the next hour
 */
gdouble
craft_librecoin_rules_reward(
	const CraftLibrecoinRules *rules,
	guint64                    hour
){
	gdouble halvings = floor((gdouble)hour / rules->hours / rules->halving);

	return MAX(rules->reward * pow(0.5, MIN(halvings, 1000.0)), rules->least) / rules->hours;
}

/**
 * craft_librecoin_rules_network: (skip)
 * @rules: the rules
 * @hour: hours paid out so far
 *
 * Returns: TF that everybody else mines with
 */
gdouble
craft_librecoin_rules_network(
	const CraftLibrecoinRules *rules,
	guint64                    hour
){
	gdouble tf = rules->tf * pow(1.0 + rules->growth, (gdouble)hour / rules->hours);

	return isfinite(tf) ? MIN(tf, MAX(rules->most_tf, rules->tf)) : MAX(rules->most_tf, rules->tf);
}

/**
 * craft_librecoin_rules_rate: (skip)
 * @rules: the rules
 * @moved: librecoin bought less those sold
 *
 * Returns: coins for one
 */
gdouble
craft_librecoin_rules_rate(
	const CraftLibrecoinRules *rules,
	gdouble                    moved
){
	return CLAMP(rules->start * exp(moved / rules->depth), rules->least_rate, rules->most_rate);
}

/* coins between two points of the curve; 0 when that leaves the price's bounds */
static gdouble
area(
	const CraftLibrecoinRules *rules,
	gdouble                    from,
	gdouble                    to
){
	if (to > rules->depth * log(rules->most_rate / rules->start) || from < rules->depth * log(rules->least_rate / rules->start))
		return 0.0;
	return rules->start * rules->depth * (exp(to / rules->depth) - exp(from / rules->depth));
}

/**
 * craft_librecoin_rules_cost: (skip)
 * @rules: the rules
 * @moved: librecoin bought less those sold
 * @count: how many to buy
 *
 * Returns: coins, rounded up; 0 when the exchange has not that many
 */
gint64
craft_librecoin_rules_cost(
	const CraftLibrecoinRules *rules,
	gdouble                    moved,
	gint64                     count
){
	gdouble coins = (count > 0) ? area(rules, moved, moved + (gdouble)count) : 0.0;

	return (coins > 0.0 && coins < 1e12) ? (gint64)ceil(coins * (1.0 + rules->spread)) : 0;
}

/**
 * craft_librecoin_rules_worth: (skip)
 * @rules: the rules
 * @moved: librecoin bought less those sold
 * @count: how many to sell
 *
 * Returns: coins, rounded down; 0 when the exchange takes no more, or they
 *   are not worth one
 */
gint64
craft_librecoin_rules_worth(
	const CraftLibrecoinRules *rules,
	gdouble                    moved,
	gint64                     count
){
	gdouble coins = (count > 0) ? area(rules, moved - (gdouble)count, moved) : 0.0;

	return (coins < 1e12) ? (gint64)floor(coins * (1.0 - rules->spread)) : 0;
}

/**
 * craft_librecoin_rules_settle: (skip)
 * @rules: the rules
 * @moved: librecoin bought less those sold
 *
 * Returns: what is left of that an hour later
 */
gdouble
craft_librecoin_rules_settle(
	const CraftLibrecoinRules *rules,
	gdouble                    moved
){
	return moved * pow(1.0 - rules->back, 1.0 / rules->hours);
}

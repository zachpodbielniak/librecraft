/* craft-ip.h - addresses, networks and rules of the game's own internet
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_IP_H
#define CRAFT_IP_H

#if !defined(LIBRECRAFT_INSIDE) && !defined(LIBRECRAFT_COMPILATION)
#error "Only <librecraft.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * CRAFT_IP_NONE:
 *
 * No address.
 */
#define CRAFT_IP_NONE (0u)

/**
 * CRAFT_IP_TEXT:
 *
 * Room for an address or network as text, its end included.
 */
#define CRAFT_IP_TEXT (20)

/**
 * CraftIpNet:
 * @address: its first address
 * @bits: how many bits all its addresses share, 0 to 32
 *
 * A network: 10.4.2.0/24.
 */
typedef struct
{
	guint32 address;
	guint   bits;
} CraftIpNet;

/**
 * CraftIpRule:
 * @allow: let it by, else refuse it
 * @from: where it comes from (0.0.0.0/0: anywhere)
 * @to: where it goes
 * @port_low: the first port it holds for
 * @port_high: the last
 *
 * One line of a firewall.  The first that fits decides.
 */
typedef struct
{
	gboolean   allow;
	CraftIpNet from;
	CraftIpNet to;
	guint      port_low;
	guint      port_high;
} CraftIpRule;

/**
 * CRAFT_IP_MAX_RULES:
 *
 * The most lines a firewall may have.
 */
#define CRAFT_IP_MAX_RULES (64)

gboolean
craft_ip_parse(
	const gchar *text,
	guint32     *address
);

gchar *
craft_ip_format(
	guint32  address,
	gchar   *out
);

gboolean
craft_ip_net_parse(
	const gchar *text,
	CraftIpNet  *net
);

gchar *
craft_ip_net_format(
	const CraftIpNet *net,
	gchar            *out
);

gboolean
craft_ip_net_has(
	const CraftIpNet *net,
	guint32           address
);

gboolean
craft_ip_net_overlaps(
	const CraftIpNet *a,
	const CraftIpNet *b
);

guint32
craft_ip_net_size(
	const CraftIpNet *net
);

guint32
craft_ip_net_pick(
	const CraftIpNet *net,
	GHashTable       *taken,
	guint32           wanted
);

guint32
craft_ip_translate(
	const CraftIpNet *from,
	const CraftIpNet *to,
	guint32           address
);

gboolean
craft_ip_is_private(
	guint32 address
);

gboolean
craft_ip_rule_parse(
	const gchar *text,
	CraftIpRule *rule,
	const gchar **why
);

gchar *
craft_ip_rule_format(
	const CraftIpRule *rule
);

gboolean
craft_ip_rules_allow(
	const CraftIpRule *rules,
	guint              n_rules,
	gboolean           otherwise,
	guint32            from,
	guint32            to,
	guint              port
);

gboolean
craft_ip_name_is_valid(
	const gchar *name
);

G_END_DECLS

#endif /* CRAFT_IP_H */

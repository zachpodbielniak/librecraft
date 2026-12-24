/* craft-ip.c - addresses, networks and rules of the game's own internet
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Numbers and text only: nothing here knows of blocks, players or the real
 * network, and no address made here is ever given to a socket.  They look
 * like IPv4 addresses because that is what people know; they are read and
 * written by this file alone, never by the operating system, so that an
 * odd way to write one (010.0.0.1, 0x7f.1) is refused and not guessed at.
 */
#include "librecraft.h"

#include <string.h>

static guint32
mask_of(
	guint bits
){
	return (bits == 0) ? 0u : (bits >= 32) ? 0xffffffffu : ~(0xffffffffu >> bits);
}

/* a decimal number without a sign or leading zeros, at most @max; moves @text past it */
static gboolean
number(
	const gchar **text,
	guint         max,
	guint        *out
){
	const gchar *p = *text;
	guint n = 0;

	if (!g_ascii_isdigit(*p) || (p[0] == '0' && g_ascii_isdigit(p[1])))
		return FALSE;
	while (g_ascii_isdigit(*p))
	{
		n = n * 10 + (guint)(*p++ - '0');
		if (n > max)
			return FALSE;
	}
	*out = n;
	*text = p;
	return TRUE;
}

static gboolean
read_address(
	const gchar **text,
	guint32      *address
){
	const gchar *p = *text;
	guint32 a = 0;
	guint i;

	for (i = 0; i < 4; i++)
	{
		guint part;

		if ((i > 0 && *p++ != '.') || !number(&p, 255, &part))
			return FALSE;
		a = (a << 8) | part;
	}
	*address = a;
	*text = p;
	return TRUE;
}

/**
 * craft_ip_parse: (skip)
 * @text: (nullable): "10.4.0.7"
 * @address: (out): the address
 *
 * Returns: whether @text is an address and nothing else
 */
gboolean
craft_ip_parse(
	const gchar *text,
	guint32     *address
){
	guint32 a;

	g_return_val_if_fail(address != NULL, FALSE);
	*address = CRAFT_IP_NONE;
	if (text == NULL || !read_address(&text, &a) || *text != '\0')
		return FALSE;
	*address = a;
	return TRUE;
}

/**
 * craft_ip_format: (skip)
 * @address: an address
 * @out: (out caller-allocates): %CRAFT_IP_TEXT bytes
 *
 * Returns: @out
 */
gchar *
craft_ip_format(
	guint32  address,
	gchar   *out
){
	g_snprintf(out, CRAFT_IP_TEXT, "%u.%u.%u.%u", address >> 24, (address >> 16) & 255u, (address >> 8) & 255u, address & 255u);
	return out;
}

/**
 * craft_ip_net_parse: (skip)
 * @text: (nullable): "10.4.0.0/16", "any", or an address alone (a network of one)
 * @net: (out caller-allocates): the network
 *
 * Bits of the address past the network's own are dropped: 10.4.7.7/16 is
 * 10.4.0.0/16.
 *
 * Returns: whether @text is a network
 */
gboolean
craft_ip_net_parse(
	const gchar *text,
	CraftIpNet  *net
){
	guint32 a;
	guint bits = 32;

	g_return_val_if_fail(net != NULL, FALSE);
	net->address = 0;
	net->bits = 0;
	if (g_strcmp0(text, "any") == 0)
		return TRUE;
	if (text == NULL || !read_address(&text, &a))
		return FALSE;
	if (*text == '/')
	{
		text++;
		if (!number(&text, 32, &bits))
			return FALSE;
	}
	if (*text != '\0')
		return FALSE;
	net->bits = bits;
	net->address = a & mask_of(bits);
	return TRUE;
}

/**
 * craft_ip_net_format: (skip)
 * @net: a network
 * @out: (out caller-allocates): %CRAFT_IP_TEXT bytes
 *
 * Returns: @out: "any" for all addresses, an address alone for a network of
 *   one, else address/bits
 */
gchar *
craft_ip_net_format(
	const CraftIpNet *net,
	gchar            *out
){
	if (net->bits == 0)
		g_strlcpy(out, "any", CRAFT_IP_TEXT);
	else
	{
		craft_ip_format(net->address, out);
		if (net->bits < 32)
			g_snprintf(out + strlen(out), CRAFT_IP_TEXT - strlen(out), "/%u", net->bits);
	}
	return out;
}

/**
 * craft_ip_net_has: (skip)
 * @net: a network
 * @address: an address
 *
 * Returns: whether @address is in it
 */
gboolean
craft_ip_net_has(
	const CraftIpNet *net,
	guint32           address
){
	return (address & mask_of(net->bits)) == net->address;
}

/**
 * craft_ip_net_overlaps: (skip)
 * @a: a network
 * @b: another
 *
 * Returns: whether any address is in both
 */
gboolean
craft_ip_net_overlaps(
	const CraftIpNet *a,
	const CraftIpNet *b
){
	guint32 mask = mask_of(MIN(a->bits, b->bits));

	return (a->address & mask) == (b->address & mask);
}

/**
 * craft_ip_net_size: (skip)
 * @net: a network
 *
 * Returns: how many addresses in it a machine may have: all but the first
 *   (the network's name) and the last (everyone in it)
 */
guint32
craft_ip_net_size(
	const CraftIpNet *net
){
	if (net->bits >= 31)
		return net->bits == 32 ? 1u : 2u;
	return (net->bits == 0) ? 0xfffffffeu : (1u << (32 - net->bits)) - 2u;
}

/**
 * craft_ip_net_pick: (skip)
 * @net: a network
 * @taken: (element-type guint32 gpointer): the addresses in use, as
 *   GUINT_TO_POINTER() keys
 * @wanted: an address to give when it is free, %CRAFT_IP_NONE for any
 *
 * The first few addresses are left for routers, so an address handed out
 * looks like 10.4.0.10.  Asking for the one a machine had gives it that
 * again: addresses do not wander.
 *
 * Returns: a free address of @net, %CRAFT_IP_NONE when it is full
 */
guint32
craft_ip_net_pick(
	const CraftIpNet *net,
	GHashTable       *taken,
	guint32           wanted
){
	guint32 size = craft_ip_net_size(net);
	guint32 skip = (size > 32) ? 10u : (net->bits < 31) ? 1u : 0u;
	guint32 i;

	g_return_val_if_fail(taken != NULL, CRAFT_IP_NONE);
	if (wanted != CRAFT_IP_NONE && craft_ip_net_has(net, wanted) && !g_hash_table_contains(taken, GUINT_TO_POINTER(wanted)))
		return wanted;
	/* no more looks than there can be taken ones, and one */
	for (i = 0; i < size && i <= g_hash_table_size(taken) + 1; i++)
	{
		guint32 a = net->address + skip + i;

		if (a < net->address || !craft_ip_net_has(net, a) || (net->bits < 31 && a == (net->address | ~mask_of(net->bits))))
			break;
		if (!g_hash_table_contains(taken, GUINT_TO_POINTER(a)))
			return a;
	}
	/* the ones kept for routers, before giving up */
	for (i = (net->bits < 31) ? 1u : 0u; i < skip; i++)
		if (!g_hash_table_contains(taken, GUINT_TO_POINTER(net->address + i)))
			return net->address + i;
	return CRAFT_IP_NONE;
}

/**
 * craft_ip_translate: (skip)
 * @from: a network
 * @to: another, of the same size
 * @address: an address of @from
 *
 * Two players who both use 10.0.0.0/16 can still meet: each sees the other
 * under another range, machine by machine.
 *
 * Returns: the address in @to that stands for @address
 */
guint32
craft_ip_translate(
	const CraftIpNet *from,
	const CraftIpNet *to,
	guint32           address
){
	return to->address | (address & ~mask_of(from->bits) & ~mask_of(to->bits));
}

/**
 * craft_ip_is_private: (skip)
 * @address: an address
 *
 * Returns: whether it is one of a player's own (10.x.x.x), not reachable
 *   over the public net
 */
gboolean
craft_ip_is_private(
	guint32 address
){
	return (address >> 24) == 10u;
}

/**
 * craft_ip_rule_parse: (skip)
 * @text: "allow|deny FROM to TO [port N[-M]]"
 * @rule: (out caller-allocates): the rule
 * @why: (out) (optional): what is wrong with it
 *
 * Returns: whether @text is a rule
 */
gboolean
craft_ip_rule_parse(
	const gchar  *text,
	CraftIpRule  *rule,
	const gchar **why
){
	g_auto(GStrv) w = g_strsplit(text != NULL ? text : "", " ", 0);
	const gchar *word[8];
	const gchar *reason = NULL;
	guint n = 0;
	guint i;

	g_return_val_if_fail(rule != NULL, FALSE);
	memset(rule, 0, sizeof(*rule));
	rule->port_high = 65535;
	for (i = 0; w[i] != NULL && n < G_N_ELEMENTS(word); i++)
		if (*w[i] != '\0')
			word[n++] = w[i];
	if (w[i] != NULL || (n != 4 && n != 6) || g_strcmp0(word[2], "to") != 0 || (n == 6 && g_strcmp0(word[4], "port") != 0))
		reason = "a rule is: allow|deny FROM to TO [port N or N-M]";
	else if (g_strcmp0(word[0], "allow") != 0 && g_strcmp0(word[0], "deny") != 0)
		reason = "a rule begins with allow or deny";
	else if (!craft_ip_net_parse(word[1], &rule->from) || !craft_ip_net_parse(word[3], &rule->to))
		reason = "that is no address or network (10.4.0.0/16, 10.4.0.7, any)";
	else if (n == 6)
	{
		const gchar *p = word[5];

		if (!number(&p, 65535, &rule->port_low))
			reason = "a port is a number up to 65535";
		else if (*p == '\0')
			rule->port_high = rule->port_low;
		else if (*p++ != '-' || !number(&p, 65535, &rule->port_high) || *p != '\0' || rule->port_high < rule->port_low)
			reason = "ports are written 80 or 8000-8010";
	}
	rule->allow = n > 0 && g_strcmp0(word[0], "allow") == 0;
	if (why != NULL)
		*why = reason;
	return reason == NULL;
}

/**
 * craft_ip_rule_format: (skip)
 * @rule: a rule
 *
 * Returns: (transfer full): it as text, as craft_ip_rule_parse() reads it
 */
gchar *
craft_ip_rule_format(
	const CraftIpRule *rule
){
	gchar from[CRAFT_IP_TEXT];
	gchar to[CRAFT_IP_TEXT];
	const gchar *verb = rule->allow ? "allow" : "deny";

	craft_ip_net_format(&rule->from, from);
	craft_ip_net_format(&rule->to, to);
	if (rule->port_low == 0 && rule->port_high == 65535)
		return g_strdup_printf("%s %s to %s", verb, from, to);
	if (rule->port_low == rule->port_high)
		return g_strdup_printf("%s %s to %s port %u", verb, from, to, rule->port_low);
	return g_strdup_printf("%s %s to %s port %u-%u", verb, from, to, rule->port_low, rule->port_high);
}

/**
 * craft_ip_rules_allow: (skip)
 * @rules: (array length=n_rules) (nullable): a firewall's lines
 * @n_rules: how many
 * @otherwise: what holds when none fits
 * @from: where something comes from
 * @to: where it goes
 * @port: to which port
 *
 * Returns: whether it may pass
 */
gboolean
craft_ip_rules_allow(
	const CraftIpRule *rules,
	guint              n_rules,
	gboolean           otherwise,
	guint32            from,
	guint32            to,
	guint              port
){
	guint i;

	/* Fix: CWE-636 - an address that is not known (a stranger's, passing through)
	 * fits every rule that refuses and only the open ones that allow */
	for (i = 0; i < n_rules; i++)
		if (((from == CRAFT_IP_NONE && !rules[i].allow) || craft_ip_net_has(&rules[i].from, from)) &&
		    ((to == CRAFT_IP_NONE && !rules[i].allow) || craft_ip_net_has(&rules[i].to, to)) && port >= rules[i].port_low &&
		    port <= rules[i].port_high)
			return rules[i].allow;
	return otherwise;
}

/**
 * craft_ip_name_is_valid: (skip)
 * @name: (nullable): one part of a name ("gpu3")
 *
 * Returns: whether it is 1 to 24 lower case letters, digits and hyphens,
 *   not at its ends, and could not be taken for an address
 */
gboolean
craft_ip_name_is_valid(
	const gchar *name
){
	gsize n = (name != NULL) ? strlen(name) : 0;
	gboolean letter = FALSE;
	gsize i;

	if (n < 1 || n > 24 || name[0] == '-' || name[n - 1] == '-')
		return FALSE;
	for (i = 0; i < n; i++)
	{
		if (!g_ascii_islower(name[i]) && !g_ascii_isdigit(name[i]) && name[i] != '-')
			return FALSE;
		letter = letter || g_ascii_islower(name[i]);
	}
	return letter;
}

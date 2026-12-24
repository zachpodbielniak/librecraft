/* test-ip.c - addresses, networks and rules of the game's own internet (0.84)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"

#include <string.h>

static guint32
ip(
	const gchar *text
){
	guint32 a;

	g_assert_true(craft_ip_parse(text, &a));
	return a;
}

static CraftIpNet
net(
	const gchar *text
){
	CraftIpNet n;

	g_assert_true(craft_ip_net_parse(text, &n));
	return n;
}

static void
test_addresses(void)
{
	static const gchar *const bad[] = { "", "10", "10.0.0", "10.0.0.", "10.0.0.256", "10.0.0.1.2", "010.0.0.1", "10.0.0.01", "0x0a.0.0.1",
	                                    " 10.0.0.1", "10.0.0.1 ", "10.0.0.-1", "10.0.0.1\n", "99999999999.0.0.1", "a.b.c.d", "10..0.1" };
	gchar text[CRAFT_IP_TEXT];
	guint32 a;
	guint i;

	g_assert_cmpuint(ip("10.4.0.7"), ==, 0x0a040007u);
	g_assert_cmpstr(craft_ip_format(0xffffffffu, text), ==, "255.255.255.255");
	g_assert_false(craft_ip_parse(NULL, &a));
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_test_message("\"%s\"", bad[i]);
		g_assert_false(craft_ip_parse(bad[i], &a));
		g_assert_cmpuint(a, ==, CRAFT_IP_NONE);
	}
	for (i = 0; i < 1000; i++)
	{
		guint32 r = g_test_rand_int();

		g_assert_cmpuint(ip(craft_ip_format(r, text)), ==, r);
	}
	g_assert_true(craft_ip_is_private(ip("10.255.1.1")));
	g_assert_false(craft_ip_is_private(ip("100.64.0.10")));
}

static void
test_networks(void)
{
	CraftIpNet n = net("10.4.7.7/16");
	CraftIpNet any = net("any");
	CraftIpNet one = net("10.4.0.7");
	gchar text[CRAFT_IP_TEXT];

	/* bits past its own are dropped */
	g_assert_cmpstr(craft_ip_net_format(&n, text), ==, "10.4.0.0/16");
	g_assert_cmpstr(craft_ip_net_format(&any, text), ==, "any");
	g_assert_cmpstr(craft_ip_net_format(&one, text), ==, "10.4.0.7");
	g_assert_true(craft_ip_net_has(&n, ip("10.4.255.255")));
	g_assert_false(craft_ip_net_has(&n, ip("10.5.0.0")));
	g_assert_true(craft_ip_net_has(&any, ip("1.2.3.4")));
	g_assert_true(craft_ip_net_overlaps(&n, &one));
	g_assert_true(craft_ip_net_overlaps(&any, &n));
	g_assert_false(craft_ip_net_parse("10.0.0.0/33", &n));
	g_assert_false(craft_ip_net_parse("10.0.0.0/", &n));
	g_assert_false(craft_ip_net_parse("10.0.0.0/8/8", &n));
	n = net("10.1.0.0/16");
	one = net("10.2.0.0/16");
	g_assert_false(craft_ip_net_overlaps(&n, &one));
	/* the same machine, seen under another range */
	any = net("10.255.0.0/16");
	g_assert_cmpuint(craft_ip_translate(&n, &any, ip("10.1.3.9")), ==, ip("10.255.3.9"));
	g_assert_cmpuint(craft_ip_translate(&any, &n, ip("10.255.3.9")), ==, ip("10.1.3.9"));
}

static void
test_pick(void)
{
	g_autoptr(GHashTable) taken = g_hash_table_new(g_direct_hash, g_direct_equal);
	CraftIpNet n = net("10.4.2.0/24");
	CraftIpNet tiny = net("10.4.2.0/30");
	guint i;

	g_assert_cmpuint(craft_ip_net_pick(&n, taken, 0), ==, ip("10.4.2.10"));
	/* the one it had, when it is free and of this network */
	g_assert_cmpuint(craft_ip_net_pick(&n, taken, ip("10.4.2.77")), ==, ip("10.4.2.77"));
	g_assert_cmpuint(craft_ip_net_pick(&n, taken, ip("10.9.2.77")), ==, ip("10.4.2.10"));
	for (i = 0; i < 254; i++)
	{
		guint32 a = craft_ip_net_pick(&n, taken, 0);

		g_assert_cmpuint(a, !=, 0);
		g_assert_true(craft_ip_net_has(&n, a));
		g_assert_cmpuint(a & 255u, !=, 0);
		g_assert_cmpuint(a & 255u, !=, 255);
		g_assert_true(g_hash_table_add(taken, GUINT_TO_POINTER(a)));
	}
	g_assert_cmpuint(craft_ip_net_pick(&n, taken, 0), ==, CRAFT_IP_NONE);
	g_hash_table_remove_all(taken);
	g_assert_cmpuint(craft_ip_net_size(&tiny), ==, 2);
	for (i = 0; i < 2; i++)
		g_assert_true(g_hash_table_add(taken, GUINT_TO_POINTER(craft_ip_net_pick(&tiny, taken, 0))));
	g_assert_cmpuint(craft_ip_net_pick(&tiny, taken, 0), ==, CRAFT_IP_NONE);
}

static void
test_rules(void)
{
	static const gchar *const good[] = { "allow any to any", "deny 10.4.0.0/16 to 10.5.0.7 port 80", "allow any to any port 8000-8010" };
	static const gchar *const bad[] = { "", "allow", "allow any any", "permit any to any", "allow 10.4.0.0/40 to any", "allow any to any port 70000",
	                                    "allow any to any port 90-80", "allow any to any port x", "allow any to any port 80 now", "allow any from any" };
	CraftIpRule rules[2];
	const gchar *why = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(good); i++)
	{
		g_autofree gchar *back = NULL;

		g_assert_true(craft_ip_rule_parse(good[i], &rules[0], NULL));
		back = craft_ip_rule_format(&rules[0]);
		g_assert_cmpstr(back, ==, good[i]);
	}
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_test_message("\"%s\"", bad[i]);
		g_assert_false(craft_ip_rule_parse(bad[i], &rules[0], &why));
		g_assert_nonnull(why);
	}
	/* the first that fits decides */
	g_assert_true(craft_ip_rule_parse("allow 10.4.0.9 to any port 22", &rules[0], NULL));
	g_assert_true(craft_ip_rule_parse("deny any to any port 1-1024", &rules[1], NULL));
	g_assert_true(craft_ip_rules_allow(rules, 2, TRUE, ip("10.4.0.9"), ip("10.4.1.1"), 22));
	g_assert_false(craft_ip_rules_allow(rules, 2, TRUE, ip("10.4.0.8"), ip("10.4.1.1"), 22));
	g_assert_true(craft_ip_rules_allow(rules, 2, TRUE, ip("10.4.0.8"), ip("10.4.1.1"), 2000));
	g_assert_false(craft_ip_rules_allow(rules, 2, FALSE, ip("10.4.0.8"), ip("10.4.1.1"), 2000));
	g_assert_true(craft_ip_rules_allow(NULL, 0, TRUE, 1, 2, 3));
	/* an address nobody knows: what refuses holds, what allows does not */
	g_assert_true(craft_ip_rule_parse("allow 10.4.0.9 to any", &rules[0], NULL));
	g_assert_true(craft_ip_rule_parse("deny any to 10.6.0.0/16", &rules[1], NULL));
	g_assert_false(craft_ip_rules_allow(rules, 2, TRUE, CRAFT_IP_NONE, CRAFT_IP_NONE, 80));
	g_assert_false(craft_ip_rules_allow(rules, 1, FALSE, CRAFT_IP_NONE, ip("10.4.1.1"), 80));
	g_assert_true(craft_ip_rules_allow(rules, 2, TRUE, CRAFT_IP_NONE, ip("10.4.1.1"), 80));
}

static void
test_names(void)
{
	static const gchar *const good[] = { "gpu3", "north-1", "a", "3d" };
	static const gchar *const bad[] = { "", "GPU", "-a", "a-", "10", "a.b", "a b", "\xc3\xa9", "abcdefghijklmnopqrstuvwxy" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(good); i++)
		g_assert_true(craft_ip_name_is_valid(good[i]));
	for (i = 0; i < G_N_ELEMENTS(bad); i++)
		g_assert_false(craft_ip_name_is_valid(bad[i]));
	g_assert_false(craft_ip_name_is_valid(NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ip/addresses", test_addresses);
	g_test_add_func("/ip/networks", test_networks);
	g_test_add_func("/ip/pick", test_pick);
	g_test_add_func("/ip/rules", test_rules);
	g_test_add_func("/ip/names", test_names);
	return g_test_run();
}

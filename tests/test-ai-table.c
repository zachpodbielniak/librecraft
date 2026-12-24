/* test-ai-table.c - what compute buys of AI, and the owner's daily limits (0.86)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "librecraft.h"

#include <glib/gstdio.h>

static void
test_tiers(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftAiTable) t = craft_ai_table_load(g_getenv("LIBRECRAFT_DATADIR"), &error);
	const CraftAiTier *small;
	const CraftAiTier *top;

	g_assert_no_error(error);
	g_assert_null(craft_ai_table_tier_for(t, 9.9));
	small = craft_ai_table_tier_for(t, 10.0);
	g_assert_true(small == craft_ai_table_get_tier(t, 0));
	/* a workstation feels like one: half a minute for a short answer */
	g_assert_cmpfloat_with_epsilon(craft_ai_tier_seconds(small, 1000, 10.0), 30.0, 0.01);
	/* only a datacenter builds */
	g_assert_cmpint(craft_ai_table_tier_for(t, 39999.0)->tools, <, CRAFT_AI_TOOLS_BUILD);
	g_assert_cmpint(craft_ai_table_tier_for(t, 40000.0)->tools, ==, CRAFT_AI_TOOLS_BUILD);
	top = craft_ai_table_tier_for(t, 1e12);
	g_assert_true(top->free);
	g_assert_cmpfloat(craft_ai_tier_seconds(top, 100000, 400000.0), ==, 0.0);
}

/* a file that would put options on a command line, or is out of order */
static void
test_bad_files(void)
{
	static const gchar *const bad[] = {
		"tiers: []\n",
		"tiers:\n  - { name: a, gpu: 1, provider: claude-code, model: --dangerously, effort: low, jobs: 1, words: 10, cost: 1, tools: read }\n",
		"tiers:\n  - { name: a, gpu: 1, provider: \"claude-code -x\", model: m, effort: low, jobs: 1, words: 10, cost: 1, tools: read }\n",
		"tiers:\n  - { name: a, gpu: 1, provider: claude-code, model: m, effort: low, jobs: 1, words: 10, cost: 1, tools: everything }\n",
		"tiers:\n  - { name: a, gpu: 5, provider: claude-code, model: m, effort: low, jobs: 1, words: 10, cost: 1, tools: read }\n"
		"  - { name: b, gpu: 5, provider: claude-code, model: m, effort: low, jobs: 1, words: 10, cost: 1, tools: read }\n"
	};
	g_autofree gchar *dir = g_dir_make_tmp("craft-ai-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "ai.yaml", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(g_file_set_contents(path, bad[i], -1, NULL));
		g_assert_null(craft_ai_table_load(dir, &error));
		g_assert_error(error, CRAFT_ERROR, CRAFT_ERROR_REGISTRY);
	}
	g_unlink(path);
	g_rmdir(dir);
}

static void
test_limits(void)
{
	static const CraftAiLimits limits = { 4, 10000, 3, 6000 };
	static const CraftAiLimits none = { 0, 0, 0, 0 };
	g_autoptr(CraftAiLedger) l = craft_ai_ledger_new();
	guint64 requests;
	guint64 tokens;

	/* two at once are counted at their largest: the third does not fit */
	g_assert_true(craft_ai_ledger_reserve(l, &limits, "Ann", 3000, 100));
	g_assert_true(craft_ai_ledger_reserve(l, &limits, "ANN", 3000, 100));
	g_assert_false(craft_ai_ledger_reserve(l, &limits, "ann", 1, 100));
	/* what was not used comes back */
	craft_ai_ledger_settle(l, "Ann", 3000, 500, 100);
	g_assert_true(craft_ai_ledger_reserve(l, &limits, "Ann", 2500, 100));
	g_assert_false(craft_ai_ledger_reserve(l, &limits, "Ann", 1, 100));
	/* the server's own limit holds for a player who has asked for nothing */
	g_assert_false(craft_ai_ledger_reserve(l, &limits, "Bob", 4001, 100));
	g_assert_true(craft_ai_ledger_reserve(l, &limits, "Bob", 4000, 100));
	g_assert_false(craft_ai_ledger_reserve(l, &limits, "Cleo", 0, 100));
	craft_ai_ledger_get_usage(l, NULL, 100, &requests, &tokens);
	g_assert_cmpuint(requests, ==, 4);
	g_assert_cmpuint(tokens, ==, 10000);
	/* sizes that would wrap around are refused */
	g_assert_false(craft_ai_ledger_reserve(l, &limits, "Ann", G_MAXUINT64, 101));
	/* a new day; a clock set back is none */
	g_assert_true(craft_ai_ledger_reserve(l, &limits, "Ann", 6000, 101));
	g_assert_false(craft_ai_ledger_reserve(l, &limits, "Ann", 6000, 100));
	/* an answer from yesterday changes nothing today */
	craft_ai_ledger_settle(l, "Ann", 2500, 0, 100);
	craft_ai_ledger_get_usage(l, "Ann", 101, &requests, &tokens);
	g_assert_cmpuint(tokens, ==, 6000);
	g_assert_true(craft_ai_ledger_reserve(l, &none, "Ann", 1000000, 101));
}

/* only what gives up its own shell and files may answer */
static void
test_providers(void)
{
	g_autoptr(CraftAiTable) t = craft_ai_table_load(g_getenv("LIBRECRAFT_DATADIR"), NULL);
	g_autoptr(GError) codex = NULL;
	g_autoptr(GError) unknown = NULL;
	guint i;

	g_assert_false(craft_ai_check_provider("sh", &unknown));
	g_assert_error(unknown, CRAFT_ERROR, CRAFT_ERROR_CONFIG);
	if (!craft_ai_is_built_in())
		return;
	for (i = 0; i < craft_ai_table_get_n_tiers(t); i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(craft_ai_check_provider(craft_ai_table_get_tier(t, i)->provider, &error));
		g_assert_no_error(error);
	}
	g_assert_false(craft_ai_check_provider("codex-cli", &codex));
	g_assert_error(codex, CRAFT_ERROR, CRAFT_ERROR_DENIED);
}

/* a restart is no new day */
static void
test_restart(void)
{
	static const CraftAiLimits limits = { 10, 10000, 1, 0 };
	g_autoptr(CraftAiLedger) a = craft_ai_ledger_new();
	g_autoptr(CraftAiLedger) b = craft_ai_ledger_new();
	g_autoptr(GVariant) state = NULL;
	g_autoptr(GVariant) other = g_variant_ref_sink(g_variant_new_string("nonsense"));

	g_assert_true(craft_ai_ledger_reserve(a, &limits, "Ann", 100, 7));
	state = g_variant_ref_sink(craft_ai_ledger_save(a));
	craft_ai_ledger_restore(b, state);
	craft_ai_ledger_restore(b, other);
	g_assert_false(craft_ai_ledger_reserve(b, &limits, "Ann", 100, 7));
	g_assert_true(craft_ai_ledger_reserve(b, &limits, "Bob", 100, 7));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-table/tiers", test_tiers);
	g_test_add_func("/ai-table/bad-files", test_bad_files);
	g_test_add_func("/ai-table/limits", test_limits);
	g_test_add_func("/ai-table/providers", test_providers);
	g_test_add_func("/ai-table/restart", test_restart);
	return g_test_run();
}

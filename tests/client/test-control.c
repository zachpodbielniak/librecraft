/* test-control.c - the control surface, the brain's decisions, judgments (0.97)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"
#include "client/craft-control-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* ── the decision table ──────────────────────────────────────────────── */

static void
test_decide(void)
{
	const CraftBrainSense calm = { FALSE, FALSE, 20.0, 20.0, 20.0, -1.0, FALSE, FALSE, FALSE, CRAFT_BRAIN_STEP_NONE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE };
	CraftBrainSense s = calm;

	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_ROAM);
	s.loot = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_LOOT);
	/* the guide before loot, once it is understood */
	s.step = CRAFT_BRAIN_STEP_CRAFT;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_THINK);
	s.understood = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.step_rests = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_LOOT);
	/* the body's needs before the guide, and only with something to meet them */
	s = calm;
	s.step = CRAFT_BRAIN_STEP_CRAFT;
	s.understood = TRUE;
	s.food = 5.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIND_FOOD);
	s.food_rests = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.meal = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_EAT);
	/* what it lost comes before the guide; the night before both, a meal before the night */
	s.lost = TRUE;
	s.meal = FALSE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FETCH);
	s.food_rests = FALSE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIND_FOOD);
	s.night = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_NIGHT);
	s.meal = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_EAT);
	s.water = 8.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_EAT);
	s.drink = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_DRINK);
	s.health = 9.0;
	s.medicine = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_HEAL);
	/* an open window is in the way of all of that; an enemy of everything */
	s.window = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_CLOSE);
	s.foe = 5.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIGHT);
	s.health = 4.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FLEE);
	s.foe = 12.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_CLOSE);
	s.dead = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_RESPAWN);
	g_assert_cmpstr(craft_brain_rule_to_string(CRAFT_BRAIN_RULE_FIND_FOOD), ==, "find-food");
	g_assert_cmpstr(craft_brain_rule_to_string(CRAFT_BRAIN_RULE_ROAM), ==, "roam");
}

/* what steps mean by their words alone */
static void
test_words(void)
{
	static const struct { const gchar *title; CraftBrainStep step; } titles[] = {
		{ "Gather wood", CRAFT_BRAIN_STEP_GATHER }, { "Make planks", CRAFT_BRAIN_STEP_CRAFT }, { "Place the crafting table", CRAFT_BRAIN_STEP_PLACE },
		{ "Mine stone", CRAFT_BRAIN_STEP_GATHER }, { "Search a building", CRAFT_BRAIN_STEP_SEARCH }, { "Eat something", CRAFT_BRAIN_STEP_CONSUME },
		{ "Drink", CRAFT_BRAIN_STEP_CONSUME }, { "See the morning", CRAFT_BRAIN_STEP_WAIT }, { "Loot the station", CRAFT_BRAIN_STEP_SEARCH },
		{ "Keep the best safe", CRAFT_BRAIN_STEP_STOW }, { "Meet a trader", CRAFT_BRAIN_STEP_GO }
	};
	static const gchar *const names[] = { "#logs", "#planks", "stone", "stone_pickaxe", "cobblestone", "crafting_table", "table", "stick", "torch", "coal", NULL };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(titles); i++)
		g_assert_cmpint(craft_brain_read_step(titles[i].title, ""), ==, titles[i].step);
	/* the longest name that stands there, in one or in many, in the text's order */
	{
		g_autoptr(GPtrArray) a = craft_brain_named_in("Make a stone pickaxe with cobblestone. Four logs and some torches; two planks on the crafting table.", names, 24);

		g_assert_cmpuint(a->len, ==, 6);
		g_assert_cmpstr(g_ptr_array_index(a, 0), ==, "stone_pickaxe");
		g_assert_cmpstr(g_ptr_array_index(a, 1), ==, "cobblestone");
		g_assert_cmpstr(g_ptr_array_index(a, 2), ==, "#logs");
		g_assert_cmpstr(g_ptr_array_index(a, 3), ==, "torch");
		g_assert_cmpstr(g_ptr_array_index(a, 4), ==, "#planks");
		g_assert_cmpstr(g_ptr_array_index(a, 5), ==, "crafting_table");
	}
	{
		g_autoptr(GPtrArray) a = craft_brain_named_in("Nothing of the kind, not even sticky.", names, 24);

		g_assert_cmpuint(a->len, ==, 0);
	}
	{
		g_autoptr(GPtrArray) a = craft_brain_named_in("stone, stick and coal", names, 2);

		g_assert_cmpuint(a->len, ==, 2);
	}
}

/* ── judgments, by a stand-in: no test asks a model ──────────────────── */

typedef struct
{
	guint    asked;
	gboolean done;
	gboolean ok;
} Heard;

static const gchar *
stand_in(
	const gchar         *state,
	const gchar         *id,
	const gchar * const *labels,
	gdouble             *probability,
	gpointer             user_data
){
	Heard *h = user_data;

	h->asked++;
	g_assert_nonnull(strstr(state, "pickaxe"));
	*probability = (g_strcmp0(id, "named") == 0) ? 0.9 : 0.8;
	return (labels != NULL) ? labels[1] : NULL;
}

static void
on_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Heard *h = user_data;
	g_autoptr(GError) error = NULL;

	h->ok = craft_judge_ask_finish(CRAFT_JUDGE(source), result, &error);
	h->done = TRUE;
}

static void
test_judge(void)
{
	static const gchar *const labels[] = { "gather", "craft", NULL };
	static const gchar *const means[] = { "Collect something.", "Make something.", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftJudge) judge = craft_judge_new("none", NULL, &error);
	g_autoptr(CraftJudge) nobody = NULL;
	Heard h = { 0, FALSE, FALSE };

	g_assert_no_error(error);
	/* with nobody to ask, a question is an error and no "no" */
	craft_judge_begin(judge, "Make a pickaxe");
	g_assert_true(craft_judge_add_choice(judge, "kind", "What is asked for?", labels, means, &error));
	craft_judge_ask_async(judge, NULL, on_answer, &h);
	while (!h.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_false(h.ok);
	g_assert_null(craft_judge_get_choice(judge, "kind"));
	/* with a stand-in: its answers, and none for what was not asked */
	h.done = FALSE;
	craft_judge_set_stand_in(judge, stand_in, &h);
	craft_judge_begin(judge, "Make a pickaxe");
	g_assert_true(craft_judge_add_choice(judge, "kind", "What is asked for?", labels, means, &error));
	g_assert_true(craft_judge_add_noul(judge, "named", "Is it named?", "It is.", "Only described.", &error));
	craft_judge_ask_async(judge, NULL, on_answer, &h);
	while (!h.done)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(h.ok);
	g_assert_cmpuint(h.asked, ==, 2);
	g_assert_cmpstr(craft_judge_get_choice(judge, "kind"), ==, "craft");
	g_assert_cmpfloat_with_epsilon(craft_judge_get_probability(judge, "named"), 0.9, 1e-9);
	g_assert_cmpfloat(craft_judge_get_probability(judge, "something else"), ==, 0.0);
	g_assert_cmpuint(craft_judge_get_asked(judge), ==, 2);
	/* a provider nobody knows */
	nobody = craft_judge_new("an oracle", NULL, &error);
	g_assert_null(nobody);
	/* (built without AI it says that instead) */
	g_assert_nonnull(error);
	g_assert_true(error->domain == CRAFT_ERROR);
}

/* ── the input layer and the tools, without a window ─────────────────── */

static void
test_input(void)
{
	craft_input_set_controlled(TRUE);
	/* a tap lasts one frame, however long that is, and is seen in it */
	craft_input_hold(KEY_E, 0.0);
	g_assert_false(craft_input_key_pressed(KEY_E));
	craft_input_begin(2.0);
	g_assert_true(craft_input_key_pressed(KEY_E));
	g_assert_true(craft_input_key_down(KEY_E));
	craft_input_begin(2.0);
	g_assert_false(craft_input_key_pressed(KEY_E));
	g_assert_false(craft_input_key_down(KEY_E));
	/* held: pressed once, down until let go */
	craft_input_hold(KEY_W, 10.0);
	craft_input_begin(0.1);
	g_assert_true(craft_input_key_pressed(KEY_W));
	craft_input_begin(0.1);
	g_assert_false(craft_input_key_pressed(KEY_W));
	g_assert_true(craft_input_key_down(KEY_W));
	craft_input_release(KEY_W);
	g_assert_false(craft_input_key_down(KEY_W));
	/* what is typed comes out a letter at a time */
	craft_input_type("ab");
	g_assert_cmpint(craft_input_char(), ==, 'a');
	g_assert_cmpint(craft_input_char(), ==, 'b');
	g_assert_cmpint(craft_input_char(), ==, 0);
	craft_input_set_controlled(FALSE);
}

static void
test_tools(void)
{
	static const gchar *const need[] = {
		"state", "screen", "messages", "find", "recipe", "screenshot", "sight", "world", "connect", "config", "stop", "quit", "look", "walk", "dig", "use",
		"place", "fight", "craft", "smelt", "hold", "stow", "drop", "drive", "surface", "key", "click", "type", "scroll", "say", "wait", "respawn", "brain", NULL
	};
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	CraftControl *control = craft_control_new(client);
	guint i;

	for (i = 0; need[i] != NULL; i++)
		if (lrg_command_registry_lookup(control->registry, need[i]) == NULL)
			g_error("no tool is called %s", need[i]);
	/* and the reference has them all: tools/craft-control-docs.sh writes it */
	{
		g_autofree gchar *path = g_build_filename(CRAFT_TEST_SRCDIR, "docs", "control", "tools.org", NULL);
		g_autofree gchar *page = NULL;
		g_autoptr(GError) error = NULL;

		g_file_get_contents(path, &page, NULL, &error);
		g_assert_no_error(error);
		for (i = 0; need[i] != NULL; i++)
		{
			g_autofree gchar *head = g_strdup_printf("\n* %s\n", need[i]);

			if (strstr(page, head) == NULL)
				g_error("docs/control/tools.org does not have %s", need[i]);
		}
	}
	/* out of a world the body's tools are refused, with a reason */
	{
		g_autoptr(JsonObject) params = json_object_new();
		g_autoptr(LrgCommandCall) call = NULL;

		json_object_set_string_member(params, "item", "stick");
		call = lrg_command_registry_invoke(control->registry, "craft", params, "test");
		g_assert_true(lrg_command_call_is_done(call));
		g_assert_nonnull(lrg_command_call_get_error(call));
		g_assert_cmpstr(lrg_command_call_get_error(call)->message, !=, "");
	}
	/* the brain: off until it is told, and it says so */
	{
		g_autoptr(JsonObject) params = json_object_new();
		g_autoptr(LrgCommandCall) call = lrg_command_registry_invoke(control->registry, "brain", params, "test");
		JsonObject *o;

		g_assert_true(lrg_command_call_is_done(call));
		g_assert_null(lrg_command_call_get_error(call));
		o = json_node_get_object(lrg_command_call_get_result(call));
		g_assert_false(json_object_get_boolean_member(o, "on"));
		g_assert_cmpuint(json_array_get_length(json_object_get_array_member(o, "journal")), ==, 0);
	}
	craft_control_free(control);
}

/* names in lines are read as words, and what is no name stays */
static void
test_pretty(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;

	if (client->registry == NULL)
		client->registry = craft_blocks_load(NULL, &error);
	if (client->items == NULL)
		client->items = craft_item_registry_load(client->registry, NULL, &error);
	g_assert_no_error(error);
	a = craft_client_pretty(client, "level 2 needs: 32 oak_planks 8 iron_ingot 12 round_9mm_fmj");
	g_assert_cmpstr(a, ==, "level 2 needs: 32 oak planks 8 iron ingot 12 9mm FMJ round");
	b = craft_client_pretty(client, "my_own_file and gpu3.north are left alone");
	g_assert_cmpstr(b, ==, "my_own_file and gpu3.north are left alone");
	g_assert_cmpstr(craft_client_item_label(client, craft_item_registry_lookup(client->items, "jungle_log")), ==, "Jungle log");
	g_assert_cmpstr(craft_client_item_label(client, CRAFT_ITEM_NONE), ==, "");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/client/control/decide", test_decide);
	g_test_add_func("/client/control/words", test_words);
	g_test_add_func("/client/control/judge", test_judge);
	g_test_add_func("/client/control/input", test_input);
	g_test_add_func("/client/control/tools", test_tools);
	g_test_add_func("/client/control/pretty", test_pretty);
	return g_test_run();
}

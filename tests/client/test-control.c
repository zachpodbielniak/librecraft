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
	const CraftBrainSense calm = { FALSE, FALSE, 20.0, 20.0, 20.0, -1.0, 0, FALSE, FALSE, FALSE, CRAFT_BRAIN_STEP_NONE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, FALSE };
	CraftBrainSense s = calm;

	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_ROAM);
	/* (somebody with a gun: back at them with one, else away, however well it is) */
	s.foe = 8.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIGHT);
	s.unarmed = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FLEE);
	s = calm;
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
	/* (in good time: at 12, and an animal it passes at any time) */
	s.food = 12.5;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.game = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIND_FOOD);
	s.game = FALSE;
	s.food = 12.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIND_FOOD);
	s.food_rests = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.meal = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_EAT);
	/* (hurt, it eats up to 18: under that nothing heals; at 14 it stayed so) */
	s.food = 15.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.health = 14.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_EAT);
	s.food = 18.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	/* (badly hurt and with nothing to eat it looks for some until it heals) */
	s.meal = FALSE;
	s.food_rests = FALSE;
	s.food = 17.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.health = 10.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIND_FOOD);
	s.food = 18.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_STEP);
	s.food_rests = TRUE;
	s.meal = TRUE;
	s.health = 20.0;
	s.food = 12.0;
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
	/* (0.106: it fought on from fourteen down to two; now it leaves at eight) */
	s.health = 8.5;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIGHT);
	s.health = 8.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FLEE);
	/* and from several at once sooner, but not with most of its health left */
	s.health = 10.0;
	s.foes = 1;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIGHT);
	s.foes = 2;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FLEE);
	s.health = 15.0;
	s.foes = 9;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FIGHT);
	s.foes = 0;
	s.health = 4.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_FLEE);
	s.foe = 12.0;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_CLOSE);
	s.dead = TRUE;
	g_assert_cmpint(craft_brain_decide(&s), ==, CRAFT_BRAIN_RULE_RESPAWN);
	g_assert_cmpstr(craft_brain_rule_to_string(CRAFT_BRAIN_RULE_FIND_FOOD), ==, "find-food");
	g_assert_cmpstr(craft_brain_rule_to_string(CRAFT_BRAIN_RULE_ROAM), ==, "roam");
}

/* full pockets, and neither rubble nor flowers in them: what goes (0.116) */
static void
test_leftovers(void)
{
	static const gchar *const bag[] = { "iron_ingot", "prospector", NULL, "sand", "red_sand", "snow", "coal" };
	static const gchar *const two[] = { "prospector", "coal", "prospector" };
	static const gchar *const sands[] = { "sand", "red_sand", "sand" };
	static const guint counts[] = { 4, 1, 0, 11, 13, 3, 17 };
	static const guint ones[] = { 1, 5, 1 };
	static const guint heaps[] = { 7, 13, 9 };
	static const guint few[] = { 3, 2, 1 };

	/* what no step takes, unless the step speaks of it or it is being got */
	g_assert_cmpstr(craft_brain_leftover(bag, counts, 7, NULL, NULL), ==, "snow");
	/* then the smaller heap of sand, all its stacks counted together */
	g_assert_cmpstr(craft_brain_leftover(bag, counts, 7, "snow", NULL), ==, "sand");
	g_assert_cmpstr(craft_brain_leftover(bag, counts, 7, NULL, "make a wall of snow"), ==, "sand");
	g_assert_cmpstr(craft_brain_leftover(sands, heaps, 3, NULL, NULL), ==, "red_sand");
	/* too little of either to do without the other; nor what is being got */
	g_assert_null(craft_brain_leftover(sands, few, 3, NULL, NULL));
	g_assert_null(craft_brain_leftover(sands, heaps, 3, "sand", NULL));
	/* one prospector stays, the second goes */
	g_assert_cmpstr(craft_brain_leftover(two, ones, 3, NULL, NULL), ==, "prospector");
	g_assert_null(craft_brain_leftover(two, ones, 2, NULL, NULL));
}

/* room for a cracker and a chemical plant beside a refinery (0.117) */
static void
test_works(void)
{
	enum { SIZE = 17, MID = SIZE / 2 };
	guint8 cells[SIZE * SIZE];
	gint at[CRAFT_BRAIN_WORKS][2];
	gint again[CRAFT_BRAIN_WORKS][2];
	guint i;
	guint k;

	/* on open ground: a chain of nine, no two pieces in one cell */
	memset(cells, CRAFT_BRAIN_CELL_OPEN, sizeof(cells));
	cells[MID * SIZE + MID] = CRAFT_BRAIN_CELL_SHUT;
	/* (its crude comes in from one side, its generator stands at another) */
	cells[MID * SIZE + MID - 1] = CRAFT_BRAIN_CELL_PIPE;
	cells[(MID - 1) * SIZE + MID] = CRAFT_BRAIN_CELL_WIRE;
	cells[(MID - 2) * SIZE + MID] = CRAFT_BRAIN_CELL_ENGINE;
	g_assert_true(craft_brain_lay_out(cells, SIZE, at));
	g_assert_cmpint(ABS(at[0][0] - MID) + ABS(at[0][1] - MID), ==, 1);
	for (i = 0; i < CRAFT_BRAIN_WORKS; i++)
	{
		g_assert_cmpint(cells[at[i][1] * SIZE + at[i][0]], ==, CRAFT_BRAIN_CELL_OPEN);
		/* (the second and third pipe lie where the first does when one is enough) */
		for (k = 0; k < i; k++)
			g_assert_true(i <= 2 || at[i][0] != at[k][0] || at[i][1] != at[k][1]);
	}
	/* the pipes on both sides of the cracker do not touch, nor does the second
	 * touch the refinery */
	g_assert_cmpint(ABS(at[2][0] - at[4][0]) + ABS(at[2][1] - at[4][1]), >, 1);
	g_assert_cmpint(ABS(at[4][0] - MID) + ABS(at[4][1] - MID), >, 1);
	/* nor the two cables, nor either of them the refinery's wire */
	g_assert_cmpint(ABS(at[6][0] - at[9][0]) + ABS(at[6][1] - at[9][1]), >, 1);
	g_assert_cmpint(ABS(at[6][0] - MID) + ABS(at[6][1] - (MID - 1)), >, 1);

	/* half of it stands: the same plan again */
	cells[at[0][1] * SIZE + at[0][0]] = CRAFT_BRAIN_CELL_PIPE;
	cells[at[3][1] * SIZE + at[3][0]] = CRAFT_BRAIN_CELL_CRACKER;
	cells[at[6][1] * SIZE + at[6][0]] = CRAFT_BRAIN_CELL_CABLE;
	g_assert_true(craft_brain_lay_out(cells, SIZE, again));
	g_assert_cmpint(again[0][0], ==, at[0][0]);
	g_assert_cmpint(again[0][1], ==, at[0][1]);
	g_assert_cmpint(again[3][0], ==, at[3][0]);
	g_assert_cmpint(again[3][1], ==, at[3][1]);

	/* wire at two sides and crude at the third, as it was in a real world: a
	 * longer pipe, and the cracker clear of the wire */
	memset(cells, CRAFT_BRAIN_CELL_OPEN, sizeof(cells));
	cells[MID * SIZE + MID] = CRAFT_BRAIN_CELL_SHUT;
	cells[(MID + 1) * SIZE + MID] = CRAFT_BRAIN_CELL_PIPE;
	cells[(MID + 2) * SIZE + MID] = CRAFT_BRAIN_CELL_FLUID;
	cells[(MID + 1) * SIZE + MID + 2] = CRAFT_BRAIN_CELL_WIRE;
	cells[(MID + 2) * SIZE + MID + 1] = CRAFT_BRAIN_CELL_WIRE;
	cells[(MID + 2) * SIZE + MID + 2] = CRAFT_BRAIN_CELL_ENGINE;
	cells[MID * SIZE + MID - 1] = CRAFT_BRAIN_CELL_WIRE;
	cells[(MID - 1) * SIZE + MID] = CRAFT_BRAIN_CELL_WIRE;
	cells[(MID - 2) * SIZE + MID] = CRAFT_BRAIN_CELL_ENGINE;
	g_assert_true(craft_brain_lay_out(cells, SIZE, at));
	g_assert_cmpint(at[0][0], ==, MID + 1);
	g_assert_cmpint(at[0][1], ==, MID);
	g_assert_true(at[2][0] != at[0][0] || at[2][1] != at[0][1]);

	/* walled in: no room, and it says so */
	memset(cells, CRAFT_BRAIN_CELL_SHUT, sizeof(cells));
	g_assert_false(craft_brain_lay_out(cells, SIZE, at));
	/* over a drop it is built out, a stone under each piece */
	memset(cells, CRAFT_BRAIN_CELL_HOLLOW, sizeof(cells));
	g_assert_true(craft_brain_lay_out(cells, SIZE, at));
	/* earth all about is dug away */
	memset(cells, CRAFT_BRAIN_CELL_EARTH, sizeof(cells));
	g_assert_true(craft_brain_lay_out(cells, SIZE, at));
}

/* two furnaces share what is worth sharing, and only with coal for both (0.112) */
static void
test_fires(void)
{
	/* one furnace does it all */
	g_assert_cmpuint(craft_brain_second_fire(20, 800.0, 10.0, FALSE), ==, 0);
	/* two: half each, sixteen at a time; the first has the odd one */
	g_assert_cmpuint(craft_brain_second_fire(8, 800.0, 10.0, TRUE), ==, 4);
	g_assert_cmpuint(craft_brain_second_fire(7, 800.0, 10.0, TRUE), ==, 3);
	g_assert_cmpuint(craft_brain_second_fire(40, 800.0, 10.0, TRUE), ==, 8);
	/* not for three pieces, nor with one piece of coal, nor with too little */
	g_assert_cmpuint(craft_brain_second_fire(3, 800.0, 10.0, TRUE), ==, 0);
	g_assert_cmpuint(craft_brain_second_fire(8, 80.0, 10.0, TRUE), ==, 0);
	g_assert_cmpuint(craft_brain_second_fire(40, 159.0, 10.0, TRUE), ==, 0);
	g_assert_cmpuint(craft_brain_second_fire(0, 0.0, 10.0, TRUE), ==, 0);
	/* steel takes thirty seconds a piece: three coal for eight of it, not two */
	g_assert_cmpuint(craft_brain_second_fire(8, 160.0, 30.0, TRUE), ==, 0);
	g_assert_cmpuint(craft_brain_second_fire(8, 240.0, 30.0, TRUE), ==, 4);
}

/* next to dead it heals before anything else, and not only for a moment */
static void
test_mends(void)
{
	g_assert_true(craft_brain_mends(FALSE, 2.0, 20.0));
	g_assert_true(craft_brain_mends(FALSE, 6.0, 18.0));
	/* (that is no reason to stop yet, but one to go on healing) */
	g_assert_true(craft_brain_mends(FALSE, 9.0, 20.0));
	g_assert_false(craft_brain_mends(FALSE, 9.5, 20.0));
	g_assert_true(craft_brain_mends(TRUE, 9.0, 20.0));
	g_assert_false(craft_brain_mends(TRUE, 16.0, 20.0));
	/* (hungry nothing heals: it would sit there for good) */
	g_assert_false(craft_brain_mends(FALSE, 2.0, 17.0));
	g_assert_false(craft_brain_mends(TRUE, 9.0, 17.0));
	g_assert_false(craft_brain_mends(TRUE, 0.0, 20.0));
}

/* what goes into the research desk next, whatever lies in it already */
static void
test_samples(void)
{
	static const guint wants[2] = { 8, 8 };
	static const guint none[2] = { 0, 0 };
	static const guint iron_in[2] = { 8, 0 };
	static const guint some_in[2] = { 5, 8 };
	static const guint all[2] = { 8, 8 };
	static const guint coal[2] = { 0, 8 };
	static const guint more[2] = { 3, 8 };

	/* one after the other */
	g_assert_cmpuint(craft_brain_next_sample(wants, none, all, 2, 0), ==, 0);
	g_assert_cmpuint(craft_brain_next_sample(wants, iron_in, coal, 2, 1), ==, 1);
	/* the iron is in and none is left, the coal is in the bag (0.98.1: it stood
	 * before the desk for half an hour) */
	g_assert_cmpuint(craft_brain_next_sample(wants, iron_in, coal, 2, 0), ==, 1);
	g_assert_cmpuint(craft_brain_next_sample(wants, none, coal, 2, 0), ==, 1);
	/* what it has enough of stays in the bag, what is short is filled up */
	g_assert_cmpuint(craft_brain_next_sample(wants, iron_in, more, 2, 0), ==, 1);
	g_assert_cmpuint(craft_brain_next_sample(wants, some_in, more, 2, 0), ==, 0);
	/* nothing to put in */
	g_assert_cmpuint(craft_brain_next_sample(wants, all, all, 2, 0), ==, 2);
	g_assert_cmpuint(craft_brain_next_sample(wants, none, none, 2, 0), ==, 2);
	g_assert_cmpuint(craft_brain_next_sample(wants, none, all, 2, 2), ==, 2);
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
	/* (0.108) one thing in the title is what the step is about, whatever its
	 * text goes on to speak of; two, none and research leave it open */
	{
		static const gchar *const oil[] = { "canister", "refinery", "pumpjack", "cable", "coal", "copper_ore", "tin_ore", NULL };

		g_assert_cmpstr(craft_brain_titled("Run a refinery", oil), ==, "refinery");
		g_assert_cmpstr(craft_brain_titled("Find coal", oil), ==, "coal");
		g_assert_null(craft_brain_titled("Give the crude somewhere to go", oil));
		g_assert_null(craft_brain_titled("A pumpjack and a refinery", oil));
		g_assert_null(craft_brain_titled("Research coal", oil));
		g_assert_null(craft_brain_titled(NULL, oil));
	}
	/* (0.109) a kind of what the title names, when its text speaks of that kind */
	{
		static const gchar *const lamps[] = { "lamp", "incandescent_lamp", "led_lamp", "glass", NULL };

		g_assert_cmpstr(craft_brain_meant("Light a lamp", "Incandescent lamps take glass, copper and iron.", lamps), ==, "incandescent_lamp");
		g_assert_cmpstr(craft_brain_meant("Light a lamp", "Put it against the wire.", lamps), ==, "lamp");
		g_assert_cmpstr(craft_brain_meant("Light a lamp", NULL, lamps), ==, "lamp");
		/* (two kinds, or the plain one as well: that is for the judge) */
		g_assert_null(craft_brain_meant("Light a lamp", "An incandescent lamp or a led lamp.", lamps));
		g_assert_null(craft_brain_meant("Light a lamp", "An incandescent lamp, not the lamp of crystal.", lamps));
		g_assert_null(craft_brain_meant("Go home", "Incandescent lamps take glass.", lamps));
	}
}

/* of several things that will do, the one that is soonest made (0.130) */
static void
test_easiest(void)
{
	g_autoptr(CraftRecipeIndex) index = craft_recipe_index_new();
	g_autoptr(GPtrArray) names = g_ptr_array_new();
	g_autoptr(GPtrArray) none = g_ptr_array_new();
	g_autoptr(GHashTable) have = g_hash_table_new(g_str_hash, g_str_equal);
	g_autoptr(GError) error = NULL;

	g_assert_true(craft_recipe_index_load_dir(index, NULL, TRUE, &error));
	g_assert_no_error(error);
	craft_recipe_index_finish(index);
	g_ptr_array_add(names, (gpointer)"medstation");
	g_ptr_array_add(names, (gpointer)"intel_desk");
	g_ptr_array_add(names, (gpointer)"hideout_workbench");
	g_hash_table_insert(have, (gpointer)"paper", GUINT_TO_POINTER(5));
	g_hash_table_insert(have, (gpointer)"oak_log", GUINT_TO_POINTER(2));
	g_assert_cmpstr(craft_brain_easiest(index, names, have), ==, "intel_desk");
	/* with the iron for the other, that */
	g_hash_table_remove_all(have);
	g_hash_table_insert(have, (gpointer)"iron_ingot", GUINT_TO_POINTER(8));
	g_hash_table_insert(have, (gpointer)"bandage", GUINT_TO_POINTER(1));
	g_assert_cmpstr(craft_brain_easiest(index, names, have), ==, "medstation");
	g_ptr_array_add(none, (gpointer)"bedrock");
	g_assert_null(craft_brain_easiest(index, none, have));
}

/* a long way, round what is in it (0.131) */
static void
test_way_on(void)
{
	CraftBrainWay way;
	const gdouble to[2] = { 1000.0, 0.0 };
	gdouble at[2] = { 0.0, 0.0 };
	gdouble next[2];
	guint legs = 0;
	guint i;

	/* straight on while it gets nearer */
	memset(&way, 0, sizeof(way));
	for (i = 0; i < 5; i++)
	{
		g_assert_false(craft_brain_way_on(&way, at, to, next));
		g_assert_cmpfloat(next[0], ==, 1000.0);
		at[0] += 60.0;
	}
	/* a ridge at 400, open to one side from 150 on: it is over there in the end */
	for (i = 0; i < 60 && at[0] < 990.0; i++)
	{
		gdouble d;
		gdouble step;

		legs += craft_brain_way_on(&way, at, to, next) ? 1 : 0;
		d = hypot(next[0] - at[0], next[1] - at[1]);
		step = MIN(d, 100.0);
		{
			const gboolean before = at[0] < 400.0;

			at[0] += (next[0] - at[0]) / d * step;
			at[1] += (next[1] - at[1]) / d * step;
			/* (up to the ridge and along it, no further) */
			if (before && at[1] > -150.0)
				at[0] = MIN(at[0], 399.0);
		}
	}
	g_assert_cmpfloat(at[0], >=, 990.0);
	g_assert_cmpuint(legs, >, 2);
	/* another place is another way */
	{
		const gdouble home[2] = { 0.0, 500.0 };

		g_assert_false(craft_brain_way_on(&way, at, home, next));
		g_assert_cmpfloat(next[1], ==, 500.0);
	}
}

/* earth and stone may lie when it is ore one is after (0.134) */
static void
test_only_rubble(void)
{
	g_assert_true(craft_control_only_rubble("No room for: Cobblestone", "tin_ore"));
	g_assert_true(craft_control_only_rubble("No room for: Cobblestone, Dirt", "raw_copper"));
	g_assert_true(craft_control_only_rubble("No room for: Dirt (1x1, for a bigger bag)", "oak_log"));
	g_assert_false(craft_control_only_rubble("No room for: Raw tin", "tin_ore"));
	g_assert_false(craft_control_only_rubble("No room for: Cobblestone, Raw tin", "tin_ore"));
	/* the stone itself is wanted */
	g_assert_false(craft_control_only_rubble("No room for: Cobblestone", "stone"));
	g_assert_false(craft_control_only_rubble("No room for: Cobblestone", NULL));
	g_assert_false(craft_control_only_rubble("No room: it fell at your feet.", "tin_ore"));
	g_assert_false(craft_control_only_rubble(NULL, "tin_ore"));
}

/* a window's slots are known for that, wherever among the others they are drawn:
 * with the grid inventory they come last (0.135) */
static void
test_box_slots(void)
{
	const CraftScreenSlot *s;

	craft_input_set_controlled(TRUE);
	craft_input_begin(0.02);
	craft_input_note_slot(7, 1, 10, 10, 20, -1);
	craft_input_note_slot(8, 2, 40, 10, 20, -1);
	craft_input_note_slot(7, 3, 300, 10, 20, 0);
	craft_input_note_slot(0, 0, 330, 10, 20, 1);
	craft_input_note_slot(9, 4, 360, 10, 20, 2);
	g_assert_null(craft_input_box_slot(2));     /* (this frame is not over) */
	craft_input_begin(0.02);
	s = craft_input_box_slot(0);
	g_assert_nonnull(s);
	g_assert_cmpint(s->x, ==, 300);
	s = craft_input_box_slot(2);
	g_assert_nonnull(s);
	g_assert_cmpuint(s->item, ==, 9);
	g_assert_cmpint(craft_input_box_slot(1)->item, ==, 0);
	g_assert_null(craft_input_box_slot(3));
	g_assert_null(craft_input_box_slot(-1));
	craft_input_begin(0.02);
	g_assert_null(craft_input_box_slot(0));
	craft_input_reset();
	craft_input_set_controlled(FALSE);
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

/* a job that never ends by itself */
static CraftJobState
step_on(
	CraftControl *self,
	CraftJob     *job,
	gdouble       dt
){
	(void)self;
	(void)job;
	(void)dt;
	return CRAFT_JOB_GOES_ON;
}

/* work is put down when something hurts whoever does it, and hunger is no such
 * thing: it broke off the climb that led to something to eat */
static void
test_hurt(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	CraftControl *control = craft_control_new(client);
	guint i;

	client->health = 20.0;
	client->food = 0.0;
	craft_control_begin(control, "surface", NULL, step_on, 1000.0);
	for (i = 0; i < 19; i++)
	{
		client->health -= 1.0;
		craft_control_frame(control, 0.05);
		g_assert_nonnull(control->job);
	}
	/* (but it is told: the answer goes by what it began with) */
	g_assert_cmpfloat(control->job->health, ==, 20.0);
	g_assert_cmpfloat(control->job->hunger, ==, 19.0);
	/* a bite is one, hungry or not */
	client->health = 20.0;
	craft_control_begin(control, "surface", NULL, step_on, 1000.0);
	client->health = 14.0;
	craft_control_frame(control, 0.05);
	g_assert_null(control->job);
	/* and so is what comes a point at a time to somebody who has eaten: fire, bad air */
	client->health = 20.0;
	client->food = 10.0;
	craft_control_begin(control, "surface", NULL, step_on, 1000.0);
	for (i = 0; i < 5; i++)
	{
		client->health -= 1.0;
		craft_control_frame(control, 0.05);
	}
	g_assert_null(control->job);
	craft_control_free(control);
}

/* (0.121) a walk begins by getting out of what it sits in, even when it is there
 * already: one starved at the throttle of a train without fuel */
static void
test_gets_off(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	CraftControl *control = craft_control_new(client);
	CraftWalk walk = { { 0.0, 0.0, 0.0 }, 2.0, NULL, 0, 0.0, 0.0, 0, FALSE, FALSE, 0.0, 0, FALSE };
	g_autofree gchar *why = NULL;

	client->health = 20.0;
	client->pos[0] = client->pos[1] = client->pos[2] = 0.0;
	g_assert_cmpint(craft_control_walk(control, &walk, 0.05, &why), ==, CRAFT_JOB_DONE);
	/* at the throttle, rolling and then standing */
	client->train = 1;
	client->train_driving = TRUE;
	client->train_dash[0] = 8.0f;
	g_assert_cmpint(craft_control_walk(control, &walk, 0.05, &why), ==, CRAFT_JOB_GOES_ON);
	client->train_dash[0] = 0.0f;
	g_assert_cmpint(craft_control_walk(control, &walk, 0.05, &why), ==, CRAFT_JOB_GOES_ON);
	client->train = 0;
	client->vehicle = 4;
	g_assert_cmpint(craft_control_walk(control, &walk, 0.05, &why), ==, CRAFT_JOB_GOES_ON);
	client->vehicle = 0;
	g_assert_cmpint(craft_control_walk(control, &walk, 0.05, &why), ==, CRAFT_JOB_DONE);
	g_assert_null(why);
	craft_control_free(control);
}

static void
fill(
	LrgVoxelWorld *w,
	guint16        id,
	gint           x0,
	gint           y0,
	gint           z0,
	gint           x1,
	gint           y1,
	gint           z1
){
	gint x;
	gint y;
	gint z;

	for (x = x0; x <= x1; x++)
		for (y = y0; y <= y1; y++)
			for (z = z0; z <= z1; z++)
				lrg_voxel_world_set_voxel(w, x, y, z, id);
}

/* where a hole for the night can be dug, and which stair is out soonest
 * (0.98: it began holes on beaches and over caves and walked off again, and
 * dug its way up into the mountain) */
static void
test_ground(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	g_autoptr(LrgVoxelWorld) w = lrg_voxel_world_new();
	g_autoptr(GError) error = NULL;
	guint16 stone;
	guint16 grass;
	gint x;
	gint z;

	if (client->registry == NULL)
		client->registry = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	stone = lrg_voxel_block_registry_lookup(client->registry, "stone");
	grass = lrg_voxel_block_registry_lookup(client->registry, "grass");
	g_object_set(w, "registry", client->registry, NULL);
	for (x = -3; x <= 3; x++)
		for (z = -3; z <= 3; z++)
		{
			lrg_voxel_world_ensure_chunk(w, x, 0, z);
			lrg_voxel_world_ensure_chunk(w, x, 1, z);
		}
	fill(w, stone, -40, 0, -40, 40, 8, 40);
	fill(w, grass, -40, 9, -40, 40, 9, 40);
	client->world = w;
	client->min_y = 0;
	client->max_y = 63;

	g_assert_true(craft_brain_sound_ground(client, 0, 10, 0));
	/* not in the ground, and not in the air */
	g_assert_false(craft_brain_sound_ground(client, 0, 9, 0));
	g_assert_false(craft_brain_sound_ground(client, 0, 11, 0));
	/* water beside the hole */
	lrg_voxel_world_set_voxel(w, 5, 9, 0, lrg_voxel_block_registry_lookup(client->registry, "water"));
	g_assert_false(craft_brain_sound_ground(client, 4, 10, 0));
	g_assert_true(craft_brain_sound_ground(client, 3, 10, 0));
	/* a cave under it */
	fill(w, LRG_VOXEL_AIR, 10, 6, 0, 10, 6, 0);
	g_assert_false(craft_brain_sound_ground(client, 10, 10, 0));
	/* somebody's floor */
	lrg_voxel_world_set_voxel(w, -8, 9, 0, lrg_voxel_block_registry_lookup(client->registry, "oak_planks"));
	g_assert_false(craft_brain_sound_ground(client, -8, 10, 0));
	/* (0.103) in a hole, and with a niche in its wall; with a way on from there,
	 * or no lid, it is open */
	fill(w, stone, 20, 4, 20, 26, 9, 26);
	fill(w, LRG_VOXEL_AIR, 23, 6, 23, 23, 7, 23);
	client->pos[0] = 23.5;
	client->pos[1] = 6.0;
	client->pos[2] = 23.5;
	g_assert_true(craft_brain_shut_in(client));
	lrg_voxel_world_set_voxel(w, 24, 6, 23, LRG_VOXEL_AIR);
	g_assert_true(craft_brain_shut_in(client));
	lrg_voxel_world_set_voxel(w, 25, 6, 23, LRG_VOXEL_AIR);
	g_assert_false(craft_brain_shut_in(client));
	lrg_voxel_world_set_voxel(w, 25, 6, 23, stone);
	lrg_voxel_world_set_voxel(w, 23, 8, 23, LRG_VOXEL_AIR);
	g_assert_false(craft_brain_shut_in(client));
	/* (0.101) but the rock of the badlands is ground like any other */
	lrg_voxel_world_set_voxel(w, -8, 9, 0, lrg_voxel_block_registry_lookup(client->registry, "yellow_terracotta"));
	g_assert_true(craft_brain_sound_ground(client, -8, 10, 0));
	/* a roof, but not a tree */
	lrg_voxel_world_set_voxel(w, -14, 14, 0, stone);
	g_assert_false(craft_brain_sound_ground(client, -14, 10, 0));
	lrg_voxel_world_set_voxel(w, -14, 14, 0, lrg_voxel_block_registry_lookup(client->registry, "oak_leaves"));
	g_assert_true(craft_brain_sound_ground(client, -14, 10, 0));

	/* (0.101) a night's hole under a tall tree is no mine: eleven leaves and the
	 * lid were twelve, and it went about its business in the dark.  Rock is */
	client->pos[0] = -13.5;
	client->pos[1] = 10.0;
	client->pos[2] = 0.5;
	fill(w, lrg_voxel_block_registry_lookup(client->registry, "jungle_leaves"), -14, 13, 0, -14, 25, 0);
	lrg_voxel_world_set_voxel(w, -14, 12, 0, stone);
	g_assert_false(craft_brain_deep_down(client));
	fill(w, stone, -14, 13, 0, -14, 25, 0);
	g_assert_true(craft_brain_deep_down(client));
	fill(w, LRG_VOXEL_AIR, -14, 12, 0, -14, 25, 0);

	/* in a hillside: high rock over all but the west, where it is open soon */
	fill(w, stone, -40, 10, -40, 40, 30, 40);
	fill(w, LRG_VOXEL_AIR, -40, 10, -40, -4, 30, 40);
	client->pos[0] = 0.5;
	client->pos[1] = 10.0;
	client->pos[2] = 0.5;
	fill(w, LRG_VOXEL_AIR, 0, 10, 0, 0, 11, 0);
	g_assert_cmpuint(craft_control_best_stair(client), ==, 2);
	/* and to the north, when that side is a lake */
	fill(w, lrg_voxel_block_registry_lookup(client->registry, "water"), -40, 10, -40, -1, 30, 40);
	fill(w, LRG_VOXEL_AIR, 0, 10, -40, 0, 30, -5);
	g_assert_cmpuint(craft_control_best_stair(client), ==, 3);
	/* by hand it is a pillar, of what is carried: not with a pickaxe, not of
	 * nothing, not up into water, and not in the open */
	{
		guint16 rubble;
		guint16 pick;

		if (client->items == NULL)
			client->items = craft_item_registry_load(client->registry, NULL, &error);
		g_assert_no_error(error);
		rubble = craft_item_registry_lookup(client->items, "cobblestone");
		pick = craft_item_registry_lookup(client->items, "stone_pickaxe");
		memset(client->inv, 0, sizeof client->inv);
		g_assert_false(craft_control_pillars(client));
		client->inv[12].item = rubble;
		client->inv[12].count = 20;
		g_assert_true(craft_control_pillars(client));
		/* (0.107) what the use key opens is told from what a block goes onto:
		 * one stood on its furnace for twelve minutes and opened it */
		{
			GHashTable *before = client->usable;
			guint16 furnace = lrg_voxel_block_registry_lookup(client->registry, "furnace");

			client->usable = g_hash_table_new(NULL, NULL);
			g_hash_table_add(client->usable, GUINT_TO_POINTER((guint)furnace));
			g_assert_false(craft_control_opens(client, 0, 9, 0));
			lrg_voxel_world_set_voxel(w, 0, 9, 0, furnace);
			g_assert_true(craft_control_opens(client, 0, 9, 0));
			g_assert_true(craft_control_pillars(client));
			lrg_voxel_world_set_voxel(w, 0, 9, 0, stone);
			g_hash_table_unref(client->usable);
			client->usable = before;
			g_assert_false(craft_control_opens(client, 0, 9, 0));
		}
		client->inv[3].item = pick;
		client->inv[3].count = 1;
		g_assert_false(craft_control_pillars(client));
		memset(&client->inv[3], 0, sizeof client->inv[3]);
		fill(w, lrg_voxel_block_registry_lookup(client->registry, "water"), 0, 13, 0, 0, 13, 0);
		g_assert_false(craft_control_pillars(client));
		fill(w, LRG_VOXEL_AIR, -40, 10, -40, 40, 30, 40);
		g_assert_false(craft_control_pillars(client));
		/* (0.99) nor up under what falls or flows, however far up it is: the
		 * gravel of a river filled a shaft again as fast as it was dug */
		fill(w, lrg_voxel_block_registry_lookup(client->registry, "stone"), -4, 10, -4, 4, 26, 4);
		fill(w, LRG_VOXEL_AIR, 0, 11, 0, 0, 12, 0);
		client->pos[1] = 11.0;
		g_assert_true(craft_control_dry_above(client, 0, 11, 0));
		g_assert_true(craft_control_pillars(client));
		fill(w, lrg_voxel_block_registry_lookup(client->registry, "gravel"), 0, 22, 0, 0, 22, 0);
		g_assert_false(craft_control_dry_above(client, 0, 11, 0));
		g_assert_false(craft_control_pillars(client));
		g_assert_true(craft_control_dry_above(client, 1, 11, 0));
		fill(w, lrg_voxel_block_registry_lookup(client->registry, "water"), 0, 22, 0, 0, 22, 0);
		g_assert_false(craft_control_dry_above(client, 0, 11, 0));
		/* (0.119) in a dip with its own machines all round it goes up over them,
		 * with a pickaxe as well: no way is dug through those.  Not while one
		 * side is open, nor up through a pipe */
		{
			guint16 pipe = lrg_voxel_block_registry_lookup(client->registry, "pipe");

			fill(w, LRG_VOXEL_AIR, -4, 11, -4, 4, 26, 4);
			client->inv[3].item = pick;
			client->inv[3].count = 1;
			g_assert_false(craft_control_hemmed(client));
			g_assert_false(craft_control_pillars(client));
			fill(w, stone, -1, 11, -1, 1, 11, 1);
			fill(w, pipe, -1, 12, -1, 1, 12, 1);
			fill(w, LRG_VOXEL_AIR, 0, 11, 0, 0, 12, 0);
			g_assert_true(craft_control_hemmed(client));
			g_assert_true(craft_control_pillars(client));
			lrg_voxel_world_set_voxel(w, 0, 13, 0, pipe);
			g_assert_false(craft_control_pillars(client));
			lrg_voxel_world_set_voxel(w, 0, 13, 0, LRG_VOXEL_AIR);
			lrg_voxel_world_set_voxel(w, 1, 12, 0, LRG_VOXEL_AIR);
			g_assert_false(craft_control_hemmed(client));
			g_assert_false(craft_control_pillars(client));
			fill(w, LRG_VOXEL_AIR, -1, 11, -1, 1, 13, 1);
		}
		memset(client->inv, 0, sizeof client->inv);
		/* (0.100) a river beside a shaft: not straight on into it, but along the
		 * river, and out over a ledge one can climb down */
		{
			gdouble shaft[3] = { 2.5, 0.0, 0.5 };
			gdouble along[3] = { 0.5, 11.0, 3.5 };

			fill(w, lrg_voxel_block_registry_lookup(client->registry, "stone"), -4, 0, -4, 4, 10, 4);
			fill(w, LRG_VOXEL_AIR, -4, 11, -4, 4, 26, 4);
			fill(w, lrg_voxel_block_registry_lookup(client->registry, "water"), -2, 9, -4, 1, 11, 4);
			fill(w, LRG_VOXEL_AIR, 2, 1, -4, 4, 11, 4);
			g_assert_true(craft_control_drop_ahead(client, shaft));
			g_assert_false(craft_control_drop_ahead(client, along));
			fill(w, lrg_voxel_block_registry_lookup(client->registry, "stone"), 2, 1, -4, 4, 8, 4);
			g_assert_false(craft_control_drop_ahead(client, shaft));
		}
	}
	/* (0.101) beside a lake: a stair down goes the other way, and what lies on
	 * the bed of the lake is not in sight, while there is any on dry land */
	{
		CraftControl *control = craft_control_new(client);
		guint16 ore = lrg_voxel_block_registry_lookup(client->registry, "copper_ore");
		const gint lake[3] = { 14, 13, 0 };
		const gint land[3] = { -14, 13, 0 };
		const gint under[3] = { 1, 5, 0 };
		gint cell[3] = { 0, 0, 0 };

		fill(w, stone, -40, 0, -40, 40, 24, 40);
		fill(w, LRG_VOXEL_AIR, -40, 25, -40, 40, 40, 40);
		fill(w, lrg_voxel_block_registry_lookup(client->registry, "water"), 5, 18, -10, 12, 24, 10);
		client->pos[1] = 25.0;
		g_assert_false(craft_control_dry_way(client, lake));
		g_assert_true(craft_control_dry_way(client, land));
		g_assert_true(craft_control_dry_way(client, under));
		lrg_voxel_world_set_voxel(w, 6, 17, 0, ore);
		g_assert_false(craft_control_nearest(control, "copper_ore", 40, TRUE, cell));
		g_assert_true(craft_control_nearest(control, "copper_ore", 40, FALSE, cell));
		lrg_voxel_world_set_voxel(w, -16, 24, 0, ore);
		g_assert_true(craft_control_nearest(control, "copper_ore", 40, TRUE, cell));
		g_assert_cmpint(cell[0], ==, -16);
		/* (0.108) the sand of a beach, and not that of the lake bed beside it */
		lrg_voxel_world_set_voxel(w, 5, 17, 0, lrg_voxel_block_registry_lookup(client->registry, "sand"));
		g_assert_false(craft_control_nearest(control, "sand", 40, TRUE, cell));
		lrg_voxel_world_set_voxel(w, -18, 24, 0, lrg_voxel_block_registry_lookup(client->registry, "sand"));
		g_assert_true(craft_control_nearest(control, "sand", 40, TRUE, cell));
		g_assert_cmpint(cell[0], ==, -18);
		/* (0.108) what a fire makes of raw meat, and of nothing else */
		{
			const CraftItemDef *raw = craft_item_registry_get(client->items, craft_item_registry_lookup(client->items, "raw_beef"));
			const CraftItemDef *done = craft_item_registry_cooked(client->items, raw);

			g_assert_nonnull(done);
			g_assert_cmpstr(done->name, ==, "cooked_beef");
			g_assert_cmpuint(done->food, >, raw->food);
			g_assert_null(craft_item_registry_cooked(client->items, done));
			g_assert_null(craft_item_registry_cooked(client->items, NULL));
			g_assert_null(craft_item_registry_cooked(client->items, craft_item_registry_get(client->items, craft_item_registry_lookup(client->items, "raw_iron"))));
		}
		/* (water itself is still found from its top, for a bucket) */
		g_assert_true(craft_control_nearest(control, "water", 40, TRUE, cell));
		craft_control_free(control);
	}
	client->world = NULL;
}

/* where a thing can be put down, and a way that only seems to lead nearer
 * (0.98: "no free ground" in every meadow, and a walk over the land that ended
 * at the bottom of a mine) */
static void
test_ways(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = craft_client_new(config);
	g_autoptr(LrgVoxelWorld) w = lrg_voxel_world_new();
	g_autoptr(GError) error = NULL;
	CraftControl *control = craft_control_new(client);
	CraftWalk walk;
	guint16 stone;
	gint cell[3];
	gint x;
	gint z;

	if (client->registry == NULL)
		client->registry = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	/* (setting a goal lets go of the way there was: with none it freed whatever lay on the stack) */
	memset(&walk, 0, sizeof walk);
	stone = lrg_voxel_block_registry_lookup(client->registry, "stone");
	g_object_set(w, "registry", client->registry, NULL);
	for (x = -3; x <= 3; x++)
		for (z = -3; z <= 3; z++)
		{
			lrg_voxel_world_ensure_chunk(w, x, 0, z);
			lrg_voxel_world_ensure_chunk(w, x, 1, z);
		}
	fill(w, stone, -40, 0, -40, 40, 29, 40);
	client->world = w;
	client->min_y = 0;
	client->max_y = 63;
	client->pos[0] = 0.5;
	client->pos[1] = 30.0;
	client->pos[2] = 0.5;

	/* what is set up is not dug through (0.105): what answers to use, and wires;
	 * the rock and an ore are */
	client->usable = g_hash_table_new(NULL, NULL);
	if (client->parts == NULL)
		client->parts = craft_parts_new(client->registry);
	g_hash_table_add(client->usable, GUINT_TO_POINTER((guint)lrg_voxel_block_registry_lookup(client->registry, "research_desk")));
	g_assert_true(craft_control_keeps(client, lrg_voxel_block_registry_lookup(client->registry, "research_desk")));
	g_assert_true(craft_control_keeps(client, lrg_voxel_block_registry_lookup(client->registry, "cable")));
	g_assert_false(craft_control_keeps(client, stone));
	g_assert_false(craft_control_keeps(client, lrg_voxel_block_registry_lookup(client->registry, "iron_ore")));
	g_assert_false(craft_control_keeps(client, LRG_VOXEL_AIR));

	/* 1. bare ground, a meadow, one bare place in it, and a lake */
	g_assert_true(craft_control_free_spot(client, 1, cell));
	fill(w, lrg_voxel_block_registry_lookup(client->registry, "tall_grass"), -6, 30, -6, 6, 30, 6);
	g_assert_true(craft_control_free_spot(client, 1, cell));
	g_assert_cmpint(cell[1], ==, 30);
	lrg_voxel_world_set_voxel(w, 2, 30, 0, LRG_VOXEL_AIR);
	g_assert_true(craft_control_free_spot(client, 1, cell));
	g_assert_cmpint(cell[0], ==, 2);
	g_assert_cmpint(cell[2], ==, 0);
	fill(w, lrg_voxel_block_registry_lookup(client->registry, "water"), -6, 30, -6, 6, 30, 6);
	g_assert_false(craft_control_free_spot(client, 1, cell));
	fill(w, LRG_VOXEL_AIR, -6, 30, -6, 6, 30, 6);

	/* a bed is two long: in a small room its foot goes where its head has room
	 * as well, and in a cupboard nowhere */
	{
		guint16 bed = lrg_voxel_block_registry_lookup(client->registry, "bed");
		guint nth = 0;

		if (client->parts == NULL)
			client->parts = craft_parts_new(client->registry);
		fill(w, stone, -3, 30, -3, 3, 33, 3);
		fill(w, LRG_VOXEL_AIR, -2, 30, -2, 2, 33, 2);
		g_assert_true(craft_control_room_for(client, LRG_VOXEL_AIR, &nth, cell));
		g_assert_cmpuint(nth, ==, 1);
		g_assert_true(ABS(cell[0]) == 2 || ABS(cell[2]) == 2);
		nth = 0;
		g_assert_true(craft_control_room_for(client, bed, &nth, cell));
		g_assert_cmpuint(nth, >, 1);
		g_assert_true(ABS(cell[0]) < 2 && ABS(cell[2]) < 2);
		fill(w, stone, -3, 30, -3, 3, 33, 3);
		fill(w, LRG_VOXEL_AIR, -1, 30, -1, 1, 33, 1);
		nth = 0;
		g_assert_true(craft_control_room_for(client, LRG_VOXEL_AIR, &nth, cell));
		nth = 0;
		g_assert_false(craft_control_room_for(client, bed, &nth, cell));
	}
	fill(w, LRG_VOXEL_AIR, -6, 30, -6, 6, 33, 6);

	/* on a pillar: down through it, unless it is hollow, or water would come in */
	fill(w, LRG_VOXEL_AIR, -6, 20, -6, 6, 29, 6);
	fill(w, stone, 0, 20, 0, 0, 29, 0);
	g_assert_true(craft_control_may_sink(client, cell));
	/* (over its edge it is still that one) */
	client->pos[0] = -0.1;
	g_assert_true(craft_control_may_sink(client, cell));
	g_assert_cmpint(cell[0], ==, 0);
	g_assert_cmpint(cell[1], ==, 29);
	client->pos[0] = 0.5;
	lrg_voxel_world_set_voxel(w, 0, 28, 0, LRG_VOXEL_AIR);
	g_assert_false(craft_control_may_sink(client, cell));
	lrg_voxel_world_set_voxel(w, 0, 28, 0, stone);
	lrg_voxel_world_set_voxel(w, 1, 29, 0, lrg_voxel_block_registry_lookup(client->registry, "lava"));
	g_assert_false(craft_control_may_sink(client, cell));
	fill(w, stone, -6, 20, -6, 6, 29, 6);

	/* 2. on a rock with walls round it, and a stair down through the rock
	 * towards where it is to go: that is no way there */
	fill(w, stone, -4, 30, -4, 4, 36, 4);
	fill(w, LRG_VOXEL_AIR, -3, 30, -3, 3, 36, 3);
	for (x = 3; x <= 23; x++)
		fill(w, LRG_VOXEL_AIR, x, 32 - x, 0, x, 35 - x, 0);
	craft_control_walk_to(&walk, 34.5, 0.0, 0.5, 2.0);
	walk.level = TRUE;
	if (craft_control_walk_plan(control, &walk))
	{
		const gint *last = &g_array_index(walk.path, gint, walk.path->len - 3);

		g_assert_true(walk.partial);
		g_assert_cmpint(last[1], >=, 30 - 14);
	}
	/* nor by stages, from halfway down */
	client->pos[0] = 12.5;
	client->pos[1] = 20.0;
	g_assert_false(craft_control_walk_plan(control, &walk));
	/* down a hill in the open is a good way, however far */
	craft_control_walk_clear(&walk);
	for (x = 3; x <= 23; x++)
		fill(w, LRG_VOXEL_AIR, x, 32 - x, -1, x, 40, 1);
	client->pos[0] = 0.5;
	client->pos[1] = 30.0;
	craft_control_walk_to(&walk, 34.5, 0.0, 0.5, 2.0);
	walk.level = TRUE;
	g_assert_true(craft_control_walk_plan(control, &walk));
	g_assert_cmpint(g_array_index(walk.path, gint, walk.path->len - 3), >=, 22);
	craft_control_walk_clear(&walk);

	/* 3. on the way down from a step that is over, the key is let go: held, it
	 * glided over the edge behind the ledge it was to land on (0.115) */
	craft_input_set_controlled(TRUE);
	client->health = 20.0;
	client->on_ground = FALSE;
	client->vel[1] = -2.0;
	client->pos[1] = 30.6;
	craft_control_begin(control, "walk", NULL, craft_control_step_walk, 1000.0);
	craft_control_walk_to(&control->job->walk, 34.5, 0.0, 0.5, 2.0);
	control->job->phase = 1;
	control->job->number[0] = client->pos[0];
	control->job->number[1] = client->pos[2];
	craft_input_hold(client->keys[CRAFT_KEY_FORWARD], 5.0);
	craft_input_begin(0.05);
	g_assert_true(craft_input_key_down(client->keys[CRAFT_KEY_FORWARD]));
	craft_control_frame(control, 0.05);
	g_assert_nonnull(control->job);
	g_assert_false(craft_input_key_down(client->keys[CRAFT_KEY_FORWARD]));
	/* (while it goes up onto one it is pressed) */
	client->vel[1] = 3.0;
	craft_control_frame(control, 0.05);
	craft_input_begin(0.05);
	g_assert_true(craft_input_key_down(client->keys[CRAFT_KEY_FORWARD]));
	/* nor does a walk without a way go on in the air */
	craft_input_release_all();
	client->vel[1] = -2.0;
	control->job->phase = 0;
	craft_control_frame(control, 0.05);
	craft_input_begin(0.05);
	g_assert_nonnull(control->job);
	g_assert_false(craft_input_key_down(client->keys[CRAFT_KEY_FORWARD]));
	craft_input_release_all();
	craft_input_set_controlled(FALSE);
	client->world = NULL;
	craft_control_free(control);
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

/* (0.121) how far a vehicle gets over the ground: up one block, not two, not
 * into water or between trees, and not where nothing is loaded */
/* who attacks: the monsters, and the people who shoot on sight, not those of a
 * village (0.122) */
static void
test_foes(void)
{
	static const struct { const gchar *kind; const gchar *people; gboolean foe; } who[] = {
		{ "zombie", NULL, TRUE }, { "zombie_brute", NULL, TRUE }, { "spider", NULL, TRUE }, { "cow", NULL, FALSE }, { "human", NULL, FALSE },
		{ "human", "scav", TRUE }, { "human", "pmc", TRUE }, { "human", "raider", TRUE }, { "human", "raider_boss", TRUE }, { "human", "bandit", TRUE },
		{ "human", "villager_guard", FALSE }, { "human", "survivor", FALSE }, { "human", "townsperson", FALSE }, { "cow", "scav", FALSE }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(who); i++)
	{
		CraftClientEntity e;
		GVariantBuilder b;
		g_autoptr(GVariant) extra = NULL;

		memset(&e, 0, sizeof(e));
		g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
		if (who[i].people != NULL)
			g_variant_builder_add(&b, "{sv}", "people", g_variant_new_string(who[i].people));
		extra = g_variant_ref_sink(g_variant_builder_end(&b));
		e.kind = (gpointer)who[i].kind;
		e.extra = extra;
		g_test_message("%s %s", who[i].kind, who[i].people);
		g_assert_cmpint(craft_control_is_foe(&e), ==, who[i].foe);
	}
}

static void
test_open_road(void)
{
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) c = craft_client_new(config);
	g_autoptr(GError) error = NULL;
	gdouble from[3] = { 16.5, 5.0, 28.5 };
	guint16 stone;
	guint16 water;
	gint x;
	gint z;

	c->registry = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	c->world = lrg_voxel_world_new();
	lrg_voxel_world_set_registry(c->world, c->registry);
	stone = lrg_voxel_block_registry_lookup(c->registry, "stone");
	water = lrg_voxel_block_registry_lookup(c->registry, "water");
	for (x = 0; x < 32; x++)
		for (z = 0; z < 32; z++)
			lrg_voxel_world_set_voxel(c->world, x, 4, z, stone);
	/* north over flat ground, as far as it was asked */
	g_assert_cmpfloat(craft_control_open_road(c, from, 0.0, 20.0), ==, 20.0);
	/* south the ground ends, and what is beyond is not known */
	g_assert_cmpfloat(craft_control_open_road(c, from, 180.0, 20.0), <, 5.0);
	/* a step up is nothing, a wall two high ends it */
	for (x = 0; x < 32; x++)
		for (z = 0; z < 20; z++)
			lrg_voxel_world_set_voxel(c->world, x, 5, z, stone);
	g_assert_cmpfloat(craft_control_open_road(c, from, 0.0, 20.0), ==, 20.0);
	for (x = 0; x < 32; x++)
	{
		lrg_voxel_world_set_voxel(c->world, x, 6, 14, stone);
		lrg_voxel_world_set_voxel(c->world, x, 7, 14, stone);
	}
	g_assert_cmpfloat(craft_control_open_road(c, from, 0.0, 20.0), <, 15.0);
	g_assert_cmpfloat(craft_control_open_road(c, from, 0.0, 20.0), >, 10.0);
	/* a tree beside the middle is in the way of a wheel; water ends it */
	lrg_voxel_world_set_voxel(c->world, 17, 5, 24, stone);
	lrg_voxel_world_set_voxel(c->world, 17, 6, 24, stone);
	g_assert_cmpfloat(craft_control_open_road(c, from, 0.0, 20.0), <, 5.0);
	lrg_voxel_world_set_voxel(c->world, 17, 5, 24, LRG_VOXEL_AIR);
	lrg_voxel_world_set_voxel(c->world, 17, 6, 24, LRG_VOXEL_AIR);
	lrg_voxel_world_set_voxel(c->world, 16, 4, 23, water);
	g_assert_cmpfloat(craft_control_open_road(c, from, 0.0, 20.0), <, 6.0);
}

/* (0.120) what the desk is asked for is what the guide means, in every guide
 * and whatever it is called inside; not open yet, then what comes before it */
static void
test_study(void)
{
	static const gchar *const guides[] = { "survival", "zombie-survival", "zombie-train", "haul-or-nothing", NULL };
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = craft_blocks_load(NULL, &error);
	g_autoptr(CraftItemRegistry) items = NULL;
	g_autoptr(CraftResearchTable) table = NULL;
	g_autoptr(GHashTable) tags = NULL;
	g_autofree guint8 *done = NULL;
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "guides", NULL);
	const gchar *dirs[2] = { NULL, NULL };
	guint n_nodes;
	guint asked = 0;
	guint i;
	guint k;

	g_assert_no_error(error);
	items = craft_item_registry_load(blocks, NULL, &error);
	g_assert_no_error(error);
	tags = craft_item_tags_load(items, NULL, &error);
	g_assert_no_error(error);
	table = craft_research_table_load(craft_get_data_dir(), items, &error);
	g_assert_no_error(error);
	dirs[0] = dir;
	n_nodes = craft_research_table_get_count(table);
	done = g_new0(guint8, n_nodes);
	for (i = 0; guides[i] != NULL; i++)
	{
		CraftGuide *guide = craft_guide_load(dirs, guides[i], tags, &error);

		g_assert_no_error(error);
		for (k = 0; k < guide->steps->len; k++)
		{
			const CraftGuideStep *step = g_ptr_array_index(guide->steps, k);
			const CraftResearchNode *n;
			guint j;

			if (step->goal != CRAFT_GUIDE_GOAL_RESEARCH || !g_str_has_prefix(step->title, "Research ") || g_strv_length(step->names) != 1)
				continue;
			/* everything else is known: only the one it means is left */
			memset(done, 1, n_nodes);
			for (j = 0; j < n_nodes; j++)
				if (strcmp(craft_research_table_get(table, j)->id, step->names[0]) == 0)
					done[j] = 0;
			/* and one that anybody would have open beside it, and nothing waits for */
			for (j = 0; j < n_nodes; j++)
				if (strcmp(craft_research_table_get(table, j)->id, "archery") == 0)
					done[j] = 0;
			n = craft_brain_study(table, done, step->title);
			g_assert_nonnull(n);
			if (strcmp(n->id, step->names[0]) != 0)
				g_error("%s: \"%s\" is %s, and it would study %s", guides[i], step->title, step->names[0], n->id);
			asked++;
		}
		craft_guide_unref(guide);
	}
	g_assert_cmpuint(asked, >, 10);
	/* nothing known: on the way to engines, not just anything */
	memset(done, 0, n_nodes);
	for (k = 0; k < 24; k++)
	{
		const CraftResearchNode *n = craft_brain_study(table, done, "Research engines");

		g_assert_nonnull(n);
		g_assert_true(craft_research_node_available(n, done));
		g_assert_cmpstr(n->id, !=, "archery");
		g_assert_cmpstr(n->id, !=, "husbandry");
		done[n->index] = 1;
		if (strcmp(n->id, "vehicles") == 0)
			break;
	}
	g_assert_cmpuint(k, <, 24);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/control/study", test_study);
	g_test_add_func("/control/easiest", test_easiest);
	g_test_add_func("/control/way-on", test_way_on);
	g_test_add_func("/control/only-rubble", test_only_rubble);
	g_test_add_func("/control/box-slots", test_box_slots);
	g_test_add_func("/control/gets-off", test_gets_off);
	g_test_add_func("/control/foes", test_foes);
	g_test_add_func("/control/open-road", test_open_road);
	g_test_add_func("/client/control/decide", test_decide);
	g_test_add_func("/client/control/words", test_words);
	g_test_add_func("/client/control/samples", test_samples);
	g_test_add_func("/client/control/mends", test_mends);
	g_test_add_func("/client/control/leftovers", test_leftovers);
	g_test_add_func("/client/control/works", test_works);
	g_test_add_func("/client/control/fires", test_fires);
	g_test_add_func("/client/control/judge", test_judge);
	g_test_add_func("/client/control/input", test_input);
	g_test_add_func("/client/control/tools", test_tools);
	g_test_add_func("/client/control/hurt", test_hurt);
	g_test_add_func("/client/control/ground", test_ground);
	g_test_add_func("/client/control/ways", test_ways);
	g_test_add_func("/client/control/pretty", test_pretty);
	return g_test_run();
}

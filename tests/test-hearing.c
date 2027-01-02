/* test-hearing.c - how loud guns and blasts are, and what that does to ears (0.94)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The cases of docs/gameplay/combat/hearing.org, each as somebody would tell
 * it: who shoots what, where, how often, who stands where, and what they wear.
 */

#include "librecraft.h"

#include <math.h>
#include <string.h>

static CraftItemRegistry *items;
static CraftHearingTable *table;

/* places: a field; a room of 5 x 3 x 5 inside, brick all round; a hall of
 * 30 x 10 x 30; the room with a door in its +x wall */
typedef enum { FIELD, ROOM, HALL, DOOR } Place;

static gboolean
wall(
	gint     x,
	gint     y,
	gint     z,
	gpointer user_data
){
	Place place = (Place)GPOINTER_TO_INT(user_data);
	gint half = (place == HALL) ? 15 : 2;
	gint high = (place == HALL) ? 10 : 3;

	if (y < 0)
		return TRUE;
	if (place == FIELD)
		return FALSE;
	if (place == DOOR && x == half + 1 && z == 0 && y < 2)
		return FALSE;
	if (y > high || x < -half - 1 || x > half + 1 || z < -half - 1 || z > half + 1)
		return FALSE;
	return y == high || x == -half - 1 || x == half + 1 || z == -half - 1 || z == half + 1;
}

/* seconds somebody's ears ring after @shots of @gun, one each @every seconds.
 * The shooter's ear is at the middle, 1.6 up, the barrel along -z; the ear in
 * question is @side metres to the right of the muzzle and @ahead before it, or
 * the shooter's own with both 0 */
static gdouble
ringing(
	Place        place,
	const gchar *gun,
	guint        shots,
	gdouble      every,
	gdouble      side,
	gdouble      ahead,
	const gchar *worn,
	gboolean     brake,
	gboolean     suppressed
){
	const CraftGunNoise *g = craft_hearing_table_gun(table, craft_item_registry_lookup(items, gun));
	const CraftEarSpec *w = (worn != NULL) ? craft_hearing_table_ears(table, craft_item_registry_lookup(items, worn)) : NULL;
	gdouble muzzle[3] = { 0.5, 1.6, 0.5 };
	gdouble ear[3] = { 0.5, 1.6, 0.5 };
	gdouble to[3];
	gdouble len;
	gdouble angle;
	gdouble gain;
	gdouble radius;
	gdouble level;
	CraftSoundWay way;
	CraftEars ears = { 0.0, 0.0 };
	guint i;

	g_assert_nonnull(g);
	g_assert_true(worn == NULL || w != NULL);
	muzzle[2] -= g->barrel;
	if (side != 0.0 || ahead != 0.0)
	{
		ear[0] = muzzle[0] + side;
		ear[2] = muzzle[2] - ahead;
	}
	to[0] = ear[0] - muzzle[0];
	to[1] = 0.0;
	to[2] = ear[2] - muzzle[2];
	len = MAX(hypot(to[0], to[2]), 1.0e-6);
	angle = acos(CLAMP(-to[2] / len, -1.0, 1.0)) * 180.0 / G_PI;
	(void)craft_hearing_way(muzzle, ear, 24.0, wall, GINT_TO_POINTER(place), &way);
	craft_hearing_room(muzzle, wall, GINT_TO_POINTER(place), &gain, &radius);
	level = craft_hearing_at_ear(craft_hearing_table_gun_level(table, g, angle, brake, suppressed),
	                             craft_hearing_table_gun_level(table, g, -1.0, brake, suppressed), &way, gain, radius);
	if (w != NULL)
		level -= w->protects;
	for (i = 0; i < shots; i++)
	{
		craft_hearing_table_recover(table, &ears, i > 0 ? every : 0.0);
		craft_hearing_table_expose(table, &ears, level, 1.0);
	}
	g_test_message("%s%s%s x%u in place %d, %.1f m at %.0f degrees%s%s: %.1f dB, rings %.0f s", gun, brake ? " with a brake" : "",
	               suppressed ? " suppressed" : "", shots, (gint)place, way.length, angle, worn != NULL ? ", " : "", worn != NULL ? worn : "",
	               level, ears.ringing);
	return ears.ringing;
}

/* a long gun without a brake, in the open, a few times: nothing */
static void
test_open(void)
{
	static const gchar *const guns[] = { "bolt_rifle", "lever_rifle", "shotgun", "musket", "pistol", "revolver" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(guns); i++)
		g_assert_cmpfloat(ringing(FIELD, guns[i], 3, 1.2, 0, 0, NULL, FALSE, FALSE), ==, 0.0);
	/* an evening's worth, slowly, is nothing either */
	g_assert_cmpfloat(ringing(FIELD, "bolt_rifle", 30, 12.0, 0, 0, NULL, FALSE, FALSE), ==, 0.0);
}

/* a machine gun in the open: decent, for a bit; more the more one shoots */
static void
test_machine_gun(void)
{
	gdouble one = ringing(FIELD, "smg", 30, 0.1, 0, 0, NULL, FALSE, FALSE);
	gdouble three = ringing(FIELD, "smg", 90, 0.12, 0, 0, NULL, FALSE, FALSE);

	g_assert_cmpfloat(one, >, 10.0);
	g_assert_cmpfloat(one, <, 65.0);
	g_assert_cmpfloat(three, >, one * 1.2);
	g_assert_cmpfloat(ringing(FIELD, "smg", 3, 0.1, 0, 0, NULL, FALSE, FALSE), ==, 0.0);
}

/* next to somebody's muzzle, or just ahead of it: yes; well away: no */
static void
test_beside(void)
{
	gdouble beside = ringing(FIELD, "bolt_rifle", 1, 0, 1.0, 0.0, NULL, FALSE, FALSE);
	gdouble before = ringing(FIELD, "bolt_rifle", 1, 0, 0.8, 0.8, NULL, FALSE, FALSE);

	g_assert_cmpfloat(beside, >, 1.0);
	g_assert_cmpfloat(before, >, beside);
	g_assert_cmpfloat(ringing(FIELD, "bolt_rifle", 3, 1.2, 12.0, 0.0, NULL, FALSE, FALSE), ==, 0.0);
	/* and behind them all is well */
	g_assert_cmpfloat(ringing(FIELD, "bolt_rifle", 1, 0, 1.0, -2.0, NULL, FALSE, FALSE), ==, 0.0);
}

/* indoors, any gun; a brake makes it worse there, and rings outdoors too */
static void
test_indoors(void)
{
	static const gchar *const guns[] = { "musket", "revolver", "pistol", "smg", "lever_rifle", "bolt_rifle", "shotgun", "anti_materiel_rifle" };
	gdouble bare;
	gdouble braked;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(guns); i++)
		g_assert_cmpfloat(ringing(ROOM, guns[i], 1, 0, 0, 0, NULL, FALSE, FALSE), >, 9.0);
	bare = ringing(ROOM, "bolt_rifle", 1, 0, 0, 0, NULL, FALSE, FALSE);
	braked = ringing(ROOM, "bolt_rifle", 1, 0, 0, 0, NULL, TRUE, FALSE);
	g_assert_cmpfloat(braked, >, bare * 1.2);
	g_assert_cmpfloat(ringing(FIELD, "bolt_rifle", 1, 0, 0, 0, NULL, TRUE, FALSE), >, 2.0);
	/* a hall is kinder than a room, a second shot is not */
	g_assert_cmpfloat(ringing(HALL, "bolt_rifle", 1, 0, 0, 0, NULL, FALSE, FALSE), >, 0.2);
	g_assert_cmpfloat(ringing(HALL, "bolt_rifle", 1, 0, 0, 0, NULL, FALSE, FALSE), <, bare * 0.6);
	g_assert_cmpfloat(ringing(ROOM, "bolt_rifle", 5, 1.2, 0, 0, NULL, FALSE, FALSE), >, MIN(bare * 1.3, 119.0));
	/* two minutes, and not a second more, whatever one does to them (0.127) */
	g_assert_cmpfloat(ringing(ROOM, "anti_materiel_rifle", 40, 0.5, 0, 0, NULL, TRUE, FALSE), ==, 120.0);
	/* an open door in line with the shooter lets a little out, and it is a room
	 * all the same; a field is none */
	{
		const gdouble at[3] = { 0.5, 1.5, 0.5 };
		gdouble shut;
		gdouble open;
		gdouble field;
		gdouble radius;

		craft_hearing_room(at, wall, GINT_TO_POINTER(ROOM), &shut, &radius);
		craft_hearing_room(at, wall, GINT_TO_POINTER(DOOR), &open, &radius);
		g_assert_cmpfloat(radius, <, 5.0);
		craft_hearing_room(at, wall, GINT_TO_POINTER(FIELD), &field, &radius);
		g_test_message("a room adds %.1f dB, with its door open %.1f, a field %.1f", shut, open, field);
		g_assert_cmpfloat(shut, >, 6.0);
		g_assert_cmpfloat(open, <, shut - 0.5);
		g_assert_cmpfloat(open, >, shut - 6.0);
		g_assert_cmpfloat(field, <, -15.0);
	}
	/* whoever waits outside, round the corner of the door, is spared */
	g_assert_cmpfloat(ringing(DOOR, "pistol", 1, 0, 5.0, 4.0, NULL, FALSE, FALSE), <, ringing(ROOM, "pistol", 1, 0, 0, 0, NULL, FALSE, FALSE) * 0.2);
}

/* protection: indoors and beside the muzzle all is well with it on; a
 * suppressor is as good; plugs are less than muffs */
static void
test_protection(void)
{
	static const gchar *const worn[] = { "ear_muffs", "electronic_ear_muffs" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(worn); i++)
	{
		g_assert_cmpfloat(ringing(ROOM, "bolt_rifle", 5, 1.2, 0, 0, worn[i], FALSE, FALSE), ==, 0.0);
		g_assert_cmpfloat(ringing(ROOM, "bolt_rifle", 1, 0, 0, 0, worn[i], TRUE, FALSE), ==, 0.0);
		g_assert_cmpfloat(ringing(FIELD, "smg", 90, 0.12, 0, 0, worn[i], FALSE, FALSE), ==, 0.0);
	}
	g_assert_cmpfloat(ringing(FIELD, "bolt_rifle", 3, 1.2, 1.0, 0, "ear_plugs", FALSE, FALSE), ==, 0.0);
	g_assert_cmpfloat(ringing(ROOM, "bolt_rifle", 8, 1.2, 0, 0, "ear_plugs", TRUE, FALSE), >,
	                  ringing(ROOM, "bolt_rifle", 8, 1.2, 0, 0, "ear_muffs", TRUE, FALSE));
	g_assert_cmpfloat(ringing(ROOM, "pistol", 5, 0.5, 0, 0, NULL, FALSE, TRUE), ==, 0.0);
	g_assert_true(craft_hearing_table_ears(table, craft_item_registry_lookup(items, "electronic_ear_muffs"))->electronic);
	g_assert_false(craft_hearing_table_ears(table, craft_item_registry_lookup(items, "ear_muffs"))->electronic);
}

static gdouble
blast(
	gdouble power,
	gdouble distance,
	gdouble less
){
	CraftEars ears = { 0.0, 0.0 };
	gdouble level = craft_hearing_table_blast_level(table, power, distance);

	craft_hearing_table_expose(table, &ears, level - less, 1.0);
	g_test_message("a blast of power %.0f, %.0f m off, less %.0f dB: %.1f dB, rings %.0f s", power, distance, less, level, ears.ringing);
	return ears.ringing;
}

/* far away nothing; near enough to live through, yes; protection helps */
static void
test_blast(void)
{
	g_assert_cmpfloat(blast(4.0, 9.0, 0.0), >, 50.0);
	g_assert_cmpfloat(blast(4.0, 20.0, 0.0), >, 6.0);
	g_assert_cmpfloat(blast(4.0, 20.0, 0.0), <, blast(4.0, 9.0, 0.0));
	g_assert_cmpfloat(blast(4.0, 100.0, 0.0), ==, 0.0);
	g_assert_cmpfloat(blast(4.0, 9.0, 27.0), ==, 0.0);
	g_assert_cmpfloat(blast(1.0, 12.0, 0.0), <, blast(4.0, 12.0, 0.0));
	g_assert_cmpfloat(craft_hearing_blast_pressure(0.0, 1.0, 5.0), ==, 0.0);
	g_assert_cmpfloat(craft_hearing_blast_pressure(NAN, 1.0, 5.0), ==, 0.0);
}

/* it wanes: loud and dull at first, softly out at the end, and is gone */
static void
test_wane(void)
{
	CraftEars ears = { 0.0, 0.0 };
	gdouble was = 2.0;
	guint i;

	craft_hearing_table_expose(table, &ears, 172.0, 1.0);
	g_assert_cmpfloat(ears.ringing, >, 100.0);
	for (i = 0; ears.ringing > 0.0 && i < 4000; i++)
	{
		gdouble now = craft_hearing_ring_strength(ears.ringing);

		g_assert_cmpfloat(now, <, was);
		g_assert_cmpfloat(craft_hearing_ring_muffle(ears.ringing), <=, 34.0);
		was = now;
		craft_hearing_table_recover(table, &ears, 1.0);
	}
	g_assert_cmpuint(i, <, 4000);
	g_assert_cmpfloat(was, <, 0.05);
	g_assert_cmpfloat(craft_hearing_ring_strength(0.0), ==, 0.0);
	/* the world may do without, and nonsense does nothing */
	memset(&ears, 0, sizeof(ears));
	g_assert_false(craft_hearing_table_expose(table, &ears, 190.0, 0.0));
	g_assert_false(craft_hearing_table_expose(table, &ears, NAN, 1.0));
	g_assert_cmpfloat(ears.ringing, ==, 0.0);
	/* it never lasts longer than the most */
	for (i = 0; i < 200; i++)
		craft_hearing_table_expose(table, &ears, 200.0, 1.0);
	g_assert_cmpfloat(ears.ringing, <=, 120.0);
}

/* ways: straight, round the door's corner, through the wall */
static void
test_way(void)
{
	gdouble in[3] = { 0.5, 1.5, 0.5 };
	gdouble before[3] = { 8.5, 1.5, 0.5 };
	gdouble behind[3] = { -6.5, 1.5, 0.5 };
	CraftSoundWay way;

	g_assert_true(craft_hearing_way(in, before, 24.0, wall, GINT_TO_POINTER(DOOR), &way));
	g_assert_cmpfloat_with_epsilon(way.length, 8.0, 1.0e-6);
	g_assert_cmpfloat(way.loss, ==, 0.0);
	g_assert_false(craft_hearing_way(in, behind, 24.0, wall, GINT_TO_POINTER(DOOR), &way));
	g_assert_cmpfloat(way.length, >, 12.0);
	g_assert_cmpfloat(way.loss, >, 10.0);
	g_assert_cmpfloat(way.loss, <, 40.0);
	g_assert_false(craft_hearing_way(in, behind, 24.0, wall, GINT_TO_POINTER(ROOM), &way));
	g_assert_cmpfloat(way.loss, ==, 45.0);
	g_assert_cmpfloat_with_epsilon(way.length, 7.0, 1.0e-6);
	g_assert_true(craft_hearing_way(in, in, 24.0, wall, GINT_TO_POINTER(ROOM), &way));
}

int
main(
	int    argc,
	char **argv
){
	g_autoptr(GError) error = NULL;
	g_autoptr(LrgVoxelBlockRegistry) blocks = NULL;
	int r;

	g_test_init(&argc, &argv, NULL);
	blocks = craft_blocks_load(NULL, &error);
	g_assert_no_error(error);
	items = craft_item_registry_load(blocks, NULL, &error);
	g_assert_no_error(error);
	table = craft_hearing_table_load(NULL, items, &error);
	g_assert_no_error(error);
	g_test_add_func("/hearing/open", test_open);
	g_test_add_func("/hearing/machine-gun", test_machine_gun);
	g_test_add_func("/hearing/beside", test_beside);
	g_test_add_func("/hearing/indoors", test_indoors);
	g_test_add_func("/hearing/protection", test_protection);
	g_test_add_func("/hearing/blast", test_blast);
	g_test_add_func("/hearing/wane", test_wane);
	g_test_add_func("/hearing/way", test_way);
	r = g_test_run();
	g_clear_object(&table);
	g_clear_object(&items);
	return r;
}

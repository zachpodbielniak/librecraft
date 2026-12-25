/* test-rent.c - places to rent (0.78): who may do what, rent and grace,
 * leases that end with things inside, notice, restarts, overlapping
 * places, shops open to buyers
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-board.h"

/* Hero's claim around the board, and a plot of it at x+4..x+7 to rent at 30
 * for three days with a deposit of 100 */
static void
offer(
	World *w
){
	typed(w, w->hero, "/claim create %d %d %d %d", w->x - 8, w->z - 8, w->x + 12, w->z + 8);
	stand(w, w->hero, w->x + 4.5, w->z - 2.5);
	typed(w, w->hero, "/rent corner");
	stand(w, w->hero, w->x + 7.5, w->z + 2.5);
	typed(w, w->hero, "/rent corner");
	typed(w, w->hero, "/rent offer 30 3 100 Corner shop");
	typed(w, w->hero, "/rent list");
	g_assert_true(bot_chat_contains(w->hero, "Corner shop"));
}

/* Hero is an operator, so rights are asked of the claims themselves */
static gboolean
may(
	World       *w,
	const gchar *who,
	gint         x
){
	return craft_claims_allows(w->server, who, FALSE, x, w->z, CRAFT_CLAIM_ACTION_USE, NULL) &&
	       craft_claims_allows(w->server, who, FALSE, x, w->z, CRAFT_CLAIM_ACTION_BUILD, NULL);
}

/* the tenant places a chest at (x+5, 65, z) and puts @n rubies in */
static void
furnish(
	World *w,
	guint  n
){
	Bot *b = w->bob;
	gint x = w->x + 5;
	guint slot;

	stand(w, b, w->x + 5.5, w->z + 2.5);
	hold(w, b, "Bob", "chest", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, w->z, ITEM("chest")));
	UNTIL(w, bot_block(b, x, 65, w->z) == (gint)ITEM("chest"));
	typed(w, w->hero, "/give Bob ruby %u", n);
	UNTIL(w, bot_count(b, ITEM("ruby")) == n);
	slot = (guint)slot_of(b, ITEM("ruby"));
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, w->z));
	UNTIL(w, b->container_kind != NULL);
	/* shift-click: from the pockets into the chest */
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", slot, (guint)CRAFT_CLICK_SHIFT));
	UNTIL(w, bot_count(b, ITEM("ruby")) == 0);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_CLOSE_WINDOW, "(u)", 0));
	settle(w);
}

/* rights: the tenant's alone, guests by the tenant's word */
static void
test_rights(
	World         *w,
	gconstpointer  data
){
	(void)data;
	offer(w);
	g_assert_false(may(w, "Bob", w->x + 5));
	g_assert_true(may(w, "Hero", w->x + 5));
	typed(w, w->hero, "/rent take 1");
	g_assert_true(may(w, "Hero", w->x + 5));
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, BAL("Bob") == 870 && BAL("Hero") == 1030 && HELD == 100);
	g_assert_true(may(w, "Bob", w->x + 5));
	/* there and nowhere else; the landlord not at all */
	g_assert_false(may(w, "Bob", w->x + 3));
	g_assert_false(may(w, "Bob", w->x + 8));
	g_assert_false(may(w, "Hero", w->x + 5));
	g_assert_true(may(w, "Hero", w->x + 3));
	typed(w, w->hero, "/claim trust Ann co-owner");
	g_assert_false(may(w, "Ann", w->x + 5));
	g_assert_true(may(w, "Ann", w->x + 3));
	/* nothing pipes out over the edge, nothing blows up inside it */
	g_assert_false(craft_claims_link_allows(w->server, w->x + 3, w->z, w->x + 4, w->z));
	g_assert_true(craft_claims_link_allows(w->server, w->x + 5, w->z, w->x + 6, w->z));
	typed(w, w->hero, "/claim flag explosions on");
	g_assert_false(craft_claims_flag(w->server, w->x + 5, w->z, CRAFT_CLAIM_FLAG_EXPLOSIONS));
	g_assert_true(craft_claims_flag(w->server, w->x + 3, w->z, CRAFT_CLAIM_FLAG_EXPLOSIONS));
	typed(w, w->hero, "/claim flag robots on");
	g_assert_false(craft_claims_robot_allows(w->server, "Hero", w->x + 5, w->z, CRAFT_CLAIM_ACTION_BUILD));
	/* guests */
	typed(w, w->hero, "/rent guest 1 Hero");
	g_assert_false(may(w, "Hero", w->x + 5));
	typed(w, w->bob, "/rent guest 1 Cid");
	g_assert_true(may(w, "Cid", w->x + 5));
	typed(w, w->bob, "/rent unguest 1 Cid");
	g_assert_false(may(w, "Cid", w->x + 5));
}

/* what may be offered: one's own land, in one claim, not twice */
static void
test_offers(
	World         *w,
	gconstpointer  data
){
	(void)data;
	offer(w);
	/* overlapping */
	stand(w, w->hero, w->x + 6.5, w->z + 0.5);
	typed(w, w->hero, "/rent corner");
	stand(w, w->hero, w->x + 9.5, w->z + 1.5);
	typed(w, w->hero, "/rent corner");
	typed(w, w->hero, "/rent offer 5 1 0 Second");
	g_assert_true(bot_chat_contains(w->hero, "overlaps"));
	/* someone else's */
	typed(w, w->bob, "/rent corner");
	typed(w, w->bob, "/rent corner");
	typed(w, w->bob, "/rent offer 5 1 0 Mine");
	typed(w, w->bob, "/rent withdraw 1");
	typed(w, w->bob, "/rent end 1");
	typed(w, w->hero, "/rent list");
	g_assert_false(bot_chat_contains(w->hero, "Mine"));
	g_assert_true(bot_chat_contains(w->hero, "Corner shop"));
	/* poor: nothing taken */
	typed(w, w->bob, "/pay Ann 900");
	typed(w, w->bob, "/rent take 1");
	g_assert_cmpint(BAL("Bob"), ==, 100);
	g_assert_cmpint(HELD, ==, 0);
	g_assert_false(may(w, "Bob", w->x + 5));
}

/* rent goes on; unpaid, there is grace; then the tenant's things are kept
 * for them, over a restart, and the landlord never gets at them */
static void
test_evicted(
	World         *w,
	gconstpointer  data
){
	(void)data;
	offer(w);
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, HELD == 100);
	furnish(w, 7);
	craft_jobs_skip(w->server, 3 * DAY + 2);
	UNTIL(w, BAL("Bob") == 840 && BAL("Hero") == 1060);
	/* the money runs out */
	typed(w, w->bob, "/pay Ann 840");
	craft_jobs_skip(w->server, 3 * DAY);
	UNTIL(w, bot_chat_contains(w->bob, "is due"));
	g_assert_true(may(w, "Bob", w->x + 5));
	world_again(w);
	g_assert_true(may(w, "Bob", w->x + 5));
	/* paid in time: it goes on */
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Bob", 30, "test", NULL));
	UNTIL(w, BAL("Hero") == 1090);
	g_assert_true(may(w, "Bob", w->x + 5));
	craft_jobs_skip(w->server, 5 * DAY + 10);
	UNTIL(w, !may(w, "Bob", w->x + 5));
	/* two days late of three at 30: 20 of the deposit is the landlord's */
	UNTIL(w, BAL("Bob") == 80 && BAL("Hero") == 1110 && HELD == 0);
	UNTIL(w, craft_storage_count(w->server, "Bob") == 1);
	UNTIL(w, may(w, "Hero", w->x + 5));
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 0);
	world_again(w);
	typed(w, w->bob, "/job collect");
	UNTIL(w, bot_count(w->bob, ITEM("ruby")) == 7);
	g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 0);
}

/* the lease ends with nobody near: sealed until the place has been emptied */
static void
test_sealed(
	World         *w,
	gconstpointer  data
){
	guint n;

	(void)data;
	offer(w);
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, HELD == 100);
	furnish(w, 3);
	/* everyone far away, the place no longer loaded */
	g_clear_pointer(&w->bob, bot_free);
	typed(w, w->hero, "/tp 3000 66 0");
	for (n = 0; n < 60; n++)
		settle(w);
	/* the landlord gives the claim up to be rid of the tenant */
	typed(w, w->hero, "/claim @1 abandon");
	craft_jobs_skip(w->server, 10);
	for (n = 0; n < 20; n++)
		settle(w);
	g_assert_cmpint(BAL("Bob"), ==, 970);
	g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 0);
	g_assert_false(may(w, "Hero", w->x + 5));
	/* and over a restart */
	world_close(w);
	world_open(w);
	w->hero = bot_join(w->server, "Hero");
	BOT_WAIT(w->hero, w->hero->id != 0 && w->hero->inv_updates > 0);
	settle(w);
	g_assert_false(may(w, "Hero", w->x + 5));
	/* someone comes by: emptied for the tenant before anyone may touch it */
	typed(w, w->hero, "/tp %d 66 %d", w->x, w->z);
	UNTIL(w, craft_storage_count(w->server, "Bob") == 1);
	UNTIL(w, may(w, "Hero", w->x + 5));
	typed(w, w->hero, "/rent list");
	g_assert_false(bot_chat_contains(w->hero, "Corner shop"));
}

/* (0.90) a cage with the landlord's rack: it computes for the tenant, whose
 * servers nobody takes, and which are in their storage when it is over */
static void
test_cage(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bob;
	gint x = w->x + 5;

	(void)data;
	offer(w);
	typed(w, w->hero, "/fill %d 65 %d %d 65 %d rack_wall", x, w->z, x, w->z);
	UNTIL(w, bot_block(b, x, 65, w->z) == (gint)ITEM("rack_wall"));
	typed(w, w->hero, "/own %d 65 %d Hero", x, w->z);
	g_assert_null(craft_rent_tenant_at(w->server, x, w->z));
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, HELD == 100);
	g_assert_cmpstr(craft_rent_tenant_at(w->server, x, w->z), ==, "Bob");
	stand(w, b, w->x + 5.5, w->z + 2.5);
	hold(w, b, "Bob", "server_cpu_1", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_RACK_USE, "(iiiyb)", x, 65, w->z, (guchar)0, FALSE));
	UNTIL(w, bot_count(b, ITEM("server_cpu_1")) == 0);
	/* the landlord may not open it: rights are the place's, whoever set the rack up */
	g_assert_false(may(w, "Hero", x));
	typed(w, w->hero, "/rent end 1");
	craft_jobs_skip(w->server, 4 * DAY);
	UNTIL(w, craft_storage_count(w->server, "Bob") == 1);
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 0);
	typed(w, w->bob, "/job collect");
	UNTIL(w, bot_count(b, ITEM("server_cpu_1")) == 1);
	UNTIL(w, craft_rent_tenant_at(w->server, x, w->z) == NULL);
}

/* notice: what is paid for is lived out; moving out gives the deposit back */
static void
test_notice(
	World         *w,
	gconstpointer  data
){
	(void)data;
	offer(w);
	typed(w, w->bob, "/rent take 1");
	typed(w, w->hero, "/rent withdraw 1");
	typed(w, w->hero, "/rent end 1");
	g_assert_true(may(w, "Bob", w->x + 5));
	craft_jobs_skip(w->server, 3 * DAY + 5);
	UNTIL(w, BAL("Bob") == 970 && HELD == 0);
	UNTIL(w, may(w, "Hero", w->x + 5));
	g_assert_cmpint(BAL("Hero"), ==, 1030);
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, HELD == 100);
	typed(w, w->hero, "/rent leave 1");
	g_assert_cmpint(HELD, ==, 100);
	typed(w, w->bob, "/rent leave 1");
	typed(w, w->bob, "/rent leave 1");
	UNTIL(w, BAL("Bob") == 940 && HELD == 0);
}

/* a rented shop: strangers buy from its machine and open nothing else; its
 * stock is the tenant's at the end */
static void
test_shop(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bob;
	Bot *cid;
	gint x = w->x + 6;

	(void)data;
	offer(w);
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, HELD == 100);
	furnish(w, 2);
	hold(w, b, "Bob", "vending_machine", 1);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", x, 65, w->z, ITEM("vending_machine")));
	UNTIL(w, bot_block(b, x, 65, w->z) == (gint)ITEM("vending_machine"));
	hold(w, b, "Bob", "iron_ingot", 20);
	typed(w, b, "/vend price 5");
	typed(w, b, "/vend stock");
	UNTIL(w, bot_count(b, ITEM("iron_ingot")) == 0);
	cid = join(w, "Cid");
	bot_send(cid, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", w->x + 5.5, 65.0, w->z + 2.5, 0.0, 0.0, TRUE));
	bot_pump(cid, 100);
	g_assert_true(craft_economy_transfer(w->server, "@bank", "Cid", 100, "test", NULL));
	bot_send(cid, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 5, 65, w->z));
	bot_pump(cid, 300);
	g_assert_null(cid->container_kind);
	bot_send(cid, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", x, 65, w->z));
	BOT_WAIT(cid, cid->container_kind != NULL);
	bot_send(cid, craft_packet_new_printf(CRAFT_PACKET_CONTAINER_ACTION, "(ss)", "buy10", ""));
	BOT_WAIT(cid, bot_count(cid, ITEM("iron_ingot")) == 10);
	g_assert_cmpint(BAL("Cid"), ==, 50);
	typed(w, b, "/rent leave 1");
	/* rubies from the chest, iron from the machine */
	UNTIL(w, craft_storage_count(w->server, "Bob") == 2);
	bot_free(cid);
}

/* the landlord's furniture used by the tenant, by hand and not, and a truck:
 * what is in them is the tenant's */
static void
test_furniture(
	World         *w,
	gconstpointer  data
){
	Bot *b = w->bob;

	(void)data;
	offer(w);
	/* a chest placed before the lease and never opened in it but once */
	typed(w, w->hero, "/fill %d 65 %d %d 65 %d chest", w->x + 5, w->z, w->x + 5, w->z);
	UNTIL(w, bot_block(b, w->x + 5, 65, w->z) == (gint)ITEM("chest"));
	/* open when the lease begins */
	typed(w, w->hero, "/claim trust Bob container");
	stand(w, b, w->x + 5.5, w->z + 2.5);
	hold(w, b, "Bob", "ruby", 4);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", w->x + 5, 65, w->z));
	UNTIL(w, b->container_kind != NULL);
	typed(w, b, "/rent take 1");
	UNTIL(w, HELD == 100);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, ITEM("ruby")), (guint)CRAFT_CLICK_SHIFT));
	UNTIL(w, bot_count(b, ITEM("ruby")) == 0);
	typed(w, b, "/rent leave 1");
	UNTIL(w, craft_storage_count(w->server, "Bob") == 1);
	UNTIL(w, may(w, "Hero", w->x + 5));
}

/* the truck standing nearest to (x, z): its entity id, 0: none */
static guint
truck_at(
	Bot     *b,
	gdouble  x,
	gdouble  z
){
	GHashTableIter iter;
	gpointer id;
	gpointer kind;

	g_hash_table_iter_init(&iter, b->entities);
	while (g_hash_table_iter_next(&iter, &id, &kind))
	{
		const gdouble *at = g_hash_table_lookup(b->entity_pos, id);

		if (g_strcmp0(kind, "vehicle") == 0 && at != NULL && fabs(at[0] - x) < 1.0 && fabs(at[2] - z) < 1.0)
			return GPOINTER_TO_UINT(id);
	}
	return 0;
}

/* two stacks of rubies into the truck at (x, z) */
static void
load_truck(
	World       *w,
	Bot         *b,
	const gchar *name,
	gdouble      x,
	gdouble      z
){
	guint id;

	UNTIL(w, truck_at(b, x, z) != 0);
	id = truck_at(b, x, z);
	hold(w, b, name, "ruby", 4);
	/* the selected hand empty of fuel and tools: a sneaking use opens it */
	g_clear_pointer(&b->container_kind, g_free);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, TRUE));
	UNTIL(w, b->container_kind != NULL);
	bot_send(b, craft_packet_new_printf(CRAFT_PACKET_INV_CLICK, "(uu)", (guint)slot_of(b, ITEM("ruby")), (guint)CRAFT_CLICK_SHIFT));
	UNTIL(w, bot_count(b, ITEM("ruby")) == 0);
}

/* the tenant's truck is emptied for them, over a restart and with nobody
 * near; one of somebody else's that stands there is not */
static void
test_trucks(
	World         *w,
	gconstpointer  data
){
	guint n;

	(void)data;
	offer(w);
	typed(w, w->hero, "/summon truck %.1f 65 %.1f 90", w->x + 6.5, w->z + 2.5);
	stand(w, w->hero, w->x + 3.5, w->z + 0.5);
	load_truck(w, w->hero, "Hero", w->x + 6.5, w->z + 2.5);
	typed(w, w->bob, "/rent take 1");
	UNTIL(w, HELD == 100);
	typed(w, w->hero, "/summon truck %.1f 65 %.1f 90", w->x + 6.5, w->z - 0.5);
	walk(w, w->bob, w->x + 1.5, w->x + 3.5, w->z + 0.5);
	load_truck(w, w->bob, "Bob", w->x + 6.5, w->z - 0.5);
	/* a guest who drives it afterwards does not make it theirs */
	typed(w, w->bob, "/rent guest 1 Hero");
	bot_send(w->hero, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", truck_at(w->hero, w->x + 6.5, w->z - 0.5), FALSE));
	UNTIL(w, w->hero->mount_id != 0);
	bot_send(w->hero, craft_packet_new_printf(CRAFT_PACKET_DISMOUNT, "(u)", 0));
	UNTIL(w, w->hero->mount_id == 0);
	typed(w, w->bob, "/rent unguest 1 Hero");
	world_again(w);
	g_clear_pointer(&w->bob, bot_free);
	typed(w, w->hero, "/tp 3000 66 0");
	for (n = 0; n < 60; n++)
		settle(w);
	g_assert_true(craft_economy_transfer(w->server, "Bob", "Ann", BAL("Bob"), "pay", NULL));
	craft_jobs_skip(w->server, 6 * DAY);
	UNTIL(w, craft_storage_count(w->server, "Bob") == 1);
	UNTIL(w, may(w, "Hero", w->x + 5));
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 0);
	/* both trucks are still there; the landlord's kept its load */
	typed(w, w->hero, "/tp %d 66 %d", w->x + 3, w->z);
	UNTIL(w, truck_at(w->hero, w->x + 6.5, w->z - 0.5) != 0 && truck_at(w->hero, w->x + 6.5, w->z + 2.5) != 0);
	g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 1);
}

/* late days are paid for however the lease ends */
static void
test_late_leaver(
	World         *w,
	gconstpointer  data
){
	(void)data;
	offer(w);
	typed(w, w->bob, "/rent take 1");
	typed(w, w->bob, "/pay Ann 870");
	craft_jobs_skip(w->server, 4 * DAY);
	UNTIL(w, bot_chat_contains(w->bob, "is due"));
	typed(w, w->bob, "/rent leave 1");
	/* one day of three at 30 */
	UNTIL(w, BAL("Bob") == 90 && BAL("Hero") == 1040 && HELD == 0);
}

/* a landlord who is no operator cannot be rid of a claim someone paid for,
 * nor fill the world with places to rent */
static void
test_landlord(
	World         *w,
	gconstpointer  data
){
	guint i;

	(void)data;
	walk(w, w->bob, w->x + 1.5, w->x + 30.5, w->z + 0.5);
	typed(w, w->bob, "/claim create %d %d %d %d", w->x + 26, w->z - 4, w->x + 40, w->z + 8);
	/* one block is no place */
	typed(w, w->bob, "/rent corner");
	typed(w, w->bob, "/rent corner");
	typed(w, w->bob, "/rent offer 5 1 0 Dot");
	g_assert_true(bot_chat_contains(w->bob, "blocks each way"));
	for (i = 0; i < 22; i++)
	{
		/* there and back like a plough */
		gint col = (i / 7) % 2 == 0 ? (gint)(i % 7) : 6 - (gint)(i % 7);

		if (i == 0)
			walk(w, w->bob, w->x + 30.5, w->x + 26.5, w->z - 3.5);
		stand(w, w->bob, w->x + 26.5 + col * 2, w->z - 3.5 + (i / 7) * 2);
		typed(w, w->bob, "/rent corner");
		stand(w, w->bob, w->x + 27.5 + col * 2, w->z - 2.5 + (i / 7) * 2);
		typed(w, w->bob, "/rent corner");
		typed(w, w->bob, "/rent offer 5 60 0 Stall");
	}
	g_assert_true(bot_chat_contains(w->bob, "20 places to rent already"));
	typed(w, w->hero, "/rent take 1");
	UNTIL(w, BAL("Hero") == 995);
	typed(w, w->bob, "/claim abandon");
	g_assert_true(bot_chat_contains(w->bob, "Someone rents"));
	g_assert_true(craft_claims_allows(w->server, "Hero", FALSE, w->x + 26, w->z - 3, CRAFT_CLAIM_ACTION_BUILD, NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/rent/rights", World, NULL, world_setup, test_rights, world_teardown);
	g_test_add("/rent/offers", World, NULL, world_setup, test_offers, world_teardown);
	g_test_add("/rent/evicted", World, NULL, world_setup, test_evicted, world_teardown);
	g_test_add("/rent/sealed", World, NULL, world_setup, test_sealed, world_teardown);
	g_test_add("/rent/cage", World, NULL, world_setup, test_cage, world_teardown);
	g_test_add("/rent/notice", World, NULL, world_setup, test_notice, world_teardown);
	g_test_add("/rent/shop", World, NULL, world_setup, test_shop, world_teardown);
	g_test_add("/rent/furniture", World, NULL, world_setup, test_furniture, world_teardown);
	g_test_add("/rent/trucks", World, NULL, world_setup, test_trucks, world_teardown);
	g_test_add("/rent/late-leaver", World, NULL, world_setup, test_late_leaver, world_teardown);
	g_test_add("/rent/landlord", World, NULL, world_setup, test_landlord, world_teardown);
	return g_test_run();
}

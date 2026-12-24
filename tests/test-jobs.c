/* test-jobs.c - the job board (0.78): rewards held and paid exactly once,
 * fetch and delivery, approval by word and by silence, disputes, what is
 * kept, restarts at every stage, damaged files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-test-board.h"

/* a fetch job: held at once, paid once, the things kept for the poster */
static void
test_fetch(
	World         *w,
	gconstpointer  data
){
	(void)data;
	/* refused: no coins for it, nonsense, an item nobody has heard of */
	typed(w, w->hero, "/job post fetch 5000 iron_ingot 10");
	typed(w, w->hero, "/job post fetch -5 iron_ingot 10");
	typed(w, w->hero, "/job post fetch 50 no_such_thing 10");
	typed(w, w->hero, "/job post fetch 50 iron_ingot 0");
	g_assert_cmpint(BAL("Hero"), ==, 1000);
	g_assert_cmpint(HELD, ==, 0);

	typed(w, w->hero, "/job post fetch 50 iron_ingot 10 for the rails");
	UNTIL(w, HELD == 50);
	g_assert_cmpint(BAL("Hero"), ==, 950);
	/* one's own is not to be taken; not enough, or a worn thing, is not enough */
	typed(w, w->hero, "/job take 1");
	typed(w, w->hero, "/job done 1");
	g_assert_cmpint(HELD, ==, 50);
	typed(w, w->bob, "/job take 1");
	hold(w, w->bob, "Bob", "iron_ingot", 6);
	typed(w, w->bob, "/job done 1");
	g_assert_cmpint(HELD, ==, 50);
	typed(w, w->hero, "/give Bob iron_ingot 6");
	UNTIL(w, bot_count(w->bob, ITEM("iron_ingot")) == 12);
	typed(w, w->bob, "/job done 1");
	UNTIL(w, BAL("Bob") == 1050);
	g_assert_cmpint(HELD, ==, 0);
	UNTIL(w, bot_count(w->bob, ITEM("iron_ingot")) == 2);
	/* again: nothing */
	typed(w, w->bob, "/job done 1");
	typed(w, w->hero, "/job cancel 1");
	g_assert_cmpint(BAL("Bob"), ==, 1050);
	g_assert_cmpint(BAL("Hero"), ==, 950);
	g_assert_cmpuint(craft_storage_count(w->server, "hero"), ==, 1);
	typed(w, w->hero, "/job collect");
	UNTIL(w, bot_count(w->hero, ITEM("iron_ingot")) == 10);
	typed(w, w->hero, "/job collect");
	g_assert_cmpuint(bot_count(w->hero, ITEM("iron_ingot")), ==, 10);
}

/* an item as the reward; cancelled, it comes back; the board is what one stands at */
static void
test_item_reward(
	World         *w,
	gconstpointer  data
){
	(void)data;
	hold(w, w->hero, "Hero", "ruby", 3);
	stand(w, w->hero, w->x + 12.5, w->z + 0.5);
	typed(w, w->hero, "/job post build held a wall");
	g_assert_cmpuint(bot_count(w->hero, ITEM("ruby")), ==, 3);
	stand(w, w->hero, w->x + 0.5, w->z + 0.5);
	typed(w, w->hero, "/job post build held a wall");
	UNTIL(w, bot_count(w->hero, ITEM("ruby")) == 0);
	typed(w, w->bob, "/job cancel 1");
	g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 0);
	typed(w, w->hero, "/job cancel 1");
	typed(w, w->hero, "/job cancel 1");
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 1);
	typed(w, w->hero, "/job collect");
	UNTIL(w, bot_count(w->hero, ITEM("ruby")) == 3);
}

/* a delivery: the goods never leave the board; no parcel, no pay */
static void
test_deliver(
	World         *w,
	gconstpointer  data
){
	(void)data;
	hold(w, w->hero, "Hero", "ruby", 5);
	typed(w, w->hero, "/job post deliver 40 %d %d Ann", w->x + 14, w->z);
	UNTIL(w, bot_count(w->hero, ITEM("ruby")) == 0 && HELD == 40);
	typed(w, w->bob, "/job take 1");
	UNTIL(w, bot_count(w->bob, ITEM("parcel")) == 1);
	/* not there yet */
	typed(w, w->bob, "/job done 1");
	g_assert_cmpint(BAL("Bob"), ==, 1000);
	/* given up: the parcel goes with it */
	typed(w, w->bob, "/job drop 1");
	UNTIL(w, bot_count(w->bob, ITEM("parcel")) == 0);
	typed(w, w->hero, "/job cancel 1");
	typed(w, w->hero, "/job collect");
	UNTIL(w, bot_count(w->hero, ITEM("ruby")) == 5 && HELD == 0);
	hold(w, w->hero, "Hero", "ruby", 1);
	typed(w, w->hero, "/job post deliver 40 %d %d Ann", w->x + 14, w->z);
	UNTIL(w, HELD == 40);
	typed(w, w->bob, "/job take 2");
	UNTIL(w, bot_count(w->bob, ITEM("parcel")) == 1);
	stand(w, w->bob, w->x + 8.0, w->z + 0.5);
	stand(w, w->bob, w->x + 13.5, w->z + 0.5);
	/* a parcel of nothing does not do */
	bot_send(w->bob, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", (guint)slot_of(w->bob, ITEM("parcel"))));
	typed(w, w->bob, "/job done 2");
	UNTIL(w, BAL("Bob") == 1040);
	UNTIL(w, bot_count(w->bob, ITEM("parcel")) == 0);
	g_assert_cmpuint(craft_storage_count(w->server, "Ann"), ==, 1);
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 0);
	g_assert_cmpint(HELD, ==, 0);
}

/* full pockets: a parcel is refused, and collecting leaves what does not fit */
static void
test_full_pockets(
	World         *w,
	gconstpointer  data
){
	CraftItemStack st = { 0, 64, 0, 0 };
	guint i;

	(void)data;
	hold(w, w->hero, "Hero", "ruby", 1);
	typed(w, w->hero, "/job post deliver 10 %d %d", w->x, w->z);
	UNTIL(w, HELD == 10);
	typed(w, w->hero, "/give Bob cobblestone %u", 36u * 64u);
	UNTIL(w, bot_count(w->bob, ITEM("cobblestone")) == 36 * 64);
	typed(w, w->bob, "/job take 1");
	g_assert_true(bot_chat_contains(w->bob, "make room"));
	/* still open: someone else may */
	typed(w, w->bob, "/job list");
	g_assert_true(bot_chat_contains(w->bob, "[open]"));
	st.item = ITEM("iron_ingot");
	for (i = 0; i < 3; i++)
		craft_storage_add(w->server, "Bob", &st);
	typed(w, w->bob, "/job collect");
	g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 3);
	g_assert_cmpuint(bot_count(w->bob, ITEM("iron_ingot")), ==, 0);
}

/* other work: approved, silent (the clock), disputed and ruled */
static void
test_approval(
	World         *w,
	gconstpointer  data
){
	(void)data;
	typed(w, w->hero, "/job post other 100 sweep the yard");
	typed(w, w->hero, "/job post other 100 paint it");
	typed(w, w->hero, "/job post other 101 guard it");
	UNTIL(w, HELD == 301);
	typed(w, w->bob, "/job take 1");
	typed(w, w->bob, "/job take 2");
	typed(w, w->bob, "/job take 3");
	/* the worker does not approve their own work, nor is it paid before it is done */
	typed(w, w->bob, "/job approve 1");
	typed(w, w->bob, "/job done 1");
	typed(w, w->bob, "/job approve 1");
	typed(w, w->bob, "/job done 2");
	typed(w, w->bob, "/job done 3");
	g_assert_cmpint(BAL("Bob"), ==, 1000);
	typed(w, w->hero, "/job approve 1");
	UNTIL(w, BAL("Bob") == 1100);
	typed(w, w->hero, "/job dispute 3");
	/* three days of silence approve 2; a dispute waits for ever */
	craft_jobs_skip(w->server, 3 * DAY + 5);
	UNTIL(w, BAL("Bob") == 1200);
	g_assert_cmpint(HELD, ==, 101);
	/* the poster is an operator, but does not judge their own job */
	typed(w, w->hero, "/job rule 3 poster");
	typed(w, w->bob, "/job rule 3 worker");
	g_assert_cmpint(HELD, ==, 101);
	craft_server_run_command(w->server, "job rule 3 split");
	UNTIL(w, HELD == 0);
	g_assert_cmpint(BAL("Bob"), ==, 1250);
	g_assert_cmpint(BAL("Hero"), ==, 750);
}

/* time limits: a worker who vanishes loses the job, one nobody wants comes down */
static void
test_time(
	World         *w,
	gconstpointer  data
){
	(void)data;
	typed(w, w->hero, "/job post fetch 50 iron_ingot 10");
	typed(w, w->bob, "/job take 1");
	craft_jobs_skip(w->server, 2 * DAY + 5);
	UNTIL(w, bot_chat_contains(w->hero, "open again"));
	g_assert_cmpint(HELD, ==, 50);
	/* once each: it is not kept from others, nor from coming down in time */
	typed(w, w->bob, "/job take 1");
	g_assert_true(bot_chat_contains(w->bob, "someone else's turn"));
	craft_jobs_skip(w->server, 12 * DAY + 5);
	UNTIL(w, BAL("Hero") == 1000);
	g_assert_cmpint(HELD, ==, 0);
}

/* a payee who cannot be paid is owed it, over a restart too; paid once */
static void
test_owed(
	World         *w,
	gconstpointer  data
){
	(void)data;
	typed(w, w->hero, "/job post other 100 x");
	typed(w, w->bob, "/job take 1");
	typed(w, w->bob, "/job done 1");
	typed(w, w->hero, "/economy freeze Bob");
	typed(w, w->hero, "/job approve 1");
	g_assert_cmpint(BAL("Bob"), ==, 1000);
	g_assert_cmpint(HELD, ==, 100);
	world_again(w);
	g_assert_cmpint(HELD, ==, 100);
	typed(w, w->hero, "/economy thaw Bob");
	UNTIL(w, BAL("Bob") == 1100);
	craft_jobs_skip(w->server, 60);
	settle(w);
	g_assert_cmpint(BAL("Bob"), ==, 1100);
	g_assert_cmpint(HELD, ==, 0);
}

/* a restart in the middle: the board gone, the poster away, the job still pays */
static void
test_restart(
	World         *w,
	gconstpointer  data
){
	(void)data;
	hold(w, w->hero, "Hero", "ruby", 2);
	typed(w, w->hero, "/job post fetch held iron_ingot 4");
	typed(w, w->hero, "/job post other 70 say \"it's done\"");
	UNTIL(w, HELD == 70);
	typed(w, w->bob, "/job take 1");
	typed(w, w->bob, "/job take 2");
	typed(w, w->bob, "/job done 2");
	typed(w, w->hero, "/fill %d 65 %d %d 65 %d air", w->x + 2, w->z, w->x + 2, w->z);
	world_again(w);
	g_assert_cmpint(HELD, ==, 70);
	typed(w, w->bob, "/job list");
	g_assert_true(bot_chat_contains(w->bob, "[taken]"));
	g_assert_true(bot_chat_contains(w->bob, "[done]"));
	typed(w, w->hero, "/give Bob iron_ingot 4");
	UNTIL(w, bot_count(w->bob, ITEM("iron_ingot")) == 4);
	typed(w, w->bob, "/job done 1");
	g_assert_cmpuint(bot_count(w->bob, ITEM("iron_ingot")), ==, 4);
	/* another board does as well; the poster is not here */
	typed(w, w->hero, "/fill %d 65 %d %d 65 %d job_board", w->x + 2, w->z, w->x + 2, w->z);
	bot_pump(w->hero, 300);
	g_clear_pointer(&w->hero, bot_free);
	w->hero = w->bob;
	w->bob = NULL;
	typed(w, w->hero, "/job done 1");
	UNTIL(w, craft_storage_count(w->server, "Bob") == 1);
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 1);
	/* nobody is paid behind the poster's back: their days wait for them */
	craft_jobs_skip(w->server, 5 * DAY);
	bot_pump(w->hero, 2500);
	g_assert_cmpint(BAL("Bob"), ==, 1000);
	w->bob = w->hero;
	w->hero = join(w, "Hero");
	UNTIL(w, bot_chat_contains(w->hero, "your job #2 is done"));
	craft_jobs_skip(w->server, 3 * DAY + 5);
	UNTIL(w, BAL("Bob") == 1070);
	g_assert_cmpint(HELD, ==, 0);
}

/* what is held is nobody's account, and strangers and long words are harmless */
static void
test_abuse(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *longest = g_strnfill(900, 'x');
	guint i;

	(void)data;
	typed(w, w->hero, "/pay @held 10");
	typed(w, w->hero, "/economy grant @held 10");
	typed(w, w->hero, "/economy freeze @held");
	g_assert_cmpint(HELD, ==, 0);
	g_assert_cmpint(BAL("Hero"), ==, 1000);
	typed(w, w->hero, "/job post other 1 %s", longest);
	typed(w, w->hero, "/job post other 100001 over the cap");
	typed(w, w->hero, "/job post deliver 5 99999999999 0");
	typed(w, w->hero, "/job take 99999999999999999999");
	typed(w, w->hero, "/job rule 1");
	typed(w, w->bob, "/job rule 1 worker");
	/* ten at a time and no more */
	for (i = 0; i < 12; i++)
		typed(w, w->bob, "/job post other 1 job %u", i);
	g_assert_cmpint(BAL("Bob"), ==, 990);
	world_again(w);
	g_assert_cmpint(HELD, ==, 11);
}

/* a damaged economy.yaml: a job that makes no sense refunds its poster */
static void
test_damaged(
	World         *w,
	gconstpointer  data
){
	g_autofree gchar *path = g_build_filename(w->dir, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GString) bad = NULL;

	(void)data;
	typed(w, w->hero, "/job post fetch 50 iron_ingot 10");
	typed(w, w->hero, "/job post other 20 y");
	UNTIL(w, HELD == 70);
	world_close(w);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	bad = g_string_new(text);
	g_assert_cmpuint(g_string_replace(bad, "want: \"iron_ingot\"", "want: \"moon_cheese\"", 1), ==, 1);
	g_assert_true(g_file_set_contents(path, bad->str, -1, NULL));
	world_open(w);
	w->hero = join(w, "Hero");
	UNTIL(w, BAL("Hero") == 980);
	g_assert_cmpint(HELD, ==, 20);
}

/* the poster never comes back: an operator decides, silence does not pay */
static void
test_absent(
	World         *w,
	gconstpointer  data
){
	(void)data;
	typed(w, w->bob, "/job post other 100 x");
	typed(w, w->hero, "/job take 1");
	typed(w, w->hero, "/job done 1");
	g_clear_pointer(&w->bob, bot_free);
	bot_pump(w->hero, 1500);
	craft_jobs_skip(w->server, 29 * DAY);
	bot_pump(w->hero, 2500);
	g_assert_cmpint(HELD, ==, 100);
	craft_server_run_command(w->server, "job rule 1 worker");
	UNTIL(w, BAL("Hero") == 1100);
}

/* taken from the board and gone, and the server dies: not in both files */
static void
test_crash(
	World         *w,
	gconstpointer  data
){
	CraftItemStack st = { 0, 5, 0, 0 };
	g_autofree gchar *path = g_build_filename(w->dir, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	guint n;

	(void)data;
	st.item = ITEM("ruby");
	craft_storage_add(w->server, "Bob", &st);
	typed(w, w->hero, "/save");
	typed(w, w->bob, "/job collect");
	UNTIL(w, bot_count(w->bob, ITEM("ruby")) == 5);
	g_clear_pointer(&w->bob, bot_free);
	/* what is on the disk now is what a crash would leave (written within
	 * ten seconds of the last time) */
	for (n = 0; n < 700; n++)
	{
		g_clear_pointer(&text, g_free);
		if (g_file_get_contents(path, &text, NULL, NULL) && strstr(text, "ruby") == NULL)
			break;
		bot_pump(w->hero, 25);
	}
	g_assert_null(strstr(text, "ruby"));
}

/* a mod's item, and the mod not there: kept for when it is back */
static void
test_unknown(
	World         *w,
	gconstpointer  data
){
	CraftItemStack st = { 0, 5, 0, 0 };
	g_autofree gchar *path = g_build_filename(w->dir, "economy.yaml", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GString) other = NULL;
	guint n;

	(void)data;
	st.item = ITEM("ruby");
	craft_storage_add(w->server, "Bob", &st);
	hold(w, w->hero, "Hero", "ruby", 2);
	typed(w, w->hero, "/job post other held y");
	world_close(w);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	other = g_string_new(text);
	g_assert_cmpuint(g_string_replace(other, "\"ruby\"", "\"moon_ruby\"", 0), ==, 2);
	g_assert_true(g_file_set_contents(path, other->str, -1, NULL));
	/* twice without it */
	for (n = 0; n < 2; n++)
	{
		world_open(w);
		g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 0);
		world_close(w);
	}
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_string_assign(other, text);
	g_assert_cmpuint(g_string_replace(other, "\"moon_ruby\"", "\"ruby\"", 0), ==, 2);
	g_assert_true(g_file_set_contents(path, other->str, -1, NULL));
	world_open(w);
	g_assert_cmpuint(craft_storage_count(w->server, "Bob"), ==, 1);
	g_assert_cmpuint(craft_storage_count(w->server, "Hero"), ==, 1);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add("/jobs/fetch", World, NULL, world_setup, test_fetch, world_teardown);
	g_test_add("/jobs/item-reward", World, NULL, world_setup, test_item_reward, world_teardown);
	g_test_add("/jobs/deliver", World, NULL, world_setup, test_deliver, world_teardown);
	g_test_add("/jobs/full-pockets", World, NULL, world_setup, test_full_pockets, world_teardown);
	g_test_add("/jobs/approval", World, NULL, world_setup, test_approval, world_teardown);
	g_test_add("/jobs/time", World, NULL, world_setup, test_time, world_teardown);
	g_test_add("/jobs/owed", World, NULL, world_setup, test_owed, world_teardown);
	g_test_add("/jobs/restart", World, NULL, world_setup, test_restart, world_teardown);
	g_test_add("/jobs/abuse", World, NULL, world_setup, test_abuse, world_teardown);
	g_test_add("/jobs/damaged", World, NULL, world_setup, test_damaged, world_teardown);
	g_test_add("/jobs/absent", World, NULL, world_setup, test_absent, world_teardown);
	g_test_add("/jobs/crash", World, NULL, world_setup, test_crash, world_teardown);
	g_test_add("/jobs/unknown", World, NULL, world_setup, test_unknown, world_teardown);
	return g_test_run();
}

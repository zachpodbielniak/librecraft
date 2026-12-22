/* test-pad.c - gamepads (0.51): pads of every family found, their buttons
 * bound to the game's actions by role (positionally, whatever each
 * family calls them), their names, the sticks and their dead zone,
 * rebinding, the hotbar bumpers and the menu button, the Steam Deck and
 * Steam Frame presets; driven by libregnum's mock input.  Valve's pads
 * read from the kernel (0.53): a fake sysfs tree and event nodes (plain
 * files of struct input_event) for the 2026 and 2015 Steam Controllers;
 * their grips, quick access, family and glyphs, the right trackpad and
 * the gyro turning the view, the ratchet, the connect toast's hints
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"

#include <math.h>
#include <string.h>
#include <glib/gstdio.h>
#include <linux/input.h>

/* a pad from @vendor:@product on a mock, bound by the defaults (or @config) */
static CraftPad *
pad_of(
	LrgInputMock *mock,
	guint16       vendor,
	guint16       product,
	const gchar  *name,
	CraftConfig  *config
){
	g_autoptr(CraftConfig) defaults = NULL;
	CraftPad *pad;

	if (config == NULL)
		config = defaults = craft_config_new();
	lrg_input_mock_set_gamepad_available(mock, 0, TRUE);
	lrg_input_mock_set_gamepad_name(mock, 0, name);
	lrg_input_mock_set_gamepad_ids(mock, 0, vendor, product);
	pad = craft_pad_new(LRG_INPUT(g_object_ref(mock)), config);
	g_assert_true(craft_pad_poll(pad));
	g_assert_true(craft_pad_connected(pad));
	return pad;
}

static void
press(
	LrgInputMock     *mock,
	GrlGamepadButton  button
){
	lrg_input_mock_set_gamepad_button_state(mock, 0, button, LRG_KEY_STATE_PRESSED);
}

static void
release(
	LrgInputMock     *mock,
	GrlGamepadButton  button
){
	lrg_input_mock_set_gamepad_button_state(mock, 0, button, LRG_KEY_STATE_UP);
}

/* no pad: nothing is down, nothing is named */
static void
test_none(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	g_autoptr(CraftConfig) config = craft_config_new();
	CraftPad *pad = craft_pad_new(LRG_INPUT(g_object_ref(mock)), config);
	gdouble x;
	gdouble y;

	craft_pad_poll(pad);
	g_assert_false(craft_pad_connected(pad));
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_JUMP));
	g_assert_null(craft_pad_glyph(pad, CRAFT_KEY_JUMP));
	craft_pad_stick(pad, FALSE, &x, &y);
	g_assert_cmpfloat(x, ==, 0.0);
	g_assert_null(craft_pad_describe(pad));
	/* NULL is no pad (the client without one) */
	g_assert_false(craft_pad_down(NULL, CRAFT_KEY_JUMP));
	craft_pad_free(pad);
}

/* an Xbox Series pad: A jumps, the triggers attack and use, by their Xbox names */
static void
test_xbox(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad = pad_of(mock, 0x045e, 0x0b13, "Xbox Wireless Controller", NULL);
	g_autofree gchar *said = NULL;

	g_assert_cmpint(craft_pad_family(pad), ==, LRG_CONTROLLER_FAMILY_XBOX_SERIES);
	g_assert_cmpstr(craft_pad_glyph(pad, CRAFT_KEY_JUMP), ==, "A");
	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_JUMP));
	g_assert_true(craft_pad_pressed(pad, CRAFT_KEY_JUMP));
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_SNEAK));
	release(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_JUMP));
	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_2);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_ATTACK));
	said = craft_pad_describe(pad);
	g_assert_nonnull(strstr(said, "A jump"));
	craft_pad_free(pad);
}

/* a DualSense: the same buttons, called Cross and so on */
static void
test_dualsense(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad = pad_of(mock, 0x054c, 0x0ce6, "DualSense Wireless Controller", NULL);

	g_assert_cmpint(craft_pad_family(pad), ==, LRG_CONTROLLER_FAMILY_DUALSENSE);
	g_assert_cmpstr(craft_pad_glyph(pad, CRAFT_KEY_JUMP), !=, "A");
	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_JUMP));
	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_UP);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_INVENTORY));
	craft_pad_free(pad);
}

/* a Switch Pro controller: positions stay positions (its bottom button jumps,
 * which Nintendo calls B) */
static void
test_switch(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad = pad_of(mock, 0x057e, 0x2009, "Pro Controller", NULL);

	g_assert_cmpint(craft_pad_family(pad), ==, LRG_CONTROLLER_FAMILY_SWITCH_PRO);
	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_JUMP));
	g_assert_cmpstr(craft_pad_glyph(pad, CRAFT_KEY_JUMP), ==, "B");
	craft_pad_free(pad);
}

/* the sticks: walking past half way is the keys, the dead zone is nothing */
static void
test_sticks(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad = pad_of(mock, 0x045e, 0x0b13, "Xbox Wireless Controller", NULL);
	gdouble x;
	gdouble y;

	lrg_input_mock_set_gamepad_axis(mock, 0, GRL_GAMEPAD_AXIS_LEFT_Y, -1.0f);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_FORWARD));
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_BACK));
	craft_pad_stick(pad, FALSE, &x, &y);
	g_assert_cmpfloat_with_epsilon(y, -1.0, 1e-6);
	lrg_input_mock_set_gamepad_axis(mock, 0, GRL_GAMEPAD_AXIS_LEFT_Y, 0.1f);
	craft_pad_stick(pad, FALSE, &x, &y);
	g_assert_cmpfloat(y, ==, 0.0);
	lrg_input_mock_set_gamepad_axis(mock, 0, GRL_GAMEPAD_AXIS_RIGHT_X, 0.575f);
	craft_pad_stick(pad, TRUE, &x, &y);
	g_assert_cmpfloat_with_epsilon(x, 0.5, 1e-3);
	craft_pad_free(pad);
}

/* rebinding, the bumpers and the menu button */
static void
test_rebind(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	g_autoptr(CraftConfig) config = craft_config_new();
	CraftPad *pad;

	g_assert_true(craft_config_set_string(config, "client.controls.pad.sneak", "dpad-down", NULL));
	pad = pad_of(mock, 0x045e, 0x0b13, "Xbox Wireless Controller", config);
	press(mock, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_SNEAK));
	release(mock, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	craft_pad_set_role(pad, CRAFT_KEY_SNEAK, "");
	press(mock, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_SNEAK));
	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_1);
	g_assert_cmpint(craft_pad_hotbar(pad), ==, 1);
	release(mock, GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_1);
	press(mock, GRL_GAMEPAD_BUTTON_LEFT_TRIGGER_1);
	g_assert_cmpint(craft_pad_hotbar(pad), ==, -1);
	press(mock, GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT);
	g_assert_true(craft_pad_menu_pressed(pad));
	craft_pad_free(pad);
}

/* the Steam Deck's and Steam Frame's own controls (through Steam Input an Xbox pad) are labelled as theirs */
static void
test_deck_frame(void)
{
	const gchar *const presets[] = { "deck", "frame" };
	const LrgControllerFamily families[] = { LRG_CONTROLLER_FAMILY_STEAM_DECK, LRG_CONTROLLER_FAMILY_STEAM_FRAME };
	guint i;

	for (i = 0; i < 2; i++)
	{
		g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
		g_autoptr(CraftConfig) config = craft_config_new();
		CraftPad *pad;
		g_autofree gchar *said = NULL;

		g_assert_true(craft_config_set_string(config, "client.controls.pad.preset", presets[i], NULL));
		pad = pad_of(mock, 0x28de, 0x11ff, "Steam Virtual Gamepad", config);
		g_assert_cmpint(craft_pad_family(pad), ==, families[i]);
		g_assert_nonnull(craft_pad_glyph(pad, CRAFT_KEY_JUMP));
		press(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
		g_assert_true(craft_pad_down(pad, CRAFT_KEY_JUMP));
		said = craft_pad_describe(pad);
		g_assert_nonnull(strstr(said, lrg_controller_family_get_display_name(families[i])));
		craft_pad_free(pad);
	}
}

/* a pad going away: nothing held any more */
static void
test_unplug(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad = pad_of(mock, 0x045e, 0x0b13, "Xbox Wireless Controller", NULL);

	press(mock, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_JUMP));
	lrg_input_mock_set_gamepad_available(mock, 0, FALSE);
	g_assert_true(craft_pad_poll(pad));
	g_assert_false(craft_pad_connected(pad));
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_JUMP));
	craft_pad_free(pad);
}

/* ── Valve's pads from the kernel (0.53) ──────────────────────────── */

typedef struct
{
	gchar *root;
	gchar *sysfs;
	gchar *dev;
} Tree;

static void
tree_init(
	Tree *t
){
	t->root = g_dir_make_tmp("craft-pad-XXXXXX", NULL);
	g_assert_nonnull(t->root);
	t->sysfs = g_build_filename(t->root, "sys", NULL);
	t->dev = g_build_filename(t->root, "dev", NULL);
	g_assert_cmpint(g_mkdir_with_parents(t->sysfs, 0755), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(t->dev, 0755), ==, 0);
}

/* removes what the test made */
static void
remove_tree(
	const gchar *path
){
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *entry;

	while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, entry, NULL);

		if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
			remove_tree(child);
		else
			g_unlink(child);
	}
	g_rmdir(path);
}

static void
tree_clear(
	Tree *t
){
	remove_tree(t->root);
	g_free(t->root);
	g_free(t->sysfs);
	g_free(t->dev);
}

static void
put(
	const gchar *dir,
	const gchar *file,
	const gchar *text
){
	g_autofree gchar *path = g_build_filename(dir, file, NULL);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* class/input/@entry (name, phys, ids, properties) with an @event child and its dev node */
static void
add_device(
	Tree        *t,
	const gchar *entry,
	const gchar *event,
	const gchar *name,
	const gchar *product,
	gboolean     sensors
){
	g_autofree gchar *dir = g_build_filename(t->sysfs, "class", "input", entry, NULL);
	g_autofree gchar *ids = g_build_filename(dir, "id", NULL);
	g_autofree gchar *ev = g_build_filename(dir, event, NULL);
	g_autofree gchar *line = g_strdup_printf("%s\n", name);
	g_autofree gchar *prod = g_strdup_printf("%s\n", product);

	g_assert_cmpint(g_mkdir_with_parents(ids, 0755), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(ev, 0755), ==, 0);
	put(dir, "name", line);
	put(dir, "phys", "usb-0000:00:14.0-2/input2\n");
	put(dir, "properties", sensors ? "40\n" : "0\n");
	put(ids, "vendor", "28de\n");
	put(ids, "product", prod);
	put(t->dev, event, "");
}

/* one input event appended to dev/@event */
static void
emit(
	Tree        *t,
	const gchar *event,
	guint16      type,
	guint16      code,
	gint32       value
){
	g_autofree gchar *path = g_build_filename(t->dev, event, NULL);
	struct input_event ev;
	FILE *f;

	memset(&ev, 0, sizeof(ev));
	ev.type = type;
	ev.code = code;
	ev.value = value;
	f = fopen(path, "ab");
	g_assert_nonnull(f);
	g_assert_cmpuint(fwrite(&ev, sizeof(ev), 1, f), ==, 1);
	fclose(f);
}

static void
key(
	Tree        *t,
	guint16      code,
	gint32       value
){
	emit(t, "event20", EV_KEY, code, value);
	emit(t, "event20", EV_SYN, SYN_REPORT, 0);
}

/* a pad over the steam source (in front of an empty mock, as the game merges it) */
static CraftPad *
steam_pad_of(
	Tree        *t,
	CraftConfig *config
){
	g_autoptr(LrgInputMerge) merge = lrg_input_merge_new();
	g_autoptr(LrgInput) steam = lrg_input_steam_controller_new_with_roots(t->sysfs, t->dev);
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad;

	lrg_input_steam_controller_set_rescan_interval(LRG_INPUT_STEAM_CONTROLLER(steam), 0.0);
	g_assert_cmpint(lrg_input_steam_controller_rescan(LRG_INPUT_STEAM_CONTROLLER(steam)), ==, 1);
	lrg_input_merge_add(merge, steam);
	lrg_input_merge_add(merge, LRG_INPUT(mock));
	pad = craft_pad_new(LRG_INPUT(g_steal_pointer(&merge)), config);
	craft_pad_set_steam(pad, LRG_INPUT_STEAM_CONTROLLER(steam));
	g_assert_true(craft_pad_poll(pad));
	g_assert_true(craft_pad_connected(pad));
	return pad;
}

/* the 2026 pad: its own family; A jumps; the L4 grip picks a block, quick access opens
 * the recipe book; glyphs as the pad prints them; the toast says the gyro works */
static void
test_steam_2026(void)
{
	Tree t;
	g_autoptr(CraftConfig) config = craft_config_new();
	CraftPad *pad;
	g_autofree gchar *toast = NULL;

	tree_init(&t);
	add_device(&t, "input20", "event20", "Steam Controller", "1302", FALSE);
	add_device(&t, "input21", "event21", "Steam Controller Motion Sensors", "1302", TRUE);
	pad = steam_pad_of(&t, config);
	g_assert_cmpint(craft_pad_family(pad), ==, LRG_CONTROLLER_FAMILY_STEAM_CONTROLLER_2026);
	g_assert_true(craft_pad_has_gyro(pad));
	toast = craft_pad_describe(pad);
	g_test_message("%s", toast);
	g_assert_nonnull(strstr(toast, "gyro aims"));
	g_assert_nonnull(strstr(toast, "hold its menu button"));

	/* A, through the evdev source's standard buttons */
	key(&t, BTN_A, 1);
	craft_pad_poll(pad);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_JUMP));
	key(&t, BTN_A, 0);
	craft_pad_poll(pad);
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_JUMP));

	/* the upper left grip (L4): pick block */
	g_assert_cmpstr(craft_pad_glyph(pad, CRAFT_KEY_PICK_BLOCK), ==,
	                lrg_controller_get_glyph(LRG_CONTROLLER_FAMILY_STEAM_CONTROLLER_2026, LRG_CONTROLLER_CONTROL_BACK_LEFT_UPPER));
	g_assert_nonnull(craft_pad_glyph(pad, CRAFT_KEY_PICK_BLOCK));
	key(&t, BTN_GRIPL, 1);
	craft_pad_poll(pad);
	g_assert_true(craft_pad_pressed(pad, CRAFT_KEY_PICK_BLOCK));
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_PICK_BLOCK));
	key(&t, BTN_GRIPL, 0);
	craft_pad_poll(pad);
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_PICK_BLOCK));

	/* quick access: the recipe book (its d-pad binding still works too) */
	key(&t, BTN_BASE, 1);
	craft_pad_poll(pad);
	g_assert_true(craft_pad_pressed(pad, CRAFT_KEY_RECIPE_BOOK));
	key(&t, BTN_BASE, 0);
	craft_pad_poll(pad);
	g_assert_false(craft_pad_pressed(pad, CRAFT_KEY_RECIPE_BOOK));

	/* any action may go on a lower grip */
	craft_pad_set_role(pad, CRAFT_KEY_RELOAD, "back-right-lower");
	key(&t, BTN_GRIPR2, 1);
	craft_pad_poll(pad);
	g_assert_true(craft_pad_pressed(pad, CRAFT_KEY_RELOAD));

	/* rumble through the pad's node: a plain file here, so it fails quietly */
	craft_pad_rumble(pad, 1.0, 0.5, 100);
	craft_pad_free(pad);
	tree_clear(&t);
}

/* the right trackpad turns the view like a mouse; the gyro too, and the ratchet holds it */
static void
test_steam_look(void)
{
	Tree t;
	g_autoptr(CraftConfig) config = craft_config_new();
	CraftPad *pad;
	gdouble yaw;
	gdouble pitch;
	guint i;

	tree_init(&t);
	add_device(&t, "input20", "event20", "Steam Controller", "1302", FALSE);
	add_device(&t, "input21", "event21", "Steam Controller Motion Sensors", "1302", TRUE);
	pad = steam_pad_of(&t, config);

	/* 1. a thumb on the right trackpad, then sliding right and up */
	emit(&t, "event20", EV_ABS, ABS_HAT1X, 2000);
	emit(&t, "event20", EV_ABS, ABS_HAT1Y, 2000);
	emit(&t, "event20", EV_SYN, SYN_REPORT, 0);
	craft_pad_poll(pad);
	craft_pad_look(pad, &yaw, &pitch);
	g_assert_cmpfloat(yaw, ==, 0.0);   /* the first touch only sets where the thumb is */
	emit(&t, "event20", EV_ABS, ABS_HAT1X, 12000);
	emit(&t, "event20", EV_ABS, ABS_HAT1Y, -6000);
	emit(&t, "event20", EV_SYN, SYN_REPORT, 0);
	craft_pad_poll(pad);
	craft_pad_look(pad, &yaw, &pitch);
	g_test_message("trackpad: yaw %.2f pitch %.2f", yaw, pitch);
	g_assert_cmpfloat(yaw, >, 1.0);
	g_assert_cmpfloat(pitch, >, 0.5);
	/* taking it clears it */
	craft_pad_look(pad, &yaw, &pitch);
	g_assert_cmpfloat(yaw, ==, 0.0);
	/* the thumb lifts: no jump when it lands again elsewhere */
	emit(&t, "event20", EV_ABS, ABS_HAT1X, 0);
	emit(&t, "event20", EV_ABS, ABS_HAT1Y, 0);
	emit(&t, "event20", EV_SYN, SYN_REPORT, 0);
	craft_pad_poll(pad);
	emit(&t, "event20", EV_ABS, ABS_HAT1X, -20000);
	emit(&t, "event20", EV_ABS, ABS_HAT1Y, 9000);
	emit(&t, "event20", EV_SYN, SYN_REPORT, 0);
	craft_pad_poll(pad);
	craft_pad_look(pad, &yaw, &pitch);
	g_assert_cmpfloat(fabs(yaw), <, 1e-9);
	emit(&t, "event20", EV_ABS, ABS_HAT1X, 0);
	emit(&t, "event20", EV_ABS, ABS_HAT1Y, 0);
	emit(&t, "event20", EV_SYN, SYN_REPORT, 0);
	craft_pad_poll(pad);

	/* 2. the gyro: the pad held flat, turning about its own Z at 90 degrees a second */
	for (i = 0; i < 10; i++)
	{
		emit(&t, "event21", EV_MSC, MSC_TIMESTAMP, (gint32)(i * 10000));
		emit(&t, "event21", EV_ABS, ABS_RZ, 16 * 90);
		emit(&t, "event21", EV_ABS, ABS_Z, 16384);
		emit(&t, "event21", EV_SYN, SYN_REPORT, 0);
		craft_pad_poll(pad);
	}
	craft_pad_look(pad, &yaw, &pitch);
	g_test_message("gyro: yaw %.2f pitch %.2f", yaw, pitch);
	/* 0.09 s at 90 degrees a second, times the sensitivity of 2 (less the dead band) */
	g_assert_cmpfloat(fabs(yaw), >, 10.0);
	g_assert_cmpfloat(fabs(yaw), <, 20.0);

	/* 3. the ratchet (R4) held: the pad turns, the view does not */
	key(&t, BTN_GRIPR, 1);
	for (i = 10; i < 20; i++)
	{
		emit(&t, "event21", EV_MSC, MSC_TIMESTAMP, (gint32)(i * 10000));
		emit(&t, "event21", EV_ABS, ABS_RZ, 16 * 90);
		emit(&t, "event21", EV_SYN, SYN_REPORT, 0);
		craft_pad_poll(pad);
	}
	craft_pad_look(pad, &yaw, &pitch);
	g_assert_cmpfloat(fabs(yaw), <, 1e-6);
	craft_pad_free(pad);

	/* 4. gyro off: still nothing */
	craft_config_set_string(config, "client.controls.pad.gyro", "off", NULL);
	pad = steam_pad_of(&t, config);
	for (i = 20; i < 30; i++)
	{
		emit(&t, "event21", EV_MSC, MSC_TIMESTAMP, (gint32)(i * 10000));
		emit(&t, "event21", EV_ABS, ABS_RZ, 16 * 90);
		emit(&t, "event21", EV_SYN, SYN_REPORT, 0);
		craft_pad_poll(pad);
	}
	craft_pad_look(pad, &yaw, &pitch);
	g_assert_cmpfloat(fabs(yaw), <, 1e-6);
	craft_pad_free(pad);
	tree_clear(&t);
}

/* the 2015 pad: its own family, upper grips only, no gyro claimed, no lizard-mode hint */
static void
test_steam_2015(void)
{
	Tree t;
	g_autoptr(CraftConfig) config = craft_config_new();
	CraftPad *pad;
	g_autofree gchar *toast = NULL;

	tree_init(&t);
	add_device(&t, "input20", "event20", "Wireless Steam Controller", "1142", FALSE);
	pad = steam_pad_of(&t, config);
	g_assert_cmpint(craft_pad_family(pad), ==, LRG_CONTROLLER_FAMILY_STEAM_CONTROLLER);
	g_assert_false(craft_pad_has_gyro(pad));
	toast = craft_pad_describe(pad);
	g_test_message("%s", toast);
	g_assert_null(strstr(toast, "gyro"));
	g_assert_null(strstr(toast, "menu button"));
	/* the quick access button is not on it: no second way to the book */
	craft_pad_set_role(pad, CRAFT_KEY_RELOAD, "quick-access");
	g_assert_null(craft_pad_glyph(pad, CRAFT_KEY_RELOAD));
	/* its grips are */
	key(&t, BTN_GRIPL, 1);
	craft_pad_poll(pad);
	g_assert_true(craft_pad_down(pad, CRAFT_KEY_PICK_BLOCK));
	craft_pad_free(pad);
	tree_clear(&t);
}

/* grips and pads on a pad that has none (an Xbox one, from the mock): unbound */
static void
test_steam_roles_elsewhere(void)
{
	g_autoptr(LrgInputMock) mock = lrg_input_mock_new();
	CraftPad *pad = pad_of(mock, 0x045e, 0x0b12, "Xbox Wireless Controller", NULL);

	g_assert_null(craft_pad_glyph(pad, CRAFT_KEY_PICK_BLOCK));
	g_assert_false(craft_pad_down(pad, CRAFT_KEY_PICK_BLOCK));
	g_assert_false(craft_pad_has_gyro(pad));
	{
		gdouble yaw;
		gdouble pitch;

		craft_pad_look(pad, &yaw, &pitch);
		g_assert_cmpfloat(yaw, ==, 0.0);
	}
	craft_pad_free(pad);
	/* no pad at all is no crash */
	g_assert_false(craft_pad_poll(NULL));
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/pad/none", test_none);
	g_test_add_func("/pad/xbox", test_xbox);
	g_test_add_func("/pad/dualsense", test_dualsense);
	g_test_add_func("/pad/switch", test_switch);
	g_test_add_func("/pad/sticks", test_sticks);
	g_test_add_func("/pad/rebind", test_rebind);
	g_test_add_func("/pad/deck-frame", test_deck_frame);
	g_test_add_func("/pad/unplug", test_unplug);
	g_test_add_func("/pad/steam-2026", test_steam_2026);
	g_test_add_func("/pad/steam-look", test_steam_look);
	g_test_add_func("/pad/steam-2015", test_steam_2015);
	g_test_add_func("/pad/steam-roles-elsewhere", test_steam_roles_elsewhere);
	return g_test_run();
}

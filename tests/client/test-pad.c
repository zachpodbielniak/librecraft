/* test-pad.c - gamepads (0.51): pads of every family found, their buttons
 * bound to the game's actions by role (positionally, whatever each
 * family calls them), their names, the sticks and their dead zone,
 * rebinding, the hotbar bumpers and the menu button, the Steam Deck and
 * Steam Frame presets; driven by libregnum's mock input
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"

#include <string.h>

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
	return g_test_run();
}

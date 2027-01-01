/* test-ui.c - the menus' input layer (0.70): a gamepad standing in for the
 * mouse and the keyboard.  The d-pad finding the nearest target, repeating
 * and scrolling a list; the stick's pointer; clicks, right clicks, quick
 * moves, Escape, the wheel and tabs; the first press only showing the
 * pointer; buttons kept from the game while a window is open and until
 * they are let go; the on-screen keyboard; capturing a button for a
 * binding.  Driven by libregnum's mock input, without a window.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft.h>
#include <librecraft-client.h>
#include "client/craft-client-private.h"

#define W (1280)
#define H (720)
#define DT (1.0 / 60.0)

typedef struct
{
	LrgInputMock *mock;
	CraftPad     *pad;
	Rectangle     r[16];   /* what the screen under test draws */
	Rectangle     clip;
	guint         n;
} Fixture;

static void
set_up(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftConfig) config = craft_config_new();

	(void)data;
	craft_ui_reset();
	f->mock = lrg_input_mock_new();
	lrg_input_mock_set_gamepad_available(f->mock, 0, TRUE);
	lrg_input_mock_set_gamepad_name(f->mock, 0, "Xbox Series X Controller");
	lrg_input_mock_set_gamepad_ids(f->mock, 0, 0x045e, 0x0b12);
	f->pad = craft_pad_new(LRG_INPUT(g_object_ref(f->mock)), config);
	craft_pad_poll(f->pad);
	f->n = 0;
}

static void
tear_down(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	craft_ui_reset();
	craft_pad_free(f->pad);
	g_object_unref(f->mock);
}

/* one frame: the input read, then the screen drawn */
static void
frame(
	Fixture  *f,
	gboolean  open
){
	guint i;

	craft_pad_poll(f->pad);
	craft_ui_begin(f->pad, open, W, H, DT);
	for (i = 0; open && i < f->n; i++)
		craft_ui_target_in(f->r[i], f->clip);
}

static void
hold(
	Fixture          *f,
	GrlGamepadButton  b,
	gboolean          down
){
	lrg_input_mock_set_gamepad_button_state(f->mock, 0, b, down ? LRG_KEY_STATE_DOWN : LRG_KEY_STATE_UP);
}

/* presses @b, runs the frame it goes down in, and lets go of it (the
 * edge is still that frame's until the next one begins) */
static void
tap(
	Fixture          *f,
	GrlGamepadButton  b
){
	hold(f, b, FALSE);
	frame(f, TRUE);
	hold(f, b, TRUE);
	frame(f, TRUE);
	hold(f, b, FALSE);
}

static guint
on(
	Fixture *f
){
	guint i;

	for (i = 0; i < f->n; i++)
		if (CheckCollisionPointRec(craft_ui_mouse(), f->r[i]))
			return i;
	return G_MAXUINT;
}

/* a three by three board of buttons, the pointer brought up on the first */
static void
open_board(
	Fixture *f
){
	guint i;

	for (i = 0; i < 9; i++)
		f->r[i] = (Rectangle){ 100.0f + (i % 3) * 120, 100.0f + (i / 3) * 60, 100, 40 };
	f->n = 9;
	frame(f, FALSE);
	frame(f, TRUE);
	frame(f, TRUE);
	g_assert_false(craft_ui_pad_mode());
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_true(craft_ui_pad_mode());
	g_assert_cmpuint(on(f), ==, 0);
}

static void
test_dpad(
	Fixture       *f,
	gconstpointer  data
){
	guint i;

	(void)data;
	open_board(f);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	g_assert_cmpuint(on(f), ==, 1);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_cmpuint(on(f), ==, 4);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_LEFT);
	g_assert_cmpuint(on(f), ==, 3);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP);
	g_assert_cmpuint(on(f), ==, 0);
	/* nothing further that way: it stays */
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP);
	g_assert_cmpuint(on(f), ==, 0);
	/* held, it waits and then repeats to the end */
	frame(f, TRUE);
	hold(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT, TRUE);
	for (i = 0; i < 12; i++)
		frame(f, TRUE);
	g_assert_cmpuint(on(f), ==, 1);
	for (i = 0; i < 30; i++)
		frame(f, TRUE);
	g_assert_cmpuint(on(f), ==, 2);
}

/* a wide button under a row of narrow ones, as in the menus: down and up
 * reach it and come back, from anywhere on the row */
static void
test_uneven(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	f->r[0] = (Rectangle){ 100, 100, 300, 40 };
	f->r[1] = (Rectangle){ 100, 150, 90, 40 };
	f->r[2] = (Rectangle){ 205, 150, 90, 40 };
	f->r[3] = (Rectangle){ 310, 150, 90, 40 };
	f->r[4] = (Rectangle){ 900, 125, 60, 40 };
	f->n = 5;
	frame(f, FALSE);
	frame(f, TRUE);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_cmpuint(on(f), ==, 0);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_cmpuint(on(f), ==, 2);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	g_assert_cmpuint(on(f), ==, 3);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP);
	g_assert_cmpuint(on(f), ==, 0);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	g_assert_cmpuint(on(f), ==, 4);
}

/* a target below the visible part of a list asks the list to scroll */
static void
test_scroll(
	Fixture       *f,
	gconstpointer  data
){
	gfloat s;

	(void)data;
	f->clip = (Rectangle){ 100, 100, 300, 100 };
	f->r[0] = (Rectangle){ 100, 100, 300, 40 };
	f->r[1] = (Rectangle){ 100, 150, 300, 40 };
	f->r[2] = (Rectangle){ 100, 200, 300, 40 };
	f->n = 3;
	frame(f, FALSE);
	frame(f, TRUE);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	g_assert_cmpfloat(craft_ui_take_scroll(), ==, 0.0f);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_DOWN);
	s = craft_ui_take_scroll();
	g_assert_cmpfloat(s, ==, 40.0f);
	/* asked for once */
	g_assert_cmpfloat(craft_ui_take_scroll(), ==, 0.0f);
	/* the pointer is where the row is once the list has scrolled */
	f->r[2].y -= s;
	g_assert_true(CheckCollisionPointRec(craft_ui_mouse(), f->r[2]));
	g_assert_true(CheckCollisionPointRec(craft_ui_mouse(), f->clip));
}

static void
test_buttons(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	open_board(f);
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	g_assert_true(craft_ui_down(MOUSE_BUTTON_LEFT));
	g_assert_false(craft_ui_shift());
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_RIGHT));
	/* once a press */
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
	frame(f, TRUE);
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	g_assert_true(craft_ui_down(MOUSE_BUTTON_LEFT));
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, FALSE);
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_LEFT);
	g_assert_true(craft_ui_pressed(MOUSE_BUTTON_RIGHT));
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_UP);
	g_assert_true(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	g_assert_true(craft_ui_shift());
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT);
	g_assert_true(craft_ui_key_pressed(KEY_ESCAPE));
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_1);
	g_assert_cmpint(craft_ui_tab(), ==, 1);
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_TRIGGER_1);
	g_assert_cmpint(craft_ui_tab(), ==, -1);
	frame(f, TRUE);
	g_assert_cmpint(craft_ui_tab(), ==, 0);
	g_assert_false(craft_ui_key_pressed(KEY_ESCAPE));
	/* (0.119) the sticks pressed in: everything out of the box, and eat, drink
	 * or put on.  Neither is a click */
	tap(f, GRL_GAMEPAD_BUTTON_LEFT_THUMB);
	g_assert_true(craft_ui_nav_pressed(CRAFT_PAD_NAV_TAKE_ALL));
	g_assert_false(craft_ui_nav_pressed(CRAFT_PAD_NAV_USE));
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_THUMB);
	g_assert_true(craft_ui_nav_pressed(CRAFT_PAD_NAV_USE));
	g_assert_false(craft_ui_nav_pressed(CRAFT_PAD_NAV_TAKE_ALL));
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_RIGHT));
}

/* the first press after the mouse shows the pointer and clicks nothing;
 * Escape is Escape at once */
static void
test_first_press(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	f->r[0] = (Rectangle){ 100, 100, 100, 40 };
	f->n = 1;
	frame(f, FALSE);
	frame(f, TRUE);
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_ui_pad_mode());
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_true(craft_ui_pressed(MOUSE_BUTTON_LEFT));

	craft_ui_reset();
	frame(f, FALSE);
	frame(f, TRUE);
	tap(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT);
	g_assert_true(craft_ui_key_pressed(KEY_ESCAPE));
}

static void
test_sticks(
	Fixture       *f,
	gconstpointer  data
){
	Vector2 was;
	gint clicks = 0;
	guint i;

	(void)data;
	open_board(f);
	was = craft_ui_mouse();
	lrg_input_mock_set_gamepad_axis(f->mock, 0, GRL_GAMEPAD_AXIS_LEFT_X, 1.0f);
	frame(f, TRUE);
	g_assert_cmpfloat(craft_ui_mouse().x, >, was.x + 5.0f);
	g_assert_cmpfloat(craft_ui_mouse().y, ==, was.y);
	g_assert_cmpfloat(craft_ui_delta().x, >, 5.0f);
	/* it stops at the window's edge */
	for (i = 0; i < 300; i++)
		frame(f, TRUE);
	g_assert_cmpfloat(craft_ui_mouse().x, ==, W - 1);
	lrg_input_mock_set_gamepad_axis(f->mock, 0, GRL_GAMEPAD_AXIS_LEFT_X, 0.0f);
	/* the right stick down is the wheel down, a dozen clicks a second */
	lrg_input_mock_set_gamepad_axis(f->mock, 0, GRL_GAMEPAD_AXIS_RIGHT_Y, 1.0f);
	for (i = 0; i < 60; i++)
	{
		frame(f, TRUE);
		clicks += (gint)craft_ui_wheel();
	}
	g_assert_cmpint(clicks, <=, -9);
	g_assert_cmpint(clicks, >=, -13);
}

/* what opens a window is not a click in it; what closes one is not the
 * game's until it is let go */
static void
test_handover(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	f->r[0] = (Rectangle){ 100, 100, 100, 40 };
	f->n = 1;
	frame(f, FALSE);
	g_assert_false(craft_ui_takes_pad());
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_UP, TRUE);
	frame(f, FALSE);
	frame(f, TRUE);
	g_assert_true(craft_ui_takes_pad());
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	/* the pad opened it: the pointer is up already */
	g_assert_true(craft_ui_pad_mode());
	g_assert_cmpuint(on(f), ==, 0);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_UP, FALSE);
	frame(f, TRUE);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, TRUE);
	frame(f, TRUE);
	g_assert_true(craft_ui_key_pressed(KEY_ESCAPE));
	frame(f, FALSE);
	g_assert_true(craft_ui_takes_pad());
	g_assert_false(craft_ui_key_pressed(KEY_ESCAPE));
	frame(f, FALSE);
	g_assert_true(craft_ui_takes_pad());
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, FALSE);
	frame(f, FALSE);
	g_assert_false(craft_ui_takes_pad());
}

/* a frame with a text field that has the keyboard; collects what is typed */
static void
type_frame(
	Fixture *f,
	GString *text
){
	gint c;

	frame(f, TRUE);
	craft_ui_text(text->str, FALSE);
	while ((c = craft_ui_char()) > 0)
		g_string_append_unichar(text, (gunichar)c);
	if (craft_ui_key_pressed(KEY_BACKSPACE) && text->len > 0)
		g_string_truncate(text, text->len - 1);
}

static void
type_tap(
	Fixture          *f,
	GString          *text,
	GrlGamepadButton  b
){
	hold(f, b, TRUE);
	type_frame(f, text);
	hold(f, b, FALSE);
	type_frame(f, text);
}

static void
test_keyboard(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(GString) text = g_string_new(NULL);

	(void)data;
	open_board(f);
	type_frame(f, text);
	g_assert_cmpint(craft_ui_keyboard_height(), ==, 0);
	/* the view button opens it for the field that has the keyboard */
	type_tap(f, text, GRL_GAMEPAD_BUTTON_MIDDLE_LEFT);
	g_assert_cmpint(craft_ui_keyboard_height(), >, 100);
	g_assert_cmpint(craft_ui_keyboard_height(), <, H / 2);
	/* it starts on q */
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_cmpstr(text->str, ==, "qw");
	/* a click on a key is not a click on the screen under it */
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
	type_frame(f, text);
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, FALSE);
	type_frame(f, text);
	g_assert_cmpstr(text->str, ==, "qww");
	/* delete, space, one capital, then small again */
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_LEFT);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_UP);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_TRIGGER_1);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_cmpstr(text->str, ==, "qw Ww");
	/* the marks: row two, second key */
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_1);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_cmpstr(text->str, ==, "qw Ww@");
	/* the wide keys: from the number row up wraps to them; tab, then space */
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	type_tap(f, text, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN);
	g_assert_cmpstr(text->str, ==, "qw Ww@ ");
	/* past the wide space, the arrow keys */
	type_tap(f, text, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
	type_frame(f, text);
	g_assert_true(craft_ui_key_pressed(KEY_LEFT));
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, FALSE);
	type_frame(f, text);
	/* menu is Enter */
	hold(f, GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT, TRUE);
	type_frame(f, text);
	g_assert_true(craft_ui_key_pressed(KEY_ENTER));
	g_assert_false(craft_ui_key_pressed(KEY_ESCAPE));
	hold(f, GRL_GAMEPAD_BUTTON_MIDDLE_RIGHT, FALSE);
	type_frame(f, text);
	/* B closes the keyboard, not the screen; again, the screen */
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, TRUE);
	type_frame(f, text);
	g_assert_cmpint(craft_ui_keyboard_height(), ==, 0);
	g_assert_false(craft_ui_key_pressed(KEY_ESCAPE));
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, FALSE);
	type_frame(f, text);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, TRUE);
	type_frame(f, text);
	g_assert_true(craft_ui_key_pressed(KEY_ESCAPE));
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, FALSE);
	/* the field gone, so is the keyboard */
	type_frame(f, text);
	craft_ui_keyboard_show();
	type_frame(f, text);
	g_assert_cmpint(craft_ui_keyboard_height(), >, 0);
	frame(f, TRUE);
	frame(f, TRUE);
	g_assert_cmpint(craft_ui_keyboard_height(), ==, 0);
}

/* chat opens the keyboard by itself, but only when the pad opened chat */
static void
test_keyboard_auto(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	frame(f, FALSE);
	frame(f, TRUE);
	craft_ui_text("", TRUE);
	g_assert_cmpint(craft_ui_keyboard_height(), ==, 0);
	frame(f, FALSE);
	frame(f, FALSE);
	hold(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP, TRUE);
	frame(f, FALSE);
	craft_ui_text("", TRUE);
	frame(f, TRUE);
	craft_ui_text("", TRUE);
	g_assert_cmpint(craft_ui_keyboard_height(), >, 0);
}

/* rebinding: the button that asked is not the answer; the menu hears none */
static void
test_capture(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	open_board(f);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
	frame(f, TRUE);
	craft_pad_capture_begin(f->pad);
	craft_ui_set_capture(TRUE);
	frame(f, TRUE);
	g_assert_null(craft_pad_capture(f->pad));
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, FALSE);
	frame(f, TRUE);
	g_assert_null(craft_pad_capture(f->pad));
	hold(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT, TRUE);
	frame(f, TRUE);
	g_assert_cmpstr(craft_pad_capture(f->pad), ==, "dpad-right");
	g_assert_null(craft_pad_capture(f->pad));
	g_assert_cmpuint(on(f), ==, 0);
	hold(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT, FALSE);
	frame(f, TRUE);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_TRIGGER_2, TRUE);
	frame(f, TRUE);
	g_assert_cmpstr(craft_pad_capture(f->pad), ==, "trigger-right");
	/* and the same button can be asked for that it already is */
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
	frame(f, TRUE);
	g_assert_cmpstr(craft_pad_capture(f->pad), ==, "face-south");
}

/* labels follow the pad, else say the role; bindings load from the file */
static void
test_labels(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(GError) error = NULL;

	(void)data;
	g_assert_cmpstr(craft_pad_role_label(f->pad, "face-south"), ==, "A");
	g_assert_cmpstr(craft_pad_role_label(f->pad, "back-left-upper"), ==, "back-left-upper");
	g_assert_cmpstr(craft_pad_role_label(NULL, "face-south"), ==, "face-south");
	g_assert_cmpstr(craft_pad_role_label(f->pad, ""), ==, "-");
	g_assert_null(craft_pad_option(CRAFT_KEY_FORWARD));
	g_assert_cmpstr(craft_pad_option(CRAFT_KEY_JUMP), ==, "client.controls.pad.jump");
	craft_config_set_string(config, "client.controls.pad.jump", "dpad-up", &error);
	g_assert_no_error(error);
	craft_config_set_string(config, "client.controls.pad.chat", "", &error);
	g_assert_no_error(error);
	craft_pad_load_roles(f->pad, config);
	g_assert_cmpstr(craft_pad_get_role(f->pad, CRAFT_KEY_JUMP), ==, "dpad-up");
	hold(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_UP, TRUE);
	craft_pad_poll(f->pad);
	g_assert_true(craft_pad_down(f->pad, CRAFT_KEY_JUMP));
	g_assert_false(craft_pad_down(f->pad, CRAFT_KEY_CHAT));
}

/* unplugged with a menu open: the mouse has it again */
static void
test_unplug(
	Fixture       *f,
	gconstpointer  data
){
	(void)data;
	open_board(f);
	hold(f, GRL_GAMEPAD_BUTTON_RIGHT_FACE_DOWN, TRUE);
	lrg_input_mock_set_gamepad_available(f->mock, 0, FALSE);
	frame(f, TRUE);
	g_assert_false(craft_ui_pad_mode());
	g_assert_false(craft_ui_pressed(MOUSE_BUTTON_LEFT));
	/* and no pad at all is no trouble */
	craft_ui_begin(NULL, TRUE, W, H, DT);
	g_assert_false(craft_ui_pad_mode());
}

/* (0.71) a guide step's text says the player's own keys, or their pad's
 * buttons once the pad was used last */
static void
test_guide_text(
	Fixture       *f,
	gconstpointer  data
){
	g_autoptr(CraftConfig) config = craft_config_new();
	g_autoptr(CraftClient) client = NULL;
	g_autofree gchar *mouse = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *pad = NULL;

	(void)data;
	craft_config_set_string(config, "client.controls.keys.inventory", "TAB", NULL);
	client = craft_client_new(config);
	mouse = craft_client_guide_text(client, "Open {inventory}, {attack} a tree, {use} it");
	g_assert_cmpstr(mouse, ==, "Open Tab, left mouse a tree, right mouse it");
	/* a sentence begins with a capital, whatever key begins it (0.97) */
	{
		g_autofree gchar *begins = craft_client_guide_text(client, "{attack} it. {use} on it.");

		g_assert_cmpstr(begins, ==, "Left mouse it. Right mouse on it.");
	}
	/* what is not a key's name stays; an open brace is only a brace */
	other = craft_client_guide_text(client, "{nothing} {} { and {inventory");
	g_assert_cmpstr(other, ==, "{nothing} {} { and {inventory");
	/* the pad's own button */
	client->pad = g_steal_pointer(&f->pad);
	craft_ui_begin(client->pad, TRUE, W, H, DT);
	hold(f, GRL_GAMEPAD_BUTTON_LEFT_FACE_RIGHT, TRUE);
	craft_pad_poll(client->pad);
	craft_ui_begin(client->pad, TRUE, W, H, DT);
	g_assert_true(craft_ui_pad_mode());
	pad = craft_client_guide_text(client, "{inventory}");
	g_assert_cmpstr(pad, ==, craft_pad_role_label(client->pad, craft_pad_get_role(client->pad, CRAFT_KEY_INVENTORY)));
	g_assert_cmpstr(pad, !=, "Tab");
	f->pad = g_steal_pointer(&client->pad);
}

#define ADD(name, func) g_test_add("/ui/" name, Fixture, NULL, set_up, func, tear_down)

/* every creature can be aimed at (0.77: people, robots and half the farm
 * could not, so they could be neither used nor hit by hand) */
static void
test_creature_sizes(void)
{
	static const gchar *const kinds[] = {
		"zombie", "zombie_runner", "zombie_brute", "zombie_screamer", "zombie_crawler", "spider", "cow", "pig", "chicken", "sheep",
		"ash_wraith", "magma_brute", "scrap_golem", "sentinel", "cinder_crawler", "cinder_colossus", "robot", "human",
		"trader_fuel", "trader_merchant", "trader_deep"
	};
	gdouble hw;
	gdouble h;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		craft_client_creature_size(kinds[i], &hw, &h);
		if (hw <= 0.0 || h <= 0.0)
			g_error("%s has no hit box", kinds[i]);
	}
	craft_client_creature_size("item", &hw, &h);
	g_assert_cmpfloat(h, ==, 0.0);
	craft_client_creature_size(NULL, &hw, &h);
	g_assert_cmpfloat(h, ==, 0.0);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	ADD("dpad", test_dpad);
	ADD("uneven", test_uneven);
	ADD("scroll", test_scroll);
	ADD("buttons", test_buttons);
	ADD("first-press", test_first_press);
	ADD("sticks", test_sticks);
	ADD("handover", test_handover);
	ADD("keyboard", test_keyboard);
	ADD("keyboard-auto", test_keyboard_auto);
	ADD("capture", test_capture);
	ADD("labels", test_labels);
	ADD("unplug", test_unplug);
	ADD("guide-text", test_guide_text);
	g_test_add_func("/ui/creature-sizes", test_creature_sizes);
	return g_test_run();
}

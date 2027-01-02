/* craft-client-input.c - the keys, the mouse and the screen's words, for a hand that is not there
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The whole client asks raylib for its keys and its mouse and hands it its
 * text (craft-client-input.h puts these functions in front of raylib's).
 * librecraftctl, an agent or the brain (0.97) presses keys and moves the
 * pointer here, so what they do takes the very way a player's hand takes:
 * a key nobody can press, a window that cannot be clicked or a thing the
 * crosshair goes through fails for them as it does for a person.
 *
 * What is drawn is remembered for a frame: every line of text and every
 * slot, with its place.  That is how a controller reads the screen, and
 * how text that runs into other text is found.
 *
 * One window, one hand: the state is the process's.  Main thread only.
 */

#define CRAFT_CLIENT_INPUT_RAW
#include "craft-client-input.h"

#include <string.h>

typedef struct
{
	gint     code;      /* a raylib key, or CRAFT_INPUT_MOUSE_BASE + a button */
	gdouble  left;      /* seconds */
	gboolean fresh;     /* went down this frame */
	gboolean seen;      /* a frame has read it */
} Held;

typedef struct
{
	gboolean  controlled;
	GArray   *held;       /* Held */
	GArray   *typed;      /* gunichar, read this frame on */
	gboolean  pointed;    /* the pointer is the controller's */
	Vector2   at;
	Vector2   delta;
	gfloat    wheel;
	GArray   *texts;      /* CraftScreenText: this frame's */
	GArray   *slots;
	GArray   *last_texts; /* the last whole frame's */
	GArray   *last_slots;
} Input;

static Input in;

static void
text_clear(
	gpointer data
){
	g_free(((CraftScreenText *)data)->text);
}

static void
ensure(void)
{
	if (in.held != NULL)
		return;
	in.held = g_array_new(FALSE, FALSE, sizeof(Held));
	in.typed = g_array_new(FALSE, FALSE, sizeof(gunichar));
	in.texts = g_array_new(FALSE, FALSE, sizeof(CraftScreenText));
	in.last_texts = g_array_new(FALSE, FALSE, sizeof(CraftScreenText));
	g_array_set_clear_func(in.texts, text_clear);
	g_array_set_clear_func(in.last_texts, text_clear);
	in.slots = g_array_new(FALSE, FALSE, sizeof(CraftScreenSlot));
	in.last_slots = g_array_new(FALSE, FALSE, sizeof(CraftScreenSlot));
}

static Held *
find(
	gint code
){
	guint i;

	for (i = 0; in.held != NULL && i < in.held->len; i++)
		if (g_array_index(in.held, Held, i).code == code)
			return &g_array_index(in.held, Held, i);
	return NULL;
}

/* ── raylib's questions ──────────────────────────────────────────────── */

gboolean
craft_input_key_down(
	gint key
){
	return find(key) != NULL || IsKeyDown(key);
}

gboolean
craft_input_key_pressed(
	gint key
){
	const Held *h = find(key);

	return (h != NULL && h->fresh) || IsKeyPressed(key);
}

gboolean
craft_input_key_repeat(
	gint key
){
	return IsKeyPressedRepeat(key);
}

gint
craft_input_char(void)
{
	if (in.typed != NULL && in.typed->len > 0)
	{
		gunichar c = g_array_index(in.typed, gunichar, 0);

		g_array_remove_index(in.typed, 0);
		return (gint)c;
	}
	return GetCharPressed();
}

gboolean
craft_input_mouse_down(
	gint button
){
	return find(CRAFT_INPUT_MOUSE_BASE + button) != NULL || IsMouseButtonDown(button);
}

gboolean
craft_input_mouse_pressed(
	gint button
){
	const Held *h = find(CRAFT_INPUT_MOUSE_BASE + button);

	return (h != NULL && h->fresh) || IsMouseButtonPressed(button);
}

Vector2
craft_input_mouse(void)
{
	return in.pointed ? in.at : GetMousePosition();
}

Vector2
craft_input_mouse_delta(void)
{
	/* a controlled player looks where it is told: a hidden window's mouse says nonsense */
	return in.pointed ? in.delta : in.controlled ? (Vector2){ 0.0f, 0.0f } : GetMouseDelta();
}

gfloat
craft_input_wheel(void)
{
	return (in.wheel != 0.0f) ? in.wheel : GetMouseWheelMove();
}

void
craft_input_draw_text(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	Color        color
){
	/* (the shadow under a line is no second line) */
	if (in.controlled && text != NULL && *text != '\0' && !(color.r == 0 && color.g == 0 && color.b == 0))
	{
		CraftScreenText t = { g_strdup(text), x, y, MeasureText(text, size), size, color };

		ensure();
		g_array_append_val(in.texts, t);
	}
	DrawText(text, x, y, size, color);
}

/* ── the controller's hand ───────────────────────────────────────────── */

/**
 * craft_input_begin: (skip)
 * @dt: seconds since the last frame
 *
 * A new frame: keys held long enough go up, the screen's words are the last
 * frame's.  Before anything reads the input.
 */
void
craft_input_begin(
	gdouble dt
){
	guint i;
	GArray *swap;

	if (!in.controlled)
		return;
	ensure();
	for (i = 0; i < in.held->len;)
	{
		Held *h = &g_array_index(in.held, Held, i);

		/* at least one frame sees it go down, however slow the frames are */
		h->fresh = !h->seen;
		if (h->seen)
			h->left -= dt;
		if (h->seen && h->left <= 0.0)
			g_array_remove_index(in.held, i);
		else
		{
			h->seen = TRUE;
			i++;
		}
	}
	in.delta = (Vector2){ 0.0f, 0.0f };
	swap = in.last_texts;
	in.last_texts = in.texts;
	in.texts = swap;
	g_array_set_size(in.texts, 0);
	swap = in.last_slots;
	in.last_slots = in.slots;
	in.slots = swap;
	g_array_set_size(in.slots, 0);
}

void
craft_input_set_controlled(
	gboolean on
){
	in.controlled = on;
	if (on)
		ensure();
	else
		craft_input_reset();
}

gboolean
craft_input_controlled(void)
{
	return in.controlled;
}

void
craft_input_reset(void)
{
	g_clear_pointer(&in.held, g_array_unref);
	g_clear_pointer(&in.typed, g_array_unref);
	g_clear_pointer(&in.texts, g_array_unref);
	g_clear_pointer(&in.last_texts, g_array_unref);
	g_clear_pointer(&in.slots, g_array_unref);
	g_clear_pointer(&in.last_slots, g_array_unref);
	memset(&in, 0, sizeof(in));
}

/**
 * craft_input_hold: (skip)
 * @code: a raylib key, or %CRAFT_INPUT_MOUSE_BASE and a mouse button
 * @seconds: how long; 0 is a tap
 *
 * Holds it down.  Held already, it is only held longer: it does not go down
 * anew.
 */
void
craft_input_hold(
	gint    code,
	gdouble seconds
){
	Held *h;

	if (!in.controlled || code <= 0)
		return;
	ensure();
	h = find(code);
	if (h != NULL)
		h->left = MAX(h->left, seconds);
	else
	{
		Held n = { code, seconds, FALSE, FALSE };

		g_array_append_val(in.held, n);
	}
}

void
craft_input_release(
	gint code
){
	guint i;

	for (i = 0; in.held != NULL && i < in.held->len; i++)
		if (g_array_index(in.held, Held, i).code == code)
		{
			g_array_remove_index(in.held, i);
			return;
		}
}

void
craft_input_release_all(void)
{
	if (in.held != NULL)
		g_array_set_size(in.held, 0);
}

void
craft_input_point(
	gfloat x,
	gfloat y
){
	in.delta = (Vector2){ x - in.at.x, y - in.at.y };
	in.at = (Vector2){ x, y };
	in.pointed = in.controlled;
}

/* for the next frame's readers; craft-control.c clears it after one */
void
craft_input_turn_wheel(
	gfloat by
){
	in.wheel = by;
}

void
craft_input_type(
	const gchar *text
){
	if (!in.controlled)
		return;
	ensure();
	for (; text != NULL && *text != '\0'; text = g_utf8_next_char(text))
	{
		gunichar c = g_utf8_get_char(text);

		g_array_append_val(in.typed, c);
	}
}

/* ── the screen ──────────────────────────────────────────────────────── */

void
craft_input_note_slot(
	guint16 item,
	guint16 count,
	gint    x,
	gint    y,
	gint    size,
	gint    box
){
	CraftScreenSlot s = { item, count, x, y, size, box };

	if (!in.controlled)
		return;
	ensure();
	g_array_append_val(in.slots, s);
}

const GArray *
craft_input_texts(void)
{
	return in.last_texts;
}

const GArray *
craft_input_slots(void)
{
	return in.last_slots;
}

/* where the last frame drew slot @box of the open window, NULL when it did not.
 * (0.135) They were taken for the first ones drawn, and with the grid inventory
 * they are the last: what a furnace had made was left in it, every time */
const CraftScreenSlot *
craft_input_box_slot(
	gint box
){
	guint i;

	for (i = 0; box >= 0 && in.last_slots != NULL && i < in.last_slots->len; i++)
		if (g_array_index(in.last_slots, CraftScreenSlot, i).box == box)
			return &g_array_index(in.last_slots, CraftScreenSlot, i);
	return NULL;
}

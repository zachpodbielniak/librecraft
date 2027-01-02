/* craft-client-input.h - the keys, the mouse and the screen's words, for a hand that is not there
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef CRAFT_CLIENT_INPUT_H
#define CRAFT_CLIENT_INPUT_H

#include <glib-object.h>
/* before raylib.h: in gnu89 it would make a bool of its own, an int, and read
 * three bytes of nothing with every answer of the library's (0.97) */
#include <stdbool.h>
#include <raylib.h>

G_BEGIN_DECLS

/*
 * CraftScreenText:
 *
 * A line of text the last frame drew (0.97).
 */
typedef struct
{
	gchar *text;
	gint   x;
	gint   y;
	gint   w;
	gint   size;
	Color  color;
} CraftScreenText;

/* a slot the last frame drew */
typedef struct
{
	guint16 item;
	guint16 count;
	gint    x;
	gint    y;
	gint    size;
	gint    box;      /* which slot of the open window it is (0.135), -1: one's own */
} CraftScreenSlot;

/* what raylib's functions answer, and what a controller holds besides */
gboolean craft_input_key_down        (gint         key);
gboolean craft_input_key_pressed     (gint         key);
gboolean craft_input_key_repeat      (gint         key);
gint     craft_input_char            (void);
gboolean craft_input_mouse_down      (gint         button);
gboolean craft_input_mouse_pressed   (gint         button);
Vector2  craft_input_mouse           (void);
Vector2  craft_input_mouse_delta     (void);
gfloat   craft_input_wheel           (void);
void     craft_input_draw_text       (const gchar *text,
                                      gint         x,
                                      gint         y,
                                      gint         size,
                                      Color        color);
/* the controller's side (craft-control.c) */
void     craft_input_begin           (gdouble      dt);
void     craft_input_reset           (void);
gboolean craft_input_controlled      (void);
void     craft_input_set_controlled  (gboolean     on);
void     craft_input_hold            (gint         code,
                                      gdouble      seconds);
void     craft_input_release         (gint         code);
void     craft_input_release_all     (void);
void     craft_input_point           (gfloat       x,
                                      gfloat       y);
void     craft_input_turn_wheel      (gfloat       by);
void     craft_input_type            (const gchar *text);
/* the screen */
void     craft_input_note_slot       (guint16      item,
                                      guint16      count,
                                      gint         x,
                                      gint         y,
                                      gint         size,
                                      gint         box);
const GArray *craft_input_texts      (void);
const GArray *craft_input_slots      (void);
const CraftScreenSlot *craft_input_box_slot (gint  box);

/* a mouse button's code among the keys' */
#define CRAFT_INPUT_MOUSE_BASE (1000)

/* every file of the client reads its input and draws its words through these */
#ifndef CRAFT_CLIENT_INPUT_RAW
#define IsKeyDown craft_input_key_down
#define IsKeyPressed craft_input_key_pressed
#define IsKeyPressedRepeat craft_input_key_repeat
#define GetCharPressed craft_input_char
#define IsMouseButtonDown craft_input_mouse_down
#define IsMouseButtonPressed craft_input_mouse_pressed
#define GetMousePosition craft_input_mouse
#define GetMouseDelta craft_input_mouse_delta
#define GetMouseWheelMove craft_input_wheel
#define DrawText craft_input_draw_text
#endif

G_END_DECLS

#endif /* CRAFT_CLIENT_INPUT_H */

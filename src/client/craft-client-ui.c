/* craft-client-ui.c - what the menus and windows read their input through
 * (0.70): the mouse and the keyboard, and a gamepad standing in for both
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every screen of the client is drawn and worked in one pass, reading the
 * mouse and the keys as it draws.  They read them here rather than from
 * raylib, so a gamepad works all of them without any of them knowing:
 *
 * - The left stick moves a pointer; the d-pad jumps it to the nearest
 *   thing that can be clicked in that direction.  Widgets say where they
 *   are as they draw (craft_ui_target()), and the d-pad looks through the
 *   last frame's.
 * - The bottom face button is the left mouse button, the left one the
 *   right, the top one a shift-click (quick move), the right one Escape.
 *   The right stick is the wheel, the bumpers change tabs or pages.
 * - A text field says it has the keyboard (craft_ui_text()); an on-screen
 *   keyboard then opens over the bottom of the screen and types into it.
 *   It answers to the mouse as well, which on a Steam Deck is the touch
 *   screen.
 *
 * The state is one per process, like raylib's own input that it stands in
 * front of: there is one window, one pointer and one frame.  Everything is
 * on the main thread.  craft_ui_begin() reads the input once a frame,
 * before anything looks at it.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define KB_COLS       (12)
#define KB_ROWS       (5)      /* four of characters, one of the wide keys */
#define KB_SPECIALS   (10)
#define REPEAT_AFTER  (0.4)    /* seconds held before a direction repeats */
#define REPEAT_EVERY  (0.09)
#define STICK_AS_KEY  (0.55)   /* how far the stick steps the on-screen keyboard */
#define EDGE          (4.0f)   /* neighbours may share a border this wide */
#define SETTLE_FRAMES (3)      /* freeing the cursor moves it: not the player's hand */

typedef struct
{
	Rectangle r;
	Rectangle clip;    /* the scrolled area it is in, or no width: none */
} UiTarget;

typedef enum
{
	KB_OFF,
	KB_ONCE,           /* the next letter only */
	KB_LOCK
} KbShift;

typedef struct
{
	/* the pad */
	gboolean  active;                     /* a menu or window is open */
	gboolean  swallow;                    /* closed with a button still down: it is not the game's */
	gboolean  pad_mode;                   /* the pad was used last, not the mouse */
	gboolean  capture;                    /* a binding waits for a button: none of them work the menu */
	gboolean  down[CRAFT_N_PAD_NAV];
	gboolean  edge[CRAFT_N_PAD_NAV];      /* went down this frame */
	gboolean  fired[CRAFT_N_PAD_NAV];     /* went down, or repeats while held */
	gdouble   held[CRAFT_N_PAD_NAV];
	gdouble   next[CRAFT_N_PAD_NAV];
	/* the pointer */
	Vector2   pointer;
	Vector2   delta;
	Vector2   real;                       /* where the mouse was last frame */
	gboolean  moved;                      /* the mouse moved since the screen opened */
	guint     settle;
	gboolean  snap;                       /* put the pointer on the first target drawn */
	gdouble   wheel_acc;
	gfloat    wheel;
	gfloat    scroll;                     /* pixels a list must scroll to show the target jumped to */
	GArray   *targets;                    /* UiTarget: this frame's, as they are drawn */
	GArray   *last;                       /* UiTarget: the last frame's */
	/* typing */
	GArray   *typed;                      /* gunichar */
	GArray   *keys;                       /* gint: raylib keys pressed for the pad this frame */
	gboolean  text_now;                   /* a field asked for the keyboard this frame */
	gboolean  text_focus;                 /* ... the last frame */
	gchar    *text;                       /* (nullable) what is in it */
	gboolean  kb_open;
	gboolean  kb_took_click;              /* the mouse clicked a key: nothing under it hears */
	guint     kb_row;
	guint     kb_col;
	KbShift   kb_shift;
	gboolean  kb_symbols;
	gint      width;
	gint      height;
} CraftUi;

static CraftUi ui;

static const gchar *const kb_letters[KB_ROWS - 1] = {
	"1234567890-_", "qwertyuiop/.", "asdfghjkl:'@", "zxcvbnm,;!?="
};
static const gchar *const kb_marks[KB_ROWS - 1] = {
	"1234567890-_", "!@#$%^&*()+=", "[]{}<>|\\/~`\"", ",.;:?'!&|<>="
};

/* the wide keys of the last row, over the same twelve columns */
static const struct
{
	const gchar *label;
	guint        cols;
	gint         key;     /* the raylib key it presses, 0: its own meaning */
} kb_special[KB_SPECIALS] = {
	{ "Shift", 1, 0 }, { "#+=", 1, 0 }, { "Tab", 1, KEY_TAB }, { "Space", 3, 0 }, { "Left", 1, KEY_LEFT },
	{ "Right", 1, KEY_RIGHT }, { "Up", 1, KEY_UP }, { "Down", 1, KEY_DOWN }, { "Del", 1, KEY_BACKSPACE },
	{ "Enter", 1, KEY_ENTER }
};

static void
ensure(void)
{
	if (ui.targets != NULL)
		return;
	ui.targets = g_array_new(FALSE, FALSE, sizeof(UiTarget));
	ui.last = g_array_new(FALSE, FALSE, sizeof(UiTarget));
	ui.typed = g_array_new(FALSE, FALSE, sizeof(gunichar));
	ui.keys = g_array_new(FALSE, FALSE, sizeof(gint));
}

/**
 * craft_ui_reset: (skip)
 *
 * Forgets everything (the client closing, a test beginning).
 */
void
craft_ui_reset(void)
{
	g_clear_pointer(&ui.targets, g_array_unref);
	g_clear_pointer(&ui.last, g_array_unref);
	g_clear_pointer(&ui.typed, g_array_unref);
	g_clear_pointer(&ui.keys, g_array_unref);
	g_free(ui.text);
	memset(&ui, 0, sizeof(ui));
}

/* the menus' pixel unit when nothing is configured: 2 at 720 lines, 3 at 1080 */
static gint
unit(void)
{
	return MAX(1, (ui.height + 179) / 360);
}

static gboolean
inside(
	Vector2   p,
	Rectangle r
){
	return p.x >= r.x && p.x < r.x + r.width && p.y >= r.y && p.y < r.y + r.height;
}

static Vector2
centre(
	Rectangle r
){
	return (Vector2){ r.x + r.width / 2, r.y + r.height / 2 };
}

/* ── the on-screen keyboard ──────────────────────────────────────────── */

static gint
kb_row_h(void)
{
	return 22 * unit();
}

/* the whole keyboard: a line showing what is typed, then the keys */
static Rectangle
kb_rect(void)
{
	gint u = unit();
	gfloat cw = MIN((gfloat)ui.width / (KB_COLS + 0.5f), 40.0f * u);
	gfloat h = (gfloat)(KB_ROWS * kb_row_h() + 26 * u);

	return (Rectangle){ (ui.width - cw * KB_COLS) / 2, ui.height - h, cw * KB_COLS, h };
}

/* the wide key at column @col of the last row; @first: the column it starts at */
static guint
kb_special_at(
	guint  col,
	guint *first
){
	guint i;
	guint at = 0;

	for (i = 0; i < KB_SPECIALS; i++)
	{
		if (col < at + kb_special[i].cols)
			break;
		at += kb_special[i].cols;
	}
	i = MIN(i, KB_SPECIALS - 1);
	if (first != NULL)
		*first = at;
	return i;
}

static Rectangle
kb_key_rect(
	guint row,
	guint col
){
	Rectangle k = kb_rect();
	gfloat cw = k.width / KB_COLS;
	gfloat top = k.y + 22.0f * unit();
	guint first = col;
	guint cols = 1;

	if (row == KB_ROWS - 1)
		cols = kb_special[kb_special_at(col, &first)].cols;
	return (Rectangle){ k.x + first * cw, top + row * (gfloat)kb_row_h(), cw * cols, (gfloat)kb_row_h() };
}

static void
press_key(
	gint key
){
	g_array_append_val(ui.keys, key);
}

static void
type_char(
	gunichar c
){
	g_array_append_val(ui.typed, c);
}

/* the character on a key as the keyboard is set now */
static gchar
kb_char(
	guint row,
	guint col
){
	gchar c = (ui.kb_symbols ? kb_marks : kb_letters)[row][col];

	return ui.kb_shift != KB_OFF ? g_ascii_toupper(c) : c;
}

/* the key at @row, @col goes down */
static void
kb_activate(
	guint row,
	guint col
){
	if (row < KB_ROWS - 1)
	{
		type_char((gunichar)kb_char(row, col));
		if (ui.kb_shift == KB_ONCE)
			ui.kb_shift = KB_OFF;
		return;
	}
	switch (kb_special_at(col, NULL))
	{
	case 0:
		/* once, then locked, then off */
		ui.kb_shift = (KbShift)((ui.kb_shift + 1) % 3);
		break;
	case 1:
		ui.kb_symbols = !ui.kb_symbols;
		break;
	case 3:
		type_char(' ');
		break;
	default:
		press_key(kb_special[kb_special_at(col, NULL)].key);
		break;
	}
}

/* the d-pad, or the stick pushed like one, over the keys; the edges wrap */
static void
kb_navigate(void)
{
	guint first = ui.kb_col;

	if (ui.fired[CRAFT_PAD_NAV_UP])
		ui.kb_row = (ui.kb_row + KB_ROWS - 1) % KB_ROWS;
	if (ui.fired[CRAFT_PAD_NAV_DOWN])
		ui.kb_row = (ui.kb_row + 1) % KB_ROWS;
	if (ui.fired[CRAFT_PAD_NAV_LEFT])
	{
		if (ui.kb_row == KB_ROWS - 1)
			kb_special_at(ui.kb_col, &first);
		ui.kb_col = (first + KB_COLS - 1) % KB_COLS;
	}
	if (ui.fired[CRAFT_PAD_NAV_RIGHT])
	{
		guint cols = 1;

		if (ui.kb_row == KB_ROWS - 1)
			cols = kb_special[kb_special_at(ui.kb_col, &first)].cols;
		ui.kb_col = (first + cols) % KB_COLS;
	}
	if (ui.edge[CRAFT_PAD_NAV_ACCEPT])
		kb_activate(ui.kb_row, ui.kb_col);
	if (ui.fired[CRAFT_PAD_NAV_ALT])
		press_key(KEY_BACKSPACE);
	if (ui.edge[CRAFT_PAD_NAV_SHIFT])
		type_char(' ');
	if (ui.edge[CRAFT_PAD_NAV_MENU])
		press_key(KEY_ENTER);
	if (ui.edge[CRAFT_PAD_NAV_PREV])
		ui.kb_shift = (KbShift)((ui.kb_shift + 1) % 3);
	if (ui.edge[CRAFT_PAD_NAV_NEXT])
		ui.kb_symbols = !ui.kb_symbols;
	if (ui.edge[CRAFT_PAD_NAV_BACK] || ui.edge[CRAFT_PAD_NAV_VIEW])
		ui.kb_open = FALSE;
}

/* ── the pointer ─────────────────────────────────────────────────────── */

/* how far apart two spans are: 0 when they overlap */
static gfloat
span_gap(
	gfloat a0,
	gfloat a1,
	gfloat b0,
	gfloat b1
){
	return MAX(0.0f, MAX(b0 - a1, a0 - b1));
}

/*
 * jump:
 *
 * Moves the pointer to the nearest target in the direction dx, dy (one of
 * them 0): what lies straight ahead first, sideways distance counting
 * three times as much.  A target scrolled out of its list is a target
 * too: the list is asked to scroll it in (craft_ui_take_scroll()) and the
 * pointer goes where it will then be.
 */
static void
jump(
	gint dx,
	gint dy
){
	Rectangle from = { ui.pointer.x, ui.pointer.y, 1, 1 };
	const UiTarget *best = NULL;
	gfloat best_cost = G_MAXFLOAT;
	Vector2 c;
	guint i;

	/* from the edges of what the pointer is on (the smallest, when they nest) */
	for (i = 0; i < ui.last->len; i++)
	{
		const UiTarget *t = &g_array_index(ui.last, UiTarget, i);

		if (inside(ui.pointer, t->r) && (from.width <= 1 || t->r.width * t->r.height < from.width * from.height))
			from = t->r;
	}
	c = centre(from);
	for (i = 0; i < ui.last->len; i++)
	{
		const UiTarget *t = &g_array_index(ui.last, UiTarget, i);
		Vector2 tc = centre(t->r);
		gfloat along = (dx != 0) ? (tc.x - c.x) * dx : (tc.y - c.y) * dy;
		gfloat gap;
		gfloat aside;
		gfloat off;
		gfloat cost;

		/* ahead means past this one's edge, give or take a border: a row
		 * under a wide button is not to its right */
		if (along <= 1.0f || (dx > 0 && t->r.x < from.x + from.width - EDGE) || (dx < 0 && t->r.x + t->r.width > from.x + EDGE) ||
		    (dy > 0 && t->r.y < from.y + from.height - EDGE) || (dy < 0 && t->r.y + t->r.height > from.y + EDGE))
			continue;
		if (dx != 0)
		{
			gap = span_gap(from.x, from.x + from.width, t->r.x, t->r.x + t->r.width);
			aside = span_gap(from.y, from.y + from.height, t->r.y, t->r.y + t->r.height);
			off = fabsf(tc.y - c.y);
		}
		else
		{
			gap = span_gap(from.y, from.y + from.height, t->r.y, t->r.y + t->r.height);
			aside = span_gap(from.x, from.x + from.width, t->r.x, t->r.x + t->r.width);
			off = fabsf(tc.x - c.x);
		}
		cost = gap + aside * 3.0f + off * 0.1f;
		if (cost < best_cost)
		{
			best_cost = cost;
			best = t;
		}
	}
	if (best == NULL)
		return;
	ui.pointer = centre(best->r);
	if (best->clip.width > 0)
	{
		gfloat over = 0.0f;

		if (best->r.y < best->clip.y)
			over = best->r.y - best->clip.y;
		else if (best->r.y + best->r.height > best->clip.y + best->clip.height)
			over = best->r.y + best->r.height - best->clip.y - best->clip.height;
		ui.scroll += over;
		ui.pointer.y -= over;
	}
}

/* the pad works the pointer, the wheel and the keys the screens know */
static void
pad_navigate(
	CraftPad *pad,
	gdouble   dt
){
	gfloat fast = (gfloat)ui.height * 1.1f;
	gdouble x;
	gdouble y;

	/* the left stick: slow near the middle, across the screen in a second at the edge */
	craft_pad_stick(pad, FALSE, &x, &y);
	ui.pointer.x += (gfloat)(x * fabs(x) * fast * MIN(dt, 0.1));
	ui.pointer.y += (gfloat)(y * fabs(y) * fast * MIN(dt, 0.1));
	/* the d-pad jumps; with the button held (a slider) it nudges instead */
	if (ui.down[CRAFT_PAD_NAV_ACCEPT])
	{
		ui.pointer.x += (gfloat)((ui.fired[CRAFT_PAD_NAV_RIGHT] ? 1 : 0) - (ui.fired[CRAFT_PAD_NAV_LEFT] ? 1 : 0)) * 2.0f * unit();
		ui.pointer.y += (gfloat)((ui.fired[CRAFT_PAD_NAV_DOWN] ? 1 : 0) - (ui.fired[CRAFT_PAD_NAV_UP] ? 1 : 0)) * 2.0f * unit();
	}
	else
	{
		if (ui.fired[CRAFT_PAD_NAV_LEFT])
			jump(-1, 0);
		if (ui.fired[CRAFT_PAD_NAV_RIGHT])
			jump(1, 0);
		if (ui.fired[CRAFT_PAD_NAV_UP])
			jump(0, -1);
		if (ui.fired[CRAFT_PAD_NAV_DOWN])
			jump(0, 1);
	}
	ui.pointer.x = CLAMP(ui.pointer.x, 0.0f, (gfloat)MAX(ui.width - 1, 0));
	ui.pointer.y = CLAMP(ui.pointer.y, 0.0f, (gfloat)MAX(ui.height - 1, 0));
	/* the right stick: up to a dozen clicks of the wheel a second */
	craft_pad_stick(pad, TRUE, &x, &y);
	if (y == 0.0)
		ui.wheel_acc = 0.0;
	ui.wheel_acc -= y * 12.0 * MIN(dt, 0.1);
	if (fabs(ui.wheel_acc) >= 1.0)
	{
		ui.wheel = ui.wheel_acc > 0.0 ? 1.0f : -1.0f;
		ui.wheel_acc = 0.0;
	}
	if (ui.edge[CRAFT_PAD_NAV_BACK] || ui.edge[CRAFT_PAD_NAV_MENU])
		press_key(KEY_ESCAPE);
	if (ui.edge[CRAFT_PAD_NAV_VIEW] && ui.text_focus)
		craft_ui_keyboard_show();
}

/**
 * craft_ui_begin: (skip)
 * @pad: (nullable): the gamepad, polled this frame
 * @active: whether a menu or a window is open to be worked
 * @width: the window's width
 * @height: the window's height
 * @dt: seconds since the last frame
 *
 * Reads this frame's input, before anything asks for it.
 */
void
craft_ui_begin(
	CraftPad *pad,
	gboolean  active,
	gint      width,
	gint      height,
	gdouble   dt
){
	GArray *swap;
	Vector2 real = GetMousePosition();
	Vector2 was;
	gboolean any = FALSE;
	gboolean used = FALSE;
	gdouble x;
	gdouble y;
	guint i;

	ensure();
	ui.width = width;
	ui.height = height;

	/* 1. what the last frame drew is what this one's buttons act on */
	swap = ui.last;
	ui.last = ui.targets;
	ui.targets = swap;
	g_array_set_size(ui.targets, 0);
	g_array_set_size(ui.typed, 0);
	g_array_set_size(ui.keys, 0);
	ui.wheel = 0.0f;
	ui.scroll = 0.0f;
	ui.kb_took_click = FALSE;
	ui.text_focus = ui.text_now;
	ui.text_now = FALSE;
	if (!ui.text_focus)
		ui.kb_open = FALSE;

	/* 2. the pad's buttons: which went down, which repeat */
	craft_pad_stick(pad, FALSE, &x, &y);
	for (i = 0; i < CRAFT_N_PAD_NAV; i++)
	{
		gboolean d = craft_pad_nav_down(pad, (CraftPadNav)i);

		any |= d;
		used |= d;
		/* over the keyboard the stick is a d-pad */
		if (ui.kb_open)
			d |= (i == CRAFT_PAD_NAV_LEFT && x < -STICK_AS_KEY) || (i == CRAFT_PAD_NAV_RIGHT && x > STICK_AS_KEY) ||
			     (i == CRAFT_PAD_NAV_UP && y < -STICK_AS_KEY) || (i == CRAFT_PAD_NAV_DOWN && y > STICK_AS_KEY);
		ui.edge[i] = d && !ui.down[i];
		ui.fired[i] = ui.edge[i];
		if (ui.edge[i])
		{
			ui.held[i] = 0.0;
			ui.next[i] = REPEAT_AFTER;
		}
		else if (d)
		{
			ui.held[i] += dt;
			if (ui.held[i] >= ui.next[i])
			{
				ui.fired[i] = TRUE;
				ui.next[i] = ui.held[i] + REPEAT_EVERY;
			}
		}
		ui.down[i] = d;
	}
	used |= x != 0.0 || y != 0.0;

	/* 3. a window closed by a button leaves the button to the window */
	if (ui.active && !active)
		ui.swallow = TRUE;
	if (!any)
		ui.swallow = FALSE;
	if (active != ui.active)
	{
		ui.settle = SETTLE_FRAMES;
		ui.snap = active;
	}
	ui.active = active;

	/* 4. the one used last has the pointer */
	if (ui.settle > 0)
		ui.settle--;
	else if (hypotf(real.x - ui.real.x, real.y - ui.real.y) > 2.0f || IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
	{
		ui.pad_mode = FALSE;
		ui.moved = TRUE;
	}
	ui.real = real;
	if (used && !ui.pad_mode && craft_pad_connected(pad))
	{
		ui.pad_mode = TRUE;
		/* the first press brings the pointer up, where the mouse was put or
		 * on the screen's first thing: it must not click what nobody saw */
		if (active)
		{
			if (ui.moved)
				ui.pointer = real;
			for (i = 0; i < CRAFT_N_PAD_NAV; i++)
				if (i != CRAFT_PAD_NAV_BACK && i != CRAFT_PAD_NAV_MENU && i != CRAFT_PAD_NAV_PREV && i != CRAFT_PAD_NAV_NEXT)
					ui.edge[i] = ui.fired[i] = FALSE;
		}
	}
	if (!craft_pad_connected(pad))
		ui.pad_mode = FALSE;
	was = ui.pointer;
	if (!active)
	{
		ui.kb_open = FALSE;
		return;
	}

	/* 5. the mouse (a touch screen) on the keyboard's keys */
	if (ui.kb_open && IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && inside(real, kb_rect()))
	{
		guint row;
		guint col;

		ui.kb_took_click = TRUE;
		for (row = 0; row < KB_ROWS; row++)
			for (col = 0; col < KB_COLS; col++)
				if (inside(real, kb_key_rect(row, col)))
				{
					ui.kb_row = row;
					ui.kb_col = col;
					kb_activate(row, col);
					row = KB_ROWS - 1;
					col = KB_COLS;
				}
	}

	/* 6. the pad: at the keyboard, or about the screen */
	if (ui.pad_mode && !ui.capture)
	{
		if (ui.kb_open)
			kb_navigate();
		else
			pad_navigate(pad, dt);
	}
	ui.delta = (Vector2){ ui.pointer.x - was.x, ui.pointer.y - was.y };
}

/**
 * craft_ui_takes_pad: (skip)
 *
 * Returns: whether the pad's buttons are the menus' now, not the game's
 */
gboolean
craft_ui_takes_pad(void)
{
	return ui.active || ui.swallow;
}

/**
 * craft_ui_pad_mode: (skip)
 *
 * Returns: whether the pad was used last (its buttons are named in hints)
 */
gboolean
craft_ui_pad_mode(void)
{
	return ui.pad_mode;
}

/**
 * craft_ui_set_capture: (skip)
 * @capture: a binding is waiting for a button
 *
 * While capturing, the pad's buttons do not work the menu.
 */
void
craft_ui_set_capture(
	gboolean capture
){
	ui.capture = capture;
}

/**
 * craft_ui_snap: (skip)
 *
 * A new screen: the pad's pointer goes to the first thing on it.
 */
void
craft_ui_snap(void)
{
	ui.snap = TRUE;
}

/**
 * craft_ui_target: (skip)
 * @r: where something that can be clicked is drawn
 */
void
craft_ui_target(
	Rectangle r
){
	craft_ui_target_in(r, (Rectangle){ 0, 0, 0, 0 });
}

/**
 * craft_ui_target_in: (skip)
 * @r: where something that can be clicked is drawn
 * @clip: the scrolled area it belongs to (it may be outside it now)
 */
void
craft_ui_target_in(
	Rectangle r,
	Rectangle clip
){
	UiTarget t;

	ensure();
	t.r = r;
	t.clip = clip;
	g_array_append_val(ui.targets, t);
	/* a screen just opened: its first thing */
	if (ui.snap && ui.active && (clip.width <= 0 || inside(centre(r), clip)))
	{
		ui.snap = FALSE;
		ui.moved = FALSE;
		ui.pointer = centre(r);
	}
}

/**
 * craft_ui_mouse: (skip)
 *
 * Returns: where the pointer is: the pad's, or the mouse
 */
Vector2
craft_ui_mouse(void)
{
	return ui.pad_mode && ui.active ? ui.pointer : GetMousePosition();
}

/**
 * craft_ui_warp: (skip)
 * @x: where, in pixels
 * @y: where, in pixels
 *
 * Moves the pad's pointer (never the mouse): a slider picked up by its
 * knob rather than set to wherever the pointer landed.
 */
void
craft_ui_warp(
	gfloat x,
	gfloat y
){
	ui.pointer = (Vector2){ x, y };
}

/**
 * craft_ui_delta: (skip)
 *
 * Returns: how far the pointer moved this frame
 */
Vector2
craft_ui_delta(void)
{
	return ui.pad_mode && ui.active ? ui.delta : GetMouseDelta();
}

/* whether the pad's buttons are clicks this frame */
static gboolean
pad_clicks(void)
{
	return ui.active && ui.pad_mode && !ui.kb_open && !ui.capture;
}

/**
 * craft_ui_pressed: (skip)
 * @button: a raylib mouse button
 *
 * Returns: whether it, or the pad's button for it, went down this frame
 */
gboolean
craft_ui_pressed(
	gint button
){
	if (IsMouseButtonPressed(button) && !ui.kb_took_click)
		return TRUE;
	if (!pad_clicks())
		return FALSE;
	if (button == MOUSE_BUTTON_LEFT)
		return ui.edge[CRAFT_PAD_NAV_ACCEPT] || ui.edge[CRAFT_PAD_NAV_SHIFT];
	return button == MOUSE_BUTTON_RIGHT && ui.edge[CRAFT_PAD_NAV_ALT];
}

/**
 * craft_ui_down: (skip)
 * @button: a raylib mouse button
 *
 * Returns: whether it, or the pad's button for it, is held
 */
gboolean
craft_ui_down(
	gint button
){
	if (IsMouseButtonDown(button))
		return TRUE;
	return pad_clicks() && button == MOUSE_BUTTON_LEFT && ui.down[CRAFT_PAD_NAV_ACCEPT];
}

/**
 * craft_ui_shift: (skip)
 *
 * Returns: whether a click is a shift-click
 */
gboolean
craft_ui_shift(void)
{
	return IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT) || (pad_clicks() && ui.down[CRAFT_PAD_NAV_SHIFT]);
}

/**
 * craft_ui_wheel: (skip)
 *
 * Returns: the wheel's movement this frame, or the right stick's
 */
gfloat
craft_ui_wheel(void)
{
	return ui.wheel != 0.0f ? ui.wheel : GetMouseWheelMove();
}

/**
 * craft_ui_take_scroll: (skip)
 *
 * Returns: how many pixels the list drawn now should scroll down to show
 *   what the d-pad jumped to; asked once a frame
 */
gfloat
craft_ui_take_scroll(void)
{
	gfloat s = ui.scroll;

	ui.scroll = 0.0f;
	return s;
}

/**
 * craft_ui_tab: (skip)
 *
 * Returns: -1 or 1 when a bumper asked for the tab (or page) before or
 *   after this one, else 0
 */
gint
craft_ui_tab(void)
{
	if (!pad_clicks())
		return 0;
	return (ui.edge[CRAFT_PAD_NAV_NEXT] ? 1 : 0) - (ui.edge[CRAFT_PAD_NAV_PREV] ? 1 : 0);
}

/**
 * craft_ui_nav_pressed: (skip)
 * @nav: a button of the pad
 *
 * Returns: whether it went down this frame, with a window open to hear it
 */
gboolean
craft_ui_nav_pressed(
	CraftPadNav nav
){
	return pad_clicks() && ui.edge[nav];
}

/**
 * craft_ui_pad_edge: (skip)
 * @nav: a button of the pad
 *
 * For photo mode (0.88), which is no window: the pad flies its camera, and
 * the buttons the windows are worked with work its panel.
 *
 * Returns: whether it went down this frame, and was not still held from a
 *   window that closed
 */
gboolean
craft_ui_pad_edge(
	CraftPadNav nav
){
	return !ui.active && !ui.swallow && ui.edge[nav];
}

/**
 * craft_ui_pad_fired: (skip)
 * @nav: a button of the pad
 *
 * Returns: craft_ui_pad_edge(), and again and again while it is held
 */
gboolean
craft_ui_pad_fired(
	CraftPadNav nav
){
	return !ui.active && !ui.swallow && ui.fired[nav];
}

/**
 * craft_ui_key_pressed: (skip)
 * @key: a raylib key
 *
 * Returns: whether it went down this frame, on a keyboard, on the
 *   on-screen one, or as what a pad's button means (Escape)
 */
gboolean
craft_ui_key_pressed(
	gint key
){
	guint i;

	for (i = 0; ui.keys != NULL && i < ui.keys->len; i++)
		if (g_array_index(ui.keys, gint, i) == key)
			return TRUE;
	return IsKeyPressed(key);
}

/**
 * craft_ui_char: (skip)
 *
 * Returns: the next character typed this frame, 0 when there are no more
 */
gint
craft_ui_char(void)
{
	if (ui.typed != NULL && ui.typed->len > 0)
	{
		gunichar c = g_array_index(ui.typed, gunichar, 0);

		g_array_remove_index(ui.typed, 0);
		return (gint)c;
	}
	return GetCharPressed();
}

/**
 * craft_ui_text: (skip)
 * @text: (nullable): what is typed so far, shown over the keyboard
 * @open: open the on-screen keyboard at once when the field is new and the
 *   pad opened it (else its button, or picking the field, does)
 *
 * A text field has the keyboard: said every frame while it does.
 */
void
craft_ui_text(
	const gchar *text,
	gboolean     open
){
	if (open && !ui.text_focus && !ui.text_now)
		craft_ui_keyboard_show();
	ui.text_now = TRUE;
	if (g_strcmp0(ui.text, text) != 0)
	{
		g_free(ui.text);
		ui.text = g_strdup(text);
	}
}

/**
 * craft_ui_has_text: (skip)
 *
 * Returns: whether a text field has the keyboard: a letter is a letter then
 */
gboolean
craft_ui_has_text(void)
{
	return ui.text_focus || ui.text_now;
}

/**
 * craft_ui_keyboard_show: (skip)
 *
 * Opens the on-screen keyboard for the field that has just been picked,
 * when it was the pad that picked it.
 */
void
craft_ui_keyboard_show(void)
{
	if (!ui.pad_mode || ui.kb_open)
		return;
	ui.kb_open = TRUE;
	/* the field says so itself from the next frame on */
	ui.text_now = TRUE;
	ui.kb_row = 1;
	ui.kb_col = 0;
	ui.kb_shift = KB_OFF;
	ui.kb_symbols = FALSE;
}

/**
 * craft_ui_keyboard_height: (skip)
 *
 * Returns: how much of the bottom of the window the keyboard covers
 */
gint
craft_ui_keyboard_height(void)
{
	return ui.kb_open ? (gint)kb_rect().height : 0;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static void
label_in(
	Rectangle    r,
	const gchar *text,
	gint         size,
	Color        color
){
	DrawText(text, (gint)(r.x + (r.width - MeasureText(text, size)) / 2), (gint)(r.y + (r.height - size) / 2), size, color);
}

static void
draw_keyboard(void)
{
	gint u = unit();
	Rectangle k = kb_rect();
	const gchar *shown = ui.text != NULL ? ui.text : "";
	guint row;
	guint col;

	DrawRectangleRec(k, (Color){ 16, 18, 24, 245 });
	DrawRectangleLinesEx(k, (gfloat)u, (Color){ 90, 100, 120, 255 });
	/* what is typed: the end of it, when it is long */
	while (*shown != '\0' && MeasureText(shown, 10 * u) > (gint)k.width - 20 * u)
		shown = g_utf8_next_char(shown);
	DrawText(TextFormat("%s_", shown), (gint)k.x + 8 * u, (gint)k.y + 6 * u, 10 * u, RAYWHITE);
	for (row = 0; row < KB_ROWS; row++)
		for (col = 0; col < KB_COLS; col++)
		{
			Rectangle r = kb_key_rect(row, col);
			guint first = col;
			gboolean on = FALSE;
			gboolean sel;
			gchar one[2] = { 0, 0 };
			const gchar *text = one;

			if (row == KB_ROWS - 1)
			{
				guint i = kb_special_at(col, &first);

				if (first != col)
					continue;
				text = (i == 0 && ui.kb_shift == KB_LOCK) ? "CAPS" : (i == 1 && ui.kb_symbols) ? "abc" : kb_special[i].label;
				on = (i == 0 && ui.kb_shift != KB_OFF) || (i == 1 && ui.kb_symbols);
				sel = ui.kb_row == row && kb_special_at(ui.kb_col, NULL) == i;
			}
			else
			{
				one[0] = kb_char(row, col);
				sel = ui.kb_row == row && ui.kb_col == col;
			}
			r = (Rectangle){ r.x + u, r.y + u, r.width - 2 * u, r.height - 2 * u };
			DrawRectangleRec(r, sel ? (Color){ 70, 110, 160, 255 } : on ? (Color){ 60, 90, 70, 255 } : (Color){ 44, 48, 58, 255 });
			if (sel)
				DrawRectangleLinesEx(r, (gfloat)u, (Color){ 255, 255, 160, 255 });
			label_in(r, text, (row == KB_ROWS - 1 ? 8 : 10) * u, RAYWHITE);
		}
}

/* what the buttons do here, along the bottom, by the pad's own names */
static void
draw_hints(
	CraftPad *pad,
	gboolean  window,
	gboolean  slots
){
	gint u = unit();
	gint size = 8 * u;
	g_autoptr(GString) s = g_string_new(NULL);
	gint w;
	gint x;
	gint y;

	if (ui.kb_open)
		g_string_append_printf(s, "%s type   %s delete   %s space   %s shift   %s symbols   %s enter   %s close",
		                       craft_pad_role_label(pad, "face-south"), craft_pad_role_label(pad, "face-west"),
		                       craft_pad_role_label(pad, "face-north"), craft_pad_role_label(pad, "page-previous"),
		                       craft_pad_role_label(pad, "page-next"), craft_pad_role_label(pad, "menu"),
		                       craft_pad_role_label(pad, "face-east"));
	else
	{
		g_string_append_printf(s, "%s select", craft_pad_role_label(pad, "face-south"));
		if (slots)
			g_string_append_printf(s, "   %s half / open   %s quick move", craft_pad_role_label(pad, "face-west"),
			                       craft_pad_role_label(pad, "face-north"));
		g_string_append_printf(s, "   %s back", craft_pad_role_label(pad, "face-east"));
		if (ui.text_focus)
			g_string_append_printf(s, "   %s keyboard", craft_pad_role_label(pad, "view"));
	}
	w = MeasureText(s->str, size) + 10 * u;
	y = ui.height - (ui.kb_open ? (gint)kb_rect().height : 0) - size - 4 * u;
	x = (ui.width - w) / 2;
	/* the menus have their buttons along the bottom: the top left corner */
	if (!window && !ui.kb_open)
	{
		x = 4 * u;
		y = 4 * u;
	}
	DrawRectangle(x, y, w, size + 4 * u, (Color){ 0, 0, 0, 190 });
	DrawText(s->str, x + 5 * u, y + 2 * u, size, (Color){ 220, 225, 235, 255 });
}

/**
 * craft_ui_draw: (skip)
 * @pad: (nullable): the gamepad
 * @window: a window in the world, not a menu (the hints go along the bottom)
 * @slots: the window has slots of items (its hints say what clicks do)
 *
 * Over everything: what the pad's pointer is on, the pointer, what the
 * buttons do, and the on-screen keyboard.
 */
void
craft_ui_draw(
	CraftPad *pad,
	gboolean  window,
	gboolean  slots
){
	gint u = unit();

	if (!ui.active)
		return;
	if (ui.kb_open)
		draw_keyboard();
	if (!ui.pad_mode)
		return;
	if (!ui.kb_open)
	{
		const UiTarget *on = NULL;
		Vector2 p = ui.pointer;
		guint i;

		for (i = 0; i < ui.targets->len; i++)
		{
			const UiTarget *t = &g_array_index(ui.targets, UiTarget, i);

			if (inside(p, t->r) && (t->clip.width <= 0 || inside(p, t->clip)) &&
			    (on == NULL || t->r.width * t->r.height < on->r.width * on->r.height))
				on = t;
		}
		if (on != NULL)
			DrawRectangleLinesEx((Rectangle){ on->r.x - u, on->r.y - u, on->r.width + 2 * u, on->r.height + 2 * u }, (gfloat)u,
			                     (Color){ 255, 220, 90, 255 });
		/* an arrow like the mouse's */
		DrawTriangle((Vector2){ p.x, p.y }, (Vector2){ p.x, p.y + 11 * u }, (Vector2){ p.x + 8 * u, p.y + 8 * u },
		             (Color){ 10, 10, 14, 255 });
		DrawTriangle((Vector2){ p.x + u, p.y + 2.4f * u }, (Vector2){ p.x + u, p.y + 9 * u }, (Vector2){ p.x + 6 * u, p.y + 7.3f * u },
		             RAYWHITE);
	}
	if (!ui.capture)
		draw_hints(pad, window, slots);
}

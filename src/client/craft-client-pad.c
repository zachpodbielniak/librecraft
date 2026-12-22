/* craft-client-pad.c - gamepads (0.51): every controller libregnum knows
 * (Xbox 360/One/Series, DualShock 4, DualSense and Edge, Switch Pro, the
 * Steam Controller, the Steam Deck's own controls, the Steam Frame's
 * controllers, anything else as a generic pad), bound to the game's
 * actions, with the family's button names, sticks and rumble
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every action the keyboard has (CraftKey) may also have a pad binding:
 * a role of libregnum's controller presets (client.controls.pad.<action>:
 * "face-south", "trigger-right", "dpad-up", ...).  Roles are by position,
 * and each family's preset says which physical button a role is, so a
 * Switch Pro controller's swapped A and B are handled for us.  The left
 * stick moves, the right stick looks, the bumpers ("page-previous",
 * "page-next") step through the hotbar and "menu" pauses.
 *
 * The pad is read from an LrgInput: the real gamepad source in the game,
 * an LrgInputMock in the tests.  craft_pad_poll() once a frame notices a
 * controller appearing, changing or going (LrgControllerMonitor).
 *
 * The Steam Deck and the Steam Frame are found by the host
 * (client.controls.pad.preset auto, or forced deck or frame): their own
 * controls report as an Xbox pad through Steam Input, but are labelled as
 * the Deck's or the Frame's.  The Frame runs the game as a flat window on
 * the headset with its controllers; there is no stereo VR mode.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

/* each action's config key under client.controls.pad (NULL: none) */
static const gchar *const pad_keys[CRAFT_N_KEYS] = {
	NULL, NULL, NULL, NULL,                       /* forward, back, left, right: the left stick */
	"client.controls.pad.jump", "client.controls.pad.sneak", "client.controls.pad.sprint",
	"client.controls.pad.attack", "client.controls.pad.use", "client.controls.pad.pick_block",
	"client.controls.pad.inventory", "client.controls.pad.drop", "client.controls.pad.chat",
	NULL, NULL, NULL, NULL,                       /* command, debug, screenshot, fullscreen */
	"client.controls.pad.reload", "client.controls.pad.zoom", "client.controls.pad.research",
	"client.controls.pad.recipe_book", "client.controls.pad.tracker",
	"client.controls.pad.train_reverse", "client.controls.pad.horn"
};

typedef struct
{
	gboolean bound;
	gboolean axis;
	gint     code;
	gboolean positive;
} PadBinding;

struct _CraftPad
{
	LrgInput             *input;      /* (owned) */
	LrgControllerMonitor *monitor;    /* (owned) */
	LrgControllerRumble  *rumble;     /* (owned) (nullable) the pad's force feedback, opened on demand */
	LrgControllerFamily   family;     /* the pad's, or the host's when it is a Deck or a Frame */
	gchar                *roles[CRAFT_N_KEYS];
	PadBinding            bind[CRAFT_N_KEYS];
	PadBinding            hot_prev;
	PadBinding            hot_next;
	PadBinding            menu;
	gchar                *preset;     /* auto, deck, frame, none */
	gdouble               deadzone;
	gboolean              connected;
};

static void
resolve(
	CraftPad    *self,
	const gchar *role,
	PadBinding  *out
){
	memset(out, 0, sizeof(*out));
	if (role == NULL || *role == '\0')
		return;
	out->bound = lrg_controller_preset_lookup(self->family, role, &out->axis, &out->code, &out->positive);
}

/* every binding again, for the family the pad (or the host) is now */
static void
rebind(
	CraftPad *self
){
	guint i;

	for (i = 0; i < CRAFT_N_KEYS; i++)
		resolve(self, self->roles[i], &self->bind[i]);
	resolve(self, "page-previous", &self->hot_prev);
	resolve(self, "page-next", &self->hot_next);
	resolve(self, "menu", &self->menu);
}

/* the family to label and bind with: a Deck's or Frame's own controls are theirs */
static LrgControllerFamily
effective_family(
	CraftPad *self
){
	LrgControllerFamily f = lrg_controller_monitor_get_family(self->monitor);

	if (g_strcmp0(self->preset, "deck") == 0)
		return LRG_CONTROLLER_FAMILY_STEAM_DECK;
	if (g_strcmp0(self->preset, "frame") == 0)
		return LRG_CONTROLLER_FAMILY_STEAM_FRAME;
	if (g_strcmp0(self->preset, "auto") == 0 && f != LRG_CONTROLLER_FAMILY_UNKNOWN)
	{
		LrgControllerFamily host = lrg_controller_monitor_get_host_family(self->monitor);

		if (host == LRG_CONTROLLER_FAMILY_STEAM_DECK || host == LRG_CONTROLLER_FAMILY_STEAM_FRAME)
			return host;
	}
	return f;
}

/**
 * craft_pad_new: (skip)
 * @input: (transfer full): the gamepad source (or a mock)
 * @config: (nullable): the client's configuration (NULL: the defaults)
 *
 * Returns: (transfer full): the first gamepad, bound by the configuration
 */
CraftPad *
craft_pad_new(
	LrgInput    *input,
	CraftConfig *config
){
	CraftPad *self = g_new0(CraftPad, 1);
	guint i;

	self->input = input;
	self->monitor = lrg_controller_monitor_new(input, 0);
	self->preset = (config != NULL) ? craft_config_get_string(config, "client.controls.pad.preset") : g_strdup("auto");
	self->deadzone = (config != NULL) ? craft_config_get_double(config, "client.controls.pad.deadzone") : 0.15;
	for (i = 0; i < CRAFT_N_KEYS; i++)
		if (pad_keys[i] != NULL)
			self->roles[i] = (config != NULL) ? craft_config_get_string(config, pad_keys[i]) : NULL;
	self->family = LRG_CONTROLLER_FAMILY_UNKNOWN;
	rebind(self);
	return self;
}

/**
 * craft_pad_free: (skip)
 * @self: (nullable): a pad
 */
void
craft_pad_free(
	CraftPad *self
){
	guint i;

	if (self == NULL)
		return;
	if (self->rumble != NULL)
		lrg_controller_rumble_stop(self->rumble);
	g_clear_object(&self->rumble);
	g_clear_object(&self->monitor);
	g_clear_object(&self->input);
	for (i = 0; i < CRAFT_N_KEYS; i++)
		g_free(self->roles[i]);
	g_free(self->preset);
	g_free(self);
}

/**
 * craft_pad_set_role: (skip)
 * @self: a pad
 * @key: an action
 * @role: (nullable): a preset role, or %NULL / "" for none
 *
 * Rebinds one action (the controls screen, the tests).
 */
void
craft_pad_set_role(
	CraftPad    *self,
	CraftKey     key,
	const gchar *role
){
	g_return_if_fail(self != NULL && (guint)key < CRAFT_N_KEYS);
	g_free(self->roles[key]);
	self->roles[key] = g_strdup(role);
	resolve(self, role, &self->bind[key]);
}

/**
 * craft_pad_poll: (skip)
 * @self: a pad
 *
 * Reads the input once a frame (the caller polls a mock itself).
 *
 * Returns: whether a controller appeared, went or changed family
 */
gboolean
craft_pad_poll(
	CraftPad *self
){
	LrgControllerFamily f;
	gboolean connected;

	lrg_controller_monitor_poll(self->monitor);
	connected = lrg_controller_monitor_is_connected(self->monitor);
	f = connected ? effective_family(self) : LRG_CONTROLLER_FAMILY_UNKNOWN;
	if (f == self->family && connected == self->connected)
		return FALSE;
	self->family = f;
	self->connected = connected;
	g_clear_object(&self->rumble);
	rebind(self);
	return TRUE;
}

/**
 * craft_pad_connected: (skip)
 * @self: (nullable): a pad
 *
 * Returns: whether a controller is there
 */
gboolean
craft_pad_connected(
	CraftPad *self
){
	return self != NULL && self->connected;
}

/**
 * craft_pad_family: (skip)
 * @self: a pad
 *
 * Returns: its family (the Deck's or Frame's on those), UNKNOWN when none
 */
LrgControllerFamily
craft_pad_family(
	CraftPad *self
){
	return (self != NULL) ? self->family : LRG_CONTROLLER_FAMILY_UNKNOWN;
}

static gboolean
binding_down(
	CraftPad         *self,
	const PadBinding *b
){
	if (!b->bound)
		return FALSE;
	if (b->axis)
	{
		gfloat v = lrg_input_get_gamepad_axis(self->input, 0, (GrlGamepadAxis)b->code);

		return b->positive ? v > 0.5f : v < -0.5f;
	}
	return lrg_input_is_gamepad_button_down(self->input, 0, (GrlGamepadButton)b->code);
}

static gboolean
binding_pressed(
	CraftPad         *self,
	const PadBinding *b
){
	if (!b->bound || b->axis)
		return FALSE;
	return lrg_input_is_gamepad_button_pressed(self->input, 0, (GrlGamepadButton)b->code);
}

/**
 * craft_pad_down: (skip)
 * @self: (nullable): a pad
 * @key: an action
 *
 * Returns: whether the action's pad button is held
 */
gboolean
craft_pad_down(
	CraftPad *self,
	CraftKey  key
){
	if (!craft_pad_connected(self) || (guint)key >= CRAFT_N_KEYS)
		return FALSE;
	/* the four ways to walk are the left stick past half way */
	if (key == CRAFT_KEY_FORWARD || key == CRAFT_KEY_BACK || key == CRAFT_KEY_LEFT || key == CRAFT_KEY_RIGHT)
	{
		gdouble x;
		gdouble y;

		craft_pad_stick(self, FALSE, &x, &y);
		return (key == CRAFT_KEY_FORWARD) ? y < -0.5 : (key == CRAFT_KEY_BACK) ? y > 0.5
		       : (key == CRAFT_KEY_LEFT) ? x < -0.5 : x > 0.5;
	}
	return binding_down(self, &self->bind[key]);
}

/**
 * craft_pad_pressed: (skip)
 * @self: (nullable): a pad
 * @key: an action
 *
 * Returns: whether the action's pad button went down this frame
 */
gboolean
craft_pad_pressed(
	CraftPad *self,
	CraftKey  key
){
	if (!craft_pad_connected(self) || (guint)key >= CRAFT_N_KEYS)
		return FALSE;
	return binding_pressed(self, &self->bind[key]);
}

/**
 * craft_pad_stick: (skip)
 * @self: (nullable): a pad
 * @right: the right stick (look) rather than the left (move)
 * @x: (out): -1 (left) .. 1 (right), 0 inside the dead zone
 * @y: (out): -1 (up) .. 1 (down)
 */
void
craft_pad_stick(
	CraftPad *self,
	gboolean  right,
	gdouble  *x,
	gdouble  *y
){
	gdouble ax;
	gdouble ay;
	gdouble m;

	*x = 0.0;
	*y = 0.0;
	if (!craft_pad_connected(self))
		return;
	ax = lrg_input_get_gamepad_axis(self->input, 0, right ? GRL_GAMEPAD_AXIS_RIGHT_X : GRL_GAMEPAD_AXIS_LEFT_X);
	ay = lrg_input_get_gamepad_axis(self->input, 0, right ? GRL_GAMEPAD_AXIS_RIGHT_Y : GRL_GAMEPAD_AXIS_LEFT_Y);
	if (!isfinite(ax) || !isfinite(ay))
		return;
	m = sqrt(ax * ax + ay * ay);
	if (m <= self->deadzone)
		return;
	/* past the dead zone the stick's travel is rescaled to start from nothing */
	m = MIN(1.0, (m - self->deadzone) / (1.0 - self->deadzone)) / (sqrt(ax * ax + ay * ay));
	*x = CLAMP(ax * m, -1.0, 1.0);
	*y = CLAMP(ay * m, -1.0, 1.0);
}

/**
 * craft_pad_hotbar: (skip)
 * @self: (nullable): a pad
 *
 * Returns: -1 or 1 when a bumper stepped the hotbar this frame, else 0
 */
gint
craft_pad_hotbar(
	CraftPad *self
){
	if (!craft_pad_connected(self))
		return 0;
	if (binding_pressed(self, &self->hot_next))
		return 1;
	if (binding_pressed(self, &self->hot_prev))
		return -1;
	return 0;
}

/**
 * craft_pad_menu_pressed: (skip)
 * @self: (nullable): a pad
 *
 * Returns: whether the menu (start, options, plus) button went down
 */
gboolean
craft_pad_menu_pressed(
	CraftPad *self
){
	return craft_pad_connected(self) && binding_pressed(self, &self->menu);
}

/**
 * craft_pad_glyph: (skip)
 * @self: (nullable): a pad
 * @key: an action
 *
 * Returns: (transfer none) (nullable): what the pad's family calls the
 *   action's button ("A", "Cross", "R2", "ZR"...), %NULL without one
 */
const gchar *
craft_pad_glyph(
	CraftPad *self,
	CraftKey  key
){
	const PadBinding *b;

	if (!craft_pad_connected(self) || (guint)key >= CRAFT_N_KEYS)
		return NULL;
	b = &self->bind[key];
	if (!b->bound)
		return NULL;
	return b->axis ? lrg_controller_get_axis_glyph(self->family, (GrlGamepadAxis)b->code)
	               : lrg_controller_get_button_glyph(self->family, (GrlGamepadButton)b->code);
}

/**
 * craft_pad_rumble: (skip)
 * @self: (nullable): a pad
 * @strong: the strong motor, 0..1
 * @weak: the weak motor, 0..1
 * @ms: how long
 *
 * Shakes the pad (a pad without force feedback, or a system that will not
 * let us, is left alone).
 */
void
craft_pad_rumble(
	CraftPad *self,
	gdouble   strong,
	gdouble   weak,
	guint     ms
){
	const gchar *name;

	if (!craft_pad_connected(self))
		return;
	if (self->rumble == NULL)
	{
		name = lrg_input_get_gamepad_name(self->input, 0);
		if (name == NULL)
			return;
		self->rumble = lrg_controller_rumble_new(name);
	}
	lrg_controller_rumble_play(self->rumble, CLAMP(strong, 0.0, 1.0), CLAMP(weak, 0.0, 1.0), MIN(ms, 65535u), NULL);
}

/**
 * craft_pad_describe: (skip)
 * @self: (nullable): a pad
 *
 * Returns: (transfer full) (nullable): "DualSense: Cross jump, Circle
 *   sneak, R2 attack, L2 use, Triangle inventory", for the toast when it
 *   connects; %NULL without one
 */
gchar *
craft_pad_describe(
	CraftPad *self
){
	static const struct { CraftKey key; const gchar *what; } shown[] = {
		{ CRAFT_KEY_JUMP, "jump" }, { CRAFT_KEY_SNEAK, "sneak" }, { CRAFT_KEY_ATTACK, "attack" },
		{ CRAFT_KEY_USE, "use" }, { CRAFT_KEY_INVENTORY, "inventory" }
	};
	GString *out;
	guint i;

	if (!craft_pad_connected(self))
		return NULL;
	out = g_string_new(lrg_controller_family_get_display_name(self->family));
	g_string_append_c(out, ':');
	for (i = 0; i < G_N_ELEMENTS(shown); i++)
	{
		const gchar *g = craft_pad_glyph(self, shown[i].key);

		if (g != NULL)
			g_string_append_printf(out, "%s %s %s", i > 0 ? "," : "", g, shown[i].what);
	}
	return g_string_free(out, FALSE);
}

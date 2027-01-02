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
 *
 * Valve's pads (0.53): with the Steam client closed, libregnum's
 * LrgInputSteamController reads the 2015 and 2026 Steam Controllers and
 * the Deck's controls straight from the kernel's hid-steam driver.  It is
 * merged in front of the ordinary gamepad source (craft_pad_set_steam()),
 * so its pad is slot 0 and the 2026 pad is named as itself
 * (steam-controller-2026).  Through it a role may also be a back grip
 * (back-left-upper L4, back-right-upper R4, back-left-lower L5,
 * back-right-lower R5), the quick access button or a trackpad click;
 * the gyro aims (LrgGyroAim, held still by a ratchet button) and the right
 * trackpad turns the view like a mouse.  Rumble goes through the pad's own
 * node.  Under the Steam client the pad is Steam's virtual one and none of
 * this applies.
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
	"client.controls.pad.train_reverse", "client.controls.pad.horn",
	"client.controls.pad.party_mark", "client.controls.pad.photo", "client.controls.pad.swap_hands",
	"client.controls.pad.drive_view", "client.controls.pad.go_inside",
	"client.controls.pad.light_head", "client.controls.pad.light_cars",
	"client.controls.pad.light_left", "client.controls.pad.light_right"
};

typedef struct
{
	gboolean             bound;
	gboolean             axis;
	gint                 code;
	gboolean             positive;
	LrgControllerControl extra;   /* a Valve pad's own control (a grip, quick access, a pad click), read from the steam source; UNKNOWN otherwise */
} PadBinding;

/* the roles only Valve's pads have, read through the steam source */
static const struct
{
	const gchar          *role;
	LrgControllerControl  control;
} extra_roles[] = {
	{ "back-left-upper", LRG_CONTROLLER_CONTROL_BACK_LEFT_UPPER },
	{ "back-right-upper", LRG_CONTROLLER_CONTROL_BACK_RIGHT_UPPER },
	{ "back-left-lower", LRG_CONTROLLER_CONTROL_BACK_LEFT_LOWER },
	{ "back-right-lower", LRG_CONTROLLER_CONTROL_BACK_RIGHT_LOWER },
	{ "quick-access", LRG_CONTROLLER_CONTROL_QUICK_ACCESS },
	{ "left-trackpad-click", LRG_CONTROLLER_CONTROL_LEFT_TRACKPAD_CLICK },
	{ "right-trackpad-click", LRG_CONTROLLER_CONTROL_RIGHT_TRACKPAD_CLICK }
};

/* the menus' buttons (0.70): fixed, so a game binding cannot lock a player
 * out of the screen that would undo it */
static const gchar *const nav_roles[CRAFT_N_PAD_NAV] = {
	"face-south", "face-east", "face-west", "face-north", "dpad-up", "dpad-down", "dpad-left", "dpad-right",
	"page-previous", "page-next", "view", "menu", "trigger-left", "trigger-right", "stick-left-click", "stick-right-click"
};

/* every role the controls screen offers; the menu button is not one: it
 * is always the way to the menus */
static const gchar *const capture_roles[] = {
	"face-south", "face-east", "face-west", "face-north", "trigger-left", "trigger-right", "page-previous", "page-next",
	"stick-left-click", "stick-right-click", "dpad-up", "dpad-down", "dpad-left", "dpad-right", "view",
	"back-left-upper", "back-right-upper", "back-left-lower", "back-right-lower", "quick-access",
	"left-trackpad-click", "right-trackpad-click"
};

struct _CraftPad
{
	LrgInput             *input;      /* (owned) */
	LrgControllerMonitor *monitor;    /* (owned) */
	LrgControllerRumble  *rumble;     /* (owned) (nullable) the pad's force feedback, opened on demand */
	LrgControllerFamily   family;     /* the pad's, or the host's when it is a Deck or a Frame */
	gchar                *roles[CRAFT_N_KEYS];
	PadBinding            bind[CRAFT_N_KEYS];
	PadBinding            nav[CRAFT_N_PAD_NAV];
	guint32               captured;   /* capture_roles held when last looked at, a bit each */
	PadBinding            hot_prev;
	PadBinding            hot_next;
	PadBinding            menu;
	gchar                *preset;     /* auto, deck, frame, none */
	gdouble               deadzone;
	gboolean              connected;
	/* Valve's pads (0.53) */
	LrgInputSteamController *steam;   /* (owned) (nullable) the hid-steam source, also a part of input */
	LrgGyroAim           *gyro;       /* (owned) */
	gchar                *gyro_mode;  /* always, off, touch */
	gchar                *ratchet_role;
	PadBinding            ratchet;
	PadBinding            quick;      /* a second way to the recipe book */
	gchar                *quick_role;
	gdouble               trackpad_speed;
	gboolean              pad_was_touched;
	gfloat                pad_last[2];
	gdouble               look[2];    /* degrees of yaw (right) and pitch (up) from the gyro and trackpad since the last craft_pad_look() */
};

static gboolean binding_down (CraftPad *self, const PadBinding *b);

/* whether slot 0 is a pad of the steam source (it comes first in the merge) */
static gboolean
steam_pad(
	CraftPad *self
){
	return self->steam != NULL && lrg_input_steam_controller_get_pad_count(self->steam) > 0;
}

static void
resolve(
	CraftPad    *self,
	const gchar *role,
	PadBinding  *out
){
	guint i;

	memset(out, 0, sizeof(*out));
	if (role == NULL || *role == '\0')
		return;
	out->bound = lrg_controller_preset_lookup(self->family, role, &out->axis, &out->code, &out->positive);
	if (out->bound)
		return;
	/* a grip, quick access or a pad click: only where the pad has it (and we read it) */
	for (i = 0; i < G_N_ELEMENTS(extra_roles); i++)
		if (g_strcmp0(extra_roles[i].role, role) == 0 && steam_pad(self) &&
		    lrg_controller_has_control(self->family, extra_roles[i].control))
		{
			out->bound = TRUE;
			out->extra = extra_roles[i].control;
		}
}

/* every binding again, for the family the pad (or the host) is now */
static void
rebind(
	CraftPad *self
){
	guint i;

	for (i = 0; i < CRAFT_N_KEYS; i++)
		resolve(self, self->roles[i], &self->bind[i]);
	for (i = 0; i < CRAFT_N_PAD_NAV; i++)
		resolve(self, nav_roles[i], &self->nav[i]);
	resolve(self, "page-previous", &self->hot_prev);
	resolve(self, "page-next", &self->hot_next);
	resolve(self, "menu", &self->menu);
	resolve(self, self->ratchet_role, &self->ratchet);
	resolve(self, self->quick_role, &self->quick);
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
	/* the gyro and trackpad of Valve's pads (0.53) */
	self->gyro = lrg_gyro_aim_new();
	self->gyro_mode = (config != NULL) ? craft_config_get_string(config, "client.controls.pad.gyro") : g_strdup("always");
	self->ratchet_role = (config != NULL) ? craft_config_get_string(config, "client.controls.pad.gyro_ratchet") : g_strdup("back-right-upper");
	self->quick_role = (config != NULL) ? craft_config_get_string(config, "client.controls.pad.quick") : g_strdup("quick-access");
	self->trackpad_speed = (config != NULL) ? craft_config_get_double(config, "client.controls.pad.trackpad_speed") : 180.0;
	if (config != NULL)
	{
		g_autofree gchar *space = craft_config_get_string(config, "client.controls.pad.gyro_space");

		lrg_gyro_aim_set_sensitivity(self->gyro, (gfloat)craft_config_get_double(config, "client.controls.pad.gyro_sensitivity"));
		lrg_gyro_aim_set_space(self->gyro, g_strcmp0(space, "local") == 0 ? LRG_GYRO_AIM_SPACE_LOCAL : LRG_GYRO_AIM_SPACE_PLAYER);
		lrg_gyro_aim_set_invert(self->gyro, FALSE, craft_config_get_boolean(config, "client.controls.pad.gyro_invert_y"));
	}
	else
	{
		lrg_gyro_aim_set_sensitivity(self->gyro, 2.0f);
		lrg_gyro_aim_set_space(self->gyro, LRG_GYRO_AIM_SPACE_PLAYER);
	}
	self->family = LRG_CONTROLLER_FAMILY_UNKNOWN;
	rebind(self);
	return self;
}

/**
 * craft_pad_set_steam: (skip)
 * @self: a pad
 * @steam: (nullable): the hid-steam source, already a part of the pad's
 *   input (an LrgInputMerge, in front of the gamepad source)
 *
 * Gives the pad Valve's pads' own controls: grips, quick access, trackpad
 * clicks, the gyro, the right trackpad as a mouse, and their rumble.  The
 * pad polls it once a frame (craft_pad_poll()).
 */
void
craft_pad_set_steam(
	CraftPad                *self,
	LrgInputSteamController *steam
){
	g_return_if_fail(self != NULL);
	g_clear_object(&self->steam);
	if (steam != NULL)
		self->steam = g_object_ref(steam);
	lrg_gyro_aim_reset(self->gyro);
	rebind(self);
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
	g_clear_object(&self->steam);
	g_clear_object(&self->input);
	g_clear_object(&self->gyro);
	for (i = 0; i < CRAFT_N_KEYS; i++)
		g_free(self->roles[i]);
	g_free(self->preset);
	g_free(self->gyro_mode);
	g_free(self->ratchet_role);
	g_free(self->quick_role);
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
 * craft_pad_option: (skip)
 * @key: an action
 *
 * Returns: (transfer none) (nullable): its client.controls.pad option,
 *   %NULL for an action a pad has no button for (walking is the stick)
 */
const gchar *
craft_pad_option(
	CraftKey key
){
	g_return_val_if_fail((guint)key < CRAFT_N_KEYS, NULL);
	return pad_keys[key];
}

/**
 * craft_pad_get_role: (skip)
 * @self: (nullable): a pad
 * @key: an action
 *
 * Returns: (transfer none) (nullable): the role it is bound to
 */
const gchar *
craft_pad_get_role(
	CraftPad *self,
	CraftKey  key
){
	g_return_val_if_fail((guint)key < CRAFT_N_KEYS, NULL);
	return (self != NULL) ? self->roles[key] : NULL;
}

/**
 * craft_pad_load_roles: (skip)
 * @self: (nullable): a pad
 * @config: the client's configuration
 *
 * Takes the bindings and the dead zone from @config again (the controls
 * screen changed them).
 */
void
craft_pad_load_roles(
	CraftPad    *self,
	CraftConfig *config
){
	guint i;

	if (self == NULL)
		return;
	for (i = 0; i < CRAFT_N_KEYS; i++)
		if (pad_keys[i] != NULL)
		{
			g_autofree gchar *role = craft_config_get_string(config, pad_keys[i]);

			craft_pad_set_role(self, (CraftKey)i, role);
		}
	craft_pad_set_deadzone(self, craft_config_get_double(config, "client.controls.pad.deadzone"));
}

/**
 * craft_pad_set_deadzone: (skip)
 * @self: (nullable): a pad
 * @deadzone: how far a stick moves before it counts, 0..0.9
 */
void
craft_pad_set_deadzone(
	CraftPad *self,
	gdouble   deadzone
){
	if (self != NULL)
		self->deadzone = CLAMP(deadzone, 0.0, 0.9);
}

/**
 * craft_pad_nav_down: (skip)
 * @self: (nullable): a pad
 * @nav: what a button does in the menus
 *
 * Returns: whether that button is held
 */
gboolean
craft_pad_nav_down(
	CraftPad    *self,
	CraftPadNav  nav
){
	return craft_pad_connected(self) && (guint)nav < CRAFT_N_PAD_NAV && binding_down(self, &self->nav[nav]);
}

/* the capture roles held now, a bit each */
static guint32
held_roles(
	CraftPad *self
){
	guint32 held = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(capture_roles); i++)
	{
		PadBinding b;

		resolve(self, capture_roles[i], &b);
		if (binding_down(self, &b))
			held |= 1u << i;
	}
	return held;
}

/**
 * craft_pad_capture_begin: (skip)
 * @self: (nullable): a pad
 *
 * An action waits for a button: those held now (the one that asked) do
 * not count until they are let go.
 */
void
craft_pad_capture_begin(
	CraftPad *self
){
	if (craft_pad_connected(self))
		self->captured = held_roles(self);
}

/**
 * craft_pad_capture: (skip)
 * @self: (nullable): a pad
 *
 * Returns: (transfer none) (nullable): the role of a button that went down
 *   since the last call, %NULL without one
 */
const gchar *
craft_pad_capture(
	CraftPad *self
){
	guint32 held;
	guint32 fresh;
	guint i;

	if (!craft_pad_connected(self))
		return NULL;
	held = held_roles(self);
	fresh = held & ~self->captured;
	self->captured = held;
	for (i = 0; i < G_N_ELEMENTS(capture_roles); i++)
		if (fresh & (1u << i))
			return capture_roles[i];
	return NULL;
}

/* the gyro and the right trackpad turn the view (Valve's pads): adds to look[] */
static void
steam_look(
	CraftPad *self
){
	gfloat x;
	gfloat y;
	gboolean touched = FALSE;
	gboolean clicked;

	if (!steam_pad(self))
		return;
	/* the right trackpad like a mouse: the thumb's movement since the last frame (the 2015
	 * pad's right trackpad is its right stick already, so only the Deck's and the 2026 pad's) */
	if (self->family != LRG_CONTROLLER_FAMILY_STEAM_CONTROLLER &&
	    lrg_input_steam_controller_get_trackpad(self->steam, 0, LRG_CONTROLLER_CONTROL_RIGHT_TRACKPAD, &x, &y, &touched, &clicked) &&
	    touched && isfinite(x) && isfinite(y))
	{
		if (self->pad_was_touched)
		{
			/* the whole pad is 2 wide: a full swipe turns trackpad_speed degrees */
			self->look[0] += (x - self->pad_last[0]) * 0.5 * self->trackpad_speed;
			self->look[1] -= (y - self->pad_last[1]) * 0.5 * self->trackpad_speed;
		}
		self->pad_last[0] = x;
		self->pad_last[1] = y;
	}
	self->pad_was_touched = touched;
	/* the gyro: always, or only with a thumb on the right trackpad; the ratchet holds it */
	if (g_strcmp0(self->gyro_mode, "off") != 0 && (g_strcmp0(self->gyro_mode, "touch") != 0 || touched))
	{
		LrgControllerMotion m;
		gfloat yaw = 0.0f;
		gfloat pitch = 0.0f;

		if (lrg_input_steam_controller_get_motion(self->steam, 0, &m))
		{
			lrg_gyro_aim_update(self->gyro, &m, binding_down(self, &self->ratchet), &yaw, &pitch);
			if (isfinite(yaw) && isfinite(pitch))
			{
				self->look[0] += yaw;
				self->look[1] += pitch;
			}
		}
	}
	else
		lrg_gyro_aim_reset(self->gyro);
}

/**
 * craft_pad_look: (skip)
 * @self: (nullable): a pad
 * @yaw: (out): degrees to turn right since the last call
 * @pitch: (out): degrees to look up
 *
 * What the gyro and the right trackpad of a Valve pad turned the view
 * (0.53); nothing on other pads.  Taking it clears it.
 */
void
craft_pad_look(
	CraftPad *self,
	gdouble  *yaw,
	gdouble  *pitch
){
	*yaw = 0.0;
	*pitch = 0.0;
	if (self == NULL)
		return;
	if (self->connected)
	{
		*yaw = CLAMP(self->look[0], -90.0, 90.0);
		*pitch = CLAMP(self->look[1], -90.0, 90.0);
	}
	self->look[0] = 0.0;
	self->look[1] = 0.0;
}

/**
 * craft_pad_has_gyro: (skip)
 * @self: (nullable): a pad
 *
 * Returns: whether the pad's gyro can be read (a Valve pad whose motion
 *   sensors node is readable)
 */
gboolean
craft_pad_has_gyro(
	CraftPad *self
){
	return craft_pad_connected(self) && steam_pad(self) && lrg_input_steam_controller_has_motion(self->steam, 0);
}

/**
 * craft_pad_poll: (skip)
 * @self: (nullable): a pad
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
	gboolean changed = FALSE;

	/* gamepads switched off (client.controls.pad.enabled): no pad at all */
	if (self == NULL)
		return FALSE;
	/* the steam source reads its event nodes when polled; the gamepad source reads raylib's state */
	if (self->steam != NULL)
		lrg_input_poll(LRG_INPUT(self->steam));
	lrg_controller_monitor_poll(self->monitor);
	connected = lrg_controller_monitor_is_connected(self->monitor);
	f = connected ? effective_family(self) : LRG_CONTROLLER_FAMILY_UNKNOWN;
	if (f != self->family || connected != self->connected)
	{
		self->family = f;
		self->connected = connected;
		g_clear_object(&self->rumble);
		lrg_gyro_aim_reset(self->gyro);
		self->pad_was_touched = FALSE;
		rebind(self);
		changed = TRUE;
	}
	if (self->connected)
		steam_look(self);
	return changed;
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
	if (b->extra != LRG_CONTROLLER_CONTROL_UNKNOWN)
		return self->steam != NULL && lrg_input_steam_controller_is_control_down(self->steam, 0, b->extra);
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
	if (b->extra != LRG_CONTROLLER_CONTROL_UNKNOWN)
		return self->steam != NULL && lrg_input_steam_controller_is_control_pressed(self->steam, 0, b->extra);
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
	/* (0.53) a Valve pad's quick access button opens the recipe book as well */
	if (key == CRAFT_KEY_RECIPE_BOOK && binding_pressed(self, &self->quick))
		return TRUE;
	return binding_pressed(self, &self->bind[key]);
}

/**
 * craft_pad_same: (skip)
 * @self: (nullable): a pad
 * @a: an action
 * @b: another
 *
 * Returns: whether both are on one button (0.121)
 */
gboolean
craft_pad_same(
	CraftPad *self,
	CraftKey  a,
	CraftKey  b
){
	const gchar *one = (self != NULL) ? craft_pad_get_role(self, a) : NULL;

	return one != NULL && *one != '\0' && g_strcmp0(one, craft_pad_get_role(self, b)) == 0;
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

/* what the pad's family calls the button (or stick direction) of a binding */
static const gchar *
binding_glyph(
	CraftPad         *self,
	const PadBinding *b
){
	if (b->extra != LRG_CONTROLLER_CONTROL_UNKNOWN)
		return lrg_controller_get_glyph(self->family, b->extra);
	return b->axis ? lrg_controller_get_axis_glyph(self->family, (GrlGamepadAxis)b->code)
	               : lrg_controller_get_button_glyph(self->family, (GrlGamepadButton)b->code);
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
	return b->bound ? binding_glyph(self, b) : NULL;
}

/**
 * craft_pad_role_label: (skip)
 * @self: (nullable): a pad
 * @role: (nullable): a role
 *
 * Returns: (transfer none): what this pad calls the role's button; the
 *   role itself with no pad to ask, or on one without that button; "-" for
 *   none
 */
const gchar *
craft_pad_role_label(
	CraftPad    *self,
	const gchar *role
){
	const gchar *glyph = NULL;

	if (role == NULL || *role == '\0')
		return "-";
	if (craft_pad_connected(self))
	{
		PadBinding b;

		resolve(self, role, &b);
		if (b.bound)
			glyph = binding_glyph(self, &b);
	}
	return glyph != NULL ? glyph : role;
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
	/* a Valve pad through its own node (the 2015 pad has none in the kernel: quietly nothing) */
	if (steam_pad(self))
	{
		lrg_input_steam_controller_rumble(self->steam, 0, CLAMP(strong, 0.0, 1.0), CLAMP(weak, 0.0, 1.0), MIN(ms, 65535u), NULL);
		return;
	}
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
	/* (0.53) Valve's pads read from the kernel: the gyro, or why not; lizard mode */
	if (steam_pad(self))
	{
		if (lrg_input_steam_controller_has_motion(self->steam, 0) && g_strcmp0(self->gyro_mode, "off") != 0)
			g_string_append(out, "; gyro aims");
		else if (self->family != LRG_CONTROLLER_FAMILY_STEAM_CONTROLLER && g_strcmp0(self->gyro_mode, "off") != 0)
			g_string_append(out, "; no gyro (its motion sensors are not readable: see the controllers docs)");
		if (self->family != LRG_CONTROLLER_FAMILY_STEAM_CONTROLLER)
			g_string_append(out, ". If it moves the mouse instead, hold its menu button for a moment");
	}
	return g_string_free(out, FALSE);
}

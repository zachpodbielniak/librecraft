/* craft-client-player.c - the local player: controls, movement, digging and placing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Movement is predicted here, against the client's copy of the world,
 * with libregnum's block-game AABB mover; the server checks it and puts
 * the player back when it disagrees.  Digging and placing show at once
 * and are corrected by the server's answer when refused.
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

/* ── key bindings ────────────────────────────────────────────────────── */

typedef struct
{
	const gchar *name;
	gint         code;
} KeyName;

/* mouse buttons share the code space, offset so they never clash */
#define MOUSE_BASE CRAFT_INPUT_MOUSE_BASE

static const KeyName key_names[] = {
	{ "SPACE", KEY_SPACE }, { "ESCAPE", KEY_ESCAPE }, { "ENTER", KEY_ENTER }, { "TAB", KEY_TAB },
	{ "BACKSPACE", KEY_BACKSPACE }, { "LEFT_SHIFT", KEY_LEFT_SHIFT }, { "RIGHT_SHIFT", KEY_RIGHT_SHIFT },
	{ "LEFT_CONTROL", KEY_LEFT_CONTROL }, { "RIGHT_CONTROL", KEY_RIGHT_CONTROL },
	{ "LEFT_ALT", KEY_LEFT_ALT }, { "RIGHT_ALT", KEY_RIGHT_ALT }, { "UP", KEY_UP }, { "DOWN", KEY_DOWN },
	{ "LEFT", KEY_LEFT }, { "RIGHT", KEY_RIGHT }, { "SLASH", KEY_SLASH }, { "COMMA", KEY_COMMA }, { "PERIOD", KEY_PERIOD }, { "GRAVE", KEY_GRAVE },
	{ "F1", KEY_F1 }, { "F2", KEY_F2 }, { "F3", KEY_F3 }, { "F4", KEY_F4 }, { "F5", KEY_F5 },
	{ "F6", KEY_F6 }, { "F7", KEY_F7 }, { "F8", KEY_F8 }, { "F9", KEY_F9 }, { "F10", KEY_F10 },
	{ "F11", KEY_F11 }, { "F12", KEY_F12 },
	{ "MOUSE_LEFT", MOUSE_BASE + MOUSE_BUTTON_LEFT }, { "MOUSE_RIGHT", MOUSE_BASE + MOUSE_BUTTON_RIGHT },
	{ "MOUSE_MIDDLE", MOUSE_BASE + MOUSE_BUTTON_MIDDLE },
	/* (0.70) an action without a key */
	{ "NONE", CRAFT_KEY_CODE_NONE }
};

static const gchar *const key_options[CRAFT_N_KEYS] = {
	"client.controls.keys.forward", "client.controls.keys.back", "client.controls.keys.left",
	"client.controls.keys.right", "client.controls.keys.jump", "client.controls.keys.sneak",
	"client.controls.keys.sprint", "client.controls.keys.attack", "client.controls.keys.use",
	"client.controls.keys.pick_block", "client.controls.keys.inventory", "client.controls.keys.drop",
	"client.controls.keys.chat", "client.controls.keys.command", "client.controls.keys.debug",
	"client.controls.keys.screenshot", "client.controls.keys.fullscreen",
	"client.controls.keys.reload", "client.controls.keys.zoom", "client.controls.keys.research",
	"client.controls.keys.recipe_book", "client.controls.keys.tracker",
	"client.controls.keys.train_reverse", "client.controls.keys.horn",
	"client.controls.keys.party_mark", "client.controls.keys.photo", "client.controls.keys.swap_hands",
	"client.controls.keys.drive_view", "client.controls.keys.go_inside",
	"client.controls.keys.light_head", "client.controls.keys.light_cars",
	"client.controls.keys.light_left", "client.controls.keys.light_right"
};

static gint key_code(const gchar *name);

/**
 * craft_client_key_code: (skip)
 * @name: a key as the configuration names it ("E", "LEFT_SHIFT", "MOUSE_LEFT")
 *
 * Returns: its code, a mouse button's from %CRAFT_INPUT_MOUSE_BASE on; -1
 *   for a name nobody knows (0.97)
 */
gint
craft_client_key_code(
	const gchar *name
){
	return key_code(name);
}

/*
 * key_code:
 *
 * A raylib key (or mouse button + MOUSE_BASE) for a configured name:
 * single letters and digits map directly, the rest by table.  -1 when
 * the name is unknown.
 */
static gint
key_code(
	const gchar *name
){
	guint i;

	if (name == NULL || *name == '\0')
		return -1;
	if (name[1] == '\0' && g_ascii_isalpha(name[0]))
		return KEY_A + (g_ascii_toupper(name[0]) - 'A');
	if (name[1] == '\0' && g_ascii_isdigit(name[0]))
		return KEY_ZERO + (name[0] - '0');
	for (i = 0; i < G_N_ELEMENTS(key_names); i++)
	{
		if (g_ascii_strcasecmp(key_names[i].name, name) == 0)
			return key_names[i].code;
	}
	return -1;
}

/**
 * craft_client_key_option: (skip)
 * @key: an action
 *
 * Returns: (transfer none): its client.controls.keys option
 */
const gchar *
craft_client_key_option(
	CraftKey key
){
	g_return_val_if_fail(key < CRAFT_N_KEYS, NULL);
	return key_options[key];
}

/**
 * craft_client_key_name: (skip)
 * @code: a raylib key, or a mouse button + 1000
 *
 * The configuration name of a key: what key_code() reads back.
 *
 * Returns: (transfer full) (nullable): the name, or %NULL for a key the
 *   configuration cannot name
 */
gchar *
craft_client_key_name(
	gint code
){
	guint i;

	if (code >= KEY_A && code <= KEY_Z)
		return g_strdup_printf("%c", 'A' + (code - KEY_A));
	if (code >= KEY_ZERO && code <= KEY_NINE)
		return g_strdup_printf("%c", '0' + (code - KEY_ZERO));
	for (i = 0; i < G_N_ELEMENTS(key_names); i++)
		if (key_names[i].code == code)
			return g_strdup(key_names[i].name);
	return NULL;
}

/**
 * craft_client_poll_binding: (skip)
 *
 * For rebinding: the key or mouse button that went down this frame, when
 * the configuration can name it.  Escape is not offered (it leaves
 * menus).
 *
 * Returns: its code, or -1
 */
gint
craft_client_poll_binding(void)
{
	gint key;
	gint b;

	for (b = MOUSE_BUTTON_LEFT; b <= MOUSE_BUTTON_MIDDLE; b++)
		if (IsMouseButtonPressed(b))
			return MOUSE_BASE + b;
	while ((key = GetKeyPressed()) != 0)
	{
		g_autofree gchar *name = NULL;

		if (key == KEY_ESCAPE)
			continue;
		name = craft_client_key_name(key);
		if (name != NULL)
			return key;
	}
	return -1;
}

/**
 * craft_client_load_keys: (skip)
 * @self: the client
 *
 * Reads the key bindings; an unknown name keeps the schema default.
 */
void
craft_client_load_keys(
	CraftClient *self
){
	guint i;

	for (i = 0; i < CRAFT_N_KEYS; i++)
	{
		g_autofree gchar *name = craft_config_get_string(self->config, key_options[i]);
		gint code = key_code(name);

		if (code < 0)
		{
			const CraftConfigOption *opt = craft_config_schema_lookup(key_options[i]);

			g_warning("%s: unknown key \"%s\"; using %s", key_options[i], name, opt->default_value);
			code = key_code(opt->default_value);
		}
		self->keys[i] = code;
	}
	self->sensitivity = craft_config_get_double(self->config, "client.controls.mouse_sensitivity");
	self->invert_y = craft_config_get_boolean(self->config, "client.controls.invert_y");
}

/**
 * craft_client_key_down: (skip)
 * @self: the client
 * @key: an action
 *
 * Returns: whether its key or button is held
 */
gboolean
craft_client_key_down(
	CraftClient *self,
	CraftKey     key
){
	/* (0.88) the camera is flown with them, the player stands still */
	if (self->photo != NULL)
		return FALSE;
	return craft_client_key_held(self, key);
}

/**
 * craft_client_key_held: (skip)
 * @self: the client
 * @key: an action
 *
 * craft_client_key_down() for what works in photo mode too.
 *
 * Returns: whether its key or button is held
 */
gboolean
craft_client_key_held(
	CraftClient *self,
	CraftKey     key
){
	gint code = self->keys[key];

	/* (0.51) or its gamepad button */
	if (!craft_ui_takes_pad() && craft_pad_down(self->pad, key))
		return TRUE;
	if (code >= MOUSE_BASE)
		return IsMouseButtonDown(code - MOUSE_BASE);
	return code > 0 && IsKeyDown(code);
}

/**
 * craft_client_key_pressed: (skip)
 * @self: the client
 * @key: an action
 *
 * Returns: whether its key or button went down this frame
 */
gboolean
craft_client_key_pressed(
	CraftClient *self,
	CraftKey     key
){
	if (self->photo != NULL)
		return FALSE;
	return craft_client_key_hit(self, key);
}

/* whether what one drives has the controller's button of @key for itself: the
 * view and the way inside in any seat, the lights in a train's cab (0.127),
 * and nowhere else */
static gboolean
taken_by_cab(
	CraftClient *self,
	CraftKey     key
){
	static const CraftKey cab[] = {
		CRAFT_KEY_DRIVE_VIEW, CRAFT_KEY_GO_INSIDE, CRAFT_KEY_LIGHT_HEAD, CRAFT_KEY_LIGHT_CARS, CRAFT_KEY_LIGHT_LEFT, CRAFT_KEY_LIGHT_RIGHT
	};
	gboolean train = self->train_driving && self->train != 0;
	guint n = train ? G_N_ELEMENTS(cab) : self->driving ? 2 : 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cab); i++)
		if (key == cab[i])
			return i >= 2 && !train;
	for (i = 0; i < n; i++)
		if (craft_pad_same(self->pad, key, cab[i]))
			return TRUE;
	return FALSE;
}

/**
 * craft_client_key_hit: (skip)
 * @self: the client
 * @key: an action
 *
 * craft_client_key_pressed() for what works in photo mode too.
 *
 * Returns: whether its key or button went down this frame
 */
gboolean
craft_client_key_hit(
	CraftClient *self,
	CraftKey     key
){
	gint code = self->keys[key];

	/* (0.121) in a cab some buttons of a controller mean something else than on
	 * foot: they do not open the recipe book as well */
	if (!craft_ui_takes_pad() && craft_pad_pressed(self->pad, key) && !taken_by_cab(self, key))
		return TRUE;
	if (code >= MOUSE_BASE)
		return IsMouseButtonPressed(code - MOUSE_BASE);
	return code > 0 && IsKeyPressed(code);
}

/* ── looking ─────────────────────────────────────────────────────────── */

/**
 * craft_client_eye: (skip)
 * @self: the client
 * @eye: (out) (array fixed-size=3): the eye position
 * @dir: (out) (array fixed-size=3): the unit view direction
 *
 * What the picture is seen from: the player's eye, photo mode's camera, or
 * the one behind what they drive (0.121).
 */
void
craft_client_eye(
	CraftClient *self,
	gdouble  *eye,
	gdouble  *dir
){
	if (!craft_client_photo_eye(self, eye, dir) && !craft_client_chase_eye(self, eye, dir))
		craft_client_player_eye(self, eye, dir);
}

/**
 * craft_client_player_eye: (skip)
 * @self: the client
 * @eye: (out) (array fixed-size=3): the eye position
 * @dir: (out) (array fixed-size=3): the unit view direction
 *
 * The player's own eye, wherever photo mode's camera is.
 */
void
craft_client_player_eye(
	CraftClient *self,
	gdouble  *eye,
	gdouble  *dir
){
	gdouble yaw = self->yaw * G_PI / 180.0;
	gdouble pitch = self->pitch * G_PI / 180.0;

	eye[0] = self->pos[0];
	/* seated in a vehicle the eye is lower: a sitting player's */
	eye[1] = self->pos[1] + ((self->vehicle != 0 || self->train != 0) ? CRAFT_CLIENT_SEATED_EYE : CRAFT_PLAYER_EYE_HEIGHT);
	eye[2] = self->pos[2];
	dir[0] = -sin(yaw) * cos(pitch);
	dir[1] = sin(pitch);
	dir[2] = -cos(yaw) * cos(pitch);
}

/* ── moving ──────────────────────────────────────────────────────────── */

#define GRAVITY        (32.0)
#define TERMINAL_SPEED (78.0)
#define JUMP_SPEED     (9.0)
#define WALK_SPEED     (4.317)
#define SPRINT_SPEED   (5.612)
#define SNEAK_SPEED    (1.31)
#define FLY_SPEED      (10.9)
#define FLY_SPRINT     (21.6)
#define BODY_DENSITY   (880.0)  /* kg/m^3: floats in water with the head out */
#define SWIM_ACCEL     (24.0)   /* jump/sneak in fluid, blocks per second squared */
#define SWIM_SPEED     (4.0)    /* fastest swimming up or down */
#define CLIMB_OUT      (6.5)    /* the push out of fluid at a ledge */
#define CLIMB_BANK     (8.7)    /* and at one a block higher than the surface: 1.18 blocks up (0.97) */

/*
 * ground_ready:
 *
 * Physics waits until the chunks around the feet arrived: unloaded
 * chunks read as air, and falling through the world while they stream in
 * is no fun.
 */
static gboolean
ground_ready(
	CraftClient *self
){
	CraftChunkPos c;

	craft_chunk_pos_from_block((gint)floor(self->pos[0]), (gint)floor(self->pos[1]), (gint)floor(self->pos[2]), &c);
	return lrg_voxel_world_has_chunk(self->world, c.x, c.y, c.z) &&
	       (c.y <= (self->min_y >> CRAFT_CHUNK_SHIFT) || lrg_voxel_world_has_chunk(self->world, c.x, c.y - 1, c.z));
}

#define SHOULDER       (0.31)   /* how far off a doorway one may be and still go in */

/*
 * into_the_doorway:
 *
 * Somebody walking at a doorway who catches its frame by less than a
 * shoulder is let in: a step to the side, no more than @most this frame.
 * Doors of trains and campers stand anywhere between the world's blocks, so
 * one walked at their middle and stuck (0.97).
 */
static void
into_the_doorway(
	CraftClient *self,
	gdouble      ux,
	gdouble      uz,
	gdouble      most
){
	gdouble from[3] = { self->pos[0], self->pos[1], self->pos[2] };
	guint i;

	for (i = 0; i < 6; i++)
	{
		gdouble side = (i % 2 == 0 ? 1.0 : -1.0) * SHOULDER * (i / 2 + 1) / 3.0;
		gdouble over[3] = { -uz * side, 0.0, ux * side };
		gdouble on[3] = { ux * 0.4, 0.0, uz * 0.4 };
		LrgVoxelMoveD mv;
		gboolean opens;

		craft_client_rv_move(self, over, &mv);
		memcpy(self->pos, mv.position, sizeof from);
		craft_client_rv_move(self, on, &mv);
		opens = (mv.position[0] - self->pos[0]) * ux + (mv.position[2] - self->pos[2]) * uz > 0.35;
		memcpy(self->pos, from, sizeof from);
		if (!opens)
			continue;
		side = CLAMP(side, -most, most);
		over[0] = -uz * side;
		over[2] = ux * side;
		craft_client_rv_move(self, over, &mv);
		self->pos[0] = mv.position[0];
		self->pos[2] = mv.position[2];
		return;
	}
}

/*
 * open_view:
 *
 * Which way one sees furthest from here: a game that begins (0.97) with
 * one's nose against a wall begins badly.  A little to either side counts
 * as well, so it is not through a crack.
 */
static gdouble
open_view(
	CraftClient *self
){
	gdouble far[16];
	gdouble eye[3] = { self->pos[0], self->pos[1] + CRAFT_PLAYER_EYE_HEIGHT, self->pos[2] };
	guint best = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(far); i++)
	{
		gdouble a = i * 2.0 * G_PI / G_N_ELEMENTS(far);
		gdouble dir[3] = { -sin(a), 0.0, -cos(a) };
		LrgVoxelRayHit hit;
		guint id;

		far[i] = lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, eye[0], eye[1], eye[2], dir[0], dir[1], dir[2], 40.0, &hit)
		         ? hit.distance : 40.0;
		if (craft_client_rv_aim(self, eye, dir, far[i], &hit, &id))
			far[i] = hit.distance;
	}
#define SEEN(I) (2.0 * far[I] + far[((I) + 1) % G_N_ELEMENTS(far)] + far[((I) + G_N_ELEMENTS(far) - 1) % G_N_ELEMENTS(far)])
	for (i = 1; i < G_N_ELEMENTS(far); i++)
		if (SEEN(i) > SEEN(best) + 1.0)
			best = i;
#undef SEEN
	return best * 360.0 / G_N_ELEMENTS(far);
}

/**
 * craft_client_move_steps: (skip)
 * @dt: the time a picture took, seconds
 *
 * A jump is worked out in steps of a sixtieth of a second at most (0.97):
 * in one step a picture it was 1.2 blocks high at sixty pictures a second
 * and 0.8 at ten, and on a slow machine nobody got up a single block.
 *
 * Returns: in how many steps to move for it, 1 or more
 */
guint
craft_client_move_steps(
	gdouble dt
){
	return (guint)CLAMP(ceil(dt * 60.0 - 1e-6), 1.0, 12.0);
}

/*
 * move_player:
 *
 * Walking with gravity in survival, free flight in creative (double tap
 * jump) and spectator (which also passes through blocks).  In fluid the
 * body is buoyed up by the fluid it displaces (BODY_DENSITY against the
 * fluid's: it floats in water with the head out, high in lava, and sinks
 * slowly in crude oil), slowed by the fluid's drag and carried by its
 * current; jump swims up, sneak dives, and jumping against a ledge
 * climbs out.
 */
static void
move_player(
	CraftClient *self,
	gdouble   dt,
	gboolean  first
){
	gdouble yaw = self->yaw * G_PI / 180.0;
	gdouble fx = -sin(yaw);
	gdouble fz = -cos(yaw);
	gdouble wx = 0.0;
	gdouble wz = 0.0;
	gdouble len;
	gdouble speed;
	gboolean can_input = self->photo == NULL && !self->chat_open && !self->paused && !self->inventory_open && !self->book_open && !self->research_open && !self->board_open;
	gboolean spectator = (self->mode == CRAFT_GAME_MODE_SPECTATOR);
	LrgVoxelFluidSample wet;
	gboolean swimming = FALSE;

	if (can_input)
	{
		if (craft_client_key_down(self, CRAFT_KEY_FORWARD)) { wx += fx; wz += fz; }
		if (craft_client_key_down(self, CRAFT_KEY_BACK)) { wx -= fx; wz -= fz; }
		if (craft_client_key_down(self, CRAFT_KEY_LEFT)) { wx += fz; wz -= fx; }
		if (craft_client_key_down(self, CRAFT_KEY_RIGHT)) { wx -= fz; wz += fx; }
		/* (0.51) the left stick, as far as it is pushed */
		if (craft_pad_connected(self->pad) && !craft_ui_takes_pad())
		{
			gdouble sx;
			gdouble sy;

			craft_pad_stick(self->pad, FALSE, &sx, &sy);
			if (fabs(sx) < 0.5 && fabs(sy) < 0.5)
			{
				/* the keys above took half pushes and more: here the gentle ones */
				wx += fx * -sy - fz * sx;
				wz += fz * -sy + fx * sx;
			}
		}

		/* creative: double tap jump to start or stop flying */
		if (first && craft_client_key_pressed(self, CRAFT_KEY_JUMP) && self->mode == CRAFT_GAME_MODE_CREATIVE)
		{
			gdouble now = GetTime();

			if (now - self->last_jump_tap < 0.3)
			{
				self->flying = !self->flying;
				self->vel[1] = 0.0;
			}
			self->last_jump_tap = now;
		}
	}
	if (spectator)
		self->flying = TRUE;
	else if (self->mode == CRAFT_GAME_MODE_SURVIVAL)
		self->flying = FALSE;

	len = sqrt(wx * wx + wz * wz);
	if (len > 0.0)
	{
		wx /= len;
		wz /= len;
	}
	if (self->flying)
		speed = (can_input && craft_client_key_down(self, CRAFT_KEY_SPRINT)) ? FLY_SPRINT : FLY_SPEED;
	else if (can_input && craft_client_key_down(self, CRAFT_KEY_SNEAK))
		speed = SNEAK_SPEED;
	else
		speed = (can_input && craft_client_key_down(self, CRAFT_KEY_SPRINT)) ? SPRINT_SPEED : WALK_SPEED;
	self->vel[0] = wx * speed;
	self->vel[2] = wz * speed;

	/* what the body is in, and what the eyes are under */
	memset(&wet, 0, sizeof(wet));
	if (!spectator)
	{
		gdouble lo[3] = { self->pos[0] - CRAFT_PLAYER_HALF_WIDTH, self->pos[1], self->pos[2] - CRAFT_PLAYER_HALF_WIDTH };
		gdouble hi[3] = { self->pos[0] + CRAFT_PLAYER_HALF_WIDTH, self->pos[1] + CRAFT_PLAYER_HEIGHT,
		                  self->pos[2] + CRAFT_PLAYER_HALF_WIDTH };

		swimming = lrg_voxel_fluid_sample_box(self->world, lo, hi, &wet) && !self->flying;
	}
	/* splashes on falling in, and a wake while swimming at the surface */
	craft_client_splash_player(self, self->swim_fraction, &wet, dt);
	self->swim_fluid = wet.fluid;
	self->swim_fraction = wet.fraction;
	self->eye_fluid = spectator ? LRG_VOXEL_AIR
	                  : lrg_voxel_fluid_at_point(self->world, self->pos[0], self->pos[1] + CRAFT_PLAYER_EYE_HEIGHT,
	                                             self->pos[2], NULL);

	if (swimming)
	{
		gdouble f = wet.fraction;
		gdouble slow = 0.35 + 0.35 * wet.viscosity;   /* water 0.7, oil 0.5, lava 0.4 */
		gdouble drag = (2.0 + 8.0 * (1.0 - wet.viscosity)) * f;
		gdouble push = MIN(1.0, f * 1.5);
		/* (0.94) fins: half as fast again, once one swims */
		gdouble kick = (f > 0.6 && craft_client_wears(self, "swim_fins")) ? 1.5 : 1.0;

		/* wading and swimming are slower; the current carries */
		self->vel[0] = self->vel[0] * (1.0 - f * (1.0 - slow)) * kick + wet.flow[0] * push;
		self->vel[2] = self->vel[2] * (1.0 - f * (1.0 - slow)) * kick + wet.flow[2] * push;

		/* gravity against the lift of the displaced fluid, then strokes */
		self->vel[1] += (GRAVITY * (wet.density / BODY_DENSITY) * f - GRAVITY) * dt + wet.flow[1] * push * dt;
		if (can_input && craft_client_key_down(self, CRAFT_KEY_JUMP))
			self->vel[1] = MIN(self->vel[1] + SWIM_ACCEL * kick * dt, MAX(self->vel[1], SWIM_SPEED * kick));
		if (can_input && craft_client_key_down(self, CRAFT_KEY_SNEAK))
			self->vel[1] = MAX(self->vel[1] - SWIM_ACCEL * kick * dt, MIN(self->vel[1], -SWIM_SPEED * kick));
		self->vel[1] *= exp(-drag * dt);
		/* standing in shallow fluid still jumps */
		if (can_input && self->on_ground && f < 0.5 && craft_client_key_down(self, CRAFT_KEY_JUMP))
			self->vel[1] = MAX(self->vel[1], JUMP_SPEED * (1.0 - f));
		self->vel[1] = CLAMP(self->vel[1], -TERMINAL_SPEED, JUMP_SPEED);
	}
	else if (self->flying)
	{
		self->vel[1] = 0.0;
		if (can_input && craft_client_key_down(self, CRAFT_KEY_JUMP))
			self->vel[1] = speed * 0.75;
		if (can_input && craft_client_key_down(self, CRAFT_KEY_SNEAK))
			self->vel[1] = -speed * 0.75;
	}
	else
	{
		if (can_input && self->on_ground && craft_client_key_down(self, CRAFT_KEY_JUMP))
			self->vel[1] = JUMP_SPEED;
		/* (0.52) the Moon pulls a sixth as hard: jumps go high and land soft */
		self->vel[1] = MAX(self->vel[1] - GRAVITY * craft_dimension_gravity(craft_dimension_at(self->pos[0], self->pos[2])) * dt, -TERMINAL_SPEED);
	}

	if (spectator)
	{
		self->pos[0] += self->vel[0] * dt;
		self->pos[1] += self->vel[1] * dt;
		self->pos[2] += self->vel[2] * dt;
		self->on_ground = FALSE;
		return;
	}
	{
		gdouble motion[3];
		LrgVoxelMoveD mv;
		gboolean wanted;

		/* in double: exact however far from the origin the player walks */
		motion[0] = self->vel[0] * dt;
		motion[1] = self->vel[1] * dt;
		motion[2] = self->vel[2] * dt;
		/* 0.60: a camper's floor and walls first, then the world */
		craft_client_rv_move(self, motion, &mv);
		/* hardly any of the way they wanted to go: past a door's frame? */
		wanted = len > 0.0 && mv.grounded && !swimming && !self->flying && !craft_client_key_down(self, CRAFT_KEY_SNEAK) &&
		         (mv.hit_x || mv.hit_z) &&
		         (mv.position[0] - self->pos[0]) * wx + (mv.position[2] - self->pos[2]) * wz < 0.25 * speed * dt;
		self->pos[0] = mv.position[0];
		self->pos[1] = mv.position[1];
		self->pos[2] = mv.position[2];
		self->on_ground = mv.grounded;
		self->touched_ground = self->touched_ground || mv.grounded;
		if (wanted)
			into_the_doorway(self, wx, wz, 0.6 * speed * dt);
		if (mv.hit_y)
			self->vel[1] = 0.0;
		/* swimming into a ledge with jump held: climb out */
		if (swimming && (mv.hit_x || mv.hit_z) && can_input && craft_client_key_down(self, CRAFT_KEY_JUMP))
		{
			/* (a bank a block above the water could not be got onto at all: the
			 * push ended a hand's breadth under its edge) */
			gint fx = (gint)floor(self->pos[0] + wx * 0.6);
			gint fz = (gint)floor(self->pos[2] + wz * 0.6);
			gint fy = (gint)floor(self->pos[1]) + 1;
			gboolean bank = lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(self->world, fx, fy, fz)) &&
			                !lrg_voxel_block_registry_is_collidable(self->registry, lrg_voxel_world_get_voxel(self->world, fx, fy + 1, fz));

			self->vel[1] = MAX(self->vel[1], bank ? CLIMB_BANK : CLIMB_OUT);
		}
		if (self->on_ground && self->flying && self->mode == CRAFT_GAME_MODE_CREATIVE &&
		    !(can_input && craft_client_key_down(self, CRAFT_KEY_JUMP)))
			self->flying = FALSE;
	}
}

/* ── digging and placing ─────────────────────────────────────────────── */


/**
 * craft_client_held: (skip)
 * @self: the client
 *
 * Returns: (transfer none) (nullable): what the selected hotbar slot holds
 */
const CraftItemDef *
craft_client_held(
	CraftClient *self
){
	const CraftItemStack *st = &self->inv[self->selected];

	if (craft_item_stack_is_empty(st))
		return NULL;
	return craft_item_registry_get(self->items, st->item);
}

/**
 * craft_client_offhand: (skip)
 * @self: the client
 *
 * Returns: (transfer none) (nullable): what the off hand holds (0.95)
 */
const CraftItemDef *
craft_client_offhand(
	CraftClient *self
){
	const CraftItemStack *st = &self->armour[CRAFT_ARMOUR_OFFHAND];

	return craft_item_stack_is_empty(st) ? NULL : craft_item_registry_get(self->items, st->item);
}

/**
 * craft_client_offhand_acts: (skip)
 * @self: the client
 *
 * The use key is the hand's.  When the hand has nothing to do with it (it is
 * empty, or holds a tool, a weapon or a flashlight), it is the off hand's,
 * if that holds a block to place, or food or medicine: torches in one hand
 * and a pickaxe in the other.
 *
 * Returns: whether the use key is the off hand's now (0.95)
 */
gboolean
craft_client_offhand_acts(
	CraftClient *self
){
	const CraftItemDef *hand = craft_client_held(self);
	const CraftItemDef *off = craft_client_offhand(self);

	if (off == NULL || (off->kind != CRAFT_ITEM_KIND_BLOCK && off->kind != CRAFT_ITEM_KIND_FOOD && off->heal <= 0.0))
		return FALSE;
	return hand == NULL || hand->kind == CRAFT_ITEM_KIND_TOOL || (hand->kind == CRAFT_ITEM_KIND_MATERIAL && hand->beam > 0) ||
	       (self->combat != NULL && craft_combat_table_weapon(self->combat, hand->id) != NULL);
}

/**
 * craft_client_set_selected: (skip)
 * @self: the client
 * @slot: a hotbar slot
 */
void
craft_client_set_selected(
	CraftClient *self,
	guint        slot
){
	if (slot >= CRAFT_HOTBAR_SIZE || slot == self->selected)
		return;
	self->selected = slot;
	self->digging = FALSE;
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_SELECT_SLOT, "(u)", slot));
}

/*
 * ray_box:
 *
 * Distance along a ray to an axis-aligned box, or -1 when it misses.
 */
static gdouble
ray_box(
	const gdouble *o,
	const gdouble *d,
	const gdouble *lo,
	const gdouble *hi
){
	gdouble tmin = 0.0;
	gdouble tmax = 1e9;
	guint a;

	for (a = 0; a < 3; a++)
	{
		if (fabs(d[a]) < 1e-9)
		{
			if (o[a] < lo[a] || o[a] > hi[a])
				return -1.0;
			continue;
		}
		{
			gdouble t1 = (lo[a] - o[a]) / d[a];
			gdouble t2 = (hi[a] - o[a]) / d[a];

			if (t1 > t2)
			{
				gdouble t = t1;

				t1 = t2;
				t2 = t;
			}
			tmin = MAX(tmin, t1);
			tmax = MIN(tmax, t2);
			if (tmin > tmax)
				return -1.0;
		}
	}
	return tmin;
}

/* the creatures' hit boxes: half a side and height */
static const struct { const gchar *kind; gdouble half; gdouble height; } creature_sizes[] = {
	{ "zombie",          0.3,  1.95 },
	{ "zombie_runner",   0.3,  1.85 },
	{ "zombie_brute",    0.55, 2.4 },
	{ "zombie_screamer", 0.3,  1.9 },
	{ "zombie_crawler",  0.45, 0.7 },
	{ "ash_wraith",      0.3,  2.1 },
	{ "magma_brute",     0.5,  2.2 },
	{ "spider",          0.7,  0.9 },
	{ "cow",             0.45, 1.4 },
	{ "tnt",             0.49, 0.98 },
	{ "trader_fuel",     0.35, 1.8 },
	{ "trader_merchant", 0.35, 1.8 },
	{ "trader_deep",     0.35, 1.8 },
	/* (0.77) these were missing: the crosshair went through them, so they
	 * could be neither used nor hit by hand */
	{ "human",           0.35, 1.8 },
	{ "robot",           0.45, 0.95 },
	{ "pig",             0.45, 0.9 },
	{ "chicken",         0.25, 0.7 },
	{ "sheep",           0.45, 1.3 },
	{ "scrap_golem",     0.6,  2.4 },
	{ "sentinel",        0.5,  1.3 },
	{ "cinder_crawler",  0.7,  0.8 },
	{ "cinder_colossus", 1.4,  5.0 },
	/* (0.96) missing as well: nobody could open one.  A little taller than it
	 * looks: it lies on the ground, where the block behind it is close */
	{ "body",            0.6,  0.5 }
};

/**
 * craft_client_creature_size: (skip)
 * @kind: an entity's kind
 * @hw: (out): half a side of its hit box, 0 for what is not a creature
 * @h: (out): its height, 0 for what is not a creature
 *
 * The hit box the crosshair finds a creature by (the server checks reach
 * only).  A kind without one can be neither used nor hit by hand.
 */
void
craft_client_creature_size(
	const gchar *kind,
	gdouble     *hw,
	gdouble     *h
){
	guint i;

	*hw = 0.0;
	*h = 0.0;
	for (i = 0; i < G_N_ELEMENTS(creature_sizes); i++)
		if (g_strcmp0(kind, creature_sizes[i].kind) == 0)
		{
			*hw = creature_sizes[i].half;
			*h = creature_sizes[i].height;
			return;
		}
}

/*
 * aimed_entity:
 *
 * The creature or player under the crosshair within attack reach and
 * nearer than @block_dist, or 0.
 */
static guint
aimed_entity(
	CraftClient   *self,
	const gdouble *eye,
	const gdouble *dir,
	gdouble        block_dist
){
	GHashTableIter iter;
	gpointer v;
	guint best = 0;
	gdouble best_t = MIN(block_dist, 4.0);

	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftClientEntity *e = v;
		gdouble hw;
		gdouble h;
		gdouble lo[3];
		gdouble hi[3];
		gdouble t;

		/* a camper (0.60) is aimed at block by block, through its interior */
		if (craft_client_rv_is_camper(self, e->id))
			continue;
		craft_client_creature_size(e->kind, &hw, &h);
		if (craft_client_vehicle_spec(self, e) != NULL)
		{
			hw = craft_client_vehicle_spec(self, e)->half_width + 0.3;
			h = craft_client_vehicle_spec(self, e)->height;
		}
		if (h <= 0.0)
			continue;
		lo[0] = e->pos[0] - hw; lo[1] = e->pos[1]; lo[2] = e->pos[2] - hw;
		hi[0] = e->pos[0] + hw; hi[1] = e->pos[1] + h; hi[2] = e->pos[2] + hw;
		t = ray_box(eye, dir, lo, hi);
		if (t >= 0.0 && t < best_t)
		{
			best_t = t;
			best = e->id;
		}
	}
	g_hash_table_iter_init(&iter, self->players);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftRemotePlayer *p = v;
		gdouble lo[3] = { p->pos[0] - 0.3, p->pos[1], p->pos[2] - 0.3 };
		gdouble hi[3] = { p->pos[0] + 0.3, p->pos[1] + 1.8, p->pos[2] + 0.3 };
		gdouble t = ray_box(eye, dir, lo, hi);

		if (t >= 0.0 && t < best_t)
		{
			best_t = t;
			best = p->id;
		}
	}
	return best;
}

/* something for oneself, whatever one looks at */
static gboolean
taken_in(
	CraftClient        *self,
	const CraftItemDef *held
){
	/* (0.97) what one wears as well: it goes on by the use key.  Only inside,
	 * where every wall is in reach: from outside one means the car */
	const CraftArmourSpec *worn = (held != NULL && self->combat != NULL && craft_client_rv_indoors(self)) ? craft_combat_table_armour(self->combat, held->id) : NULL;

	return held != NULL && ((worn != NULL && (gint)worn->slot != CRAFT_ARMOUR_OFFHAND) || held->food > 0 || held->heal > 0.0 || g_strcmp0(held->name, "water_bottle") == 0 || g_strcmp0(held->name, "soda") == 0 ||
	                        g_strcmp0(held->name, "pocket_computer") == 0 || g_strcmp0(held->name, "cleaning_kit") == 0);
}

/* whether the use key is a handful of water (0.132): thirsty, with nothing or a
 * tool in the hand, and water under the crosshair before anything solid.  The
 * server looks for itself (craft_needs_drink()) */
static gboolean
drinks_by_hand(
	CraftClient        *self,
	const CraftItemDef *held,
	const gdouble      *eye,
	const gdouble      *dir
){
	gdouble t;

	if ((self->needs_flags & 1u) == 0 || self->thirst >= 19.5 || self->mode != CRAFT_GAME_MODE_SURVIVAL)
		return FALSE;
	if (held != NULL && (held->kind != CRAFT_ITEM_KIND_TOOL || (self->combat != NULL && craft_combat_table_gun(self->combat, held->id) != NULL)))
		return FALSE;
	for (t = 0.0; t <= 5.0; t += 0.1)
	{
		guint16 id = lrg_voxel_world_get_voxel(self->world, (gint)floor(eye[0] + dir[0] * t), (gint)floor(eye[1] + dir[1] * t), (gint)floor(eye[2] + dir[2] * t));

		if (id == LRG_VOXEL_AIR)
			continue;
		if (g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), "water") == 0)
			return TRUE;
		if (lrg_voxel_block_registry_is_collidable(self->registry, id))
			return FALSE;
	}
	return FALSE;
}

/* the trader of a stall: the nearest within a few blocks of it, 0 for none */
static guint
trader_at(
	CraftClient *self,
	gdouble      x,
	gdouble      y,
	gdouble      z
){
	GHashTableIter iter;
	gpointer v;
	guint best = 0;
	gdouble least = 4.0;

	g_hash_table_iter_init(&iter, self->entities);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		const CraftClientEntity *e = v;
		gdouble d = hypot(hypot(e->pos[0] - x, e->pos[2] - z), e->pos[1] - y);

		if (g_str_has_prefix(e->kind, "trader_") && d < least)
		{
			least = d;
			best = e->id;
		}
	}
	return best;
}

/*
 * opens_instead:
 *
 * With a gun or a bow in the hand the use key fires it.  Pointed from close
 * by at something that answers to use, it is a hand on a door: unless one
 * has just fired, or an enemy is in the way.  Sneaking, only what has more
 * to say to somebody who does: a trader asked for work, a load, a robot.
 */
static gboolean
opens_instead(
	CraftClient *self
){
	const LrgVoxelRayHit *t = self->rv_has_target ? &self->rv_target : &self->target;

	gboolean sneak = craft_client_key_down(self, CRAFT_KEY_SNEAK);

	if (!craft_client_key_pressed(self, CRAFT_KEY_USE) ||
	    g_get_monotonic_time() < self->next_shot + G_USEC_PER_SEC)
		return FALSE;
	if (self->looking_at != 0)
	{
		/* one gets into a truck and talks to a shopkeeper with it in the hand as
		 * well: nobody means to shoot them from an arm's length */
		const CraftClientEntity *e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(self->looking_at));

		return e != NULL && hypot(e->pos[0] - self->pos[0], e->pos[2] - self->pos[2]) < 4.0 &&
		       (craft_client_vehicle_spec(self, (CraftClientEntity *)e) != NULL || g_strcmp0(e->kind, "robot") == 0 ||
		        g_str_has_prefix(e->kind, "trader_") ||
		        (g_strcmp0(e->kind, "human") == 0 && e->extra != NULL && g_variant_lookup(e->extra, "job", "&s", NULL)));
	}
	if (!self->rv_has_target && !self->has_target)
		return FALSE;
	/* a door is aimed past from cover, a step away; a locker, a workbench or
	 * a machine one looks at is meant as far as the arm reaches: with a gun in
	 * the hand they stayed shut from there, and nobody could know why */
	{
		/* (0.119: in a car only its doors are doors.  The heater on its wall did
		 * nothing from the middle of the room for who had a pistol in hand) */
		const gchar *name = lrg_voxel_block_registry_get_name(self->registry, self->rv_has_target ? t->id : craft_parts_whole(self->parts, t->id));

		if (t->distance > ((name == NULL || strstr(name, "door") != NULL) ? 3.2 : 4.5))
			return FALSE;
	}
	/* (sneaking, with somebody it asks for work, opens a load or picks a robot
	 * up, as above; with a block only a stall has more to say: one shoots
	 * from cover sneaking) */
	if (sneak)
		return !self->rv_has_target && g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, craft_parts_whole(self->parts, t->id)), "trade_stall") == 0;
	if (self->rv_has_target)
		return craft_camper_fixture_of(self->registry, t->id) != CRAFT_CAMPER_FIXTURE_NONE;
	return self->usable != NULL && g_hash_table_contains(self->usable, GUINT_TO_POINTER((guint)craft_parts_whole(self->parts, t->id)));
}

/* what one lays from machine to machine: held at a machine it is to be laid
 * there, not to open its window (0.97) */
static gboolean
is_line(
	const CraftItemDef *held
){
	static const gchar *const lines[] = {
		"cable", "dc_wire", "industrial_cable", "hv_line", "pipe", "item_pipe", "network_cable", "fibre_line", "conveyor_belt", "fast_conveyor",
		"express_conveyor", NULL
	};

	return held != NULL && g_strv_contains(lines, held->name);
}

static gboolean
is_usable_block(
	CraftClient *self,
	guint16      id
){
	/* a fridge's top is the fridge, half a bed the bed */
	guint16 whole = craft_parts_whole(self->parts, id);
	const CraftItemDef *held = craft_client_held(self);
	GVariant *on;

	if (is_line(held) && lrg_voxel_block_registry_get_connects(self->registry, whole) != 0)
		return FALSE;
	/* an empty hand uses whatever it touches, and the server decides what that
	 * does; with something in the other hand only what answers (0.97) */
	if (self->usable == NULL || g_hash_table_contains(self->usable, GUINT_TO_POINTER((guint)whole)))
		return self->usable != NULL || held == NULL;
	if (held == NULL)
		return craft_client_offhand(self) == NULL;
	/* a wrench on a device, a seed on its soil: the server said what goes on what */
	on = g_hash_table_lookup(self->used_on, GUINT_TO_POINTER((guint)held->id));
	if (on == NULL)
		return FALSE;
	{
		gsize n = 0;
		const guint16 *blocks = g_variant_get_fixed_array(on, &n, sizeof(guint16));
		gsize i;

		for (i = 0; i < n; i++)
			if (blocks[i] == id)
				return TRUE;
		return n == 0;
	}
}

/*
 * overlaps_player:
 *
 * A block in this cell would intersect the local player.
 */
static gboolean
overlaps_player(
	CraftClient *self,
	gint      x,
	gint      y,
	gint      z
){
	return self->pos[0] + CRAFT_PLAYER_HALF_WIDTH > x && self->pos[0] - CRAFT_PLAYER_HALF_WIDTH < x + 1 &&
	       self->pos[2] + CRAFT_PLAYER_HALF_WIDTH > z && self->pos[2] - CRAFT_PLAYER_HALF_WIDTH < z + 1 &&
	       self->pos[1] + CRAFT_PLAYER_HEIGHT > y && self->pos[1] < y + 1;
}

/*
 * dig:
 *
 * Creative breaks at once (every quarter second while held).  Survival
 * starts a dig, fills the progress by the material's break time with the
 * held tool, and breaks when full; letting go or looking away starts over.
 */
static void
dig(
	CraftClient *self,
	gdouble      dt
){
	LrgVoxelRayHit *t = &self->target;
	gboolean held = craft_client_key_down(self, CRAFT_KEY_ATTACK);

	if (!self->has_target || !held)
	{
		self->digging = FALSE;
		self->dig_progress = 0.0;
		return;
	}
	if (self->mode == CRAFT_GAME_MODE_CREATIVE)
	{
		if (craft_client_key_pressed(self, CRAFT_KEY_ATTACK) || self->attack_cooldown <= 0.0)
		{
			craft_client_set_block(self, t->x, t->y, t->z, LRG_VOXEL_AIR, 0);
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", t->x, t->y, t->z));
			self->attack_cooldown = 0.25;
		}
		return;
	}
	if (!self->digging || self->dig[0] != t->x || self->dig[1] != t->y || self->dig[2] != t->z)
	{
		self->digging = TRUE;
		self->dig[0] = t->x;
		self->dig[1] = t->y;
		self->dig[2] = t->z;
		self->dig_progress = 0.0;
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DIG_START, "(iii)", t->x, t->y, t->z));
	}
	{
		gdouble need = craft_material_table_break_time(self->materials, t->id, craft_client_held(self));

		if (need < 0.0)
			return;
		self->dig_progress = (need == 0.0) ? 1.0 : self->dig_progress + dt / need;
	}
	if (self->dig_progress >= 1.0)
	{
		craft_client_set_block(self, t->x, t->y, t->z, LRG_VOXEL_AIR, 0);
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DIG, "(iii)", t->x, t->y, t->z));
		self->digging = FALSE;
		self->dig_progress = 0.0;
	}
}

/*
 * rv_interact:
 *
 * The attack and use keys on a camper's block (0.60): digging (by the
 * material's break time in survival, at once in creative) sends RV_DIG; the
 * use key sends RV_PLACE for a block held against a cell that is not a
 * fitting, else RV_USE (sneaking or not). The server decides; the block is
 * predicted here. Returns whether the keys were the camper's this frame.
 */
static gboolean
rv_interact(
	CraftClient *self,
	gdouble      dt
){
	LrgVoxelRayHit *t = &self->rv_target;
	const CraftItemDef *held = craft_client_held(self);
	gboolean sneak = craft_client_key_down(self, CRAFT_KEY_SNEAK);

	/* digging */
	if (craft_client_key_down(self, CRAFT_KEY_ATTACK))
	{
		gdouble need;

		if (self->rv_dig[0] != t->x || self->rv_dig[1] != t->y || self->rv_dig[2] != t->z ||
		    craft_client_key_pressed(self, CRAFT_KEY_ATTACK))
		{
			self->rv_dig[0] = t->x;
			self->rv_dig[1] = t->y;
			self->rv_dig[2] = t->z;
			self->rv_dig_progress = 0.0;
		}
		need = (self->mode == CRAFT_GAME_MODE_CREATIVE) ? 0.0 : craft_material_table_break_time(self->materials, t->id, held);
		if (need >= 0.0)
		{
			self->rv_dig_progress = (need == 0.0) ? 1.0 : self->rv_dig_progress + dt / need;
			if (self->rv_dig_progress >= 1.0 && self->attack_cooldown <= 0.0)
			{
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RV_DIG, "(uiii)", self->rv_target_id, t->x, t->y,
				                                                t->z));
				self->rv_dig_progress = 0.0;
				self->attack_cooldown = 0.25;
			}
		}
		self->digging = FALSE;
		return TRUE;
	}
	self->rv_dig_progress = 0.0;
	if (!craft_client_key_pressed(self, CRAFT_KEY_USE))
		return FALSE;
	/* a block held against something that is no fitting: placed in front of it */
	if (held != NULL && held->kind == CRAFT_ITEM_KIND_BLOCK && !sneak &&
	    craft_camper_fixture_of(self->registry, t->id) == CRAFT_CAMPER_FIXTURE_NONE)
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RV_PLACE, "(uiiiq)", self->rv_target_id, t->prev_x,
		                                                t->prev_y, t->prev_z, held->block));
		return TRUE;
	}
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RV_USE, "(uiiib)", self->rv_target_id, t->x, t->y, t->z,
	                                                sneak));
	return TRUE;
}

/*
 * car_interact:
 *
 * The keys on the walls and the floor of a train's livable car (0.74),
 * which are the car itself: sneaking, an attack picks it up and a use
 * uncouples behind it; a use takes a seat (the server puts it back on its
 * rails with a wrench instead).  Building against them, climbing up from
 * the ground and pouring fuel in are the room's (rv_interact).  Returns
 * whether the keys were the car's this frame.
 */
static gboolean
car_interact(
	CraftClient *self
){
	const CraftItemDef *held = craft_client_held(self);
	gboolean sneak = craft_client_key_down(self, CRAFT_KEY_SNEAK);
	gboolean attack = craft_client_key_pressed(self, CRAFT_KEY_ATTACK);
	guint train;
	guint car;
	gboolean below;

	if ((!attack && !craft_client_key_pressed(self, CRAFT_KEY_USE)) ||
	    !craft_client_rv_car(self, self->rv_target_id, &train, &car, &below) ||
	    !craft_camper_is_shell(self->registry, self->rv_target.id))
		return FALSE;
	if (attack && !sneak)
		return FALSE;
	if (!attack && !sneak && (below || (held != NULL && (held->kind == CRAFT_ITEM_KIND_BLOCK ||
	                                                     g_str_has_suffix(held->name, "canister") ||
	                                                     g_str_has_prefix(held->name, "jerry_can")))))
		return FALSE;
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", train, car,
	                                                (guchar)(attack ? 2 : sneak ? 1 : 0)));
	return TRUE;
}

/**
 * craft_client_place_cell: (skip)
 * @world: the blocks
 * @registry: what they are
 * @eye: (array fixed-size=3): the eye
 * @dir: (array fixed-size=3): where it looks
 * @hit: what is aimed at
 * @out: (out) (array fixed-size=3): where a block goes
 *
 * The cell at the side one looks at; and when that is taken, the one sight
 * came through (0.97).  A cable in a trench is thinner than its cell: one
 * sees its side, which stands against rock, and nothing could be set on it.
 */
void
craft_client_place_cell(
	LrgVoxelWorld         *world,
	LrgVoxelBlockRegistry *registry,
	const gdouble         *eye,
	const gdouble         *dir,
	const LrgVoxelRayHit  *hit,
	gint                  *out
){
	gdouble at;

	out[0] = hit->prev_x;
	out[1] = hit->prev_y;
	out[2] = hit->prev_z;
	if (craft_blocks_is_replaceable(registry, lrg_voxel_world_get_voxel(world, out[0], out[1], out[2])))
		return;
	for (at = hit->distance; at > 0.0; at -= 0.02)
	{
		gint x = (gint)floor(eye[0] + dir[0] * at);
		gint y = (gint)floor(eye[1] + dir[1] * at);
		gint z = (gint)floor(eye[2] + dir[2] * at);

		if (x == hit->x && y == hit->y && z == hit->z)
			continue;
		/* only a neighbour of it, and only an empty one */
		if (ABS(x - hit->x) + ABS(y - hit->y) + ABS(z - hit->z) == 1 &&
		    craft_blocks_is_replaceable(registry, lrg_voxel_world_get_voxel(world, x, y, z)))
		{
			out[0] = x;
			out[1] = y;
			out[2] = z;
		}
		return;
	}
}

/*
 * sight_ends:
 *
 * How far one sees past tall grass, ferns and dead bushes, up to CRAFT_REACH
 * (0.97): the block they stand before, or nothing.  They give way to whatever
 * is behind them: a tuft took the blow meant for a zombie in it, and the use
 * of a car it grew beside.  They are cut when nothing is behind them.
 */
static gdouble
sight_ends(
	CraftClient   *self,
	const gdouble *eye,
	const gdouble *dir
){
	gdouble from = 0.0;
	guint i;

	for (i = 0; i < 12 && from < CRAFT_REACH; i++)
	{
		LrgVoxelRayHit hit;
		gdouble at[3];
		gint cell[3];

		if (!lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_ANY, eye[0] + dir[0] * from, eye[1] + dir[1] * from,
		                             eye[2] + dir[2] * from, dir[0], dir[1], dir[2], CRAFT_REACH - from, &hit))
			return CRAFT_REACH;
		if (!craft_blocks_is_replaceable(self->registry, hit.id))
			return from + hit.distance;
		/* on, until it is behind */
		from += hit.distance;
		do
		{
			from += 0.05;
			at[0] = eye[0] + dir[0] * from;
			at[1] = eye[1] + dir[1] * from;
			at[2] = eye[2] + dir[2] * from;
			cell[0] = (gint)floor(at[0]);
			cell[1] = (gint)floor(at[1]);
			cell[2] = (gint)floor(at[2]);
		}
		while (cell[0] == hit.x && cell[1] == hit.y && cell[2] == hit.z);
	}
	return CRAFT_REACH;
}

static void
interact(
	CraftClient *self,
	gdouble   dt
){
	gdouble clear;
	gdouble eye[3];
	gdouble dir[3];
	gfloat wheel;
	const CraftItemDef *held;

	craft_client_eye(self, eye, dir);
	/* every block stops the aim (plants too, which are not collidable, and
	 * machines and racks, whose own cubes are invisible: a model stands
	 * there); fluids do not: the ray goes on to what is under the water */
	self->has_target = lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_ANY, eye[0], eye[1], eye[2],
	                                           dir[0], dir[1], dir[2], CRAFT_REACH, &self->target);
	if (self->has_target &&
	    lrg_voxel_block_registry_get_render_mode(self->registry, self->target.id) == LRG_VOXEL_RENDER_LIQUID)
		self->has_target = lrg_voxel_world_raycast(self->world, LRG_VOXEL_RAY_COLLIDABLE, eye[0], eye[1], eye[2],
		                                           dir[0], dir[1], dir[2], CRAFT_REACH, &self->target);
	/* (0.88) nothing is aimed at from a camera: no outline in the picture */
	if (self->photo != NULL || craft_client_chase_active(self))
	{
		craft_client_photo_forget_target(self);
		return;
	}
	clear = (self->has_target && craft_blocks_is_replaceable(self->registry, self->target.id)) ? sight_ends(self, eye, dir)
	        : self->has_target ? self->target.distance : CRAFT_REACH;
	/* 0.60: a camper's block nearer than the world's is what is aimed at */
	/* (0.77) whose name is shown */
	self->looking_at = (self->vehicle == 0) ? aimed_entity(self, eye, dir, self->has_target ? clear : 5.0) : 0;
	self->rv_has_target = self->vehicle == 0 &&
	                      craft_client_rv_aim(self, eye, dir, (self->has_target && craft_client_key_down(self, CRAFT_KEY_ATTACK)) ?
	                                                              self->target.distance : clear,
	                                          &self->rv_target, &self->rv_target_id);
	if (self->photo != NULL || self->chat_open || self->paused || self->inventory_open || self->book_open || self->research_open || self->board_open)
	{
		self->digging = FALSE;
		return;
	}
	if (self->dead)
	{
		if (IsKeyPressed(KEY_R) || craft_ui_nav_pressed(CRAFT_PAD_NAV_ACCEPT))
		{
			self->weapon_pick = TRUE;
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RESPAWN, "(u)", 0));
		}
		return;
	}

	/* the hotbar: number keys and the wheel */
	{
		guint i;

		for (i = 0; i < CRAFT_HOTBAR_SIZE; i++)
		{
			if (IsKeyPressed(KEY_ONE + (gint)i) && !self->digit_spent)
				craft_client_set_selected(self, i);
		}
	}
	wheel = GetMouseWheelMove();
	/* (0.51) the bumpers step through the hotbar */
	if (!craft_ui_takes_pad() && craft_pad_hotbar(self->pad) != 0)
		wheel = (gfloat)-craft_pad_hotbar(self->pad);
	/* (0.121) from outside what one drives it moves the camera */
	if (craft_client_chase_scroll(self, wheel))
		;
	else if (wheel < 0.0f)
		craft_client_set_selected(self, (self->selected + 1) % CRAFT_HOTBAR_SIZE);
	else if (wheel > 0.0f)
		craft_client_set_selected(self, (self->selected + CRAFT_HOTBAR_SIZE - 1) % CRAFT_HOTBAR_SIZE);

	if (self->mode == CRAFT_GAME_MODE_SPECTATOR)
		return;
	self->attack_cooldown = MAX(0.0, self->attack_cooldown - dt);
	/* (0.97) one does not wake with empty hands and a pistol at the belt */
	if (self->weapon_pick && self->grid_on)
	{
		guint i;

		for (i = 0; i < 4; i++)
			if (!craft_item_stack_is_empty(&self->inv[i]))
			{
				if (craft_item_stack_is_empty(&self->inv[self->selected]))
					craft_client_set_selected(self, i);
				self->weapon_pick = FALSE;
				break;
			}
	}
	/* (0.95) the server exchanges them and sends the inventory.  Both before
	 * anything a gun in the hand does, which takes every key there is: nobody
	 * could throw one away or put it into the other hand (0.121) */
	if (craft_client_key_pressed(self, CRAFT_KEY_SWAP_HANDS))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_SWAP_HANDS, "()"));
		return;
	}
	if (craft_client_key_pressed(self, CRAFT_KEY_DROP))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_DROP, "(b)", IsKeyDown(KEY_LEFT_CONTROL)));
		return;
	}
	held = craft_client_held(self);

	/* (0.96) a body before anything it lies on or in: a car, a camper, a chest
	 * behind it.  Whatever is in the hand, a use opens it */
	if (self->vehicle == 0 && !self->train_driving && craft_client_key_pressed(self, CRAFT_KEY_USE))
	{
		gdouble reach = self->has_target ? clear + 0.3 : 5.0;
		guint id;
		CraftClientEntity *e;

		if (self->rv_has_target)
			reach = MIN(reach, self->rv_target.distance + 0.3);
		id = aimed_entity(self, eye, dir, reach);
		e = (id != 0) ? g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id)) : NULL;
		if (e != NULL && g_strcmp0(e->kind, "body") == 0)
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", id, FALSE));
			craft_client_hands_swing(self, FALSE);
			return;
		}
	}

	/* (0.122) at the wheel or in the cab: what one eats and drinks is for the
	 * driver too.  The key did nothing there */
	if ((self->vehicle != 0 || self->train != 0) && craft_client_key_pressed(self, CRAFT_KEY_USE) && taken_in(self, held))
	{
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		return;
	}

	/* (0.97) inside a car or a camper every wall is within reach, and took the
	 * keys from whatever one was really doing: a creature before it is hit, a
	 * gun is fired, and what is eaten or drunk is eaten and drunk */
	if (self->rv_has_target && craft_client_key_pressed(self, CRAFT_KEY_ATTACK))
	{
		gdouble reach = MIN(craft_client_combat_reach(self), self->rv_target.distance);
		guint id = aimed_entity(self, eye, dir, MIN(clear, reach));
		const CraftClientEntity *e = (id != 0) ? g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id)) : NULL;

		if (e != NULL && g_strcmp0(e->kind, "vehicle") != 0)
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", id));
			craft_client_hands_swing(self, FALSE);
			self->attack_cooldown = 0.4;
			return;
		}
	}
	if (self->rv_has_target && !craft_client_key_down(self, CRAFT_KEY_ATTACK) && !opens_instead(self) && craft_client_combat_update(self, dt))
		return;
	if (self->rv_has_target && craft_client_key_pressed(self, CRAFT_KEY_USE) && !craft_client_key_down(self, CRAFT_KEY_SNEAK) &&
	    craft_camper_fixture_of(self->registry, self->rv_target.id) == CRAFT_CAMPER_FIXTURE_NONE && taken_in(self, held))
	{
		craft_client_hands_swing(self, FALSE);
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
		return;
	}

	/* a train's car (0.48): a use gets in, fuels it or shows its load;
	 * sneaking, a use uncouples behind it and a hit picks it up (its owner) */
	if (self->vehicle == 0 && self->train == 0 &&
	    (craft_client_key_pressed(self, CRAFT_KEY_ATTACK) || craft_client_key_pressed(self, CRAFT_KEY_USE)))
	{
		guint tid = 0;
		guint car = 0;

		gdouble reach = self->has_target ? MIN(clear, 6.0) : 6.0;

		/* (0.97) a swing at somebody before the car is at them, sneaking or not */
		gboolean at_someone = craft_client_key_pressed(self, CRAFT_KEY_ATTACK) &&
		                      aimed_entity(self, eye, dir, MIN(reach, craft_client_combat_reach(self))) != 0;

		if (self->rv_has_target)
		{
			reach = MIN(reach, self->rv_target.distance);
			if (!at_someone && car_interact(self))
				return;
		}
		if (!at_someone && craft_client_trains_aim(self, eye, dir, reach, &tid, &car))
		{
			gboolean hit = craft_client_key_pressed(self, CRAFT_KEY_ATTACK);
			gboolean sneak = craft_client_key_down(self, CRAFT_KEY_SNEAK);

			/* (0.97) a swing at a zombie beside it put the engine into one's
			 * pocket: a car is picked up on purpose, sneaking */
			if (!hit || sneak)
			{
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_TRAIN_USE, "(uuy)", tid, car, (guchar)(hit ? 2 : sneak ? 1 : 0)));
				return;
			}
		}
	}
	/* 0.60: inside a camper (or at its walls) */
	if (self->rv_has_target && rv_interact(self, dt))
		return;
	/* a click on a creature (nearer than the block) is an attack (a spear reaches further) */
	if (craft_client_key_pressed(self, CRAFT_KEY_ATTACK))
	{
		gdouble reach = craft_client_combat_reach(self);
		guint id = aimed_entity(self, eye, dir, MIN(clear, reach));

		if (id != 0)
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_ATTACK, "(u)", id));
			self->attack_cooldown = 0.4;
			return;
		}
	}
	dig(self, dt);

	/* a gun or bow in hand takes the use key (0.41); not from a door or a
	 * shelf right before one, when nobody is being shot at (0.97) */
	if (!opens_instead(self) && craft_client_combat_update(self, dt))
		return;

	if (craft_client_key_pressed(self, CRAFT_KEY_USE))
	{
		LrgVoxelRayHit *t = &self->target;
		guint aimed = (self->vehicle == 0) ? aimed_entity(self, eye, dir, self->has_target ? clear : 5.0) : 0;
		CraftClientEntity *ae = (aimed != 0) ? g_hash_table_lookup(self->entities, GUINT_TO_POINTER(aimed)) : NULL;
		gboolean offhand;

		/* (0.97) at the wheel with a canister in the hand: into its own tank */
		if (self->vehicle != 0 && held != NULL && g_str_has_suffix(held->name, "canister") && g_strcmp0(held->name, "canister") != 0)
		{
			craft_client_vehicles_interact(self, self->vehicle);
			return;
		}
		/* a vehicle under the crosshair: get in, fuel or repair it, or its cargo */
		if (ae != NULL && craft_client_vehicle_spec(self, ae) != NULL)
		{
			craft_client_vehicles_interact(self, aimed);
			return;
		}
		/* a robot (0.40): its panel; sneaking, its owner picks it up */
		if (ae != NULL && g_strcmp0(ae->kind, "robot") == 0)
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", aimed,
			                                                craft_client_key_down(self, CRAFT_KEY_SNEAK)));
			return;
		}
		/* a farm animal (0.42): fed, leashed, sheared or milked with what is held */
		if (ae != NULL && (g_strcmp0(ae->kind, "cow") == 0 || g_strcmp0(ae->kind, "pig") == 0 ||
		                   g_strcmp0(ae->kind, "chicken") == 0 || g_strcmp0(ae->kind, "sheep") == 0))
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", aimed, FALSE));
			return;
		}
		/* who lives in a town (0.77): their wares or service, or sneaking a word */
		if (ae != NULL && g_strcmp0(ae->kind, "human") == 0)
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", aimed,
			                                                craft_client_key_down(self, CRAFT_KEY_SNEAK)));
			return;
		}
		/* a trader (0.37): its stall's trade window; sneaking, its work (0.64; never sent until 0.97) */
		if (ae != NULL && g_str_has_prefix(ae->kind, "trader_"))
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", aimed,
			                                                craft_client_key_down(self, CRAFT_KEY_SNEAK)));
			return;
		}

		/* (0.92) an extinguisher is for whatever burns there, a rack too */
		{
			const CraftItemDef *held = craft_client_held(self);

			if (held != NULL && g_strcmp0(held->name, "fire_extinguisher") == 0)
			{
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
				return;
			}
		}
		/* a server into the rack, or out of it (0.83) */
		if (craft_client_racks_use(self))
			return;
		/* (0.97) sneaking at a stall is asking who stands behind it for work */
		if (self->has_target && craft_client_key_down(self, CRAFT_KEY_SNEAK) &&
		    g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, craft_parts_whole(self->parts, t->id)), "trade_stall") == 0)
		{
			guint trader = trader_at(self, t->x + 0.5, t->y, t->z + 0.5);

			if (trader != 0)
			{
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_INTERACT, "(ub)", trader, TRUE));
				return;
			}
		}
		/* (0.132) a handful of water, with nothing or a tool in the hand.  Before
		 * the block behind it, which an empty hand would touch, unless that
		 * answers: a chest on the bed of a lake is opened */
		if (!craft_client_offhand_acts(self) && drinks_by_hand(self, craft_client_held(self), eye, dir) &&
		    !(self->has_target && self->usable != NULL &&
		      g_hash_table_contains(self->usable, GUINT_TO_POINTER((guint)craft_parts_whole(self->parts, t->id)))))
		{
			craft_client_hands_swing(self, FALSE);
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)", 0u));
			return;
		}
		if (self->has_target && is_usable_block(self, t->id) && !craft_client_key_down(self, CRAFT_KEY_SNEAK))
		{
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_BLOCK, "(iii)", t->x, t->y, t->z));
			craft_client_hands_swing(self, FALSE);
			return;
		}
		/* (0.95) from here on the other hand may be the one that acts */
		offhand = craft_client_offhand_acts(self);
		if (offhand)
			held = craft_client_offhand(self);
		if (held != NULL && (held->kind == CRAFT_ITEM_KIND_FOOD ||
		                          (held->kind != CRAFT_ITEM_KIND_BLOCK && held->kind != CRAFT_ITEM_KIND_TOOL)))
		{
			/* food, and things that are used rather than placed: a pocket
			 * computer, a robot or vehicle put down (the server decides) */
			/* (0.48) bit 0: sneaking (the track layer's other use) */
			if (offhand)
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
			craft_client_hands_swing(self, offhand);
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_ITEM, "(u)",
			                                                craft_client_key_down(self, CRAFT_KEY_SNEAK) ? 1u : 0u));
		}
		else if (self->has_target && held != NULL && held->kind == CRAFT_ITEM_KIND_BLOCK)
		{
			/* aimed at tall grass and the like: the block replaces it */
			gboolean into = craft_blocks_is_replaceable(self->registry, t->id);
			gint cell[3];
			gint px;
			gint py;
			gint pz;

			craft_client_place_cell(self->world, self->registry, eye, dir, t, cell);
			px = into ? t->x : cell[0];
			py = into ? t->y : cell[1];
			pz = into ? t->z : cell[2];

			if (py >= self->min_y && py <= self->max_y &&
			    !(lrg_voxel_block_registry_is_collidable(self->registry, held->block) && overlaps_player(self, px, py, pz)))
			{
				guint16 laid = craft_parts_laid(self->parts, held->block);
				guint16 state = craft_blocks_placed_state(self->registry, laid, self->yaw);
				guint against = CRAFT_BLOCKS_AGAINST_NOTHING;
				gint hx = 0;
				gint hz = 0;
				guint16 head = craft_parts_head_of(self->parts, laid, state, &hx, &hz);

				/* predict the facing the server will choose (same function) */
				guint16 upper = craft_parts_upper(self->parts, held->block);
				gint high = (gint)craft_parts_height(self->parts, held->block);
				gboolean room = TRUE;
				gint up;

				for (up = 1; up < high; up++)
					room = room && py + up <= self->max_y && !overlaps_player(self, px, py + up, pz) &&
					       craft_blocks_is_replaceable(self->registry, lrg_voxel_world_get_voxel(self->world, px, py + up, pz));

				/* (0.126) on a wall or under a ceiling it is another block */
				if (!into)
					against = (t->x > px) ? 0u : (t->x < px) ? 1u : (t->y > py) ? 2u : (t->y < py) ? 3u : (t->z > pz) ? 4u : 5u;
				if (laid == held->block)
					laid = craft_blocks_laid_as(self->registry, laid, against, self->yaw, self->pitch, &state);
				if (head != LRG_VOXEL_AIR)
					room = !overlaps_player(self, px + hx, py, pz + hz) &&
					       craft_blocks_is_replaceable(self->registry, lrg_voxel_world_get_voxel(self->world, px + hx, py, pz + hz));
				/* two cells: both halves at once, or (no room) only what the server says */
				if (room)
					craft_client_set_block(self, px, py, pz, laid, state);
				if (room && head != LRG_VOXEL_AIR)
					craft_client_set_block(self, px + hx, py, pz + hz, head, state);
				for (up = 1; room && up < high; up++)
				{
					craft_client_set_block(self, px, py + up, pz, upper,
					                       (guint16)(state | ((upper == held->block) ? CRAFT_DOOR_STATE_UPPER : 0u)));
					upper = craft_parts_upper(self->parts, upper);
				}
				if (craft_blocks_hangs(self->registry, held->block))
					craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_AGAINST, "(y)", (guchar)against));
				if (offhand)
					craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_USE_OFFHAND, "()"));
				craft_client_hands_swing(self, offhand);
				craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_PLACE, "(iiiq)", px, py, pz, held->block));
			}
		}
	}
	else if (self->has_target && craft_client_key_pressed(self, CRAFT_KEY_PICK_BLOCK) &&
	         self->mode == CRAFT_GAME_MODE_CREATIVE)
	{
		guint16 item = craft_item_registry_for_block(self->items, craft_blocks_item_block(self->registry, craft_parts_whole(self->parts, self->target.id)));

		if (item != CRAFT_ITEM_NONE)
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CREATIVE_SET, "(uqq)", self->selected, item, 64));
	}
}

/**
 * craft_client_update_player: (skip)
 * @self: the client
 * @dt: seconds since the last frame
 *
 * Mouse look, movement, the target block and actions, and the position
 * report to the server (20 times a second, when it changed).
 */
void
craft_client_update_player(
	CraftClient *self,
	gdouble   dt
){
	gint64 now = g_get_monotonic_time();
	gdouble pad_turn[2];

	/*
	 * A paused single-player world stops here too: the player neither
	 * falls nor drifts, and no movement piles up in the paused server's
	 * inbox (twenty a second would trip its flood limit on resuming).
	 */
	/* (0.51) a gamepad appearing or going, said in the chat with its buttons */
	if (self->pad_news)
	{
		g_autofree gchar *pad = craft_pad_describe(self->pad);

		self->pad_news = FALSE;
		craft_client_add_chat(self, pad != NULL ? pad : "Gamepad disconnected");
	}
	if (craft_client_world_paused(self))
		return;
	if (self->cursor_locked && self->look_settle > 0)
	{
		/* capturing the cursor moves it to the window's centre: that
		 * jump is not the player looking around */
		self->look_settle--;
		(void)GetMouseDelta();
	}
	else if (self->photo == NULL && self->cursor_locked && !self->paused && !self->chat_open && !self->inventory_open && !self->book_open && !self->research_open && !self->board_open && !self->view_forced)
	{
		Vector2 md = GetMouseDelta();

		self->yaw -= md.x * 0.12 * self->sensitivity;
		self->pitch += (self->invert_y ? md.y : -md.y) * 0.12 * self->sensitivity;
		self->pitch = CLAMP(self->pitch, -89.9, 89.9);
		self->yaw = fmod(self->yaw + 360.0, 360.0);
	}
	/* (0.53) what a Valve pad's gyro and right trackpad turned since the last
	 * frame: taken every frame, so a menu left open does not store up a jump */
	if (self->photo != NULL)
		pad_turn[0] = pad_turn[1] = 0.0;    /* (0.88) the camera's */
	else
		craft_pad_look(self->pad, &pad_turn[0], &pad_turn[1]);
	/* (0.51) the right stick looks, faster the further it is pushed */
	if (self->photo == NULL && craft_pad_connected(self->pad) && !craft_ui_takes_pad() && !self->paused && !self->chat_open && !self->inventory_open && !self->book_open && !self->research_open && !self->board_open &&
	    !self->view_forced)
	{
		gdouble rx;
		gdouble ry;
		gdouble speed = craft_config_get_double(self->config, "client.controls.pad.look_speed");
		gboolean invert = craft_config_get_boolean(self->config, "client.controls.pad.invert_y");

		craft_pad_stick(self->pad, TRUE, &rx, &ry);
		/* a gentle curve: fine aim near the middle, quick turns at the edge */
		self->yaw -= rx * fabs(rx) * speed * MIN(dt, 0.1);
		self->pitch += (invert ? ry * fabs(ry) : -ry * fabs(ry)) * speed * MIN(dt, 0.1);
		/* (0.53) a Valve pad's gyro and right trackpad: degrees, as they moved */
		self->yaw -= pad_turn[0];
		self->pitch += pad_turn[1];
		self->pitch = CLAMP(self->pitch, -89.9, 89.9);
		self->yaw = fmod(self->yaw + 360.0, 360.0);
	}
	dt = MIN(dt, 0.1);
	/* in a vehicle the vehicle moves the player; on a train, the train (0.48) */
	{
		gboolean riding;

		craft_client_trains_frame();
		riding = craft_client_vehicles_update(self, dt) || craft_client_trains_update(self, dt);

		/* 0.60: campers move to this frame's place, and whoever stands in one with them */
		craft_client_rv_frame(self, !riding);
		if (!riding && !self->dead && (ground_ready(self) || self->mode == CRAFT_GAME_MODE_SPECTATOR))
		{
			guint n = craft_client_move_steps(dt);
			guint i;

			for (i = 0; i < n; i++)
				move_player(self, dt / n, i == 0);
		}
	}
	if (self->look_about > 0.0)
	{
		/* they looked for themselves, or stand on something and it is time */
		if (self->yaw != 0.0 || self->pitch != 0.0)
			self->look_about = 0.0;
		else if (self->on_ground && ground_ready(self) && (self->look_about -= dt) <= 0.0)
		{
			self->yaw = open_view(self);
			self->look_about = 0.0;
		}
	}
	interact(self, dt);

	if (now - self->last_move_sent >= G_USEC_PER_SEC / 20)
	{
		self->last_move_sent = now;
		/* a landing between two of these counts too: down a flight of steps with
		 * jump held, the whole of it was one fall to the server (0.97) */
		craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_MOVE, "(dddddb)", self->pos[0], self->pos[1],
		                                                    self->pos[2], self->yaw, self->pitch, self->on_ground || self->touched_ground));
		self->touched_ground = FALSE;
	}
}

/* craft-cutscenes.c - what players' clients are told there is to watch (0.89)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A cutscene is the client's: its camera, its bars, its words
 * (craft-client-cutscene.c).  The server only says that something worth
 * watching happens, what it is about and where that is (CUTSCENE), and to
 * whom:
 *
 *   - their client watches cutscenes at all (CUTSCENE_STATE says so);
 *   - they take part: they launched, opened, woke or own it, or are in the
 *     party of whoever did, and they are near;
 *   - they are in no danger.  When danger comes to somebody who was sent one,
 *     a CUTSCENE without a name ends it.
 *
 * Nothing waits for a scene and nothing stands still, with one exception: a
 * rocket's crew is taken to the Moon when they have watched their own launch
 * (craft_space_crew_go()), and at the latest when `wait` seconds are over.
 *
 * Everything here runs on the region's thread of the player it is about, and
 * the command on the global tick, when no region ticks.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* a scene nobody heard the end of is over by then */
#define LONGEST_SECONDS  (40)
#define CALM_US          (5 * G_USEC_PER_SEC)  /* since they were last hurt */
#define HUNT_REACH       (16.0)
#define HUNT_HEIGHT      (8.0)
#define HUNT_CLOSE       (4.0)                 /* this near a wall between does not calm anybody */
#define FALLING          (3.0)
#define LANDING_FROM     (34.0)                /* blocks over the ground a lander on autopilot is told at */
#define LANDING_HIGH     (20.0)                /* what it must have come down from: no little hop */
#define COMMAND_REACH    (64.0)

/* ── danger ──────────────────────────────────────────────────────────── */

/* whether something that goes for players is near @s, and not behind a wall */
static gboolean
hunted(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            except
){
	guint i;

	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return FALSE;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];
		gdouble d[3];
		gdouble far;
		LrgVoxelRayHit hit;
		guint k;

		if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e) || craft_entity_get_id(e) == except)
			continue;
		if (CRAFT_IS_HUMAN(e) ? !craft_human_fights(CRAFT_HUMAN(e), self, s) : !craft_mob_is_hostile(CRAFT_MOB(e)))
			continue;
		craft_entity_get_position(e, p);
		if (fabs(p[1] - s->pos[1]) > HUNT_HEIGHT || (p[0] - s->pos[0]) * (p[0] - s->pos[0]) + (p[2] - s->pos[2]) * (p[2] - s->pos[2]) > HUNT_REACH * HUNT_REACH)
			continue;
		for (k = 0; k < 3; k++)
			d[k] = p[k] - s->pos[k];
		far = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		if (far < HUNT_CLOSE ||
		    !lrg_voxel_world_raycast(region->world, LRG_VOXEL_RAY_COLLIDABLE, s->pos[0], s->pos[1] + 1.5, s->pos[2],
		                             d[0] / far, d[1] / far, d[2] / far, far, &hit))
			return TRUE;
	}
	return FALSE;
}

/**
 * craft_cutscenes_in_danger: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 * @except: the entity a scene is about, 0: none
 *
 * Returns: whether @s should have their own eyes now: hurt a moment ago,
 *   burning, bleeding, falling, out of breath, or something hunts them
 */
gboolean
craft_cutscenes_in_danger(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            except
){
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		if (s->hurt_at != 0 && g_get_monotonic_time() - s->hurt_at < CALM_US)
			return TRUE;
		if (s->burn_ticks > 0 || s->bleed_ticks > 0 || s->air < CRAFT_PLAYER_AIR_TICKS / 2)
			return TRUE;
		if (s->vehicle == 0 && s->train == 0 && s->airborne && s->fall_peak - s->pos[1] > FALLING)
			return TRUE;
	}
	return hunted(self, region, s, except);
}

/* ── telling ─────────────────────────────────────────────────────────── */

static void
send(
	CraftSession  *s,
	const gchar   *name,
	guint          entity,
	const gdouble *at,
	gdouble        yaw,
	const gchar   *flag
){
	GVariantBuilder more;

	g_variant_builder_init(&more, G_VARIANT_TYPE_VARDICT);
	if (flag != NULL)
		g_variant_builder_add(&more, "{sv}", flag, g_variant_new_boolean(TRUE));
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_CUTSCENE,
	                                       g_variant_new("(sudddda{sv})", name, entity, at[0], at[1], at[2], yaw, &more)));
}

/* the way from @at to @s, when a scene has no front of its own: the side
 * they stand on is open */
static gdouble
towards(
	const gdouble      *at,
	const CraftSession *s
){
	gdouble dx = s->pos[0] - at[0];
	gdouble dz = s->pos[2] - at[2];

	return (fabs(dx) + fabs(dz) < 0.1) ? 0.0 : atan2(-dx, -dz) * 180.0 / G_PI;
}

/**
 * craft_cutscenes_send: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 * @name: the scene
 * @entity: the entity it is about, 0: none
 * @at: (array fixed-size=3): the place it is about: its foot
 * @yaw: the way that faces, degrees; NAN: towards @s
 * @wait: seconds the crew @s belongs to stays till they have watched, 0: no
 *   crew
 *
 * Returns: whether @s was told: they watch cutscenes, are alive, near, not
 *   driving, and in no danger
 */
gboolean
craft_cutscenes_send(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *name,
	guint            entity,
	const gdouble   *at,
	gdouble          yaw,
	guint            wait
){
	guint tps = MAX(self->tick_rate, 1u);

	if (!s->watches || s->dead || s->kick != NULL || s->portal_pending || s->sleeping || s->mode == CRAFT_GAME_MODE_SPECTATOR ||
	    s->container_open || s->train_driving ||
	    (s->pos[0] - at[0]) * (s->pos[0] - at[0]) + (s->pos[1] - at[1]) * (s->pos[1] - at[1]) +
	    (s->pos[2] - at[2]) * (s->pos[2] - at[2]) > CRAFT_CUTSCENES_REACH * CRAFT_CUTSCENES_REACH ||
	    craft_cutscenes_in_danger(self, region, s, entity))
		return FALSE;
	send(s, name, entity, at, isfinite(yaw) ? yaw : towards(at, s), (wait > 0) ? "wait" : NULL);
	s->watching = LONGEST_SECONDS * tps;
	s->watching_entity = entity;
	if (wait > 0)
		s->crew_wait = wait * tps;
	return TRUE;
}

/**
 * craft_server_play_cutscene:
 * @self: the server
 * @player: a player's name
 * @name: a scene, the game's or a mod's (data/cutscenes/)
 * @entity: the entity it is about, 0: none
 * @at: (array fixed-size=3): the place it is about: its foot
 * @yaw: the way that faces, degrees (0: -Z); NAN: towards the player
 *
 * For mods (0.89), from the global tick: commands and the server's signals.
 * The player's client plays it when it has the scene, finds room for its
 * camera, and the player wants cutscenes.
 *
 * Returns: whether the player was told: they are there, near, in no danger,
 *   and watch cutscenes
 */
gboolean
craft_server_play_cutscene(
	CraftServer   *self,
	const gchar   *player,
	const gchar   *name,
	guint          entity,
	const gdouble *at,
	gdouble        yaw
){
	CraftSession *s;

	g_return_val_if_fail(CRAFT_IS_SERVER(self), FALSE);
	g_return_val_if_fail(player != NULL && name != NULL && *name != '\0' && at != NULL, FALSE);
	g_return_val_if_fail(isfinite(at[0]) && isfinite(at[1]) && isfinite(at[2]), FALSE);

	s = craft_server_find_session(self, player);
	return s != NULL && s->region != NULL && craft_cutscenes_send(self, s->region, s, name, entity, at, yaw, 0);
}

/**
 * craft_cutscenes_tell: (skip)
 * @self: the server
 * @region: the region it happens in (its thread)
 * @name: the scene
 * @entity: the entity it is about, 0: none
 * @at: (array fixed-size=3): the place it is about: its foot
 * @yaw: the way that faces, degrees; NAN: towards each player
 * @who: (nullable): whose doing it is
 * @also: (nullable): somebody else's as well
 *
 * Tells those near who take part: @who, @also and their parties; with
 * neither known, everybody near.
 *
 * Returns: how many were told
 */
guint
craft_cutscenes_tell(
	CraftServer     *self,
	CraftTickRegion *region,
	const gchar     *name,
	guint            entity,
	const gdouble   *at,
	gdouble          yaw,
	const gchar     *who,
	const gchar     *also
){
	guint told = 0;
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gboolean part = who == NULL && also == NULL;
		guint k;

		if (!s->watches || s->crew_wait > 0)
			continue;
		for (k = 0; k < 2 && !part; k++)
		{
			const gchar *one = (k == 0) ? who : also;
			guint party;

			if (one == NULL)
				continue;
			party = craft_party_id_of(self, one);
			part = g_ascii_strcasecmp(one, s->name) == 0 || (party != 0 && party == s->party_id);
		}
		if (part && craft_cutscenes_send(self, region, s, name, entity, at, yaw, 0))
			told++;
	}
	return told;
}

/**
 * craft_cutscenes_state: (skip)
 * @self: the server
 * @s: a player (their region's thread)
 * @state: a #CraftCutsceneState, or whatever a client sends
 */
void
craft_cutscenes_state(
	CraftServer  *self,
	CraftSession *s,
	guint         state
){
	switch (state)
	{
	case CRAFT_CUTSCENE_STATE_ON:
		s->watches = TRUE;
		break;
	case CRAFT_CUTSCENE_STATE_OFF:
		s->watches = FALSE;
		/* fall through */
	case CRAFT_CUTSCENE_STATE_OVER:
		s->watching = 0;
		craft_space_crew_go(self, s);
		break;
	default:
		break;
	}
}

/**
 * craft_cutscenes_session_tick: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player
 *
 * Each tick: a crew whose time is up flies, and somebody who watches while
 * danger comes gets their eyes back.
 */
void
craft_cutscenes_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	static const gdouble nowhere[3] = { 0.0, 0.0, 0.0 };

	if (s->crew_wait > 0)
	{
		if (s->crew_wait > 1)
			s->crew_wait--;
		else
		{
			/* (its scene is over as well: they are put somewhere else) */
			s->watching = 0;
			craft_space_crew_go(self, s);
		}
		return;
	}
	if (s->watching == 0)
		return;
	s->watching--;
	if ((region->ticks + s->id) % MAX(self->tick_rate / 4, 1u) == 0 && craft_cutscenes_in_danger(self, region, s, s->watching_entity))
	{
		send(s, "", 0, nowhere, 0.0, NULL);
		s->watching = 0;
	}
}

/* ── places ──────────────────────────────────────────────────────────── */

/**
 * craft_cutscenes_door_place: (skip)
 * @door: (array fixed-size=6): the corners of a door
 * @guard: (array fixed-size=6): the corners of what it belongs to
 * @at: (out) (array fixed-size=3): the foot of its outer side, in its middle
 *
 * Which side of a blast door is the outer one: it is a wall across its
 * shorter side, and stands nearer to the end one comes in by.
 *
 * Returns: the way the door faces, degrees
 */
gdouble
craft_cutscenes_door_place(
	const gint *door,
	const gint *guard,
	gdouble    *at
){
	guint thin = (door[3] - door[0] <= door[5] - door[2]) ? 0 : 2;
	guint wide = 2 - thin;
	gboolean low = door[thin] - guard[thin] <= guard[thin + 3] - door[thin + 3];
	gdouble out[3] = { 0.0, 0.0, 0.0 };

	at[1] = door[1];
	at[wide] = (door[wide] + door[wide + 3] + 1) * 0.5;
	at[thin] = low ? door[thin] : door[thin + 3] + 1;
	out[thin] = low ? -1.0 : 1.0;
	return atan2(-out[0], -out[2]) * 180.0 / G_PI;
}

/**
 * craft_cutscenes_lander: (skip)
 * @self: the server
 * @region: the lander's region (its thread)
 * @s: somebody aboard
 * @v: the lander
 * @ground: the height of the ground under it, when it was not told yet
 *
 * A landing on Mars.  The autopilot has nobody at the stick, so those aboard
 * can watch the last of the way down from the ground.  A pilot needs their
 * eyes until the lander stands: they see it afterwards.  A landing that hurt
 * is none to look at (craft_cutscenes_in_danger()).
 */
void
craft_cutscenes_lander(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             ground
){
	CraftVehicleState st;
	gdouble at[3];

	craft_vehicle_get_state(v, &st);
	if (craft_dimension_at(st.pos[0], st.pos[2]) != CRAFT_DIMENSION_MARS)
		return;
	memcpy(at, st.pos, sizeof(at));
	if (st.on_ground)
	{
		if (!s->lander_told && s->lander_high - st.pos[1] > LANDING_HIGH)
			(void)craft_cutscenes_send(self, region, s, "mars_touchdown", craft_entity_get_id(CRAFT_ENTITY(v)), at, st.yaw, 0);
		s->lander_high = st.pos[1];
		s->lander_told = FALSE;
		return;
	}
	s->lander_high = MAX(s->lander_high, st.pos[1]);
	if (!s->lander_told && craft_vehicle_get_rider(v, 0) == 0 && st.vy < -1.0 && s->lander_high - ground > LANDING_HIGH &&
	    st.pos[1] - ground < LANDING_FROM)
	{
		at[1] = ground;
		s->lander_told = TRUE;
		(void)craft_cutscenes_send(self, region, s, "mars_landing", craft_entity_get_id(CRAFT_ENTITY(v)), at, st.yaw, 0);
	}
}

/* ── the command ─────────────────────────────────────────────────────── */

/* the entity @s looks at, or nearly */
static CraftEntity *
entity_in_view(
	CraftSession  *s,
	const gdouble *dir,
	gdouble        within
){
	CraftEntity *best = NULL;
	gdouble best_off = 0.12;
	guint i;

	for (i = 0; i < s->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(s->region->entities, i);
		gdouble p[3];
		gdouble far = 0.0;
		gdouble along = 0.0;
		gdouble off;
		guint k;

		if (craft_entity_is_removed(e) || g_strcmp0(craft_entity_get_kind(e), "item") == 0)
			continue;
		craft_entity_get_position(e, p);
		p[1] += 1.0;
		for (k = 0; k < 3; k++)
		{
			gdouble d = p[k] - s->pos[k] - (k == 1 ? CRAFT_PLAYER_EYE_HEIGHT : 0.0);

			far += d * d;
			along += d * dir[k];
		}
		far = sqrt(far);
		if (far < 0.5 || far > within || along <= 0.0)
			continue;
		off = 1.0 - along / far;
		if (off < best_off)
		{
			best_off = off;
			best = e;
		}
	}
	return best;
}

/**
 * craft_cutscenes_command: (skip)
 * @self: the server
 * @s: an operator (the global tick: no region ticks)
 * @name: a scene
 *
 * `/cutscene NAME`: plays it for @s, about what they look at.  Of a blast
 * door it takes the whole door, of a site controller its racks; else the
 * entity in view, or the block.
 *
 * Returns: (transfer full): what to say
 */
gchar *
craft_cutscenes_command(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name
){
	CraftTickRegion *region = s->region;
	gdouble dir[3];
	gdouble at[3];
	gdouble yaw;
	gdouble far = COMMAND_REACH;
	guint entity = 0;
	gboolean found;
	LrgVoxelRayHit hit;
	CraftEntity *e;
	const gchar *p;

	for (p = name; g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '_'; p++)
		;
	if (*p != '\0' || *name == '\0' || p - name > 48)
		return g_strdup("cutscene: a name is made of a-z, 0-9 and _");
	if (!s->watches)
		return g_strdup("cutscene: they are switched off (Settings > Game)");
	dir[0] = -sin(s->yaw * G_PI / 180.0) * cos(s->pitch * G_PI / 180.0);
	dir[1] = sin(s->pitch * G_PI / 180.0);
	dir[2] = -cos(s->yaw * G_PI / 180.0) * cos(s->pitch * G_PI / 180.0);
	found = lrg_voxel_world_raycast(region->world, LRG_VOXEL_RAY_ANY, s->pos[0], s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT, s->pos[2],
	                                dir[0], dir[1], dir[2], COMMAND_REACH, &hit);
	if (found)
		far = hit.distance + 1.0;
	e = entity_in_view(s, dir, far);
	if (e != NULL)
	{
		craft_entity_get_position(e, at);
		entity = craft_entity_get_id(e);
		yaw = craft_entity_get_yaw(e);
	}
	else if (found)
	{
		const gchar *block = lrg_voxel_block_registry_get_name(self->registry, hit.id);
		/* (what is two blocks high is its lower one) */
		gint y = craft_parts_main_y(self, region, hit.x, hit.y, hit.z);
		CraftBlockEntity *be = craft_region_block_entity_at(region, hit.x, y, hit.z);
		CraftLineLock lock;

		at[0] = hit.x + 0.5;
		at[1] = y;
		at[2] = hit.z + 0.5;
		yaw = towards(at, s);
		if (g_strcmp0(block, "blast_door") == 0 && craft_world_generator_line_lock(self->generator, hit.x, hit.z, &lock) && lock.guarded)
			yaw = craft_cutscenes_door_place(lock.door, lock.guard, at);
		else if (be != NULL && CRAFT_IS_SITE_CONTROLLER(be))
			(void)craft_site_controller_view(region, be, at, &yaw);
	}
	else
		return g_strdup("cutscene: look at what it is about, a block or a creature within 64 blocks");
	send(s, name, entity, at, yaw, "asked");
	s->watching = LONGEST_SECONDS * MAX(self->tick_rate, 1u);
	s->watching_entity = entity;
	return g_strdup_printf("cutscene %s", name);
}

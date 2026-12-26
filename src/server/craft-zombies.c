/* craft-zombies.c - zombies (0.58): the walker and its kin, what they sense, how they break in, hordes, infection
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * docs/gameplay/zombie-survival.org has the long version.
 *
 *   kinds        the walker (`zombie`, since the beginning), the runner
 *                (fast, frail, fiercest at night), the brute (slow, huge,
 *                breaks through almost anything), the screamer (calls every
 *                zombie around when it sees you) and the crawler (low and
 *                slow).  Each is a CraftMob: the mob tick walks them at the
 *                nearest player they see and hits; the zombie mind here
 *                adds the rest.
 *   the mind     smell: a player within 12 blocks is found without being
 *                seen.  Light: at night, a player standing in bright light
 *                draws zombies from 40 blocks.  Breaking in: a zombie that
 *                cannot get any closer to the player it is after hacks at
 *                the block in its way, as long as the block's hardness
 *                (data/materials.yaml) allows, for a time by that hardness
 *                (a brute is five times as strong); spike traps hurt them;
 *                alarms ring when they come near.  The world mode turns the
 *                breaking on (`zombies: { break_blocks: true }`).
 *   hordes       with `zombies: { hordes: true }`, every few minutes of
 *                night a player may have a horde come for them: a crowd
 *                spawned 56 to 72 blocks away walking at them (or at their
 *                claim), kept on course for three minutes.
 *   infection    with `zombies: { infection: P }`, a zombie's bite infects
 *                with chance P: an infected player loses health slowly until
 *                antibiotics cure them (kept in the player file).
 *
 * Threads: every zombie is ticked by its region's thread, and touches only
 * its region's world, players and entities.
 */

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define SMELL_RANGE     (12.0)
#define LIGHT_RANGE     (40.0)
#define STUCK_SECONDS   (2)
#define BREAK_REACH     (16.0)
#define HORDE_TICKS     (3600)   /* three minutes at 20 ticks a second */
#define SPIKE_DAMAGE    (2.0)
#define ALARM_RANGE     (6)

/*
 * ZombieMind:
 *
 * What a zombie remembers beyond the mob's own: whether it is getting any
 * closer, the block it is breaking, a horde's goal, its scream's cooldown.
 */
typedef struct
{
	gdouble   last[3];
	guint     stuck;
	gint64    breaking;        /* the block key it hacks at (0: none) */
	gdouble   progress;        /* seconds of hacking done */
	gdouble   horde_goal[3];
	guint     horde_ticks;
	guint     scream_ready;
	guint     sense_ready;
	gboolean  ready;
	CraftTrainCling train;     /* the car it is on (0.76) */
} ZombieMind;

struct _CraftZombie         { CraftMob parent_instance; ZombieMind mind; };
struct _CraftZombieRunner   { CraftMob parent_instance; ZombieMind mind; };
struct _CraftZombieBrute    { CraftMob parent_instance; ZombieMind mind; };
struct _CraftZombieScreamer { CraftMob parent_instance; ZombieMind mind; };
struct _CraftZombieCrawler  { CraftMob parent_instance; ZombieMind mind; };

G_DEFINE_FINAL_TYPE(CraftZombie, craft_zombie, CRAFT_TYPE_MOB)
G_DEFINE_FINAL_TYPE(CraftZombieRunner, craft_zombie_runner, CRAFT_TYPE_MOB)
G_DEFINE_FINAL_TYPE(CraftZombieBrute, craft_zombie_brute, CRAFT_TYPE_MOB)
G_DEFINE_FINAL_TYPE(CraftZombieScreamer, craft_zombie_screamer, CRAFT_TYPE_MOB)
G_DEFINE_FINAL_TYPE(CraftZombieCrawler, craft_zombie_crawler, CRAFT_TYPE_MOB)

static ZombieMind *mind_of(CraftEntity *e);

/**
 * craft_mob_is_zombie:
 * @entity: an entity
 *
 * Returns: whether it is a zombie of any kind
 */
gboolean
craft_mob_is_zombie(
	CraftEntity *entity
){
	return CRAFT_IS_ZOMBIE(entity) || CRAFT_IS_ZOMBIE_RUNNER(entity) || CRAFT_IS_ZOMBIE_BRUTE(entity) ||
	       CRAFT_IS_ZOMBIE_SCREAMER(entity) || CRAFT_IS_ZOMBIE_CRAWLER(entity);
}

/**
 * craft_zombies_of_train: (skip)
 * @entity: an entity
 *
 * Returns: whether it is a zombie that hangs on a train (0.96)
 */
gboolean
craft_zombies_of_train(
	CraftEntity *entity
){
	return craft_mob_is_zombie(entity) && mind_of(entity)->train.on;
}

static ZombieMind *
mind_of(
	CraftEntity *e
){
	if (CRAFT_IS_ZOMBIE(e))
		return &((CraftZombie *)e)->mind;
	if (CRAFT_IS_ZOMBIE_RUNNER(e))
		return &((CraftZombieRunner *)e)->mind;
	if (CRAFT_IS_ZOMBIE_BRUTE(e))
		return &((CraftZombieBrute *)e)->mind;
	if (CRAFT_IS_ZOMBIE_SCREAMER(e))
		return &((CraftZombieScreamer *)e)->mind;
	if (CRAFT_IS_ZOMBIE_CRAWLER(e))
		return &((CraftZombieCrawler *)e)->mind;
	return NULL;
}

static gboolean
is_night(
	CraftServer *self
){
	guint64 t = craft_server_get_level_time(self) % 24000;

	return t >= 13000 && t < 23000;
}

/* the nearest survival player within @range (seen or not) */
static CraftSession *
nearest_player(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          range
){
	CraftSession *best = NULL;
	gdouble best_d = range * range;
	guint i;

	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
		gdouble d = (s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[1] - pos[1]) * (s->pos[1] - pos[1]) +
		            (s->pos[2] - pos[2]) * (s->pos[2] - pos[2]);

		if (s->dead || s->kick != NULL || s->mode != CRAFT_GAME_MODE_SURVIVAL || d > best_d || craft_player_untouchable(ctx->server, s))
			continue;
		best = s;
		best_d = d;
	}
	return best;
}

/* a block by name */
static gboolean
named(
	CraftServer *self,
	guint16      id,
	const gchar *name
){
	return id != LRG_VOXEL_AIR && g_strcmp0(lrg_voxel_block_registry_get_name(self->registry, id), name) == 0;
}

/*
 * hack:
 *
 * A zombie that gets no closer to its player hacks at the solid block in
 * its way (at its feet's height, then its head's), toward the player.  The
 * block goes when the seconds done reach its hardness times six over the
 * zombie's strength; one harder than the zombie can manage is left alone.
 */
static void
hack(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	ZombieMind      *m,
	const gdouble   *pos,
	const gdouble   *at,
	gdouble          strength,
	gdouble          max_hardness
){
	CraftServer *server = ctx->server;
	gdouble dx = at[0] - pos[0];
	gdouble dz = at[2] - pos[2];
	gdouble n = sqrt(dx * dx + dz * dz);
	gint k;

	if (n < 0.5)
		return;
	dx /= n;
	dz /= n;
	for (k = 0; k < 2; k++)
	{
		gint bx = (gint)floor(pos[0] + dx * 0.9);
		gint by = (gint)floor(pos[1] + 0.2) + k;
		gint bz = (gint)floor(pos[2] + dz * 0.9);
		guint16 id = lrg_voxel_world_get_voxel(ctx->region->world, bx, by, bz);
		const CraftMaterial *mat;
		gint64 key;
		gdouble need;

		if (id == LRG_VOXEL_AIR || !lrg_voxel_block_registry_is_collidable(server->registry, id) ||
		    lrg_voxel_block_registry_is_fluid(server->registry, id))
			continue;
		/* a hideout's blocks are never broken (0.59) */
		{
			gdouble at[3] = { bx + 0.5, by, bz + 0.5 };

			if (craft_hideout_safe(server, at))
				return;
		}
		mat = (server->materials != NULL) ? craft_material_table_get(server->materials, id) : NULL;
		/* unbreakable, or too hard for it */
		if (mat == NULL || mat->hardness < 0.0 || mat->hardness > max_hardness)
			return;
		key = craft_block_key(bx, by, bz);
		if (key != m->breaking)
		{
			m->breaking = key;
			m->progress = 0.0;
		}
		m->progress += craft_entity_tick_get_dt(ctx) * strength;
		need = MAX(0.5, mat->hardness * 6.0);
		/* a knock now and then, heard by those inside */
		if (((guint)(m->progress * 4.0) % 6) == 0)
		{
			guint i;

			for (i = 0; i < ctx->region->sessions->len; i++)
				craft_session_send(g_ptr_array_index(ctx->region->sessions, i),
				                   craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "zombie_bash", bx + 0.5, by + 0.5,
				                                           bz + 0.5, 0.85 + g_random_double() * 0.3));
		}
		if (m->progress < need)
			return;
		/* it gives way */
		{
			g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
			CraftBlockEdit e;

			e.x = bx;
			e.y = by;
			e.z = bz;
			e.old_id = id;
			e.new_id = LRG_VOXEL_AIR;
			lrg_voxel_world_set_voxel(ctx->region->world, bx, by, bz, LRG_VOXEL_AIR);
			g_array_append_val(edits, e);
			craft_region_apply_edits(server, ctx->region, edits, 0.3);
		}
		m->breaking = 0;
		m->progress = 0.0;
		(void)entity;
		return;
	}
}

/* an alarm near: everyone within 64 is told, once in ten seconds per alarm */
static void
alarms(
	CraftEntityTick *ctx,
	const gdouble   *pos
){
	CraftServer *server = ctx->server;
	gint x0 = (gint)floor(pos[0]);
	gint y0 = (gint)floor(pos[1]);
	gint z0 = (gint)floor(pos[2]);
	gint x;
	gint y;
	gint z;

	for (x = x0 - ALARM_RANGE; x <= x0 + ALARM_RANGE; x++)
		for (z = z0 - ALARM_RANGE; z <= z0 + ALARM_RANGE; z++)
			for (y = y0 - 2; y <= y0 + 3; y++)
			{
				guint16 id = lrg_voxel_world_get_voxel(ctx->region->world, x, y, z);
				guint16 state;
				guint i;

				if (!named(server, id, "alarm"))
					continue;
				/* the low byte of its state counts down (each zombie near counts it,
				 * once a second) till it may ring again */
				state = lrg_voxel_world_get_state(ctx->region->world, x, y, z);
				if ((state & 0xffu) != 0)
				{
					lrg_voxel_world_set_state(ctx->region->world, x, y, z, (guint16)(state - 1u));
					return;
				}
				for (i = 0; i < ctx->region->sessions->len; i++)
				{
					CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

					if (fabs(s->pos[0] - x) > 64 || fabs(s->pos[2] - z) > 64)
						continue;
					craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "alarm", x + 0.5, y + 0.5, z + 0.5, 1.0));
					craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
					                   g_strdup_printf("An alarm is ringing at %d %d %d.", x, y, z)));
				}
				lrg_voxel_world_set_state(ctx->region->world, x, y, z, (guint16)((state & ~0xffu) | 10u));
				return;
			}
}

/*
 * zombie_tick:
 *
 * The mob's tick (walk at the player it sees, hit), then the mind: smell
 * and light, a horde's goal, breaking in, spikes, alarms, the screamer's
 * call.
 */
static void
zombie_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx,
	gdouble          strength,
	gdouble          max_hardness,
	gboolean         screams
){
	CraftServer *server = ctx->server;
	const CraftWorldModeSettings *ms = craft_server_mode_settings(server);
	ZombieMind *m = mind_of(entity);
	CraftSession *s;
	gdouble pos[3];
	guint64 now = ctx->region->ticks;

	/* 0. on or against a train one lives on (0.76) */
	if (m != NULL && craft_train_horde_zombie(entity, ctx, &m->train, strength))
		return;

	/* 1. the mob's own: sight, walking, hitting, despawning (the mob class,
	 * not craft_zombie_parent_class: that is only set once a walker exists) */
	CRAFT_ENTITY_CLASS(g_type_class_peek(CRAFT_TYPE_MOB))->tick(entity, ctx);
	if (craft_entity_is_removed(entity) || m == NULL)
		return;
	craft_entity_get_position(entity, pos);

	/* 2. spikes under it */
	if (named(server, lrg_voxel_world_get_voxel(ctx->region->world, (gint)floor(pos[0]), (gint)floor(pos[1] + 0.1), (gint)floor(pos[2])),
	          "spike_trap") && now % 10 == 0)
	{
		craft_entity_hurt(entity, ctx, SPIKE_DAMAGE, 0);
		if (craft_entity_is_removed(entity))
			return;
	}

	/* 3. every second: smell, light, alarms */
	if (now >= m->sense_ready)
	{
		m->sense_ready = now + 20;
		s = nearest_player(ctx, pos, LIGHT_RANGE);
		if (s != NULL)
		{
			gdouble d = sqrt((s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[2] - pos[2]) * (s->pos[2] - pos[2]));
			guint8 light = lrg_voxel_world_get_light(ctx->region->world, (gint)floor(s->pos[0]), (gint)floor(s->pos[1] + 1.0),
			                                         (gint)floor(s->pos[2])) & 0x0f;

			if (d <= SMELL_RANGE || (is_night(server) && light >= 10))
				craft_mob_alert(CRAFT_MOB(entity), s->pos);
			/* a screamer that has a player in sight calls every zombie within 40 */
			if (screams && now >= m->scream_ready && d <= CRAFT_MOB_GET_CLASS(entity)->sight)
			{
				guint i;

				m->scream_ready = now + 200;
				for (i = 0; i < ctx->region->entities->len; i++)
				{
					CraftEntity *o = g_ptr_array_index(ctx->region->entities, i);
					gdouble at[3];

					if (o == entity || !craft_mob_is_zombie(o))
						continue;
					craft_entity_get_position(o, at);
					if (fabs(at[0] - pos[0]) <= 40.0 && fabs(at[2] - pos[2]) <= 40.0)
						craft_mob_alert(CRAFT_MOB(o), s->pos);
				}
				for (i = 0; i < ctx->region->sessions->len; i++)
					craft_session_send(g_ptr_array_index(ctx->region->sessions, i),
					                   craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "zombie_scream", pos[0], pos[1] + 1.5,
					                                           pos[2], 1.0));
			}
		}
		alarms(ctx, pos);
	}

	/* 4. a horde's member keeps on toward its goal */
	if (m->horde_ticks > 0)
	{
		m->horde_ticks--;
		if (now % 100 == 0)
			craft_mob_alert(CRAFT_MOB(entity), m->horde_goal);
	}

	/* 5. breaking in: after it got no closer for a while to a player it is after */
	if (ms == NULL || !ms->zombies_break)
		return;
	s = nearest_player(ctx, pos, BREAK_REACH);
	if (s == NULL)
	{
		m->stuck = 0;
		return;
	}
	/* how far it got in the last second: under a block and it is stuck */
	if (now % MAX(server->tick_rate, 1u) == 0)
	{
		if (fabs(pos[0] - m->last[0]) + fabs(pos[2] - m->last[2]) < 0.5)
			m->stuck++;
		else
		{
			m->stuck = 0;
			m->breaking = 0;
			m->progress = 0.0;
		}
		memcpy(m->last, pos, sizeof(m->last));
	}
	if (m->stuck >= STUCK_SECONDS && sqrt((s->pos[0] - pos[0]) * (s->pos[0] - pos[0]) + (s->pos[2] - pos[2]) * (s->pos[2] - pos[2])) > 1.4)
		hack(entity, ctx, m, pos, s->pos, strength, max_hardness);
}

/* ── the kinds ───────────────────────────────────────────────────────── */

static void
walker_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	zombie_tick(entity, ctx, 1.0, 3.0, FALSE);
}

static void
craft_zombie_class_init(
	CraftZombieClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "zombie";
	CRAFT_ENTITY_CLASS(klass)->tick = walker_tick;
	m->hostile = TRUE;
	m->speed = 2.3;
	m->attack_damage = 3.0;
	m->sight = 24.0;
	m->max_health = 20.0;
}

static void
craft_zombie_init(
	CraftZombie *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.3, 1.95);
	/* zombies sink and walk the bottom */
	craft_entity_set_density(CRAFT_ENTITY(self), 1150.0);
}

/* the runner: quick and frail; faster still at night */
static void
runner_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	zombie_tick(entity, ctx, 0.8, 2.0, FALSE);
}

static void
craft_zombie_runner_class_init(
	CraftZombieRunnerClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "zombie_runner";
	CRAFT_ENTITY_CLASS(klass)->tick = runner_tick;
	m->hostile = TRUE;
	m->speed = 4.4;
	m->attack_damage = 2.0;
	m->sight = 32.0;
	m->max_health = 12.0;
}

static void
craft_zombie_runner_init(
	CraftZombieRunner *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.3, 1.85);
	craft_entity_set_density(CRAFT_ENTITY(self), 1150.0);
}

/* the brute: slow, enormous, and through nearly any wall */
static void
brute_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	zombie_tick(entity, ctx, 5.0, 30.0, FALSE);
}

static void
craft_zombie_brute_class_init(
	CraftZombieBruteClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "zombie_brute";
	CRAFT_ENTITY_CLASS(klass)->tick = brute_tick;
	m->hostile = TRUE;
	m->speed = 1.7;
	m->attack_damage = 7.0;
	m->sight = 24.0;
	m->max_health = 70.0;
	m->reach = 2.2;
}

static void
craft_zombie_brute_init(
	CraftZombieBrute *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.55, 2.4);
	craft_entity_set_density(CRAFT_ENTITY(self), 1300.0);
}

/* the screamer: weak, but its call brings the rest */
static void
screamer_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	zombie_tick(entity, ctx, 0.5, 2.0, TRUE);
}

static void
craft_zombie_screamer_class_init(
	CraftZombieScreamerClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "zombie_screamer";
	CRAFT_ENTITY_CLASS(klass)->tick = screamer_tick;
	m->hostile = TRUE;
	m->speed = 2.6;
	m->attack_damage = 1.5;
	m->sight = 28.0;
	m->max_health = 14.0;
}

static void
craft_zombie_screamer_init(
	CraftZombieScreamer *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.3, 1.9);
	craft_entity_set_density(CRAFT_ENTITY(self), 1150.0);
}

/* the crawler: low under the shelves, slow, easy to miss */
static void
crawler_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	zombie_tick(entity, ctx, 0.6, 2.5, FALSE);
}

static void
craft_zombie_crawler_class_init(
	CraftZombieCrawlerClass *klass
){
	CraftMobClass *m = CRAFT_MOB_CLASS(klass);

	CRAFT_ENTITY_CLASS(klass)->kind = "zombie_crawler";
	CRAFT_ENTITY_CLASS(klass)->tick = crawler_tick;
	m->hostile = TRUE;
	m->speed = 1.2;
	m->attack_damage = 2.5;
	m->sight = 16.0;
	m->max_health = 10.0;
}

static void
craft_zombie_crawler_init(
	CraftZombieCrawler *self
){
	craft_entity_set_size(CRAFT_ENTITY(self), 0.45, 0.7);
	craft_entity_set_density(CRAFT_ENTITY(self), 1150.0);
}

/**
 * craft_zombies_new: (skip)
 * @kind: zombie, zombie_runner, zombie_brute, zombie_screamer or zombie_crawler
 *
 * Returns: (transfer full) (nullable): a zombie of that kind
 */
CraftEntity *
craft_zombies_new(
	const gchar *kind
){
	if (g_strcmp0(kind, "zombie") == 0)
		return craft_mob_new(CRAFT_TYPE_ZOMBIE);
	if (g_strcmp0(kind, "zombie_runner") == 0)
		return craft_mob_new(CRAFT_TYPE_ZOMBIE_RUNNER);
	if (g_strcmp0(kind, "zombie_brute") == 0)
		return craft_mob_new(CRAFT_TYPE_ZOMBIE_BRUTE);
	if (g_strcmp0(kind, "zombie_screamer") == 0)
		return craft_mob_new(CRAFT_TYPE_ZOMBIE_SCREAMER);
	if (g_strcmp0(kind, "zombie_crawler") == 0)
		return craft_mob_new(CRAFT_TYPE_ZOMBIE_CRAWLER);
	return NULL;
}

/* ── hordes ──────────────────────────────────────────────────────────── */

/*
 * craft_zombies_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Once a second (with the region's spawning).  At night, with hordes on,
 * each player has a one-in-ninety chance a second of a horde coming: a
 * crowd 56 to 72 blocks off, walking at them, or at the middle of the
 * claim they stand in (a base draws the horde, not the person).
 */
void
craft_zombies_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	guint i;

	/* (where people live on trains, what follows those is the horde: 0.76) */
	if (ms == NULL || ms->bases == CRAFT_BASE_RULE_TRAIN || !ms->zombies_hordes || !ms->monsters || !is_night(self) ||
	    self->level->difficulty == CRAFT_DIFFICULTY_PEACEFUL)
		return;
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		/* (0.96: nor for one just back in the world) */
		if (s->dead || s->mode != CRAFT_GAME_MODE_SURVIVAL || s->quiet_ticks > 0 || s->shelter_ticks > 0 || g_random_int_range(0, 90) != 0)
			continue;
		craft_zombies_horde(self, region, s, (guint)ms->horde_size);
	}
}

/**
 * craft_zombies_horde: (skip)
 * @self: the server
 * @region: the player's region
 * @s: who the horde comes for
 * @size: how many
 *
 * A horde, now (also /horde, for operators and tests).
 *
 * Returns: how many zombies came
 */
guint
craft_zombies_horde(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	guint            size
){
	static const gchar *const kinds[] = { "zombie", "zombie", "zombie", "zombie_runner", "zombie_crawler", "zombie_screamer", "zombie_brute" };
	gdouble a = g_random_double() * 2.0 * G_PI;
	gdouble r = g_random_double_range(56.0, 72.0);
	gdouble goal[3];
	gint cx = 0;
	gint cz = 0;
	guint n = 0;
	guint k;

	memcpy(goal, s->pos, sizeof(goal));
	/* a claim draws it to its middle */
	{
		const CraftClaim *c = (self->claims != NULL && self->claims_enabled)
		                      ? craft_claim_set_at(self->claims, (gint)floor(s->pos[0]), (gint)floor(s->pos[2])) : NULL;

		if (c != NULL)
		{
			goal[0] = (c->x0 + c->x1) / 2.0 + 0.5;
			goal[2] = (c->z0 + c->z1) / 2.0 + 0.5;
		}
	}
	/* somewhere that is loaded: a short view distance does not reach 72 blocks
	 * every way, and a horde that found no ground used to be lost (0.69) */
	for (k = 0; k < 16; k++)
	{
		gint y;

		cx = (gint)floor(s->pos[0] + cos(a) * r);
		cz = (gint)floor(s->pos[2] + sin(a) * r);
		y = craft_world_generator_surface_height(self->generator, cx, cz) + 1;
		if (lrg_voxel_world_has_chunk(region->world, cx >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, cz >> CRAFT_CHUNK_SHIFT))
			break;
		a += 2.4;                     /* well round the circle each time */
		r = MAX(32.0, r - 3.0);
	}
	for (k = 0; k < size; k++)
	{
		gint x = cx + (gint)(k % 5) - 2;
		gint z = cz + (gint)(k / 5) - 2;
		gint y = craft_world_generator_surface_height(self->generator, x, z) + 1;
		g_autoptr(CraftEntity) e = NULL;
		ZombieMind *m;

		if (!lrg_voxel_world_has_chunk(region->world, x >> CRAFT_CHUNK_SHIFT, y >> CRAFT_CHUNK_SHIFT, z >> CRAFT_CHUNK_SHIFT))
			continue;
		e = craft_zombies_new(kinds[g_random_int_range(0, G_N_ELEMENTS(kinds))]);
		m = mind_of(e);
		memcpy(m->horde_goal, goal, sizeof(goal));
		m->horde_ticks = HORDE_TICKS;
		craft_entity_set_position(e, x + 0.5, y, z + 0.5);
		craft_mob_alert(CRAFT_MOB(e), goal);
		craft_region_spawn(self, region, e);
		n++;
	}
	if (n > 0)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
		                   "You hear a great many of them, coming this way."));
	return n;
}

/**
 * craft_zombies_send: (skip)
 * @self: the server
 * @region: the region that place is in (its thread, or the regions resting)
 * @x: where
 * @y: where
 * @z: where
 * @goal: (array fixed-size=3): where it goes, for the next three minutes
 *
 * One of a horde (0.76), of any kind.
 */
void
craft_zombies_send(
	CraftServer     *self,
	CraftTickRegion *region,
	gdouble          x,
	gdouble          y,
	gdouble          z,
	const gdouble   *goal
){
	static const gchar *const kinds[] = { "zombie", "zombie", "zombie", "zombie", "zombie_runner", "zombie_runner", "zombie_crawler",
	                                      "zombie_screamer", "zombie_brute" };
	g_autoptr(CraftEntity) e = craft_zombies_new(kinds[g_random_int_range(0, G_N_ELEMENTS(kinds))]);
	ZombieMind *m = mind_of(e);

	memcpy(m->horde_goal, goal, sizeof(m->horde_goal));
	m->horde_ticks = HORDE_TICKS;
	craft_entity_set_position(e, x, y, z);
	craft_mob_alert(CRAFT_MOB(e), goal);
	craft_region_spawn(self, region, e);
}

/* ── infection ───────────────────────────────────────────────────────── */

/**
 * craft_zombies_bitten: (skip)
 * @self: the server
 * @s: a player a zombie hit
 *
 * The mode's chance of the bite infecting them.
 */
void
craft_zombies_bitten(
	CraftServer  *self,
	CraftSession *s
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	if (ms == NULL || ms->zombies_infection <= 0.0 || s->infected || g_random_double() >= ms->zombies_infection)
		return;
	s->infected = TRUE;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)",
	                   "The bite burns. You are infected: find antibiotics."));
}

/**
 * craft_zombies_session_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Every tick (acting once a second): an infected player loses a point of health every twenty
 * seconds (it kills, slowly, if nothing is done) and is reminded every two
 * minutes.
 */
void
craft_zombies_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	/* called every tick: once a second */
	if (!s->infected || s->dead || s->mode != CRAFT_GAME_MODE_SURVIVAL || region->ticks % MAX(self->tick_rate, 1u) != 0)
		return;
	if (++s->infection_seconds % 20 != 0)
		return;
	craft_player_hurt_by(self, region, s, 1.0, "infection");
	if (s->infection_seconds % 120 == 0)
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "The infection spreads. Antibiotics will stop it."));
}

/**
 * craft_zombies_cure: (skip)
 * @s: a player taking antibiotics
 *
 * Returns: whether they were infected (and are no longer)
 */
gboolean
craft_zombies_cure(
	CraftSession *s
){
	if (!s->infected)
		return FALSE;
	s->infected = FALSE;
	s->infection_seconds = 0;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "The fever breaks. The infection is gone."));
	return TRUE;
}

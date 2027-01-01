/* craft-combat-server.c - fighting on the server: armour, melee, projectiles, guns, noise (0.41)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The rules are data/combat.yaml (CraftCombatTable); this is how the
 * server plays them out, all on the thread ticking the region involved:
 *
 *   armour      a player's five armour slots (head, chest, legs, feet,
 *               off hand) add up their points against a hit's type; each
 *               hit wears every piece worn by one.  A shield in the off
 *               hand stops its share of a hit from the front while its
 *               holder sneaks (not an axe's, nor a bullet's unless it is
 *               a steel riot shield).  Mobs have their hides (`mobs:`).
 *   melee       a swing's damage grows with the time since the last one,
 *               to full at its class's cooldown (a quarter at once); each
 *               class adds its ability (sweep, shield break, reach, crush,
 *               bleed).
 *   projectiles CraftProjectile: an arrow, bullet or pellet flying under
 *               gravity, swept along its whole path each tick (a bullet
 *               crosses ten blocks a tick), hitting the first block or
 *               body in the way.  Glass, leaves and the like shatter and
 *               let it through; a round with penetration goes through
 *               soft blocks (wood) losing some; it may ricochet off stone
 *               and metal at a glancing angle.  What it hits it hurts by
 *               its round's damage, type and penetration, then burns or
 *               bursts by its effect.
 *   guns        SHOOT (the player's aim and a bow's draw): the gun must be
 *               held, ready (its fire rate) and loaded; a shot uses a
 *               round from its stack's data, drops the empty case, fouls
 *               the barrel (a jammed gun needs a reload to clear) and
 *               tells the monsters within its noise where the shooter is.
 *               RELOAD fills it from the inventory over its reload time.
 *               A bow shoots an arrow from the inventory, harder the
 *               longer it was drawn.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define GRAVITY_ARROW   (20.0)   /* blocks per second squared */
#define GRAVITY_BULLET  (4.0)
#define PROJECTILE_LIFE (100)    /* ticks */
#define JAM_FROM        (120)    /* fouling past which a gun may jam */

/* ── armour ──────────────────────────────────────────────────────────── */

/**
 * craft_combat_armour_of_player: (skip)
 * @self: the server
 * @s: a player
 * @type: a damage type
 *
 * Returns: the player's armour points against @type, all pieces worn
 */
gdouble
craft_combat_armour_of_player(
	CraftServer     *self,
	CraftSession    *s,
	CraftDamageType  type
){
	gdouble total = 0.0;
	guint i;

	if (s->armour == NULL || self->combat == NULL)
		return 0.0;
	for (i = 0; i < CRAFT_ARMOUR_N_SLOTS; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->armour, i);
		const CraftArmourSpec *a = craft_item_stack_is_empty(st) ? NULL : craft_combat_table_armour(self->combat, st->item);

		/* (a helmet carried in the off hand is not worn, 0.95) */
		if (a != NULL && (guint)a->slot == i)
			total += a->protect[type];
	}
	return total;
}

/* every piece worn loses a use (a ceramic plate a use per hit point of a bullet); worn out, it is gone */
static void
wear_armour(
	CraftServer       *self,
	CraftSession      *s,
	const CraftDamage *dmg
){
	guint i;

	/* (a shield wears by what it stops; a tank's and a mask's wear is what is
	 * used of them) */
	for (i = 0; i < CRAFT_ARMOUR_OFFHAND; i++)
	{
		CraftItemStack st = *craft_inventory_get(s->armour, i);
		const CraftItemDef *def = craft_item_stack_is_empty(&st) ? NULL : craft_item_registry_get(self->items, st.item);
		guint wear = 1;

		if (def == NULL || def->durability == 0)
			continue;
		if (dmg->type == CRAFT_DAMAGE_BALLISTIC && g_strcmp0(def->name, "plate_carrier") == 0)
			wear = (guint)MAX(1.0, dmg->amount);
		st.damage = (guint16)MIN(65535u, st.damage + wear);
		craft_inventory_set(s->armour, i, st.damage >= def->durability ? NULL : &st);
		/* (0.97) it was simply gone, in the middle of a fight */
		if (st.damage >= def->durability)
		{
			g_autofree gchar *name = g_strdelimit(g_strdup(def->name), "_", ' ');
			g_autofree gchar *line = g_strdup_printf("Your %s %s in pieces.", name, g_str_has_suffix(name, "s") ? "are" : "is");

			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
		}
		s->inv_dirty = TRUE;
	}
}

/* the shield in the off hand stops a hit from in front */
static gboolean
shield_blocks(
	CraftServer       *self,
	CraftSession      *s,
	const CraftDamage *dmg,
	const gdouble     *from
){
	const CraftItemStack *st = craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND);
	const CraftArmourSpec *a = craft_item_stack_is_empty(st) ? NULL : craft_combat_table_armour(self->combat, st->item);
	gdouble yaw;
	gdouble look[2];
	gdouble to[2];
	gdouble d;

	/* raised unless its holder swung in the last half second */
	if (a == NULL || a->slot != CRAFT_ARMOUR_OFFHAND || a->block <= 0.0 || from == NULL || dmg->shield_break ||
	    (s->region != NULL && s->region->ticks >= s->last_swing && s->region->ticks < s->last_swing + 10))
		return FALSE;
	/* bullets go through all but a shield rated against them */
	if (dmg->type == CRAFT_DAMAGE_BALLISTIC && a->protect[CRAFT_DAMAGE_BALLISTIC] <= 0.0)
		return FALSE;
	yaw = s->yaw * G_PI / 180.0;
	look[0] = -sin(yaw);
	look[1] = -cos(yaw);
	to[0] = from[0] - s->pos[0];
	to[1] = from[2] - s->pos[2];
	d = sqrt(to[0] * to[0] + to[1] * to[1]);
	/* in front: within 60 degrees of where the player looks */
	if (d < 0.01 || (look[0] * to[0] + look[1] * to[1]) / d < 0.5)
		return FALSE;
	return g_random_double() < a->block;
}

/**
 * craft_combat_hurt_player: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player hurt
 * @dmg: the hit
 * @from: (nullable) (array fixed-size=3): where it came from (a shield's direction)
 *
 * A hit on a player: a shield may stop it, armour takes its share (and
 * wears), a knife's bleed and a burning round's fire follow.
 */
void
craft_combat_hurt_player(
	CraftServer       *self,
	CraftTickRegion   *region,
	CraftSession      *s,
	const CraftDamage *dmg,
	const gdouble     *from
){
	gdouble amount;

	if (s->dead || s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return;
	if (shield_blocks(self, s, dmg, from))
	{
		CraftItemStack st = *craft_inventory_get(s->armour, CRAFT_ARMOUR_OFFHAND);
		const CraftItemDef *def = craft_item_registry_get(self->items, st.item);

		if (def != NULL && def->durability > 0)
		{
			st.damage++;
			craft_inventory_set(s->armour, CRAFT_ARMOUR_OFFHAND, st.damage >= def->durability ? NULL : &st);
			s->inv_dirty = TRUE;
		}
		return;
	}
	amount = craft_damage_after_armour(dmg, craft_combat_armour_of_player(self, s, dmg->type));
	wear_armour(self, s, dmg);
	/* a rubber baton hurts, but never kills */
	if (!dmg->lethal)
		amount = MIN(amount, MAX(0.0, s->health - 1.0));
	if (dmg->bleed > 0.0)
	{
		s->bleed_ticks = 3 * self->tick_rate;
		s->bleed_rate = dmg->bleed / s->bleed_ticks;
	}
	if (dmg->burn > 0.0)
		s->burn_ticks = MAX(s->burn_ticks, (guint)(dmg->burn * self->tick_rate));
	/* (0.97) by whom, for the word of their death */
	{
		CraftEntity *by = (dmg->attacker != 0) ? craft_region_find_entity(region, dmg->attacker) : NULL;
		const gchar *kind = (by != NULL) ? craft_entity_get_kind(by) : NULL;

		s->last_hurt_kind = (kind == NULL) ? NULL : (g_strcmp0(kind, "human") == 0) ? (dmg->type == CRAFT_DAMAGE_BALLISTIC ? "stranger's bullet" : "stranger") : kind;
	}
	craft_player_hurt_by(self, region, s, amount, "weapon");
}

/**
 * craft_combat_hurt_entity: (skip)
 * @ctx: the region's tick
 * @e: an entity
 * @dmg: the hit
 *
 * A hit on a mob (or a vehicle, robot): its hide from data/combat.yaml
 * takes its share.
 */
void
craft_combat_hurt_entity(
	CraftEntityTick   *ctx,
	CraftEntity       *e,
	const CraftDamage *dmg
){
	const CraftMobArmour *hide = (ctx->server->combat != NULL)
	                             ? craft_combat_table_mob(ctx->server->combat, craft_entity_get_kind(e)) : NULL;
	gdouble amount = craft_damage_after_armour(dmg, hide != NULL ? hide->protect[dmg->type] : 0.0);

	if (!dmg->lethal)
		amount = MIN(amount, MAX(0.0, craft_entity_get_health(e) - 1.0));
	/* a knife's bleed, at once on a mob (it does not wait to die) */
	amount += dmg->bleed;
	if (amount > 0.0)
		craft_entity_hurt(e, ctx, amount, dmg->attacker);
	/* (0.64) a kill counts towards the attacker's contracts (people count
	 * where they die, craft_human_die, however they die) */
	if (amount > 0.0 && dmg->attacker != 0 && ctx->region != NULL && !CRAFT_IS_HUMAN(e) &&
	    (craft_entity_is_removed(e) || craft_entity_get_health(e) <= 0.0))
	{
		guint i;

		for (i = 0; i < ctx->region->sessions->len; i++)
		{
			CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);

			if (s->id == dmg->attacker)
			{
				craft_quests_on_kill(ctx->server, s, e);
				/* (0.77) a monster less: whoever lives here saw it */
				if (CRAFT_IS_MOB(e) && craft_mob_is_hostile(CRAFT_MOB(e)))
				{
					gdouble at[3];

					craft_entity_get_position(e, at);
					craft_residents_helped(ctx->server, ctx->region, s, at);
				}
			}
		}
	}
}

/* ── noise ───────────────────────────────────────────────────────────── */

/**
 * craft_combat_noise: (skip)
 * @ctx: the region's tick
 * @pos: (array fixed-size=3): where the noise was
 * @radius: blocks it carries
 *
 * Hostile mobs within @radius come to see (a gunshot).  What players, their
 * turrets and robots fire also calls craft_train_horde_noise(): the horde
 * behind a train does not count a fight between others against it (0.77).
 */
void
craft_combat_noise(
	CraftEntityTick *ctx,
	const gdouble   *pos,
	gdouble          radius
){
	guint i;

	if (radius <= 0.0)
		return;
	for (i = 0; i < ctx->region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(ctx->region->entities, i);
		gdouble at[3];

		if (!CRAFT_IS_MOB(e) || craft_entity_is_removed(e))
			continue;
		craft_entity_get_position(e, at);
		if ((at[0] - pos[0]) * (at[0] - pos[0]) + (at[1] - pos[1]) * (at[1] - pos[1]) + (at[2] - pos[2]) * (at[2] - pos[2]) <=
		    radius * radius)
			craft_mob_alert(CRAFT_MOB(e), pos);
	}
}

/* ── projectiles ─────────────────────────────────────────────────────── */

struct _CraftProjectile
{
	CraftEntity          parent_instance;

	const CraftAmmoSpec *ammo;
	gdouble              damage;
	gdouble              penetration;
	guint                owner;        /* a player's session id or an entity id */
	gboolean             owner_player;
	guint                party;       /* the shooter's, 0: none (0.72) */
	gdouble              vel[3];
	gdouble              gravity;
	guint                life;
};

G_DEFINE_FINAL_TYPE(CraftProjectile, craft_projectile, CRAFT_TYPE_ENTITY)

/* sets a fire on top of x, y, z when there is room */
static void
light_fire(
	CraftEntityTick *ctx,
	gint             x,
	gint             y,
	gint             z
){
	CraftServer *server = ctx->server;
	g_autoptr(GArray) edits = NULL;
	CraftBlockEdit e;

	if (server->weather.fire == LRG_VOXEL_AIR || lrg_voxel_world_get_voxel(ctx->region->world, x, y, z) != LRG_VOXEL_AIR)
		return;
	/* Fix: CWE-863 - a fire arrow does not light a claim that keeps fire out (the
	 * weather's fire and spreading already ask; a shot did not) */
	if (!craft_claims_flag(server, x, z, CRAFT_CLAIM_FLAG_FIRE))
		return;
	lrg_voxel_world_set_voxel(ctx->region->world, x, y, z, server->weather.fire);
	edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = LRG_VOXEL_AIR;
	e.new_id = server->weather.fire;
	g_array_append_val(edits, e);
	craft_region_apply_edits(server, ctx->region, edits, 0.0);
}

/* the hit's damage */
static CraftDamage
damage_of(
	CraftProjectile *self
){
	CraftDamage d;

	memset(&d, 0, sizeof(d));
	d.amount = self->damage;
	d.type = self->ammo->type;
	d.penetration = self->penetration;
	d.attacker = self->owner;
	d.lethal = (self->ammo->effect != CRAFT_AMMO_NONLETHAL);
	d.burn = (self->ammo->effect == CRAFT_AMMO_FIRE) ? 4.0 : 0.0;
	return d;
}

/* it is done: an explosive round bursts, a burning one sets its fire */
static void
impact(
	CraftProjectile *self,
	CraftEntityTick *ctx,
	const gdouble   *at,
	const gint      *block_before
){
	if (self->ammo->effect == CRAFT_AMMO_EXPLODE)
	{
		gdouble from[3] = { at[0], at[1], at[2] };

		/* (0.94) in front of the wall it hit, not in it: the wall is cover */
		if (block_before != NULL)
		{
			from[0] = block_before[0] + 0.5;
			from[1] = block_before[1] + 0.5;
			from[2] = block_before[2] + 0.5;
		}
		craft_region_explode(ctx->server, ctx->region, from, MAX(self->ammo->radius, 0.5), self->party,
		                     self->owner_player ? self->owner : 0);
	}
	else if (self->ammo->effect == CRAFT_AMMO_FIRE && block_before != NULL)
		light_fire(ctx, block_before[0], block_before[1], block_before[2]);
	craft_entity_remove(CRAFT_ENTITY(self));
}

/* shot_by_friend: whether @s is of the shooter's party, which does not
 * fight itself (0.72). By the party the shot left with: the shooter may
 * be in another region by now */
static gboolean
shot_by_friend(
	CraftProjectile *self,
	CraftSession    *s
){
	return self->party != 0 && s->party_id == self->party && !s->party_fire;
}

/* the first body (player or entity) the segment a -> b passes through; its distance along it */
static gboolean
first_body(
	CraftProjectile  *self,
	CraftEntityTick  *ctx,
	const gdouble    *a,
	const gdouble    *b,
	gdouble          *t_out,
	CraftEntity     **entity_out,
	CraftSession    **session_out
){
	gdouble best = 2.0;
	guint i;

	*entity_out = NULL;
	*session_out = NULL;
	/* a body is a box; the segment's slab test against it */
	for (i = 0; i < ctx->region->entities->len + ctx->region->sessions->len; i++)
	{
		gdouble lo[3];
		gdouble hi[3];
		gdouble t0 = 0.0;
		gdouble t1 = 1.0;
		guint k;
		gboolean miss = FALSE;
		CraftEntity *e = NULL;
		CraftSession *s = NULL;

		if (i < ctx->region->entities->len)
		{
			gdouble pos[3];
			gdouble hw;
			gdouble h;

			e = g_ptr_array_index(ctx->region->entities, i);
			if (e == CRAFT_ENTITY(self) || craft_entity_is_removed(e) || CRAFT_IS_ITEM_ENTITY(e) || CRAFT_IS_PROJECTILE(e) || craft_endgame_is_ember(e) ||
			    (!self->owner_player && craft_entity_get_id(e) == self->owner))
				continue;
			craft_entity_get_position(e, pos);
			craft_entity_get_size(e, &hw, &h);
			lo[0] = pos[0] - hw; lo[1] = pos[1]; lo[2] = pos[2] - hw;
			hi[0] = pos[0] + hw; hi[1] = pos[1] + h; hi[2] = pos[2] + hw;
		}
		else
		{
			s = g_ptr_array_index(ctx->region->sessions, i - ctx->region->entities->len);
			/* with pvp off nobody's shot hurts a player: not a player's, a
			 * robot's nor a turret's (monsters do not shoot) */
			if (!ctx->server->pvp || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR ||
			    !craft_claims_flag(ctx->server, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), CRAFT_CLAIM_FLAG_PVP) ||
			    (self->owner_player && (s->id == self->owner || shot_by_friend(self, s))))
				continue;
			lo[0] = s->pos[0] - 0.3; lo[1] = s->pos[1]; lo[2] = s->pos[2] - 0.3;
			hi[0] = s->pos[0] + 0.3; hi[1] = s->pos[1] + 1.8; hi[2] = s->pos[2] + 0.3;
		}
		for (k = 0; k < 3 && !miss; k++)
		{
			gdouble d = b[k] - a[k];

			if (fabs(d) < 1e-9)
			{
				if (a[k] < lo[k] || a[k] > hi[k])
					miss = TRUE;
				continue;
			}
			{
				gdouble u = (lo[k] - a[k]) / d;
				gdouble v = (hi[k] - a[k]) / d;

				if (u > v)
				{
					gdouble w = u;

					u = v;
					v = w;
				}
				t0 = MAX(t0, u);
				t1 = MIN(t1, v);
				if (t0 > t1)
					miss = TRUE;
			}
		}
		if (!miss && t0 < best)
		{
			best = t0;
			*entity_out = e;
			*session_out = s;
		}
	}
	*t_out = best;
	return best <= 1.0;
}

static void
craft_projectile_tick(
	CraftEntity     *entity,
	CraftEntityTick *ctx
){
	CraftProjectile *self = CRAFT_PROJECTILE(entity);
	LrgVoxelWorld *world = ctx->region->world;
	CraftServer *server = ctx->server;
	gdouble a[3];
	gdouble b[3];
	gdouble dist;
	gint steps;
	gint i;
	gint prev[3] = { G_MININT, 0, 0 };
	gboolean hull;

	if (self->life-- == 0)
	{
		craft_entity_remove(entity);
		return;
	}
	craft_entity_get_position(entity, a);
	self->vel[1] -= self->gravity * ctx->dt;
	for (i = 0; i < 3; i++)
		b[i] = a[i] + self->vel[i] * ctx->dt;
	/* the wall of a train's car (it is no block): no further than that (0.78) */
	{
		gdouble t;

		hull = craft_train_horde_stops(server, a, b, &t);
		for (i = 0; hull && i < 3; i++)
			b[i] = a[i] + (b[i] - a[i]) * t;
	}

	/* 1. bodies along the way, first */
	{
		gdouble t;
		CraftEntity *e = NULL;
		CraftSession *s = NULL;
		gdouble block_t = 2.0;
		gdouble hit[3];
		CraftDamage d = damage_of(self);

		/* how far the blocks let it get (looked at below): a body behind a wall is safe */
		dist = sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
		steps = MAX(1, (gint)ceil(dist / 0.2));
		for (i = 1; i <= steps && block_t > 1.0; i++)
		{
			gdouble f = (gdouble)i / steps;
			gint c[3] = { (gint)floor(a[0] + (b[0] - a[0]) * f), (gint)floor(a[1] + (b[1] - a[1]) * f),
			              (gint)floor(a[2] + (b[2] - a[2]) * f) };
			guint16 id;

			if (!lrg_voxel_world_has_chunk(world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
			{
				block_t = f;
				break;
			}
			id = lrg_voxel_world_get_voxel(world, c[0], c[1], c[2]);
			if (id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(server->registry, id))
				block_t = f;
		}
		if (first_body(self, ctx, a, b, &t, &e, &s) && t <= block_t)
		{
			for (i = 0; i < 3; i++)
				hit[i] = a[i] + (b[i] - a[i]) * t;
			if (s != NULL)
				craft_combat_hurt_player(server, ctx->region, s, &d, a);
			else if (e != NULL)
			{
				craft_combat_hurt_entity(ctx, e, &d);
				/* a baton (and any hit) shoves a little */
				craft_entity_set_velocity(e, self->vel[0] * 0.02, 2.0, self->vel[2] * 0.02);
			}
			impact(self, ctx, hit, NULL);
			return;
		}
	}

	/* 2. blocks along the way: shattered, gone through, glanced off, or stopped by */
	for (i = 1; i <= steps; i++)
	{
		gdouble f = (gdouble)i / steps;
		gdouble p[3] = { a[0] + (b[0] - a[0]) * f, a[1] + (b[1] - a[1]) * f, a[2] + (b[2] - a[2]) * f };
		gint c[3] = { (gint)floor(p[0]), (gint)floor(p[1]), (gint)floor(p[2]) };
		guint16 id;
		const CraftMaterial *mat;

		if (c[0] == prev[0] && c[1] == prev[1] && c[2] == prev[2])
			continue;
		if (!lrg_voxel_world_has_chunk(world, c[0] >> CRAFT_CHUNK_SHIFT, c[1] >> CRAFT_CHUNK_SHIFT, c[2] >> CRAFT_CHUNK_SHIFT))
		{
			craft_entity_remove(entity);
			return;
		}
		id = lrg_voxel_world_get_voxel(world, c[0], c[1], c[2]);
		if (id == LRG_VOXEL_AIR || !lrg_voxel_block_registry_is_collidable(server->registry, id))
		{
			memcpy(prev, c, sizeof(c));
			continue;
		}
		mat = craft_material_table_get(server->materials, id);
		/* glass, leaves, panes: they shatter and it flies on (a bullet; an arrow sticks) */
		/* Fix: CWE-863 - in a claim that keeps explosions out a bullet shatters nothing
		 * (anyone could shoot out the windows of someone's base); it stops instead */
		if (mat->hardness >= 0.0 && mat->hardness <= 0.5 && self->ammo->velocity > 100.0 &&
		    craft_claims_flag(server, c[0], c[2], CRAFT_CLAIM_FLAG_EXPLOSIONS))
		{
			g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
			CraftBlockEdit e = { c[0], c[1], c[2], id, LRG_VOXEL_AIR };

			lrg_voxel_world_set_voxel(world, c[0], c[1], c[2], LRG_VOXEL_AIR);
			g_array_append_val(edits, e);
			craft_region_apply_edits(server, ctx->region, edits, 0.0);
			self->damage *= 0.8;
			memcpy(prev, c, sizeof(c));
			continue;
		}
		/* a round with penetration goes through soft blocks (wood, dirt), losing some */
		if (mat->hardness >= 0.0 && self->penetration >= mat->hardness * 4.0 && self->ammo->velocity > 100.0)
		{
			self->penetration -= mat->hardness * 4.0;
			self->damage *= 0.7;
			memcpy(prev, c, sizeof(c));
			continue;
		}
		/* a glancing hit on stone or metal ricochets, once in a while */
		if (self->ammo->velocity > 100.0 && mat->hardness >= 1.5 && prev[0] != G_MININT && g_random_double() < 0.35)
		{
			gint n[3] = { c[0] - prev[0], c[1] - prev[1], c[2] - prev[2] };
			gdouble speed = sqrt(self->vel[0] * self->vel[0] + self->vel[1] * self->vel[1] + self->vel[2] * self->vel[2]);
			gdouble along = 0.0;
			guint k;

			for (k = 0; k < 3; k++)
				along += self->vel[k] * n[k];
			/* shallow: little of its speed goes into the face */
			if (speed > 0.0 && fabs(along) / speed < 0.35)
			{
				for (k = 0; k < 3; k++)
					if (n[k] != 0)
						self->vel[k] = -self->vel[k] * 0.6;
				self->damage *= 0.5;
				craft_entity_set_position(entity, prev[0] + 0.5, prev[1] + 0.5, prev[2] + 0.5);
				/* heard by whoever is in the region */
				for (k = 0; k < ctx->region->sessions->len; k++)
					craft_session_send(g_ptr_array_index(ctx->region->sessions, k),
					                   craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "ricochet", prev[0] + 0.5,
					                                           prev[1] + 0.5, prev[2] + 0.5, 0.9 + g_random_double() * 0.2));
				return;
			}
		}
		/* stopped */
		impact(self, ctx, p, prev[0] != G_MININT ? prev : NULL);
		return;
	}
	if (hull)
	{
		impact(self, ctx, b, NULL);
		return;
	}
	craft_entity_set_position(entity, b[0], b[1], b[2]);
	/* it faces where it flies (an arrow's model) */
	craft_entity_set_yaw(entity, atan2(-self->vel[0], -self->vel[2]) * 180.0 / G_PI);
}

static void
craft_projectile_describe(
	CraftEntity     *entity,
	GVariantBuilder *extra
){
	CraftProjectile *self = CRAFT_PROJECTILE(entity);

	g_variant_builder_add(extra, "{sv}", "tracer", g_variant_new_boolean(self->ammo->effect == CRAFT_AMMO_TRACER));
	g_variant_builder_add(extra, "{sv}", "arrow", g_variant_new_boolean(self->ammo->velocity <= 100.0));
	g_variant_builder_add(extra, "{sv}", "velocity", g_variant_new("(ddd)", self->vel[0], self->vel[1], self->vel[2]));
}

static void
craft_projectile_class_init(
	CraftProjectileClass *klass
){
	CraftEntityClass *e = CRAFT_ENTITY_CLASS(klass);

	e->kind = "projectile";
	e->tick = craft_projectile_tick;
	e->describe = craft_projectile_describe;
}

static void
craft_projectile_init(
	CraftProjectile *self
){
	self->life = PROJECTILE_LIFE;
}

/**
 * craft_combat_fire: (skip)
 * @ctx: the region's tick
 * @owner: who fired (a player's session id, or an entity's id)
 * @owner_player: @owner is a player
 * @pos: (array fixed-size=3): the muzzle
 * @dir: (array fixed-size=3): where it points (a unit vector)
 * @ammo: the round
 * @spread: degrees of the gun's spread (each pellet strays within it)
 * @scale: the gun's damage scale (a bow's draw too)
 *
 * Sends a round's projectiles on their way (a shotgun shell's pellets
 * each their own way).
 */
void
craft_combat_fire(
	CraftEntityTick     *ctx,
	guint                owner,
	gboolean             owner_player,
	const gdouble       *pos,
	const gdouble       *dir,
	const CraftAmmoSpec *ammo,
	gdouble              spread,
	gdouble              scale
){
	guint party = 0;
	guint n;

	gdouble start[3];
	gdouble t;

	/* a muzzle held through the wall of a train's car: from this side of it (0.78) */
	for (n = 0; n < 3; n++)
		start[n] = pos[n] - dir[n] * 0.75;
	if (!craft_train_horde_stops(ctx->server, start, pos, &t))
		memcpy(start, pos, sizeof(start));
	/* who shoots is in this region now */
	for (n = 0; owner_player && n < ctx->region->sessions->len; n++)
	{
		CraftSession *o = g_ptr_array_index(ctx->region->sessions, n);

		if (o->id == owner)
			party = o->party_id;
	}
	for (n = 0; n < ammo->pellets; n++)
	{
		g_autoptr(CraftProjectile) p = g_object_new(CRAFT_TYPE_PROJECTILE, NULL);
		gdouble cone = (spread + ammo->spread) * G_PI / 180.0;
		gdouble yaw = atan2(dir[0], dir[2]) + g_random_double_range(-cone, cone) * 0.5;
		gdouble pitch = asin(CLAMP(dir[1], -1.0, 1.0)) + g_random_double_range(-cone, cone) * 0.5;
		gdouble speed = ammo->velocity * (ammo->velocity <= 100.0 ? CLAMP(scale, 0.2, 1.5) : 1.0);

		p->ammo = ammo;
		p->damage = ammo->damage * scale;
		p->penetration = ammo->penetration;
		p->owner = owner;
		p->owner_player = owner_player;
		p->party = party;
		p->vel[0] = sin(yaw) * cos(pitch) * speed;
		p->vel[1] = sin(pitch) * speed;
		p->vel[2] = cos(yaw) * cos(pitch) * speed;
		p->gravity = (ammo->velocity <= 100.0) ? GRAVITY_ARROW : GRAVITY_BULLET;
		craft_entity_set_size(CRAFT_ENTITY(p), 0.05, 0.05);
		craft_entity_set_position(CRAFT_ENTITY(p), start[0], start[1], start[2]);
		craft_region_spawn(ctx->server, ctx->region, CRAFT_ENTITY(p));
	}
}

/* ── melee ───────────────────────────────────────────────────────────── */

/**
 * craft_combat_melee: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player swinging
 * @target: (nullable): the entity hit, or %NULL
 * @victim: (nullable): the player hit (PvP), or %NULL
 *
 * A swing with what the player holds: its class's damage type, the
 * charge since the last swing, and its ability.
 */
void
craft_combat_melee(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftEntity     *target,
	CraftSession    *victim
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = craft_item_stack_is_empty(held) ? NULL : craft_item_registry_get(self->items, held->item);
	const CraftWeaponSpec *w = (def != NULL && self->combat != NULL) ? craft_combat_table_weapon(self->combat, def->id) : NULL;
	guint64 now = region->ticks;
	guint cooldown = (w != NULL) ? w->cooldown : 10;
	/* Fix: CWE-191 Integer Underflow - region tick counters are per region, so a
	 * last_swing taken in another region may be ahead of now; the unsigned
	 * subtraction wrapped to a huge value and gave every swing full charge */
	guint64 since = (now >= s->last_swing) ? now - s->last_swing : 0;
	gdouble charge = CLAMP((gdouble)since / (gdouble)MAX(cooldown, 1u), 0.0, 1.0);
	CraftDamage d;
	CraftEntityTick ctx;

	memset(&d, 0, sizeof(d));
	d.amount = ((def != NULL && def->damage > 0.0) ? def->damage : 1.0) * (0.2 + 0.8 * charge * charge);
	d.type = (w != NULL) ? w->type : CRAFT_DAMAGE_BLUNT;
	d.attacker = s->id;
	d.lethal = TRUE;
	d.crush = (w != NULL && w->ability == CRAFT_ABILITY_CRUSH);
	d.shield_break = (w != NULL && w->ability == CRAFT_ABILITY_SHIELD_BREAK);
	d.bleed = (w != NULL && w->ability == CRAFT_ABILITY_BLEED && charge > 0.9) ? 3.0 : 0.0;
	s->last_swing = now;
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	if (victim != NULL)
	{
		gdouble from[3] = { s->pos[0], s->pos[1], s->pos[2] };

		craft_combat_hurt_player(self, region, victim, &d, from);
		return;
	}
	if (target == NULL)
		return;
	craft_combat_hurt_entity(&ctx, target, &d);
	/* a sword's full swing hits others close to its target for half */
	if (w != NULL && w->ability == CRAFT_ABILITY_SWEEP && charge > 0.9)
	{
		gdouble at[3];
		guint i;

		craft_entity_get_position(target, at);
		d.amount *= 0.5;
		for (i = 0; i < region->entities->len; i++)
		{
			CraftEntity *o = g_ptr_array_index(region->entities, i);
			gdouble p[3];

			if (o == target || !CRAFT_IS_MOB(o) || craft_entity_is_removed(o))
				continue;
			craft_entity_get_position(o, p);
			if ((p[0] - at[0]) * (p[0] - at[0]) + (p[2] - at[2]) * (p[2] - at[2]) <= 2.25 && fabs(p[1] - at[1]) < 1.5)
				craft_combat_hurt_entity(&ctx, o, &d);
		}
	}
}

/**
 * craft_combat_reach: (skip)
 * @self: the server
 * @s: a player
 *
 * Returns: how far the held weapon reaches (a spear further)
 */
gdouble
craft_combat_reach(
	CraftServer  *self,
	CraftSession *s
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftWeaponSpec *w = (!craft_item_stack_is_empty(held) && self->combat != NULL)
	                           ? craft_combat_table_weapon(self->combat, held->item) : NULL;

	return (w != NULL) ? w->reach : 4.5;
}

/* ── guns ────────────────────────────────────────────────────────────── */

/* the first inventory stack of a round of @calibre (the kind already loaded first) */
static gint
find_round(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *calibre,
	guint16       prefer
){
	gint found = -1;
	guint i;

	for (i = 0; i < CRAFT_INVENTORY_PLAYER_SIZE; i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);
		const CraftAmmoSpec *a = craft_item_stack_is_empty(st) ? NULL : craft_combat_table_ammo(self->combat, st->item);

		if (a == NULL || g_strcmp0(a->calibre, calibre) != 0)
			continue;
		if (st->item == prefer)
			return (gint)i;
		if (found < 0)
			found = (gint)i;
	}
	return found;
}

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

/* whether the gun in a key's slot is the one that jammed there */
static gboolean
is_jammed(
	const CraftSession *s,
	guint               slot,
	guint16             item
){
	return slot < G_N_ELEMENTS(s->jammed) && item != CRAFT_ITEM_NONE && s->jammed[slot] == item;
}

/* a gun jams, or (CRAFT_ITEM_NONE) is clear again; their client is told */
static void
set_jam(
	CraftSession *s,
	guint         slot,
	guint16       item
){
	if (slot >= G_N_ELEMENTS(s->jammed) || s->jammed[slot] == item)
		return;
	s->jammed[slot] = item;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_JAM, "(uq)", slot, item));
}

/**
 * craft_combat_shoot: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @yaw: where they aim (degrees)
 * @pitch: (degrees)
 * @draw: a bow's draw, 0..1 (guns: ignored)
 *
 * The SHOOT packet (see the top of the file).
 */
void
craft_combat_shoot(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gdouble          yaw,
	gdouble          pitch,
	gdouble          draw
){
	CraftItemStack gun = *craft_inventory_get(s->inventory, s->selected);
	const CraftGunSpec *spec = craft_item_stack_is_empty(&gun) ? NULL : craft_combat_table_gun(self->combat, gun.item);
	const CraftItemDef *gdef = craft_item_stack_is_empty(&gun) ? NULL : craft_item_registry_get(self->items, gun.item);
	const CraftAmmoSpec *ammo = NULL;
	CraftEntityTick ctx;
	gdouble dir[3];
	gdouble muzzle[3];
	gdouble scale;
	gdouble y;
	gdouble p;

	if (spec == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || !isfinite(yaw) || !isfinite(pitch) ||
	    !isfinite(draw))
		return;
	craft_player_end_shelter(s);
	/* a server may do without firearms (server.combat.firearms): bows and crossbows still shoot */
	if (!self->firearms && spec->magazine > 0 && g_strcmp0(spec->calibre, "bolt") != 0)
		return;
	/* Fix: CWE-799 - the fire rate and the reload are the server's: a client
	 * sending SHOOT faster than the gun fires gets no more shots */
	/* Fix: CWE-682 Incorrect Calculation - ready_tick is a tick of the region the
	 * last shot was fired in; ticks are per region, so one far ahead of this
	 * region's (no gun fires for hours) is stale: no fire delay is over 1000 ticks */
	if (s->ready_tick > region->ticks + 1000u)
		s->ready_tick = 0;
	if (region->ticks < s->ready_tick || s->reload_ticks > 0)
		return;
	/* the aim may not be far from where the player looks */
	y = remainder(yaw - s->yaw, 360.0);
	p = pitch - s->pitch;
	if (fabs(y) > 30.0 || fabs(p) > 30.0)
		return;

	/* 1. the round: from the magazine, or for a bow an arrow from the inventory */
	if (spec->magazine == 0)
	{
		gint slot = find_round(self, s, spec->calibre, 0);
		CraftItemStack st;

		if (slot < 0)
			return;
		st = *craft_inventory_get(s->inventory, (guint)slot);
		ammo = craft_combat_table_ammo(self->combat, st.item);
		if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			st.count--;
			craft_inventory_set(s->inventory, (guint)slot, st.count > 0 ? &st : NULL);
		}
		scale = spec->damage_scale * CLAMP(draw, 0.2, 1.0);
	}
	else
	{
		guint count = craft_gun_data_count(gun.data);
		guint foul = craft_gun_data_fouling(gun.data);

		if (count == 0)
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "gun_click", s->pos[0], s->pos[1] + 1.5,
			                                              s->pos[2], 1.0));
			s->ready_tick = region->ticks + spec->fire_ticks;
			return;
		}
		/* a fouled barrel jams now and then: a reload clears it.  (0.123) That gun
		 * and no other: whoever drew a pistol because of it had one that did
		 * nothing either, and was not told why */
		if (is_jammed(s, s->selected, gun.item))
		{
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "gun_click", s->pos[0], s->pos[1] + 1.5,
			                                              s->pos[2], 1.0));
			s->ready_tick = region->ticks + spec->fire_ticks;
			return;
		}
		if (foul > JAM_FROM && g_random_double() < (gdouble)(foul - JAM_FROM) / 400.0 * self->fouling)
		{
			say(s, "Jammed! Reload to clear it.");
			set_jam(s, s->selected, gun.item);
			s->ready_tick = region->ticks + spec->fire_ticks;
			return;
		}
		ammo = craft_combat_table_ammo(self->combat, craft_gun_data_round(gun.data));
		if (ammo == NULL)
			return;
		gun.data = craft_gun_data_make(craft_gun_data_round(gun.data), count - 1,
		                               MIN(255u, foul + (guint)(ammo->fouling * self->fouling)));
		/* the barrel wears */
		if (gdef != NULL && gdef->durability > 0 && s->mode == CRAFT_GAME_MODE_SURVIVAL)
			gun.damage++;
		craft_inventory_set(s->inventory, s->selected, (gdef != NULL && gdef->durability > 0 && gun.damage >= gdef->durability)
		                                               ? NULL : &gun);
		scale = spec->damage_scale;
	}
	if (ammo == NULL)
		return;
	s->inv_dirty = TRUE;
	s->ready_tick = region->ticks + spec->fire_ticks;

	/* 2. off it goes, from the eye along the aim */
	yaw *= G_PI / 180.0;
	pitch *= G_PI / 180.0;
	dir[0] = -sin(yaw) * cos(pitch);
	dir[1] = sin(pitch);
	dir[2] = -cos(yaw) * cos(pitch);
	muzzle[0] = s->pos[0] + dir[0] * 0.5;
	muzzle[1] = s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT - 0.1 + dir[1] * 0.5;
	muzzle[2] = s->pos[2] + dir[2] * 0.5;
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	craft_combat_fire(&ctx, s->id, TRUE, muzzle, dir, ammo, spec->spread, scale);

	/* 3. the bang (every player near hears it), the case on the ground, the monsters coming */
	{
		g_autofree gchar *sound = g_strdup_printf("shot_%s", gdef != NULL ? gdef->name : "gun");
		gboolean suppressed = FALSE;
		gboolean brake = FALSE;
		guint16 brake_item = craft_item_registry_lookup(self->items, "muzzle_brake");
		gdouble eye[3] = { s->pos[0], s->pos[1] + CRAFT_PLAYER_EYE_HEIGHT, s->pos[2] };
		guint i;

		/* a suppressor anywhere in the hotbar (fitted) quiets it */
		for (i = 0; i < CRAFT_INVENTORY_HOTBAR && spec->magazine > 0; i++)
		{
			const CraftItemStack *st = craft_inventory_get(s->inventory, i);

			suppressed = suppressed || (!craft_item_stack_is_empty(st) &&
			                            st->item == craft_item_registry_lookup(self->items, "suppressor"));
			brake = brake || (!craft_item_stack_is_empty(st) && st->item == brake_item);
		}
		/* (0.94) and what it does to the ears around it */
		craft_ears_shot(self, region, gun.item, eye, dir, brake, suppressed);
		if (spec->magazine > 0)
			craft_gases_spark(self, region, muzzle);
		for (i = 0; i < region->sessions->len; i++)
		{
			CraftSession *o = g_ptr_array_index(region->sessions, i);

			craft_session_send(o, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)",
			                                              suppressed ? "shot_suppressed" : sound, muzzle[0], muzzle[1],
			                                              muzzle[2], 1.0));
		}
		if (ammo->casing != CRAFT_ITEM_NONE && s->mode == CRAFT_GAME_MODE_SURVIVAL)
		{
			CraftItemStack casing = { ammo->casing, 1, 0, 0 };
			gdouble side[3] = { cos(yaw) * 2.0, 2.0, -sin(yaw) * 2.0 };
			gdouble at[3] = { s->pos[0], s->pos[1] + 1.2, s->pos[2] };

			craft_region_spawn_item(self, region, at, &casing, side);
		}
		craft_combat_noise(&ctx, muzzle, suppressed ? spec->noise * 0.25 : spec->noise);
		craft_train_horde_noise(self, muzzle, suppressed ? spec->noise * 0.25 : spec->noise);
	}
}

/**
 * craft_combat_reload: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 *
 * The RELOAD packet: starts filling the held gun (the rounds come out of
 * the inventory when the reload is done); clears a jam.
 */
void
craft_combat_reload(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemStack *gun = craft_inventory_get(s->inventory, s->selected);
	const CraftGunSpec *spec = craft_item_stack_is_empty(gun) ? NULL : craft_combat_table_gun(self->combat, gun->item);
	gboolean jammed;

	(void)region;
	if (spec == NULL || spec->magazine == 0 || s->dead || s->reload_ticks > 0)
		return;
	jammed = is_jammed(s, s->selected, gun->item);
	if (!jammed && craft_gun_data_count(gun->data) >= spec->magazine)
		return;
	if (find_round(self, s, spec->calibre, craft_gun_data_round(gun->data)) < 0 && !jammed &&
	    s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		say(s, "No rounds for it.");
		return;
	}
	s->reload_ticks = spec->reload_ticks;
	s->reload_slot = s->selected;
	s->reload_item = gun->item;
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SOUND, "(sdddd)", "gun_reload", s->pos[0], s->pos[1] + 1.5,
	                                              s->pos[2], 1.0));
}

/* a reload done: the gun takes rounds (one kind) from the inventory up to its magazine */
static void
finish_reload(
	CraftServer  *self,
	CraftSession *s
){
	CraftItemStack gun = *craft_inventory_get(s->inventory, s->reload_slot);
	const CraftGunSpec *spec = craft_item_stack_is_empty(&gun) ? NULL : craft_combat_table_gun(self->combat, gun.item);
	guint16 round;
	guint count;
	guint foul;
	gint slot;

	set_jam(s, s->reload_slot, CRAFT_ITEM_NONE);
	if (spec == NULL)
		return;
	round = craft_gun_data_round(gun.data);
	count = craft_gun_data_count(gun.data);
	foul = craft_gun_data_fouling(gun.data);
	slot = find_round(self, s, spec->calibre, count > 0 ? round : 0);
	/* a different round than what is left in it: what is left comes out first */
	if (slot >= 0 && count > 0 && craft_inventory_get(s->inventory, (guint)slot)->item != round)
	{
		CraftItemStack back = { round, (guint16)count, 0, 0 };

		if (craft_inventory_add(s->inventory, &back) > 0 && s->region != NULL)
			craft_region_spawn_item(self, s->region, s->pos, &back, NULL);
		count = 0;
	}
	if (slot >= 0)
		round = craft_inventory_get(s->inventory, (guint)slot)->item;
	/* creative: a full magazine of what it has, or its calibre's first round */
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
	{
		if (slot < 0)
		{
			g_autoptr(GPtrArray) all = craft_combat_table_list_ammo(self->combat);
			guint i;

			for (i = 0; i < all->len && slot < 0; i++)
				if (g_strcmp0(((const CraftAmmoSpec *)g_ptr_array_index(all, i))->calibre, spec->calibre) == 0)
				{
					round = ((const CraftAmmoSpec *)g_ptr_array_index(all, i))->item;
					slot = 0;
				}
		}
		count = spec->magazine;
	}
	else
	{
		while (slot >= 0 && count < spec->magazine)
		{
			CraftItemStack st = *craft_inventory_get(s->inventory, (guint)slot);
			guint take = MIN((guint)st.count, spec->magazine - count);

			st.count = (guint16)(st.count - take);
			count += take;
			craft_inventory_set(s->inventory, (guint)slot, st.count > 0 ? &st : NULL);
			slot = find_round(self, s, spec->calibre, round);
			if (slot >= 0 && craft_inventory_get(s->inventory, (guint)slot)->item != round)
				break;
		}
	}
	gun.data = craft_gun_data_make(count > 0 ? round : 0, count, foul);
	craft_inventory_set(s->inventory, s->reload_slot, &gun);
	s->inv_dirty = TRUE;
}

/**
 * craft_combat_clean: (skip)
 * @self: the server
 * @s: a player using a cleaning kit
 *
 * Cleans every gun in the hotbar (their fouling cleared) and clears a jam.
 *
 * Returns: %TRUE (the kit is worn by the caller)
 */
gboolean
craft_combat_clean(
	CraftServer  *self,
	CraftSession *s
){
	guint i;

	/* the kit cleans every gun in the hotbar */
	for (i = 0; i < CRAFT_INVENTORY_HOTBAR; i++)
	{
		CraftItemStack gun = *craft_inventory_get(s->inventory, i);

		if (craft_item_stack_is_empty(&gun) || craft_combat_table_gun(self->combat, gun.item) == NULL)
			continue;
		gun.data = craft_gun_data_make(craft_gun_data_round(gun.data), craft_gun_data_count(gun.data), 0);
		craft_inventory_set(s->inventory, i, &gun);
		set_jam(s, i, CRAFT_ITEM_NONE);
	}
	s->inv_dirty = TRUE;
	return TRUE;
}

/**
 * craft_combat_session_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * A reload under way, and bleeding.
 */
void
craft_combat_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	if (s->reload_ticks > 0)
	{
		/* switching away from the gun stops the reload */
		/* Fix: CWE-367 TOCTOU - the gun in the slot may have been swapped (inventory
		 * click) for one with a shorter reload since the reload began: cancel it */
		if (s->selected != s->reload_slot || craft_inventory_get(s->inventory, s->reload_slot)->item != s->reload_item)
			s->reload_ticks = 0;
		else if (--s->reload_ticks == 0)
			finish_reload(self, s);
	}
	if (s->bleed_ticks > 0)
	{
		s->bleed_ticks--;
		if (s->bleed_ticks % self->tick_rate == 0)
		{
			s->hurt_cooldown = 0;
			craft_player_hurt_by(self, region, s, s->bleed_rate * self->tick_rate, "bleeding");
		}
	}
}

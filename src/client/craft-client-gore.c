/* craft-client-gore.c - hits one sees: blood, and how the dead fall (0.127)
 *
 * The server says of every hit on a creature near where it was, which way
 * the blow went, how hard, and whether it was the last (HIT, craft-hits.c).
 * From that alone this file makes what one sees:
 *
 *   - the creature flinches and is red for a moment (craft_client_draw_mob());
 *   - blood flies the way the blow went and leaves stains where it lands,
 *     which dry up after a minute and a half;
 *   - one that died falls over, thrown by the blow, and lies there for a
 *     while before it is gone.  A person whose body the server lays down falls
 *     into that body.
 *
 * All of it is only seen: nothing here is asked about by the game's rules.
 * client.graphics.blood turns the blood off (the falls stay), and
 * client.graphics.particles says how much of it there is.  Everything is
 * bounded, whatever a server sends.
 *
 * Main thread only.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

#define MAX_DROPS    (600u)
#define MAX_STAINS   (300u)
#define MAX_FALLEN   (48u)
#define STAIN_LASTS  (90.0)    /* seconds */
#define LIES_FOR     (25.0)    /* seconds a dead creature is seen */
#define SINKS_FOR    (1.5)     /* the last of them, going into the ground */

typedef struct
{
	gdouble pos[3];
	gdouble vel[3];
	gfloat  size;
	gfloat  life;    /* seconds left */
	Color   color;
	gboolean stains;
} Drop;

typedef struct
{
	gdouble pos[3];
	gfloat  size;
	gdouble age;
	Color   color;
} Stain;

struct _CraftClientGore
{
	GArray    *drops;    /* (element-type Drop) */
	GArray    *stains;   /* (element-type Stain), the oldest first */
	GPtrArray *fallen;   /* (element-type CraftClientEntity) (owned), the oldest first */
	gdouble    swept;    /* seconds until the stains are looked at again */
};

/* what comes out of a kind of creature; FALSE: nothing does */
static gboolean
blood_of(
	const gchar *kind,
	Color       *color,
	gboolean    *stains
){
	static const gchar *const hard[] = { "scrap_golem", "sentinel", "robot", "magma_brute", "cinder_crawler", "cinder_colossus", "ash_wraith" };
	guint i;

	*stains = TRUE;
	if (g_str_has_prefix(kind, "zombie"))
		*color = (Color){ 92, 14, 16, 255 };
	else if (g_strcmp0(kind, "spider") == 0)
		*color = (Color){ 78, 104, 30, 255 };
	else
		*color = (Color){ 150, 12, 14, 255 };
	/* stone, steel and ash give sparks */
	for (i = 0; i < G_N_ELEMENTS(hard); i++)
		if (g_strcmp0(kind, hard[i]) == 0)
		{
			*color = (Color){ 255, 176, 70, 255 };
			*stains = FALSE;
		}
	return TRUE;
}

/* how much of it is wanted: 0 none .. 1 all */
static gdouble
how_much(
	CraftClient *self
){
	g_autofree gchar *v = craft_config_get_string(self->config, "client.graphics.particles");

	if (!craft_config_get_boolean(self->config, "client.graphics.blood") || g_strcmp0(v, "off") == 0)
		return 0.0;
	return (g_strcmp0(v, "minimal") == 0) ? 0.3 : (g_strcmp0(v, "decreased") == 0) ? 0.6 : 1.0;
}

/* whether something solid is at a place */
static gboolean
solid(
	CraftClient *self,
	gdouble      x,
	gdouble      y,
	gdouble      z
){
	guint16 id = lrg_voxel_world_get_voxel(self->world, (gint)floor(x), (gint)floor(y), (gint)floor(z));

	return id != LRG_VOXEL_AIR && lrg_voxel_block_registry_is_collidable(self->registry, id);
}

static CraftClientGore *
gore(
	CraftClient *self
){
	if (self->gore == NULL)
	{
		self->gore = g_new0(CraftClientGore, 1);
		self->gore->drops = g_array_new(FALSE, FALSE, sizeof(Drop));
		self->gore->stains = g_array_new(FALSE, FALSE, sizeof(Stain));
		self->gore->fallen = g_ptr_array_new_with_free_func(craft_client_entity_free);
	}
	return self->gore;
}

/**
 * craft_client_gore_reset: (skip)
 * @self: a client leaving its world, or closing
 */
void
craft_client_gore_reset(
	CraftClient *self
){
	if (self->gore == NULL)
		return;
	g_array_unref(self->gore->drops);
	g_array_unref(self->gore->stains);
	g_ptr_array_unref(self->gore->fallen);
	g_clear_pointer(&self->gore, g_free);
}

static void
bleed(
	CraftClient   *self,
	const gchar   *kind,
	const gdouble *at,
	gdouble        dx,
	gdouble        dz,
	gdouble        amount,
	gboolean       died
){
	CraftClientGore *g = gore(self);
	gdouble much = how_much(self);
	Color color;
	gboolean stains;
	guint n;
	guint i;

	if (much <= 0.0 || !blood_of(kind, &color, &stains))
		return;
	n = (guint)((CLAMP(amount * 2.0, 5.0, 30.0) + (died ? 22.0 : 0.0)) * much);
	for (i = 0; i < n && g->drops->len < MAX_DROPS; i++)
	{
		Drop d;
		gdouble turn = g_random_double_range(0.0, 2.0 * G_PI);
		gdouble out = g_random_double_range(0.4, died ? 3.2 : 2.2);
		gfloat shade = (gfloat)g_random_double_range(0.7, 1.15);

		d.pos[0] = at[0] + g_random_double_range(-0.15, 0.15);
		d.pos[1] = at[1] + g_random_double_range(-0.25, 0.25);
		d.pos[2] = at[2] + g_random_double_range(-0.15, 0.15);
		d.vel[0] = cos(turn) * out + dx * g_random_double_range(0.2, 1.1);
		d.vel[1] = g_random_double_range(0.5, 4.0);
		d.vel[2] = sin(turn) * out + dz * g_random_double_range(0.2, 1.1);
		d.size = (gfloat)g_random_double_range(0.03, stains ? 0.09 : 0.05);
		d.life = stains ? 4.0f : 0.5f;
		d.color = (Color){ (guchar)MIN(color.r * shade, 255.0f), (guchar)MIN(color.g * shade, 255.0f), (guchar)MIN(color.b * shade, 255.0f), 255 };
		d.stains = stains;
		g_array_append_val(g->drops, d);
	}
}

/**
 * craft_client_gore_hit: (skip)
 * @self: a client
 * @body: a HIT packet's body
 */
void
craft_client_gore_hit(
	CraftClient *self,
	GVariant    *body
){
	guint id;
	gdouble at[3];
	gdouble dx;
	gdouble dz;
	gdouble amount;
	gboolean died;
	CraftClientEntity *e;
	const gchar *kind;

	g_variant_get(body, "(uddddddb)", &id, &at[0], &at[1], &at[2], &dx, &dz, &amount, &died);
	e = g_hash_table_lookup(self->entities, GUINT_TO_POINTER(id));
	/* Fix: CWE-20 - a place or a speed that is no number would be walked through the world */
	if (e == NULL || !isfinite(at[0]) || !isfinite(at[1]) || !isfinite(at[2]) || !isfinite(dx) || !isfinite(dz) || !isfinite(amount))
		return;
	dx = CLAMP(dx, -20.0, 20.0);
	dz = CLAMP(dz, -20.0, 20.0);
	kind = e->kind;
	e->hit_at = g_get_monotonic_time();
	if (amount > 0.0)
		bleed(self, kind, at, dx, dz, MIN(amount, 100.0), died);
	if (died)
	{
		e->fell_at = e->hit_at;
		e->thrown[0] = dx * 0.7;
		e->thrown[1] = (dx != 0.0 || dz != 0.0) ? 2.0 : 0.0;
		e->thrown[2] = dz * 0.7;
	}
}

/**
 * craft_client_gore_gone: (skip)
 * @self: a client
 * @e: (transfer none): an entity the server removes, still in the table
 *
 * One that died stays to be seen falling: it is taken out of the table here.
 *
 * Returns: whether it was taken
 */
gboolean
craft_client_gore_gone(
	CraftClient       *self,
	CraftClientEntity *e
){
	CraftClientGore *g;

	if (e == NULL || e->fell_at == 0 || g_strcmp0(e->kind, "robot") == 0)
		return FALSE;
	g = gore(self);
	g_hash_table_steal(self->entities, GUINT_TO_POINTER(e->id));
	if (g->fallen->len >= MAX_FALLEN)
		g_ptr_array_remove_index(g->fallen, 0);
	memcpy(e->prev, e->pos, sizeof e->prev);
	g_ptr_array_add(g->fallen, e);
	return TRUE;
}

/**
 * craft_client_gore_body: (skip)
 * @self: a client
 * @body: a body the server laid down
 *
 * The person who just fell there is that body: it falls in their place.
 */
void
craft_client_gore_body(
	CraftClient       *self,
	CraftClientEntity *body
){
	gint64 now = g_get_monotonic_time();
	guint i;

	for (i = (self->gore != NULL) ? self->gore->fallen->len : 0; i > 0; i--)
	{
		CraftClientEntity *e = g_ptr_array_index(self->gore->fallen, i - 1);

		if (g_strcmp0(e->kind, "human") == 0 && now - e->fell_at < G_USEC_PER_SEC && fabs(e->pos[0] - body->pos[0]) < 2.5 &&
		    fabs(e->pos[1] - body->pos[1]) < 4.0 && fabs(e->pos[2] - body->pos[2]) < 2.5)
		{
			body->fell_at = e->fell_at;
			g_ptr_array_remove_index(self->gore->fallen, i - 1);
			return;
		}
	}
}

/**
 * craft_client_gore_frame: (skip)
 * @self: a client
 * @dt: seconds since the last frame
 */
void
craft_client_gore_frame(
	CraftClient *self,
	gdouble      dt
){
	CraftClientGore *g = self->gore;
	gint64 now = g_get_monotonic_time();
	guint i;

	if (g == NULL || craft_client_world_paused(self))
		return;
	dt = MIN(dt, 0.1);
	/* 1. what flies falls, and leaves a stain on what it falls on */
	for (i = 0; i < g->drops->len; )
	{
		Drop *d = &g_array_index(g->drops, Drop, i);
		gdouble was = d->pos[1];
		guint k;

		d->vel[1] -= 16.0 * dt;
		for (k = 0; k < 3; k++)
			d->pos[k] += d->vel[k] * dt;
		d->life -= (gfloat)dt;
		if (solid(self, d->pos[0], d->pos[1], d->pos[2]))
		{
			gdouble top = floor(d->pos[1]) + 1.0;

			/* (on a top it came down through, and not inside of a wall) */
			if (d->stains && d->vel[1] < 0.0 && was >= top - 0.05 && !solid(self, d->pos[0], top + 0.05, d->pos[2]))
			{
				Stain s;

				memcpy(s.pos, d->pos, sizeof s.pos);
				s.pos[1] = top + 0.004 + 0.004 * g_random_double();
				s.size = d->size * (gfloat)g_random_double_range(1.6, 4.0);
				s.age = 0.0;
				s.color = d->color;
				if (g->stains->len >= MAX_STAINS)
					g_array_remove_index(g->stains, 0);
				g_array_append_val(g->stains, s);
			}
			d->life = 0.0f;
		}
		if (d->life <= 0.0f)
			g_array_remove_index_fast(g->drops, i);
		else
			i++;
	}
	/* 2. stains dry, and go with the block under them */
	g->swept -= dt;
	for (i = 0; i < g->stains->len; i++)
		g_array_index(g->stains, Stain, i).age += dt;
	if (g->swept <= 0.0)
	{
		g->swept = 0.5;
		for (i = 0; i < g->stains->len; )
		{
			const Stain *s = &g_array_index(g->stains, Stain, i);

			if (s->age > STAIN_LASTS || !solid(self, s->pos[0], s->pos[1] - 0.1, s->pos[2]))
				g_array_remove_index(g->stains, i);
			else
				i++;
		}
	}
	/* 3. the dead go where the blow threw them */
	for (i = 0; i < g->fallen->len; )
	{
		CraftClientEntity *e = g_ptr_array_index(g->fallen, i);
		gdouble gone = (gdouble)(now - e->fell_at) / G_USEC_PER_SEC;
		gdouble motion[3];
		LrgVoxelMoveD mv;
		guint k;

		if (gone > LIES_FOR + SINKS_FOR)
		{
			g_ptr_array_remove_index(g->fallen, i);
			continue;
		}
		i++;
		if (gone > LIES_FOR)
			continue;
		e->thrown[1] = MAX(e->thrown[1] - 20.0 * dt, -30.0);
		for (k = 0; k < 3; k++)
			motion[k] = e->thrown[k] * dt;
		lrg_voxel_world_move_aabb_d(self->world, e->pos, 0.25, 0.4, motion, 0.0, &mv);
		memcpy(e->pos, mv.position, sizeof e->pos);
		memcpy(e->prev, e->pos, sizeof e->prev);
		if (mv.hit_y)
			e->thrown[1] = 0.0;
		if (mv.grounded)
		{
			e->thrown[0] *= MAX(0.0, 1.0 - 6.0 * dt);
			e->thrown[2] *= MAX(0.0, 1.0 - 6.0 * dt);
		}
	}
}

/**
 * craft_client_gore_draw: (skip)
 * @self: a client in its 3D pass, or a shadow pass
 */
void
craft_client_gore_draw(
	CraftClient *self
){
	CraftClientGore *g = self->gore;
	gint64 now = g_get_monotonic_time();
	guint i;

	if (g == NULL)
		return;
	for (i = 0; i < g->fallen->len; i++)
	{
		CraftClientEntity *e = g_ptr_array_index(g->fallen, i);
		gdouble gone = (gdouble)(now - e->fell_at) / G_USEC_PER_SEC;
		gdouble sunk = (gone > LIES_FOR) ? (gone - LIES_FOR) / SINKS_FOR * 0.7 : 0.0;
		Vector3 p = { (gfloat)(e->pos[0] - self->origin[0]), (gfloat)(e->pos[1] - sunk - self->origin[1]), (gfloat)(e->pos[2] - self->origin[2]) };

		craft_client_draw_mob(self, e, p);
	}
	if (self->shadow_pass)
		return;
	for (i = 0; i < g->stains->len; i++)
	{
		const Stain *s = &g_array_index(g->stains, Stain, i);
		gfloat dry = (gfloat)CLAMP((STAIN_LASTS - s->age) / 10.0, 0.0, 1.0);
		gfloat l = craft_client_light_at(self, s->pos[0], s->pos[1] + 0.1, s->pos[2], TRUE);

		craft_client_draw_cube(self, (Vector3){ (gfloat)(s->pos[0] - self->origin[0]), (gfloat)(s->pos[1] - self->origin[1]), (gfloat)(s->pos[2] - self->origin[2]) },
		                       s->size * dry, 0.008f, s->size * dry, s->color, l);
	}
	for (i = 0; i < g->drops->len; i++)
	{
		const Drop *d = &g_array_index(g->drops, Drop, i);
		gfloat l = d->stains ? craft_client_light_at(self, d->pos[0], d->pos[1], d->pos[2], TRUE) : 1.0f;

		craft_client_draw_cube(self, (Vector3){ (gfloat)(d->pos[0] - self->origin[0]), (gfloat)(d->pos[1] - self->origin[1]), (gfloat)(d->pos[2] - self->origin[2]) },
		                       d->size, d->size, d->size, d->color, l);
	}
}

/**
 * craft_client_gore_count: (skip)
 * @self: a client
 * @drops: (out) (optional): drops in the air
 * @stains: (out) (optional): stains on the ground
 * @fallen: (out) (optional): the dead one sees
 */
void
craft_client_gore_count(
	CraftClient *self,
	guint       *drops,
	guint       *stains,
	guint       *fallen
){
	if (drops != NULL)
		*drops = (self->gore != NULL) ? self->gore->drops->len : 0;
	if (stains != NULL)
		*stains = (self->gore != NULL) ? self->gore->stains->len : 0;
	if (fallen != NULL)
		*fallen = (self->gore != NULL) ? self->gore->fallen->len : 0;
}

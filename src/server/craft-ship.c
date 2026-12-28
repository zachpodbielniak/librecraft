/* craft-ship.c - the Mars ship under way (0.79): its blocks, its crew, what
 * goes wrong and how it is put right
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A ship is real blocks in the empty band between the worlds
 * (CRAFT_DIMENSION_TRANSIT): nothing there moves against anything, so it
 * needs no moving grid, and chests, doors, beds and the airtight rooms work
 * aboard as anywhere.  Its sections (data/ship.yaml) are set down once, when
 * the ground there is first loaded.  Every ship has a berth of its own,
 * BERTH blocks from the next.
 *
 * The numbers of the crossing are a CraftVoyage; this file makes them
 * felt: a leak is a breach in the hull that drains its section, a fire is
 * blocks that burn, cold and the storm hurt.  It is ticked by the region the
 * ship is in, and only while somebody is aboard: with nobody there the ship
 * waits.
 *
 * A ship that is lost loses no one: the crew comes down at the pad it left
 * from, and what was in its chests is kept for them at mission control.
 *
 * There and back.  A ship stays in orbit where it arrives.  Its landers go
 * down with what is in the last chest aboard (engineering's) and come back up
 * with what they carry, which is stowed in its chests.  The ship holds
 * helium-3 for the way out and home; after that it needs more.
 *
 * What a lander takes is held by the server until its pilot has arrived
 * (a Descent): if they never do, it is aboard again.
 *
 * Threads: any region may launch or look at a ship, so all is under the
 * lock.  Nothing that takes another lock of ours (blocks changing, the air)
 * is called with it held.  Saved in ships.yaml.
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>
#include <yaml-glib.h>

#define BERTH        (256)      /* blocks from one ship to the next, along X */
#define WINDOW_SHUT "the launch window is shut"
#define BERTHS       (512u)     /* before they are used again */
#define SHIP_Y       (96)
#define MAX_SHIPS    (256u)
#define WIDTH        (7)
#define HEIGHT       (5)
#define STEPS        (3u)       /* to restart the reactor, to correct the course */
#define MAX_FIRES    (4u)
#define MAX_KEPT     (4096u)    /* stacks kept from a lost ship: more than the largest holds */
#define MAX_HOLD     (512u)     /* stacks waiting to be stowed */
#define SITE_FROM    (1000)     /* blocks from the middle of Mars a first landing may be */
#define HOLD         (27u)      /* stacks a lander carries */
#define MAX_CREW     (32u)      /* names a ship remembers */
#define LANDERS      (6u)       /* a ship's lander module holds */
#define LEGS         (2u)       /* crossings one load of helium-3 is good for */
#define DROP_FROM    (110)      /* blocks over the ground a lander starts: near enough to see it */
#define TO_THE_MOON  (0x100u)   /* in SHIP's trouble bits: bound for, or over, the Moon */

typedef enum
{
	SHIP_UNDER_WAY,
	SHIP_ARRIVED,
	SHIP_LOST
} ShipState;

static const gchar *const state_names[] = { "under-way", "arrived", "lost" };

/* the sections, front to back, in the order they are joined */
static const gchar *const kinds[CRAFT_SHIP_N_SECTIONS] = { "ship_command", "ship_living", "ship_cargo", "ship_engineering", "ship_engine" };

typedef struct
{
	guint       id;
	gchar      *owner;
	ShipState   state;
	gboolean    set_down;                       /* its blocks are there */
	guint       n[CRAFT_SHIP_N_SECTIONS];       /* how many of each section */
	gint        home[3];                        /* the pad it left from */
	CraftVoyage v;
	guint       steps[2];                       /* done of: the reactor's restart, the course */
	guint64     step_at;                        /* the tick of the last */
	gint        breach[3];                      /* where the hull is open (y 0: nowhere) */
	guint       warned;                         /* a bit for each low store told */
	GArray     *kept;                           /* CraftItemStack: out of a lost ship's chests */
	GArray     *hold;                           /* CraftItemStack: come up, not stowed yet */
	GPtrArray  *crew;                           /* names: who has been aboard */
	CraftDimension place;                       /* where it is bound for, or in orbit of */
	guint       landers;                        /* aboard */
	guint       legs;                           /* crossings its fuel is still good for */
	gboolean    autopilot;                      /* its landers can land themselves */
	gint        site[2];                        /* X and Z they go down to; 0 0: not chosen */
} Ship;

/* a lander on its way down whose pilot has not arrived yet */
typedef struct
{
	gchar         *name;
	guint          ship;
	CraftDimension place;
	gint           at[3];
	gboolean       autopilot;
	GArray        *cargo;    /* CraftItemStack */
} Descent;

struct _CraftShips
{
	GMutex     lock;
	GPtrArray *ships;   /* Ship */
	GPtrArray *descents; /* Descent */
	guint      next_id;
	guint64    ticks;
	guint16    hull;
	guint16    breach;
	guint16    fire;
};

/* what the crew hears when something begins, and what to do about it */
static const gchar *const alarms[CRAFT_VOYAGE_N_FAULTS] = {
	"HULL BREACH!",   /* (says where: see below) */
	"REACTOR TRIPPED: the ship is on its battery. Restart it in engineering: use the reactor three times.",
	"FIRE in engineering! Use the flames to put them out before they eat the hull.",
	"OFF COURSE: we make half the way until it is corrected. Use the helm three times.",
	"SOLAR STORM: into the living quarters, their walls are shielded. It passes in under a minute.",
};

static const gchar *const mended[CRAFT_VOYAGE_N_FAULTS] = {
	"The breach is sealed.",
	"The reactor is running again.",
	"The fire is out.",
	"Back on course.",
	"The storm has passed.",
};

static void craft_mission_control_asked_by (CraftMissionControl *self,
                                            guint                who);
static void stock (CraftServer     *self,
                   CraftTickRegion *region,
                   const Ship      *sh);

static void
ship_free(
	gpointer data
){
	Ship *sh = data;

	g_free(sh->owner);
	g_array_unref(sh->kept);
	g_array_unref(sh->hold);
	g_ptr_array_unref(sh->crew);
	g_free(sh);
}

static Ship *
ship_new(void)
{
	Ship *sh = g_new0(Ship, 1);

	sh->kept = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
	sh->hold = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
	sh->crew = g_ptr_array_new_with_free_func(g_free);
	sh->place = CRAFT_DIMENSION_MARS;
	sh->landers = LANDERS;
	sh->legs = LEGS - 1;
	return sh;
}

static void
descent_free(
	gpointer data
){
	Descent *d = data;

	g_free(d->name);
	g_array_unref(d->cargo);
	g_free(d);
}

static const gchar *
place_name(
	CraftDimension place
){
	return (place == CRAFT_DIMENSION_MOON) ? "the Moon" : "Mars";
}

/**
 * craft_ships_init: (skip)
 * @self: the server
 */
void
craft_ships_init(
	CraftServer *self
){
	CraftShips *f = g_new0(CraftShips, 1);

	g_mutex_init(&f->lock);
	f->ships = g_ptr_array_new_with_free_func(ship_free);
	f->descents = g_ptr_array_new_with_free_func(descent_free);
	f->next_id = 1;
	f->hull = lrg_voxel_block_registry_lookup(self->registry, "ship_hull");
	f->breach = lrg_voxel_block_registry_lookup(self->registry, "ship_breach");
	f->fire = lrg_voxel_block_registry_lookup(self->registry, "ship_fire");
	self->ships = f;
}

/**
 * craft_ships_free: (skip)
 * @self: the server
 */
void
craft_ships_free(
	CraftServer *self
){
	CraftShips *f = self->ships;

	if (f == NULL)
		return;
	g_ptr_array_unref(f->ships);
	g_ptr_array_unref(f->descents);
	g_mutex_clear(&f->lock);
	g_free(f);
	self->ships = NULL;
}

/* ── where it is ─────────────────────────────────────────────────────── */

/* its left, bottom, front corner */
static void
corner(
	const Ship *sh,
	gint       *at
){
	at[0] = (gint)(sh->id % BERTHS) * BERTH - (gint)(BERTHS / 2) * BERTH;
	at[1] = SHIP_Y;
	at[2] = CRAFT_TRANSIT_ORIGIN_Z;
}

/* the length of a kind of section (their layouts are checked at start) */
static guint
length_of(
	CraftServer *self,
	guint        kind
){
	g_autoptr(LrgVoxelGrid) g = craft_camper_table_build(self->camper_table, kinds[kind]);
	guint sz = 0;

	if (g != NULL)
		lrg_voxel_grid_get_size(g, NULL, NULL, &sz);
	return sz;
}

/* the @nth section of @kind: where it begins, or -1 */
static gint
section_z(
	CraftServer *self,
	const Ship  *sh,
	guint        kind,
	guint        nth,
	guint       *out_length
){
	guint z = 0;
	guint k;

	for (k = 0; k < CRAFT_SHIP_N_SECTIONS; k++)
	{
		guint len = length_of(self, k);

		if (k == kind && nth < sh->n[k])
		{
			if (out_length != NULL)
				*out_length = len;
			return (gint)(z + nth * len);
		}
		z += len * sh->n[k];
	}
	return -1;
}

static guint
length(
	CraftServer *self,
	const Ship  *sh
){
	guint z = 0;
	guint k;

	for (k = 0; k < CRAFT_SHIP_N_SECTIONS; k++)
		z += length_of(self, k) * sh->n[k];
	return z;
}

/* whether every chunk of it is in @region */
static gboolean
here(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	gint at[3];
	gint end;
	gint cx;
	gint cy;
	gint cz;

	corner(sh, at);
	/* most regions hold none of it: the length is only worked out for the one that may */
	if (!lrg_voxel_world_has_chunk(region->world, at[0] >> CRAFT_CHUNK_SHIFT, at[1] >> CRAFT_CHUNK_SHIFT, at[2] >> CRAFT_CHUNK_SHIFT))
		return FALSE;
	end = at[2] + (gint)length(self, sh) - 1;
	for (cx = at[0] >> CRAFT_CHUNK_SHIFT; cx <= (at[0] + WIDTH - 1) >> CRAFT_CHUNK_SHIFT; cx++)
		for (cy = at[1] >> CRAFT_CHUNK_SHIFT; cy <= (at[1] + HEIGHT - 1) >> CRAFT_CHUNK_SHIFT; cy++)
			for (cz = at[2] >> CRAFT_CHUNK_SHIFT; cz <= end >> CRAFT_CHUNK_SHIFT; cz++)
				if (!lrg_voxel_world_has_chunk(region->world, cx, cy, cz))
					return FALSE;
	return TRUE;
}

static gboolean
within(
	CraftServer   *self,
	const Ship    *sh,
	const gdouble *pos
){
	gint at[3];

	corner(sh, at);
	return pos[0] >= at[0] && pos[0] <= at[0] + WIDTH && pos[1] >= at[1] && pos[1] <= at[1] + HEIGHT &&
	       pos[2] >= at[2] && pos[2] <= at[2] + (gint)length(self, sh);
}

static gboolean
aboard(
	CraftServer        *self,
	const Ship         *sh,
	const CraftSession *s
){
	return within(self, sh, s->pos);
}

/* ── its blocks ──────────────────────────────────────────────────────── */

static void
put(
	GArray          *edits,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id,
	guint16          state
){
	CraftBlockEdit e;

	e.x = x;
	e.y = y;
	e.z = z;
	e.old_id = lrg_voxel_world_get_voxel(region->world, x, y, z);
	e.new_id = id;
	if (e.old_id == id && lrg_voxel_world_get_state(region->world, x, y, z) == state)
		return;
	lrg_voxel_world_set_voxel(region->world, x, y, z, id);
	lrg_voxel_world_set_state(region->world, x, y, z, state);
	g_array_append_val(edits, e);
}

/* sets the whole ship down (the lock is not held) */
static void
set_down(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));
	gint at[3];
	guint k;
	guint i;
	gint z0;

	corner(sh, at);
	z0 = at[2];
	for (k = 0; k < CRAFT_SHIP_N_SECTIONS; k++)
	{
		g_autoptr(LrgVoxelGrid) g = craft_camper_table_build(self->camper_table, kinds[k]);
		guint sz = 0;

		if (g == NULL)
			continue;
		lrg_voxel_grid_get_size(g, NULL, NULL, &sz);
		for (i = 0; i < sh->n[k]; i++, z0 += (gint)sz)
		{
			gint x;
			gint y;
			gint z;

			for (y = 0; y < HEIGHT; y++)
				for (z = 0; z < (gint)sz; z++)
					for (x = 0; x < WIDTH; x++)
					{
						guint16 state = 0;
						guint16 id = lrg_voxel_grid_get_voxel(g, x, y, z, &state);

						put(edits, region, at[0] + x, at[1] + y, z0 + z, id, state);
					}
		}
	}
	craft_region_apply_edits(self, region, edits, 0.0);
	g_message("ship %u set down at %d %d %d (%u blocks)", sh->id, at[0], at[1], at[2], edits->len);
}

/* one block of it changed (the lock is not held) */
static void
set_one(
	CraftServer     *self,
	CraftTickRegion *region,
	gint             x,
	gint             y,
	gint             z,
	guint16          id
){
	g_autoptr(GArray) edits = g_array_new(FALSE, FALSE, sizeof(CraftBlockEdit));

	put(edits, region, x, y, z, id, 0);
	craft_region_apply_edits(self, region, edits, 0.0);
}

/* ── telling the crew ────────────────────────────────────────────────── */

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

static void
tell(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh,
	const gchar     *text
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (aboard(self, sh, s))
			say(s, text);
	}
}

/* ── the crossing ────────────────────────────────────────────────────── */

/* where the hull breaks: the side wall of one of the sections one walks in
 * (never the shielded one: it is where the crew shelters) */
static void
breach_at(
	CraftServer *self,
	const Ship  *sh,
	gint        *out
){
	static const guint may[] = { CRAFT_SHIP_ENGINEERING, CRAFT_SHIP_CARGO };
	guint pick = (guint)((sh->v.seed >> 7) + sh->v.next);
	guint kind = may[pick % G_N_ELEMENTS(may)];
	guint len = 0;
	gint z;

	if (sh->n[kind] == 0)
		kind = CRAFT_SHIP_ENGINEERING;
	z = section_z(self, sh, kind, (pick / 2) % MAX(sh->n[kind], 1u), &len);
	corner(sh, out);
	out[0] += ((pick / 3) % 2 == 0) ? 0 : WIDTH - 1;
	/* the third row: nothing stands against the wall there in any section */
	out[1] += 2;
	out[2] += z + 2;
}

/* what is wrong shows as blocks: a breach, or flames along engineering */
static void
begin(
	CraftServer     *self,
	CraftTickRegion *region,
	Ship            *sh,
	guint            began
){
	CraftShips *f = self->ships;
	gint at[3];

	if ((began & (1u << CRAFT_VOYAGE_FAULT_LEAK)) != 0)
	{
		breach_at(self, sh, at);
		memcpy(sh->breach, at, sizeof(at));
		set_one(self, region, at[0], at[1], at[2], f->breach);
	}
	if ((began & (1u << CRAFT_VOYAGE_FAULT_FIRE)) != 0)
	{
		gint z = section_z(self, sh, CRAFT_SHIP_ENGINEERING, 0, NULL);
		guint i;

		corner(sh, at);
		for (i = 0; i < MAX_FIRES; i++)
		{
			gint x = at[0] + 2 + (gint)(i % 2) * 2;
			gint fz = at[2] + z + 1 + (gint)(i / 2) * 2;

			if (lrg_voxel_world_get_voxel(region->world, x, at[1] + 1, fz) == LRG_VOXEL_AIR)
				set_one(self, region, x, at[1] + 1, fz, f->fire);
		}
	}
	if ((began & (1u << CRAFT_VOYAGE_FAULT_REACTOR)) != 0)
		sh->steps[0] = 0;
	if ((began & (1u << CRAFT_VOYAGE_FAULT_DRIFT)) != 0)
		sh->steps[1] = 0;
}

/* flames left in engineering */
static guint
flames(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh,
	gboolean         out
){
	guint len = 0;
	gint z0 = section_z(self, sh, CRAFT_SHIP_ENGINEERING, 0, &len);
	guint n = 0;
	gint at[3];
	gint x;
	gint z;

	corner(sh, at);
	for (z = at[2] + z0; z < at[2] + z0 + (gint)len; z++)
		for (x = at[0] + 1; x < at[0] + WIDTH - 1; x++)
			if (lrg_voxel_world_get_voxel(region->world, x, at[1] + 1, z) == self->ships->fire)
			{
				n++;
				if (out)
					set_one(self, region, x, at[1] + 1, z, LRG_VOXEL_AIR);
			}
	return n;
}

/* air into every section one walks in, as much as the ship has to give */
static void
give_air(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	gint at[3];
	guint k;
	guint i;

	corner(sh, at);
	for (k = 0; k < CRAFT_SHIP_ENGINE; k++)
		for (i = 0; i < sh->n[k]; i++)
		{
			guint len = 0;
			gint z = section_z(self, sh, k, i, &len);

			/* the middle of the room, a block above the floor */
			craft_space_ship_air(self, region, at[0] + WIDTH / 2, at[1] + 2, at[2] + z + (gint)len / 2, sh->v.air > 0.0);
		}
}

/* cold, and the storm outside the shielded section */
static void
harm(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	guint len = 0;
	gint z0 = section_z(self, sh, CRAFT_SHIP_LIVING, 0, &len);
	gint at[3];
	guint i;

	corner(sh, at);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gboolean sheltered;

		if (!aboard(self, sh, s))
			continue;
		sheltered = s->pos[2] >= at[2] + z0 && s->pos[2] < at[2] + z0 + (gint)(len * sh->n[CRAFT_SHIP_LIVING]);
		if (craft_voyage_has(&sh->v, CRAFT_VOYAGE_FAULT_STORM) && !sheltered)
			craft_player_hurt_by(self, region, s, 1.0, "radiation");
		else if (sh->v.heat <= 0.0)
			craft_player_hurt_by(self, region, s, 1.0, "cold");
		else if (craft_voyage_has(&sh->v, CRAFT_VOYAGE_FAULT_FIRE) &&
		         lrg_voxel_world_get_voxel(region->world, (gint)floor(s->pos[0]), (gint)floor(s->pos[1] + 0.1),
		                                   (gint)floor(s->pos[2])) == self->ships->fire)
			craft_player_hurt_by(self, region, s, 2.0, "fire");
	}
}

/* the stores that run low, told once until they recover */
static void
warn_low(
	CraftServer     *self,
	CraftTickRegion *region,
	Ship            *sh
){
	static const gchar *const texts[] = {
		"Air is below a quarter: mend what is wrong, and mind your suits.",
		"The battery is below a quarter: without it there is no air and no heat.",
		"It is getting very cold aboard: the heaters need power.",
		"Water is below a quarter: no water, no new air.",
		"The hull is giving way!",
	};
	const gdouble stores[] = { sh->v.air, sh->v.power, sh->v.heat, sh->v.water, sh->v.hull };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(stores); i++)
	{
		if (stores[i] < 0.25 && (sh->warned & (1u << i)) == 0)
		{
			sh->warned |= 1u << i;
			tell(self, region, sh, texts[i]);
		}
		else if (stores[i] > 0.4)
			sh->warned &= ~(1u << i);
	}
}

/* the ship is lost: what is in its chests and what was never stowed is kept
 * for the crew.
 *
 * Fix: CWE-362 - gathered first, then handed over together with the state under
 * the lock: mission control, in another region, reads it from then on */
static void
lose(
	CraftServer     *self,
	CraftTickRegion *region,
	Ship            *sh
){
	g_autoptr(GArray) out = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
	gint end = (gint)length(self, sh);
	gint at[3];
	gint x;
	gint y;
	gint z;

	corner(sh, at);
	for (x = 0; x < WIDTH; x++)
		for (y = 0; y < HEIGHT; y++)
			for (z = 0; z < end; z++)
			{
				CraftBlockEntity *e = craft_region_block_entity_at(region, at[0] + x, at[1] + y, at[2] + z);
				CraftInventory *inv = (e != NULL) ? craft_block_entity_get_inventory(e) : NULL;
				guint i;

				for (i = 0; inv != NULL && i < craft_inventory_get_size(inv) && out->len < MAX_KEPT; i++)
				{
					CraftItemStack st = *craft_inventory_get(inv, i);

					if (craft_item_stack_is_empty(&st))
						continue;
					craft_inventory_set(inv, i, NULL);
					g_array_append_val(out, st);
				}
				if (inv != NULL)
					craft_block_entity_changed(e);
			}
	g_mutex_lock(&self->ships->lock);
	g_array_append_vals(sh->kept, out->data, out->len);
	g_array_append_vals(sh->kept, sh->hold->data, sh->hold->len);
	g_array_set_size(sh->hold, 0);
	sh->state = SHIP_LOST;
	g_mutex_unlock(&self->ships->lock);
	self->save_soon = TRUE;
}

/* the crew of a lost ship, down at the pad it left from */
static void
bring_home(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (!aboard(self, sh, s) || s->dead || s->portal_pending)
			continue;
		say(s, "The ship is lost. The lifeboat brings you back to the pad; what was in the chests is kept at mission control.");
		craft_portals_send(self, s, sh->home[0] + 2, sh->home[1], sh->home[2]);
	}
}

/* how the ship is, for the crew's gauges and what is in the windows */
static void
send_state(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	const CraftVoyage *v = &sh->v;
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (aboard(self, sh, s))
			craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_SHIP, "(ddddddddu)", v->done, v->length, v->air, v->power,
			                                              v->heat, v->water, v->hull, v->storm_left,
			                                              v->active | (sh->place == CRAFT_DIMENSION_MOON ? TO_THE_MOON : 0u)));
	}
}

/* a second of one ship's life, with the lock held but while blocks change:
 * its Ship stays, only this region touches one that is here */
static void
second(
	CraftServer     *self,
	CraftTickRegion *region,
	Ship            *sh,
	guint            crew
){
	guint before = sh->v.active;
	guint began = 0;
	guint more = 0;
	guint i;
	CraftVoyageState st = CRAFT_VOYAGE_UNDER_WAY;

	for (i = 0; i < 4 && st != CRAFT_VOYAGE_LOST; i++)
	{
		st = craft_voyage_tick(&sh->v, 0.25, crew, &more);
		began |= more;
	}
	if (began != 0)
	{
		gint at[3];

		begin(self, region, sh, began);
		corner(sh, at);
		craft_region_sound(self, region, "alarm", at[0] + WIDTH / 2.0, at[1] + 2.0, at[2] + 10.0);
		for (i = 0; i < CRAFT_VOYAGE_N_FAULTS; i++)
			if ((began & (1u << i)) != 0)
			{
				g_autofree gchar *line = NULL;

				/* (0.97) where to run: one looked for the hole in every room */
				if (i == CRAFT_VOYAGE_FAULT_LEAK)
				{
					guint len = 0;
					gint z = section_z(self, sh, CRAFT_SHIP_ENGINEERING, 0, &len);
					gboolean aft = sh->breach[2] >= at[2] + z && sh->breach[2] < at[2] + z + (gint)len;

					line = g_strdup_printf("HULL BREACH in %s: it is losing its air. Panels are in the lockers by the helm: use one on the hole.",
					                       aft ? "engineering" : "the cargo hold");
				}
				tell(self, region, sh, line != NULL ? line : alarms[i]);
			}
	}
	/* over by itself: the storm; a fire with nothing left to burn in */
	for (i = 0; i < CRAFT_VOYAGE_N_FAULTS; i++)
		if ((before & ~sh->v.active & (1u << i)) != 0)
		{
			if (i == CRAFT_VOYAGE_FAULT_FIRE)
				(void)flames(self, region, sh, TRUE);
			tell(self, region, sh, mended[i]);
		}
	/* a fire that found nowhere to burn, or whose flames are gone */
	if (craft_voyage_has(&sh->v, CRAFT_VOYAGE_FAULT_FIRE) && flames(self, region, sh, FALSE) == 0 &&
	    craft_voyage_mend(&sh->v, CRAFT_VOYAGE_FAULT_FIRE))
		tell(self, region, sh, mended[CRAFT_VOYAGE_FAULT_FIRE]);
	give_air(self, region, sh);
	harm(self, region, sh);
	warn_low(self, region, sh);
	send_state(self, region, sh);
	if (st == CRAFT_VOYAGE_ARRIVED && sh->state == SHIP_UNDER_WAY)
	{
		sh->state = SHIP_ARRIVED;
		{
			g_autofree gchar *t = g_strdup_printf("In orbit of %s! Use the helm to take a lander down.", place_name(sh->place));

			tell(self, region, sh, t);
		}
	}
	else if (st == CRAFT_VOYAGE_LOST)
	{
		lose(self, region, sh);
		bring_home(self, region, sh);
	}
}

/* ── what comes and goes with the landers ────────────────────────────── */

/* whoever is aboard now belongs to it: they can fly back up to it */
static void
note_crew(
	CraftServer     *self,
	CraftTickRegion *region,
	Ship            *sh
){
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);

		if (!aboard(self, sh, s))
			continue;
		g_mutex_lock(&self->ships->lock);
		if (sh->crew->len < MAX_CREW && !g_ptr_array_find_with_equal_func(sh->crew, s->name, g_str_equal, NULL))
			g_ptr_array_add(sh->crew, g_strdup(s->name));
		g_mutex_unlock(&self->ships->lock);
	}
}

/* each chest of the sections of @kind, until @each says to stop */
typedef gboolean (*ChestFunc) (CraftInventory *inv,
                               gpointer        data);

static void
chests(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh,
	guint            kind,
	ChestFunc        each,
	gpointer         data
){
	gint at[3];
	guint len = 0;
	guint i;

	corner(sh, at);
	for (i = 0; i < sh->n[kind]; i++)
	{
		gint z0 = section_z(self, sh, kind, i, &len);
		gint x;
		gint y;
		gint z;

		for (y = 1; y < HEIGHT; y++)
			for (z = 0; z < (gint)len; z++)
				for (x = 0; x < WIDTH; x++)
				{
					CraftBlockEntity *e = craft_region_block_entity_at(region, at[0] + x, at[1] + y, at[2] + z0 + z);
					/* (chests only: a load has no business in the stove) */
					CraftInventory *inv = (e != NULL && CRAFT_IS_CHEST(e)) ? craft_block_entity_get_inventory(e) : NULL;
					gboolean more;

					if (inv == NULL)
						continue;
					more = each(inv, data);
					craft_block_entity_changed(e);
					if (!more)
						return;
				}
	}
}

/* ChestFunc: as much of a hold as fits */
static gboolean
put_in(
	CraftInventory *inv,
	gpointer        data
){
	GArray *hold = data;
	guint i;

	for (i = hold->len; i > 0; i--)
	{
		CraftItemStack *st = &g_array_index(hold, CraftItemStack, i - 1);
		guint left = craft_inventory_add(inv, st);

		if (left == 0)
			g_array_remove_index(hold, i - 1);
		else
			st->count = (guint16)left;
	}
	return hold->len > 0;
}

/* ChestFunc: a lander's load out of it */
static gboolean
take_out(
	CraftInventory *inv,
	gpointer        data
){
	GArray *cargo = data;
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv) && cargo->len < HOLD; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);

		if (craft_item_stack_is_empty(&st))
			continue;
		craft_inventory_set(inv, i, NULL);
		g_array_append_val(cargo, st);
	}
	return cargo->len < HOLD;
}

static guint
count_all(
	const GArray *list
){
	guint n = 0;
	guint i;

	for (i = 0; i < list->len; i++)
		n += g_array_index(list, CraftItemStack, i).count;
	return n;
}

/* what the landers brought up, into the chests: the holds first, and the
 * one whose load goes down last */
static void
stow(
	CraftServer     *self,
	CraftTickRegion *region,
	Ship            *sh
){
	static const guint order[] = { CRAFT_SHIP_CARGO, CRAFT_SHIP_LIVING, CRAFT_SHIP_COMMAND, CRAFT_SHIP_ENGINEERING };
	g_autoptr(GArray) hold = NULL;
	guint i;

	/* taken over while no lander can add to it, then worked on without the lock */
	g_mutex_lock(&self->ships->lock);
	if (sh->hold->len > 0)
	{
		hold = sh->hold;
		sh->hold = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
	}
	g_mutex_unlock(&self->ships->lock);
	if (hold == NULL)
		return;
	i = count_all(hold);
	{
		guint k;

		for (k = 0; k < G_N_ELEMENTS(order) && hold->len > 0; k++)
			chests(self, region, sh, order[k], put_in, hold);
	}
	/* (the chests and ships.yaml belong together) */
	if (count_all(hold) != i)
		self->save_soon = TRUE;
	if (hold->len > 0)
	{
		g_mutex_lock(&self->ships->lock);
		g_array_append_vals(sh->hold, hold->data, hold->len);
		g_mutex_unlock(&self->ships->lock);
	}
}

/* level ground of nine blocks each way for the landers, near @x @z */
static void
find_site(
	CraftServer *self,
	gint         x,
	gint         z,
	gint        *out
){
	gint ring;

	out[0] = x;
	out[1] = z;
	for (ring = 0; ring < 24; ring++)
	{
		gint i;

		for (i = 0; i < MAX(ring * 8, 1); i++)
		{
			gdouble a = (ring > 0) ? (gdouble)i / (ring * 8) * 2.0 * G_PI : 0.0;
			gint cx = x + (gint)(cos(a) * ring * 20.0);
			gint cz = z + (gint)(sin(a) * ring * 20.0);
			gint h = craft_world_generator_surface_height(self->generator, cx, cz);
			gboolean flat = TRUE;
			gint k;

			if (!craft_dimension_in_border(self->level->border, cx - 24, cz - 24) ||
			    !craft_dimension_in_border(self->level->border, cx + 24, cz + 24))
				continue;
			for (k = 0; k < 8 && flat; k++)
				flat = ABS(craft_world_generator_surface_height(self->generator, cx + ((k & 1) ? 9 : -9) / ((k & 4) ? 2 : 1),
				                                               cz + ((k & 2) ? 9 : -9) / ((k & 4) ? 2 : 1)) - h) <= 1;
			if (flat)
			{
				out[0] = cx;
				out[1] = cz;
				return;
			}
		}
	}
}

/* a lander down, with @s in it: the pilot goes to the sky over the site, and
 * finds it there (see arrivals()) */
static void
descend(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	Ship            *sh,
	gboolean         autopilot
){
	CraftShips *f = self->ships;
	Descent *d;
	guint i;
	guint nth;
	gint site[2] = { 0, 0 };
	gboolean ready;

	/* looked for without the lock: it takes many looks at the terrain (only a
	 * lander that docks changes the site, and it always sets one) */
	g_mutex_lock(&f->lock);
	/* Fix: CWE-770 - only for who is about to go down: a flood of refused
	 * asks must not search the terrain each time */
	ready = sh->state == SHIP_ARRIVED && sh->landers > 0 && (!autopilot || sh->autopilot);
	for (i = 0; i < f->descents->len && ready; i++)
		ready = g_strcmp0(((Descent *)g_ptr_array_index(f->descents, i))->name, s->name) != 0;
	i = (ready && sh->site[0] == 0 && sh->site[1] == 0);
	g_mutex_unlock(&f->lock);
	if (i != 0 && sh->place == CRAFT_DIMENSION_MOON)
		find_site(self, sh->home[0] + 24, sh->home[2], site);
	else if (i != 0)
	{
		gint r = CLAMP(craft_dimension_border(CRAFT_DIMENSION_MARS, self->level->border) / 2, 16, SITE_FROM);

		find_site(self, (gint)(sh->v.seed % (guint)(2 * r)) - r,
		          CRAFT_MARS_ORIGIN_Z + (gint)((sh->v.seed >> 20) % (guint)(2 * r)) - r, site);
	}

	g_mutex_lock(&f->lock);
	for (i = 0; i < f->descents->len; i++)
		if (g_strcmp0(((Descent *)g_ptr_array_index(f->descents, i))->name, s->name) == 0)
			break;
	if (i < f->descents->len || sh->state != SHIP_ARRIVED || sh->landers == 0 || (autopilot && !sh->autopilot))
	{
		g_mutex_unlock(&f->lock);
		say(s, "No lander is ready.");
		return;
	}
	nth = LANDERS - MIN(sh->landers, LANDERS);
	sh->landers--;
	if (sh->site[0] == 0 && sh->site[1] == 0)
		memcpy(sh->site, site, sizeof(site));
	d = g_new0(Descent, 1);
	d->name = g_strdup(s->name);
	d->ship = sh->id;
	d->place = sh->place;
	d->autopilot = autopilot;
	d->cargo = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
	/* side by side: nobody comes down on the lander before them */
	d->at[0] = sh->site[0] + (gint)(nth % 3) * 8 - 8;
	d->at[2] = sh->site[1] + (gint)(nth / 3) * 8;
	d->at[1] = MIN(craft_world_generator_surface_height(self->generator, d->at[0], d->at[2]) + DROP_FROM,
	               self->level->max_y - 4 * CRAFT_LANDER_DOCK);
	chests(self, region, sh, CRAFT_SHIP_ENGINEERING, take_out, d->cargo);
	g_ptr_array_add(f->descents, d);
	i = d->cargo->len;
	nth = (guint)d->at[1];
	{
		gint x = d->at[0];
		gint z = d->at[2];

		g_mutex_unlock(&f->lock);
		craft_portals_send(self, s, x, (gint)nth, z);
	}
	self->save_soon = TRUE;
	{
		g_autofree gchar *t = g_strdup_printf("The lander drops away from the ship with %u load%s aboard. %s", i, i == 1 ? "" : "s",
		                                      autopilot ? "The autopilot has it."
		                                                : "Jump fires the engine; touch down slower than 4 blocks a second.");

		say(s, t);
	}
}

/* pilots who have arrived over their site get their lander; whoever went
 * astray gives it back */
static void
arrivals(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftShips *f = self->ships;
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		const CraftVehicleSpec *spec;
		CraftVehicleState st;
		g_autoptr(CraftVehicle) v = NULL;
		CraftBlockEntity *box;
		Descent *d = NULL;
		CraftDimension in;
		guint k;

		if (s->portal_pending || s->vehicle != 0)
			continue;
		in = craft_dimension_at(s->pos[0], s->pos[2]);
		g_mutex_lock(&f->lock);
		for (k = 0; k < f->descents->len && d == NULL; k++)
			if (g_strcmp0(((Descent *)g_ptr_array_index(f->descents, k))->name, s->name) == 0)
				d = g_ptr_array_index(f->descents, k);
		if (d == NULL)
		{
			g_mutex_unlock(&f->lock);
			continue;
		}
		if (!s->dead && in == CRAFT_DIMENSION_TRANSIT)
		{
			/* still aboard: they left the game before they arrived */
			gint at[3];

			memcpy(at, d->at, sizeof(at));
			g_mutex_unlock(&f->lock);
			craft_portals_send(self, s, at[0], at[1], at[2]);
			continue;
		}
		if (s->dead || in != d->place || fabs(s->pos[0] - d->at[0]) > 16.0 || fabs(s->pos[2] - d->at[2]) > 16.0)
		{
			for (k = 0; k < f->ships->len; k++)
			{
				Ship *sh = g_ptr_array_index(f->ships, k);

				if (sh->id != d->ship)
					continue;
				sh->landers++;
				/* (nobody stows aboard a ship that is lost) */
				g_array_append_vals(sh->state == SHIP_LOST ? sh->kept : sh->hold, d->cargo->data, d->cargo->len);
			}
			g_ptr_array_remove(f->descents, d);
			g_mutex_unlock(&f->lock);
			continue;
		}
		/* theirs now: off the list before anything else can go wrong */
		(void)g_ptr_array_find(f->descents, d, &k);
		(void)g_ptr_array_steal_index(f->descents, k);
		g_mutex_unlock(&f->lock);
		spec = (self->vehicle_table != NULL) ? craft_vehicle_table_lookup(self->vehicle_table, "mars_lander") : NULL;
		if (spec == NULL)
		{
			descent_free(d);
			continue;
		}
		v = craft_vehicle_new(spec, self->items);
		memset(&st, 0, sizeof(st));
		memcpy(st.pos, s->pos, sizeof(st.pos));
		/* (not into the ground, wherever they were put) */
		st.pos[1] = MAX(st.pos[1], (gdouble)d->at[1]);
		st.fuel = spec->tank;
		craft_vehicle_set_state(v, &st);
		box = craft_vehicle_get_cargo(v);
		if (box != NULL)
			(void)put_in(craft_block_entity_get_inventory(box), d->cargo);
		craft_region_spawn(self, region, CRAFT_ENTITY(v));
		/* with the autopilot nobody holds the stick: the lander flies itself */
		craft_vehicles_mount(self, region, s, v, d->autopilot ? 1 : 0);
		s->mount_again = MAX(self->tick_rate / 2, 2u);
		descent_free(d);
		self->save_soon = TRUE;
	}
}

/**
 * craft_ships_dock: (skip)
 * @self: the server
 * @region: the lander's region (its thread)
 * @s: its pilot
 * @v: a lander near the top of the world
 *
 * Up to the ship of its pilot, if one is in orbit here: the riders come
 * aboard, and what the lander carries is stowed.
 *
 * Returns: whether it docked (the lander is gone)
 */
gboolean
craft_ships_dock(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v
){
	CraftShips *f = self->ships;
	CraftDimension in = craft_dimension_at(s->pos[0], s->pos[2]);
	CraftBlockEntity *box = craft_vehicle_get_cargo(v);
	Ship *sh = NULL;
	gint at[3];
	gint z;
	guint i;

	g_mutex_lock(&f->lock);
	for (i = f->ships->len; i > 0 && sh == NULL; i--)
	{
		Ship *it = g_ptr_array_index(f->ships, i - 1);

		if (it->state == SHIP_ARRIVED && it->place == in && g_ptr_array_find_with_equal_func(it->crew, s->name, g_str_equal, NULL))
			sh = it;
	}
	if (sh == NULL || sh->hold->len + HOLD > MAX_HOLD)
	{
		g_mutex_unlock(&f->lock);
		if (region->ticks % (MAX(self->tick_rate, 1u) * 3) == 0)
			say(s, sh == NULL ? "No ship of yours is in orbit here." : "The ship's holds are full: make room in its chests first.");
		return FALSE;
	}
	if (box != NULL)
		for (i = 0; i < craft_inventory_get_size(craft_block_entity_get_inventory(box)); i++)
		{
			CraftItemStack st = *craft_inventory_get(craft_block_entity_get_inventory(box), i);

			if (craft_item_stack_is_empty(&st))
				continue;
			craft_inventory_set(craft_block_entity_get_inventory(box), i, NULL);
			g_array_append_val(sh->hold, st);
		}
	sh->landers++;
	/* where it flew from is where the next one goes */
	sh->site[0] = (gint)floor(s->pos[0]);
	sh->site[1] = (gint)floor(s->pos[2]);
	/* (not at the border: the landers come down side by side) */
	{
		gint most = MAX(craft_dimension_border(in, self->level->border) - 24, 8);
		gint lx = (gint)craft_dimension_local_x(s->pos[0], s->pos[2]);
		gint lz = (gint)craft_dimension_local_z(s->pos[0], s->pos[2]);

		sh->site[0] += CLAMP(lx, -most, most) - lx;
		sh->site[1] += CLAMP(lz, -most, most) - lz;
	}
	corner(sh, at);
	z = at[2] + section_z(self, sh, CRAFT_SHIP_LIVING, 0, NULL) + 1;
	g_mutex_unlock(&f->lock);
	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *r = g_ptr_array_index(region->sessions, i);

		if (r->vehicle != craft_entity_get_id(CRAFT_ENTITY(v)))
			continue;
		craft_vehicles_dismount(self, region, r);
		craft_portals_send(self, r, at[0] + WIDTH / 2, at[1] + 1, z + (gint)(i % 4));
		say(r, "The lander docks with the ship. What it carried is stowed in the chests.");
	}
	craft_entity_remove(CRAFT_ENTITY(v));
	self->save_soon = TRUE;
	return TRUE;
}

/**
 * craft_ships_global_tick: (skip)
 * @self: the server
 */
void
craft_ships_global_tick(
	CraftServer *self
){
	g_mutex_lock(&self->ships->lock);
	self->ships->ticks++;
	g_mutex_unlock(&self->ships->lock);
}

/* whoever is out there without a ship: one that was lost while they were away,
 * or one ships.yaml knows nothing of */
static void
strays(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftShips *f = self->ships;
	guint i;

	for (i = 0; i < region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(region->sessions, i);
		gint to[3];
		guint k;
		gboolean flying = FALSE;
		gboolean known = FALSE;

		if (s->dead || s->portal_pending || craft_dimension_at(s->pos[0], s->pos[2]) != CRAFT_DIMENSION_TRANSIT)
			continue;
		for (k = 0; k < 3; k++)
			to[k] = (gint)floor(self->level->spawn[k]);
		g_mutex_lock(&f->lock);
		for (k = 0; k < f->ships->len && !flying && !known; k++)
		{
			const Ship *sh = g_ptr_array_index(f->ships, k);

			if (!aboard(self, sh, s))
				continue;
			flying = sh->state != SHIP_LOST;
			known = !flying;
			if (known)
			{
				memcpy(to, sh->home, sizeof(to));
				to[0] += 2;
			}
		}
		g_mutex_unlock(&f->lock);
		/* (who may fly may look at the ships from outside) */
		if (flying || (!known && (s->mode == CRAFT_GAME_MODE_CREATIVE || s->mode == CRAFT_GAME_MODE_SPECTATOR)))
			continue;
		say(s, known ? "The ship was lost. The lifeboat has brought you back to the pad." : "There is no ship here any more. You are back at the spawn.");
		craft_portals_send(self, s, to[0], to[1], to[2]);
	}
}

/**
 * craft_ships_region_tick: (skip)
 * @self: the server
 * @region: a region (its thread)
 *
 * Sets down the ships that are due here and flies those with somebody
 * aboard.
 */
void
craft_ships_region_tick(
	CraftServer     *self,
	CraftTickRegion *region
){
	CraftShips *f = self->ships;
	guint rate = MAX(self->tick_rate, 1u);
	g_autoptr(GPtrArray) mine = NULL;
	guint i;

	if (f == NULL || region->sessions->len == 0)
		return;
	arrivals(self, region);
	if (region->ticks % MAX(rate / 4, 1u) != 0)
		return;
	strays(self, region);
	/* a ship is in one region at a time, and only its region changes it: it
	 * is found under the lock and worked on outside it.  Ships are never
	 * freed while the server runs regions */
	g_mutex_lock(&f->lock);
	for (i = 0; i < f->ships->len; i++)
	{
		Ship *sh = g_ptr_array_index(f->ships, i);

		if (sh->state == SHIP_LOST || !here(self, region, sh))
			continue;
		if (mine == NULL)
			mine = g_ptr_array_new();
		g_ptr_array_add(mine, sh);
	}
	g_mutex_unlock(&f->lock);
	for (i = 0; mine != NULL && i < mine->len; i++)
	{
		Ship *sh = g_ptr_array_index(mine, i);
		guint crew = 0;
		guint k;

		if (!sh->set_down)
		{
			set_down(self, region, sh);
			stock(self, region, sh);
			sh->set_down = TRUE;
			self->save_soon = TRUE;
		}
		if (region->ticks % rate >= MAX(rate / 4, 1u))
			continue;
		for (k = 0; k < region->sessions->len; k++)
		{
			const CraftSession *s = g_ptr_array_index(region->sessions, k);

			if (!s->portal_pending && !s->dead && s->mode != CRAFT_GAME_MODE_SPECTATOR && aboard(self, sh, s))
				crew++;
		}
		if (crew > 0)
			second(self, region, sh, crew);
		if (crew > 0 && sh->state != SHIP_LOST)
		{
			note_crew(self, region, sh);
			stow(self, region, sh);
		}
	}
}

/* the ship @s stands in, or NULL */
static Ship *
ship_of(
	CraftServer        *self,
	const CraftSession *s
){
	CraftShips *f = self->ships;
	Ship *found = NULL;
	guint i;

	if (f == NULL || craft_dimension_at(s->pos[0], s->pos[2]) != CRAFT_DIMENSION_TRANSIT)
		return NULL;
	g_mutex_lock(&f->lock);
	for (i = 0; i < f->ships->len && found == NULL; i++)
	{
		Ship *sh = g_ptr_array_index(f->ships, i);

		if (sh->state != SHIP_LOST && aboard(self, sh, s))
			found = sh;
	}
	g_mutex_unlock(&f->lock);
	return found;
}

/* one of the uses it takes to mend @fault (at most two a second) */
static void
step(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	Ship             *sh,
	CraftVoyageFault  fault,
	guint             which,
	const gchar      *doing
){
	if (sh->step_at != 0 && region->ticks - sh->step_at < MAX(self->tick_rate, 1u) / 2)
		return;
	sh->step_at = region->ticks;
	if (++sh->steps[which] < STEPS)
	{
		g_autofree gchar *t = g_strdup_printf("%s: %u of %u.", doing, sh->steps[which], STEPS);

		say(s, t);
		return;
	}
	sh->steps[which] = 0;
	if (craft_voyage_mend(&sh->v, fault))
		tell(self, region, sh, mended[fault]);
}

static void
tell_state(
	CraftSession *s,
	const Ship   *sh
){
	g_autofree gchar *t = NULL;
	gdouble left = MAX(sh->v.length - sh->v.done, 0.0);

	if (sh->state == SHIP_ARRIVED)
		t = g_strdup_printf("In orbit of %s.", place_name(sh->place));
	else
		t = g_strdup_printf("%.0f %% of the way, %u:%02u to go. Air %.0f %%, power %.0f %%, heat %.0f %%, water %.0f %%, hull %.0f %%.",
		                    sh->v.done / sh->v.length * 100.0, (guint)left / 60, (guint)left % 60, sh->v.air * 100.0,
		                    sh->v.power * 100.0, sh->v.heat * 100.0, sh->v.water * 100.0, sh->v.hull * 100.0);
	say(s, t);
}

/**
 * craft_ships_use_block: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: a player using a block
 * @name: the block's name
 * @x: its X
 * @y: its Y
 * @z: its Z
 *
 * The ship's own blocks: the helm, the reactor, a breach, flames, and the
 * rest, which say how the ship is.
 *
 * Returns: whether it was one of them
 */
gboolean
craft_ships_use_block(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	const gchar     *name,
	gint             x,
	gint             y,
	gint             z
){
	Ship *sh;

	if (name == NULL || !g_str_has_prefix(name, "ship_"))
		return FALSE;
	sh = ship_of(self, s);
	if (sh == NULL)
		return TRUE;
	if (g_strcmp0(name, "ship_breach") == 0)
	{
		if (!craft_player_take_held(self, s, "habitat_panel"))
		{
			say(s, "Hold a habitat panel to seal it (there are some in the lockers by the helm).");
			return TRUE;
		}
		set_one(self, region, x, y, z, self->ships->hull);
		memset(sh->breach, 0, sizeof(sh->breach));
		if (craft_voyage_mend(&sh->v, CRAFT_VOYAGE_FAULT_LEAK))
			tell(self, region, sh, mended[CRAFT_VOYAGE_FAULT_LEAK]);
	}
	else if (g_strcmp0(name, "ship_fire") == 0)
	{
		set_one(self, region, x, y, z, LRG_VOXEL_AIR);
		craft_region_sound(self, region, "fizz", x + 0.5, y + 0.5, z + 0.5);
		if (flames(self, region, sh, FALSE) == 0 && craft_voyage_mend(&sh->v, CRAFT_VOYAGE_FAULT_FIRE))
			tell(self, region, sh, mended[CRAFT_VOYAGE_FAULT_FIRE]);
	}
	else if (g_strcmp0(name, "ship_reactor") == 0 && craft_voyage_has(&sh->v, CRAFT_VOYAGE_FAULT_REACTOR))
		step(self, region, s, sh, CRAFT_VOYAGE_FAULT_REACTOR, 0, "Restarting the reactor");
	else if (g_strcmp0(name, "ship_helm") == 0 && craft_voyage_has(&sh->v, CRAFT_VOYAGE_FAULT_DRIFT))
		step(self, region, s, sh, CRAFT_VOYAGE_FAULT_DRIFT, 1, "Correcting the course");
	else if (g_strcmp0(name, "ship_helm") == 0)
		return FALSE;     /* its window opens */
	else if (g_strcmp0(name, "ship_reactor") == 0 ||
	         g_strcmp0(name, "ship_life_support") == 0 || g_strcmp0(name, "ship_water_recycler") == 0)
		tell_state(s, sh);
	else
		return FALSE;
	return TRUE;
}

/* ── leaving ─────────────────────────────────────────────────────────── */

/* how much goes wrong on a crossing, by the world's difficulty */
static guint
n_faults(
	CraftServer *self
){
	switch (self->level->difficulty)
	{
	case CRAFT_DIFFICULTY_PEACEFUL:
		return 0;
	case CRAFT_DIFFICULTY_EASY:
		return 3;
	case CRAFT_DIFFICULTY_HARD:
		return 7;
	default:
		return 5;
	}
}

/**
 * craft_ships_bunk: (skip)
 * @self: the server
 * @pos: where somebody's bunk was
 *
 * Returns: whether that is aboard a ship that is not lost, and that one can
 *   get off again: in orbit without a lander nobody can (0.97)
 */
gboolean
craft_ships_bunk(
	CraftServer   *self,
	const gdouble *pos
){
	CraftShips *f = self->ships;
	gboolean found = FALSE;
	guint i;

	if (f == NULL)
		return FALSE;
	g_mutex_lock(&f->lock);
	for (i = 0; i < f->ships->len && !found; i++)
	{
		const Ship *sh = g_ptr_array_index(f->ships, i);

		found = sh->state != SHIP_LOST && !(sh->state == SHIP_ARRIVED && sh->landers == 0) && within(self, sh, pos);
	}
	g_mutex_unlock(&f->lock);
	return found;
}

/**
 * craft_ships_wake: (skip)
 * @self: the server
 * @name: who died
 * @died: where
 * @out: (out caller-allocates) (array fixed-size=3): where they wake
 *
 * Who dies aboard wakes aboard, in the living quarters, bunk or no bunk
 * (0.97): they woke on the Earth, and the ship with all they had waited out
 * there for ever, as it does while nobody is in it.  And so does who dies on
 * Mars with their ship still in orbit: a first landing often goes wrong, and
 * the other landers are up there.  (Ask only for who has no bed on Mars.)
 *
 * Returns: whether there is such a ship, that is not lost
 */
gboolean
craft_ships_wake(
	CraftServer   *self,
	const gchar   *name,
	const gdouble *died,
	gdouble       *out
){
	CraftShips *f = self->ships;
	CraftDimension in = craft_dimension_at(died[0], died[2]);
	gboolean found = FALSE;
	guint i;

	if (f == NULL || (in != CRAFT_DIMENSION_TRANSIT && in != CRAFT_DIMENSION_MARS))
		return FALSE;
	g_mutex_lock(&f->lock);
	/* (the newest first, as a lander docks) */
	for (i = f->ships->len; i > 0 && !found; i--)
	{
		const Ship *sh = g_ptr_array_index(f->ships, i - 1);
		gint at[3];

		/* (one in orbit without a lander left leads nowhere: home, then) */
		if (sh->state == SHIP_LOST || (sh->state == SHIP_ARRIVED && sh->landers == 0))
			continue;
		corner(sh, at);
		if (in == CRAFT_DIMENSION_MARS)
		{
			if (sh->state != SHIP_ARRIVED || sh->place != in || !g_ptr_array_find_with_equal_func(sh->crew, name, g_str_equal, NULL))
				continue;
		}
		/* (or just outside of it) */
		else if (fabs(died[0] - (at[0] + WIDTH / 2)) > WIDTH / 2 + 24.0 || died[2] < at[2] - 24.0 || died[2] > at[2] + (gint)length(self, sh) + 24.0)
			continue;
		out[0] = at[0] + WIDTH / 2 + 0.5;
		out[1] = at[1] + 1;
		out[2] = at[2] + section_z(self, sh, CRAFT_SHIP_LIVING, 0, NULL) + 1.5;
		found = TRUE;
	}
	g_mutex_unlock(&f->lock);
	return found;
}

/**
 * craft_ships_window: (skip)
 * @self: the server
 * @out_ticks: (out) (optional): ticks until it closes, or opens
 *
 * Returns: whether a ship may leave for Mars now
 */
gboolean
craft_ships_window(
	CraftServer *self,
	guint64     *out_ticks
){
	guint64 time;

	g_mutex_lock(&self->level_lock);
	time = self->level->time;
	g_mutex_unlock(&self->level_lock);
	return craft_voyage_window(time, (guint)craft_config_get_int(self->config, "server.space.window_days"),
	                           (guint)craft_config_get_int(self->config, "server.space.window_open_days"), out_ticks);
}

/* a new ship; its crew is sent aboard, held there until it is set down */
static Ship *
launch(
	CraftServer  *self,
	const gchar  *owner,
	const guint  *n,
	const gint   *home,
	GPtrArray    *crew
){
	CraftShips *f = self->ships;
	Ship *sh = ship_new();
	gint at[3];
	guint i;

	sh->owner = g_strdup(owner);
	memcpy(sh->n, n, sizeof(sh->n));
	memcpy(sh->home, home, sizeof(sh->home));
	g_mutex_lock(&f->lock);
	if (f->ships->len >= MAX_SHIPS)
	{
		/* the oldest wreck nobody has anything left in makes room */
		for (i = 0; i < f->ships->len; i++)
		{
			const Ship *old = g_ptr_array_index(f->ships, i);

			if (old->state == SHIP_LOST && old->kept->len == 0)
				break;
		}
		if (i == f->ships->len)
		{
			g_mutex_unlock(&f->lock);
			ship_free(sh);
			return NULL;
		}
		/* (another region may be reading it: it is dropped from the list, not freed) */
		g_ptr_array_set_free_func(f->ships, NULL);
		g_ptr_array_remove_index(f->ships, i);
		g_ptr_array_set_free_func(f->ships, ship_free);
	}
	sh->id = f->next_id++;
	/* bigger ships last longer: a third more for each extra section */
	craft_voyage_start(&sh->v, ((guint64)self->level->seed << 16) ^ (guint64)sh->id * 7919u,
	                   60.0 * (gdouble)craft_config_get_int(self->config, "server.space.transit_minutes"), n_faults(self),
	                   1.0 + (n[CRAFT_SHIP_LIVING] - 1 + n[CRAFT_SHIP_CARGO]) / 3.0);
	g_ptr_array_add(f->ships, sh);
	g_mutex_unlock(&f->lock);

	corner(sh, at);
	for (i = 0; i < crew->len; i++)
	{
		CraftSession *s = g_ptr_array_index(crew, i);

		/* in the aisle of the living quarters, one behind the other */
		craft_portals_send(self, s, at[0] + WIDTH / 2, at[1] + 1,
		                   at[2] + section_z(self, sh, CRAFT_SHIP_LIVING, 0, NULL) + 1 + (gint)i % 6);
		say(s, "Lift-off! The Moon falls away behind you. The helm shows how the ship is; trouble will be called out.");
	}
	self->save_soon = TRUE;
	g_message("ship %u leaves for Mars with a crew of %u", sh->id, crew->len);
	return sh;
}

/* what the lockers by the helm hold when the ship leaves */
static void
stock(
	CraftServer     *self,
	CraftTickRegion *region,
	const Ship      *sh
){
	static const struct
	{
		const gchar *item;
		guint16      count;
	} with[] = { { "habitat_panel", 8 }, { "oxygen_canister", 6 }, { "canned_beans", 16 }, { "bandage", 8 } };
	gint at[3];
	gint x;
	gint z;

	corner(sh, at);
	for (z = 0; z < (gint)length_of(self, CRAFT_SHIP_COMMAND); z++)
		for (x = 0; x < WIDTH; x++)
		{
			CraftBlockEntity *e = craft_region_block_entity_at(region, at[0] + x, at[1] + 1, at[2] + z);
			CraftInventory *inv = (e != NULL) ? craft_block_entity_get_inventory(e) : NULL;
			guint i;

			if (inv == NULL)
				continue;
			for (i = 0; i < G_N_ELEMENTS(with) && i < craft_inventory_get_size(inv); i++)
			{
				CraftItemStack st = { 0, 0, 0, 0 };

				st.item = craft_item_registry_lookup(self->items, with[i].item);
				st.count = with[i].count;
				if (st.item != CRAFT_ITEM_NONE)
					craft_inventory_set(inv, i, &st);
			}
			craft_block_entity_changed(e);
			return;
		}
}

/* helium-3 for the way there and back */
static guint
helium_for(
	const Ship *sh
){
	return 8u + 4u * (sh->n[CRAFT_SHIP_LIVING] - 1 + sh->n[CRAFT_SHIP_CARGO]);
}

typedef struct
{
	guint16 item;
	guint   want;
} Fuel;

/* ChestFunc: counts down what is there */
static gboolean
count_fuel(
	CraftInventory *inv,
	gpointer        data
){
	Fuel *fuel = data;

	fuel->want -= MIN(fuel->want, craft_inventory_count(inv, fuel->item));
	return fuel->want > 0;
}

/* ChestFunc: burns it */
static gboolean
burn_fuel(
	CraftInventory *inv,
	gpointer        data
){
	Fuel *fuel = data;
	guint i;

	for (i = 0; i < craft_inventory_get_size(inv) && fuel->want > 0; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		guint n = (st.item == fuel->item) ? MIN((guint)st.count, fuel->want) : 0;

		if (n == 0)
			continue;
		st.count = (guint16)(st.count - n);
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
		fuel->want -= n;
	}
	return fuel->want > 0;
}

/* the ship sets out again: from Mars to the Moon, or back to Mars */
static void
set_course(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	Ship            *sh
){
	CraftDimension to = (sh->place == CRAFT_DIMENSION_MOON) ? CRAFT_DIMENSION_MARS : CRAFT_DIMENSION_MOON;
	guint64 ticks = 0;
	g_autofree gchar *t = NULL;

	if (!craft_ships_window(self, &ticks))
	{
		t = g_strdup_printf("The launch window is shut: it opens in %.1f days.", (gdouble)ticks / 24000.0);
		say(s, t);
		return;
	}
	if (sh->legs == 0)
	{
		Fuel fuel = { craft_item_registry_lookup(self->items, "helium3_cell"), helium_for(sh) };

		chests(self, region, sh, CRAFT_SHIP_ENGINEERING, count_fuel, &fuel);
		if (fuel.want > 0)
		{
			t = g_strdup_printf("The drive is out of fuel: put %u more helium-3 cells in the chest in engineering.", fuel.want);
			say(s, t);
			return;
		}
		fuel.want = helium_for(sh);
		chests(self, region, sh, CRAFT_SHIP_ENGINEERING, burn_fuel, &fuel);
		sh->legs = LEGS;
	}
	g_mutex_lock(&self->ships->lock);
	sh->legs--;
	sh->place = to;
	sh->state = SHIP_UNDER_WAY;
	sh->site[0] = sh->site[1] = 0;
	sh->steps[0] = sh->steps[1] = 0;
	sh->warned = 0;
	craft_voyage_start(&sh->v, sh->v.seed * 6364136223846793005u + 1u, 60.0 * (gdouble)craft_config_get_int(self->config, "server.space.transit_minutes"),
	                   n_faults(self), 1.0 + (sh->n[CRAFT_SHIP_LIVING] - 1 + sh->n[CRAFT_SHIP_CARGO]) / 3.0);
	g_mutex_unlock(&self->ships->lock);
	self->save_soon = TRUE;
	t = g_strdup_printf("%s sets course for %s. Whoever is not aboard stays behind.", s->name, place_name(to));
	tell(self, region, sh, t);
}

/* ── the helm ────────────────────────────────────────────────────────── */

struct _CraftShipHelm
{
	CraftBlockEntity parent_instance;
	guint            ticks;
};

G_DEFINE_FINAL_TYPE(CraftShipHelm, craft_ship_helm, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_ship_helm_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftShipHelm *self = CRAFT_SHIP_HELM(entity);

	/* its clock and gauges, for whoever has it open */
	if (++self->ticks % MAX(ctx->server->tick_rate * 2, 1u) == 0)
		craft_block_entity_changed(entity);
}

static void
line(
	GVariantDict *props,
	gchar        *text
){
	g_autofree gchar *key = g_strdup_printf("text:%s", text);

	g_variant_dict_insert(props, key, "s", "");
	g_free(text);
}

static void
craft_ship_helm_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftServer *server = craft_server_get_default();
	CraftShips *f = (server != NULL) ? server->ships : NULL;
	guint64 ticks = 0;
	gboolean open;
	gint pos[3];
	guint i;

	g_variant_dict_insert(props, "title", "s", "Helm");
	if (f == NULL)
		return;
	craft_block_entity_get_position(entity, &pos[0], &pos[1], &pos[2]);
	open = craft_ships_window(server, &ticks);
	g_mutex_lock(&f->lock);
	for (i = 0; i < f->ships->len; i++)
	{
		const Ship *sh = g_ptr_array_index(f->ships, i);
		gint at[3];

		corner(sh, at);
		if (sh->state == SHIP_LOST || pos[0] < at[0] || pos[0] >= at[0] + WIDTH || pos[2] < at[2])
			continue;
		if (sh->state == SHIP_UNDER_WAY)
		{
			guint left = (guint)MAX(sh->v.length - sh->v.done, 0.0);

			line(props, g_strdup_printf("under way to %s: %u:%02u to go", place_name(sh->place), left / 60, left % 60));
		}
		else
		{
			line(props, g_strdup_printf("in orbit of %s, %u lander%s aboard", place_name(sh->place), sh->landers, sh->landers == 1 ? "" : "s"));
			line(props, g_strdup("a lander takes what is in engineering's chest down with it"));
			line(props, g_strdup_printf("launch window: %s %.1f days", open ? "OPEN, shuts in" : "opens in", (gdouble)ticks / 24000.0));
			if (sh->legs == 0)
				line(props, g_strdup_printf("the next crossing needs %u helium-3 cells in engineering's chest", helium_for(sh)));
			if (sh->landers > 0)
				g_variant_dict_insert(props, "button:00:land", "s", "Take a lander down");
			if (sh->landers > 0 && sh->autopilot)
				g_variant_dict_insert(props, "button:01:auto", "s", "Land on autopilot");
			if (!sh->autopilot)
				g_variant_dict_insert(props, "button:01:fit", "s", "Fit a lander autopilot (in hand)");
			g_variant_dict_insert(props, "button:02:course", "s",
			                      sh->place == CRAFT_DIMENSION_MOON ? "Set course for Mars" : "Set course for the Moon");
		}
		break;
	}
	g_mutex_unlock(&f->lock);
}

static void
craft_ship_helm_class_init(
	CraftShipHelmClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	be->kind = "ship_helm";
	be->tick = craft_ship_helm_tick;
	be->describe = craft_ship_helm_describe;
}

static void
craft_ship_helm_init(
	CraftShipHelm *self
){
	(void)self;
}

/**
 * craft_ship_helm_new: (skip)
 *
 * Returns: (transfer full): a helm's block entity
 */
CraftBlockEntity *
craft_ship_helm_new(void)
{
	return g_object_new(CRAFT_TYPE_SHIP_HELM, NULL);
}

/**
 * craft_ships_helm_action: (skip)
 * @self: the server
 * @region: the player's region (its thread)
 * @s: who pressed it
 * @entity: the block entity whose window is open
 * @id: the button
 *
 * Returns: whether @entity is a ship's helm
 */
gboolean
craft_ships_helm_action(
	CraftServer      *self,
	CraftTickRegion  *region,
	CraftSession     *s,
	CraftBlockEntity *entity,
	const gchar      *id
){
	Ship *sh;

	/* whoever presses Launch goes along before anybody else */
	if (CRAFT_IS_MISSION_CONTROL(entity))
	{
		craft_mission_control_asked_by(CRAFT_MISSION_CONTROL(entity), s->id);
		return FALSE;
	}
	if (!CRAFT_IS_SHIP_HELM(entity))
		return FALSE;
	/* Fix: CWE-863 - the buttons are for the living aboard this ship, and only do
	 * anything in orbit, whatever the client sends */
	sh = ship_of(self, s);
	if (sh == NULL || s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR || sh->state != SHIP_ARRIVED || !here(self, region, sh))
		return TRUE;
	if (g_strcmp0(id, "land") == 0)
		descend(self, region, s, sh, FALSE);
	else if (g_strcmp0(id, "auto") == 0)
		descend(self, region, s, sh, TRUE);
	else if (g_strcmp0(id, "course") == 0)
		set_course(self, region, s, sh);
	else if (g_strcmp0(id, "fit") == 0 && !sh->autopilot)
	{
		if (craft_player_take_held(self, s, "lander_autopilot"))
		{
			sh->autopilot = TRUE;
			self->save_soon = TRUE;
			say(s, "The landers can land themselves now.");
		}
		else
			say(s, "Hold a lander autopilot.");
	}
	craft_block_entity_changed(entity);
	return TRUE;
}

/* ── mission control ─────────────────────────────────────────────────── */

enum
{
	MC_COMMAND,
	MC_LIVING,
	MC_CARGO,
	MC_ENGINEERING,
	MC_ENGINE,
	MC_LANDER,
	MC_HELIUM,
	MC_URANIUM,
	MC_KEPT,        /* and seven more: what comes back from a lost ship */
	MC_SLOTS = MC_KEPT + 8
};

/* what goes in each slot, and the least of it */
static const struct
{
	const gchar *item;
	const gchar *label;
	guint        least;
	guint        most;
} parts[MC_KEPT] = {
	{ "command_module", "a command module", 1, 1 },
	{ "living_module", "a living module", 1, 2 },
	{ "cargo_module", "a cargo module", 0, 3 },
	{ "engineering_module", "an engineering module", 1, 1 },
	{ "fusion_drive", "a fusion drive", 1, 1 },
	{ "mars_lander", "a Mars lander", 1, 1 },
	{ "helium3_cell", "helium-3 cells", 8, 64 },
	{ "fuel_rod", "a uranium fuel rod", 1, 1 },
};

#define CREW_REACH  (6.0)
#define MOST_CREW   (6u)
#define HELIUM_EACH (4u)    /* more cells for each extra section */

struct _CraftMissionControl
{
	CraftBlockEntity  parent_instance;
	gchar            *problem;  /* (owned) (nullable) */
	gchar            *asked;    /* (owned) (nullable) an action to do at its next tick */
	guint             who;      /* the session that asked */
	guint             ticks;
};

G_DEFINE_FINAL_TYPE(CraftMissionControl, craft_mission_control, CRAFT_TYPE_BLOCK_ENTITY)

static void
craft_mission_control_asked_by(
	CraftMissionControl *self,
	guint                who
){
	self->who = who;
}

static guint
count_in(
	CraftMissionControl *self,
	guint                slot
){
	CraftServer *server = craft_server_get_default();
	const CraftItemStack *st = craft_inventory_get(craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self)), slot);

	if (server == NULL || craft_item_stack_is_empty(st) || st->item != craft_item_registry_lookup(server->items, parts[slot].item))
		return 0;
	return st->count;
}

static guint
helium_needed(
	CraftMissionControl *self
){
	guint living = MIN(count_in(self, MC_LIVING), parts[MC_LIVING].most);
	guint cargo = MIN(count_in(self, MC_CARGO), parts[MC_CARGO].most);

	return parts[MC_HELIUM].least + HELIUM_EACH * ((living > 1 ? living - 1 : 0) + cargo);
}

/* (transfer full) what is missing, NULL: ready but for the window and crew */
static gchar *
missing(
	CraftMissionControl *self
){
	guint i;

	for (i = 0; i < MC_KEPT; i++)
	{
		guint need = (i == MC_HELIUM) ? helium_needed(self) : parts[i].least;

		if (count_in(self, i) < need)
			return (need > 1) ? g_strdup_printf("%u %s", need, parts[i].label) : g_strdup(parts[i].label);
	}
	return NULL;
}

static void
set_problem(
	CraftMissionControl *self,
	const gchar         *why
){
	if (g_strcmp0(self->problem, why) == 0)
		return;
	g_free(self->problem);
	self->problem = g_strdup(why);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/* the launch: everything looked at again, then the parts become the ship */
static void
go(
	CraftMissionControl *self,
	CraftEntityTick     *ctx
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	g_autoptr(GPtrArray) crew = g_ptr_array_new();
	g_autofree gchar *m = missing(self);
	guint n[CRAFT_SHIP_N_SECTIONS];
	guint helium = helium_needed(self);
	gint home[3];
	guint i;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &home[0], &home[1], &home[2]);
	if (m != NULL)
	{
		g_autofree gchar *t = g_strdup_printf("the ship needs %s", m);

		set_problem(self, t);
		return;
	}
	if (craft_dimension_at(home[0], home[2]) != CRAFT_DIMENSION_MOON)
	{
		set_problem(self, "a ship to Mars can only leave from the Moon");
		return;
	}
	if (!craft_space_room_has_air(ctx->server, home[0], home[1], home[2]))
	{
		set_problem(self, "mission control must stand in a closed room with air");
		return;
	}
	if (!craft_ships_window(ctx->server, NULL))
	{
		set_problem(self, WINDOW_SHUT);
		return;
	}
	for (i = 0; i < ctx->region->sessions->len; i++)
	{
		CraftSession *s = g_ptr_array_index(ctx->region->sessions, i);
		gdouble dx = s->pos[0] - (home[0] + 0.5);
		gdouble dy = s->pos[1] - home[1];
		gdouble dz = s->pos[2] - (home[2] + 0.5);

		if (!s->dead && s->vehicle == 0 && s->train == 0 && !s->portal_pending && s->mode != CRAFT_GAME_MODE_SPECTATOR &&
		    dx * dx + dy * dy + dz * dz <= CREW_REACH * CREW_REACH && craft_space_has_suit(ctx->server, s))
			g_ptr_array_add(crew, s);
	}
	if (crew->len == 0)
	{
		set_problem(self, "no crew: players in space suits, within six blocks");
		return;
	}
	for (i = 0; i < crew->len; i++)
		if (((CraftSession *)g_ptr_array_index(crew, i))->id == self->who)
			break;
	if (i == crew->len)
	{
		set_problem(self, "whoever launches goes along: put a space suit on");
		return;
	}
	if (crew->len > MOST_CREW)
	{
		/* the first six of them, the one who launches among them */
		if (i >= MOST_CREW)
			crew->pdata[0] = crew->pdata[i];
		g_ptr_array_set_size(crew, (gint)MOST_CREW);
	}
	n[CRAFT_SHIP_COMMAND] = 1;
	n[CRAFT_SHIP_LIVING] = MIN(count_in(self, MC_LIVING), parts[MC_LIVING].most);
	n[CRAFT_SHIP_CARGO] = MIN(count_in(self, MC_CARGO), parts[MC_CARGO].most);
	n[CRAFT_SHIP_ENGINEERING] = 1;
	n[CRAFT_SHIP_ENGINE] = 1;
	if (launch(ctx->server, craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(self)), n, home, crew) == NULL)
	{
		set_problem(self, "too many ships are under way");
		return;
	}
	for (i = 0; i < MC_KEPT; i++)
	{
		CraftItemStack st = *craft_inventory_get(inv, i);
		guint used = (i == MC_HELIUM) ? helium : MIN((guint)st.count, parts[i].most);

		st.count = (guint16)(st.count - MIN((guint)st.count, used));
		craft_inventory_set(inv, i, st.count > 0 ? &st : NULL);
	}
	craft_region_sound(ctx->server, ctx->region, "rocket_launch", home[0] + 0.5, home[1] + 2.0, home[2] + 0.5);
	set_problem(self, NULL);
	craft_block_entity_changed(CRAFT_BLOCK_ENTITY(self));
}

/* what was in lost ships that left from here, into its free slots; whether
 * there is more */
static gboolean
collect(
	CraftMissionControl *self,
	CraftServer         *server,
	gboolean             take
){
	CraftInventory *inv = craft_block_entity_get_inventory(CRAFT_BLOCK_ENTITY(self));
	CraftShips *f = server->ships;
	gboolean more = FALSE;
	gint at[3];
	guint i;
	guint slot;

	craft_block_entity_get_position(CRAFT_BLOCK_ENTITY(self), &at[0], &at[1], &at[2]);
	g_mutex_lock(&f->lock);
	for (i = 0; i < f->ships->len; i++)
	{
		Ship *sh = g_ptr_array_index(f->ships, i);

		if (sh->state != SHIP_LOST || memcmp(sh->home, at, sizeof(at)) != 0)
			continue;
		for (slot = MC_KEPT; take && slot < MC_SLOTS && sh->kept->len > 0; slot++)
		{
			if (!craft_item_stack_is_empty(craft_inventory_get(inv, slot)))
				continue;
			craft_inventory_set(inv, slot, &g_array_index(sh->kept, CraftItemStack, sh->kept->len - 1));
			g_array_set_size(sh->kept, sh->kept->len - 1);
		}
		more = more || sh->kept->len > 0;
	}
	g_mutex_unlock(&f->lock);
	return more;
}

static void
craft_mission_control_tick(
	CraftBlockEntity *entity,
	CraftEntityTick  *ctx
){
	CraftMissionControl *self = CRAFT_MISSION_CONTROL(entity);
	g_autofree gchar *asked = g_steal_pointer(&self->asked);

	/* (what was wrong a while ago: it said so under "OPEN") */
	if (ctx->region->ticks % 20 == 0 && g_strcmp0(CRAFT_MISSION_CONTROL(entity)->problem, WINDOW_SHUT) == 0 && craft_ships_window(ctx->server, NULL))
		set_problem(CRAFT_MISSION_CONTROL(entity), NULL);

	if (g_strcmp0(asked, "launch") == 0)
		go(self, ctx);
	else if (g_strcmp0(asked, "collect") == 0)
	{
		(void)collect(self, ctx->server, TRUE);
		ctx->server->save_soon = TRUE;
		craft_block_entity_changed(entity);
	}
	/* the clock to the window, for whoever has it open */
	if (++self->ticks % MAX(ctx->server->tick_rate * 5, 1u) == 0)
		craft_block_entity_changed(entity);
}

static gboolean
craft_mission_control_accepts(
	CraftBlockEntity *entity,
	guint             slot,
	guint16           item
){
	CraftServer *server = craft_server_get_default();

	(void)entity;
	return server != NULL && slot < MC_KEPT && item == craft_item_registry_lookup(server->items, parts[slot].item);
}

static void
craft_mission_control_describe(
	CraftBlockEntity *entity,
	GVariantDict     *props
){
	CraftMissionControl *self = CRAFT_MISSION_CONTROL(entity);
	CraftServer *server = craft_server_get_default();
	g_autofree gchar *m = missing(self);
	g_autofree gchar *when = NULL;
	guint64 ticks = 0;
	gboolean open;

	g_variant_dict_insert(props, "title", "s", "Mission control");
	if (server == NULL)
		return;
	open = craft_ships_window(server, &ticks);
	when = g_strdup_printf("text:launch window to Mars: %s %.1f days", open ? "OPEN, shuts in" : "opens in", (gdouble)ticks / 24000.0);
	g_variant_dict_insert(props, when, "s", "");
	g_variant_dict_insert(props, "text:command, living, cargo, engineering, drive, lander; helium-3 cells and a fuel rod", "s", "");
	if (m != NULL)
	{
		g_autofree gchar *t = g_strdup_printf("text:the ship needs %s", m);

		g_variant_dict_insert(props, t, "s", "");
	}
	else
		g_variant_dict_insert(props, "button:00:launch", "s", "Launch for Mars");
	if (collect(self, server, FALSE))
		g_variant_dict_insert(props, "button:01:collect", "s", "Collect from the lost ship");
	if (self->problem != NULL)
	{
		g_autofree gchar *t = g_strdup_printf("text:%s", self->problem);

		g_variant_dict_insert(props, t, "s", "");
	}
}

static void
craft_mission_control_action(
	CraftBlockEntity *entity,
	const gchar      *id,
	const gchar      *arg
){
	CraftMissionControl *self = CRAFT_MISSION_CONTROL(entity);

	(void)arg;
	g_free(self->asked);
	self->asked = g_strdup(id);
}

static void
craft_mission_control_finalize(
	GObject *object
){
	CraftMissionControl *self = CRAFT_MISSION_CONTROL(object);

	g_free(self->problem);
	g_free(self->asked);
	G_OBJECT_CLASS(craft_mission_control_parent_class)->finalize(object);
}

static void
craft_mission_control_class_init(
	CraftMissionControlClass *klass
){
	CraftBlockEntityClass *be = CRAFT_BLOCK_ENTITY_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = craft_mission_control_finalize;
	be->kind = "mission_control";
	be->tick = craft_mission_control_tick;
	be->accepts = craft_mission_control_accepts;
	be->describe = craft_mission_control_describe;
	be->action = craft_mission_control_action;
}

static void
craft_mission_control_init(
	CraftMissionControl *self
){
	(void)self;
}

/**
 * craft_mission_control_new: (skip)
 * @items: the item registry
 *
 * Returns: (transfer full): a mission control's block entity
 */
CraftBlockEntity *
craft_mission_control_new(
	CraftItemRegistry *items
){
	CraftMissionControl *self = g_object_new(CRAFT_TYPE_MISSION_CONTROL, NULL);

	craft_block_entity_set_inventory(CRAFT_BLOCK_ENTITY(self), craft_inventory_new(MC_SLOTS, items));
	return CRAFT_BLOCK_ENTITY(self);
}

/* ── the operator's command ──────────────────────────────────────────── */

/**
 * craft_ships_command: (skip)
 * @self: the server
 * @from: an operator
 * @argc: words after "ship"
 * @argv: they
 *
 * "/ship": how the ship @from is in does.  "/ship launch [LIVING CARGO]":
 * one without parts or a window.  "/ship fault NAME": something goes
 * wrong.  "/ship skip SECONDS": further on the way.
 * "/ship hull SHARE": how whole its hull is.  "/ship land [auto]": a lander
 * down, as from the helm.
 *
 * Returns: (transfer full): the answer
 */
gchar *
craft_ships_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	Ship *sh = ship_of(self, from);
	guint i;

	if (argc >= 1 && g_strcmp0(argv[0], "launch") == 0)
	{
		g_autoptr(GPtrArray) crew = g_ptr_array_new();
		guint n[CRAFT_SHIP_N_SECTIONS] = { 1, 1, 0, 1, 1 };
		gint home[3] = { (gint)floor(from->pos[0]), (gint)floor(from->pos[1]), (gint)floor(from->pos[2]) };

		if (argc >= 2)
			n[CRAFT_SHIP_LIVING] = (guint)CLAMP(g_ascii_strtoll(argv[1], NULL, 10), 1, (gint64)parts[MC_LIVING].most);
		if (argc >= 3)
			n[CRAFT_SHIP_CARGO] = (guint)CLAMP(g_ascii_strtoll(argv[2], NULL, 10), 0, (gint64)parts[MC_CARGO].most);
		g_ptr_array_add(crew, from);
		sh = launch(self, from->name, n, home, crew);
		return sh != NULL ? g_strdup_printf("Ship %u leaves.", sh->id) : g_strdup("Too many ships are under way.");
	}
	if (sh == NULL)
		return g_strdup("You are not aboard a ship. /ship launch [LIVING CARGO], fault NAME, skip SECONDS, hull SHARE, land [auto]");
	if (argc == 2 && g_strcmp0(argv[0], "fault") == 0)
	{
		for (i = 0; i < CRAFT_VOYAGE_N_FAULTS; i++)
			if (g_strcmp0(argv[1], craft_voyage_fault_to_string((CraftVoyageFault)i)) == 0)
			{
				craft_voyage_force(&sh->v, (CraftVoyageFault)i);
				return g_strdup_printf("%s, at the ship's next second.", argv[1]);
			}
		return g_strdup("One of: leak, reactor, fire, drift, storm");
	}
	if (argc >= 1 && g_strcmp0(argv[0], "land") == 0)
	{
		if (from->region == NULL)
			return g_strdup("Not yet.");
		sh->autopilot = sh->autopilot || argc >= 2;
		descend(self, from->region, from, sh, argc >= 2 && g_strcmp0(argv[1], "auto") == 0);
		return g_strdup("Landing.");
	}
	if (argc == 2 && g_strcmp0(argv[0], "hull") == 0)
		sh->v.hull = CLAMP(g_ascii_strtod(argv[1], NULL), 0.0, 1.0);
	if (argc == 2 && g_strcmp0(argv[0], "skip") == 0)
	{
		gdouble by = g_ascii_strtod(argv[1], NULL);

		if (isfinite(by) && by > 0.0)
			sh->v.done = MIN(sh->v.done + by, sh->v.length);
	}
	return g_strdup_printf("Ship %u (%s): %s, %.0f of %.0f s; air %.2f power %.2f heat %.2f water %.2f hull %.2f; trouble %u", sh->id,
	                       sh->owner != NULL ? sh->owner : "?", state_names[sh->state], sh->v.done, sh->v.length, sh->v.air,
	                       sh->v.power, sh->v.heat, sh->v.water, sh->v.hull, sh->v.active);
}

/* ── saving ──────────────────────────────────────────────────────────── */

static void
number(
	GString     *out,
	const gchar *key,
	gdouble      v
){
	gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

	g_string_append_printf(out, "    %s: %s\n", key, g_ascii_dtostr(buf, sizeof(buf), v));
}

/* a list of items, as a member of a mapping four deep */
static void
stacks_write(
	CraftServer *self,
	GString     *out,
	const gchar *key,
	GArray      *list
){
	guint k;

	g_string_append_printf(out, "    %s:\n", key);
	for (k = 0; k < list->len; k++)
	{
		const CraftItemStack *st = &g_array_index(list, CraftItemStack, k);
		const CraftItemDef *d = craft_item_registry_get(self->items, st->item);

		if (d != NULL)
			g_string_append_printf(out, "      - [\"%s\", %u, %u, %u]\n", d->name, (guint)st->count, (guint)st->damage, st->data);
	}
}

/**
 * craft_ships_save: (skip)
 * @self: the server
 *
 * Writes ships.yaml (nothing for a world no ship ever left from).
 */
void
craft_ships_save(
	CraftServer *self
){
	CraftShips *f = self->ships;
	g_autoptr(GString) out = g_string_new("# The ships to Mars (0.79), written by the server.\n");
	g_autofree gchar *path = g_build_filename(self->world_dir, "ships.yaml", NULL);
	g_autoptr(GError) error = NULL;
	guint i;
	guint k;

	g_mutex_lock(&f->lock);
	if (f->next_id == 1)
	{
		g_mutex_unlock(&f->lock);
		return;
	}
	g_string_append_printf(out, "next: %u\nships:\n", f->next_id);
	for (i = 0; i < f->ships->len; i++)
	{
		const Ship *sh = g_ptr_array_index(f->ships, i);
		const CraftVoyage *v = &sh->v;

		/* (an owner is a player's name: letters, digits and underscores) */
		g_string_append_printf(out, "  - id: %u\n    owner: \"%s\"\n    state: %s\n    set-down: %s\n    home: [%d, %d, %d]\n", sh->id,
		                       sh->owner != NULL ? sh->owner : "", state_names[sh->state], sh->set_down ? "true" : "false",
		                       sh->home[0], sh->home[1], sh->home[2]);
		g_string_append(out, "    sections: [");
		for (k = 0; k < CRAFT_SHIP_N_SECTIONS; k++)
			g_string_append_printf(out, "%s%u", k > 0 ? ", " : "", sh->n[k]);
		g_string_append_printf(out, "]\n    seed: \"%" G_GUINT64_FORMAT "\"\n    active: %u\n    next-fault: %u\n", v->seed, v->active, v->next);
		number(out, "length", v->length);
		number(out, "done", v->done);
		number(out, "spares", v->spares);
		number(out, "air", v->air);
		number(out, "power", v->power);
		number(out, "heat", v->heat);
		number(out, "water", v->water);
		number(out, "hull", v->hull);
		number(out, "storm", v->storm_left);
		g_string_append(out, "    faults: [");
		for (k = 0; k < v->n_faults; k++)
		{
			gchar buf[G_ASCII_DTOSTR_BUF_SIZE];

			g_string_append_printf(out, "%s%u, %s", k > 0 ? ", " : "", (guint)v->faults[k], g_ascii_dtostr(buf, sizeof(buf), v->at[k]));
		}
		g_string_append_printf(out, "]\n    place: %s\n    landers: %u\n    legs: %u\n    autopilot: %s\n    site: [%d, %d]\n    crew: [",
		                       sh->place == CRAFT_DIMENSION_MOON ? "moon" : "mars", sh->landers, sh->legs, sh->autopilot ? "true" : "false",
		                       sh->site[0], sh->site[1]);
		for (k = 0; k < sh->crew->len; k++)
			g_string_append_printf(out, "%s\"%s\"", k > 0 ? ", " : "", (const gchar *)g_ptr_array_index(sh->crew, k));
		g_string_append(out, "]\n");
		stacks_write(self, out, "kept", sh->kept);
		stacks_write(self, out, "hold", sh->hold);
	}
	g_string_append(out, "descents:\n");
	for (i = 0; i < f->descents->len; i++)
	{
		const Descent *d = g_ptr_array_index(f->descents, i);

		g_string_append_printf(out, "  - name: \"%s\"\n    ship: %u\n    place: %s\n    at: [%d, %d, %d]\n    autopilot: %s\n", d->name, d->ship,
		                       d->place == CRAFT_DIMENSION_MOON ? "moon" : "mars", d->at[0], d->at[1], d->at[2],
		                       d->autopilot ? "true" : "false");
		stacks_write(self, out, "cargo", d->cargo);
	}
	g_mutex_unlock(&f->lock);
	if (!g_file_set_contents(path, out->str, (gssize)out->len, &error))
		g_message("librecraft: cannot save %s: %s", path, error->message);
}

static gdouble
real(
	YamlMapping *m,
	const gchar *key
){
	const gchar *t = yaml_mapping_get_string_member(m, key);

	return (t != NULL) ? g_ascii_strtod(t, NULL) : 0.0;
}

static guint
whole(
	const gchar *t,
	guint        most
){
	guint64 v = 0;

	return (t != NULL && g_ascii_string_to_unsigned(t, 10, 0, most, &v, NULL)) ? (guint)v : 0;
}

/* block coordinates (what is missing stays 0) */
static void
places_read(
	YamlMapping *m,
	const gchar *key,
	gint        *out,
	guint        n
){
	YamlSequence *list = yaml_mapping_get_sequence_member(m, key);
	guint i;

	for (i = 0; list != NULL && i < n && i < yaml_sequence_get_length(list); i++)
	{
		gint64 c = 0;
		const gchar *t = yaml_sequence_get_string_element(list, i);

		if (t != NULL && g_ascii_string_to_signed(t, 10, -2000000, 2000000, &c, NULL))
			out[i] = (gint)c;
	}
}

static void
stacks_read(
	CraftServer *self,
	YamlMapping *m,
	const gchar *key,
	GArray      *into,
	guint        most
){
	YamlSequence *kept = yaml_mapping_get_sequence_member(m, key);
	guint i;

	for (i = 0; kept != NULL && i < yaml_sequence_get_length(kept) && i < most; i++)
	{
		YamlNode *node = yaml_sequence_get_element(kept, i);
		YamlSequence *q = (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE) ? yaml_node_get_sequence(node) : NULL;
		CraftItemStack st = { 0, 0, 0, 0 };
		const CraftItemDef *d;

		if (q == NULL || yaml_sequence_get_length(q) != 4)
			continue;
		st.item = craft_item_registry_lookup(self->items, yaml_sequence_get_string_element(q, 0));
		d = (st.item != CRAFT_ITEM_NONE) ? craft_item_registry_get(self->items, st.item) : NULL;
		st.count = (guint16)MIN(whole(yaml_sequence_get_string_element(q, 1), G_MAXUINT16), d != NULL ? (guint)d->max_stack : 0u);
		st.damage = (guint16)whole(yaml_sequence_get_string_element(q, 2), G_MAXUINT16);
		st.data = (guint32)whole(yaml_sequence_get_string_element(q, 3), G_MAXUINT32);
		if (st.count > 0)
			g_array_append_val(into, st);
	}
}

/* a lander that was on its way down */
static Descent *
descent_read(
	CraftServer *self,
	YamlMapping *m
){
	Descent *d;
	const gchar *name = yaml_mapping_get_string_member(m, "name");

	if (name == NULL)
		return NULL;
	d = g_new0(Descent, 1);
	d->name = g_strdup(name);
	d->ship = whole(yaml_mapping_get_string_member(m, "ship"), G_MAXINT);
	d->place = (g_strcmp0(yaml_mapping_get_string_member(m, "place"), "moon") == 0) ? CRAFT_DIMENSION_MOON : CRAFT_DIMENSION_MARS;
	d->autopilot = g_strcmp0(yaml_mapping_get_string_member(m, "autopilot"), "true") == 0;
	d->cargo = g_array_new(FALSE, FALSE, sizeof(CraftItemStack));
	places_read(m, "at", d->at, 3);
	stacks_read(self, m, "cargo", d->cargo, HOLD);
	/* Fix: CWE-1284 - a place that is not where it says would send its pilot into nothing */
	if (craft_dimension_at(d->at[0], d->at[2]) != d->place)
	{
		descent_free(d);
		return NULL;
	}
	d->at[1] = CLAMP(d->at[1], self->level->min_y + 1, self->level->max_y - 4 * CRAFT_LANDER_DOCK);
	return d;
}

/* one ship from its mapping, NULL when it cannot be flown */
static Ship *
ship_read(
	CraftServer *self,
	YamlMapping *m
){
	Ship *sh = ship_new();
	YamlSequence *n = yaml_mapping_get_sequence_member(m, "sections");
	YamlSequence *faults = yaml_mapping_get_sequence_member(m, "faults");
	YamlSequence *names = yaml_mapping_get_sequence_member(m, "crew");
	const gchar *state = yaml_mapping_get_string_member(m, "state");
	const gchar *seed = yaml_mapping_get_string_member(m, "seed");
	CraftVoyage *v = &sh->v;
	guint i;

	sh->id = whole(yaml_mapping_get_string_member(m, "id"), G_MAXINT);
	sh->owner = g_strdup(yaml_mapping_get_string_member(m, "owner"));
	sh->set_down = g_strcmp0(yaml_mapping_get_string_member(m, "set-down"), "true") == 0;
	for (i = 0; i < G_N_ELEMENTS(state_names); i++)
		if (g_strcmp0(state, state_names[i]) == 0)
			sh->state = (ShipState)i;
	places_read(m, "home", sh->home, 3);
	for (i = 0; n != NULL && i < CRAFT_SHIP_N_SECTIONS && i < yaml_sequence_get_length(n); i++)
		sh->n[i] = whole(yaml_sequence_get_string_element(n, i), 3);
	v->seed = (seed != NULL) ? g_ascii_strtoull(seed, NULL, 10) : 0;
	v->active = whole(yaml_mapping_get_string_member(m, "active"), 255);
	v->next = whole(yaml_mapping_get_string_member(m, "next-fault"), CRAFT_VOYAGE_MAX_FAULTS);
	v->length = real(m, "length");
	v->done = real(m, "done");
	v->spares = real(m, "spares");
	v->air = real(m, "air");
	v->power = real(m, "power");
	v->heat = real(m, "heat");
	v->water = real(m, "water");
	v->hull = real(m, "hull");
	v->storm_left = real(m, "storm");
	for (i = 0; faults != NULL && i < CRAFT_VOYAGE_MAX_FAULTS && i * 2 + 1 < yaml_sequence_get_length(faults); i++)
	{
		const gchar *when = yaml_sequence_get_string_element(faults, i * 2 + 1);

		v->faults[i] = (guint8)whole(yaml_sequence_get_string_element(faults, i * 2), CRAFT_VOYAGE_N_FAULTS - 1);
		v->at[i] = (when != NULL) ? g_ascii_strtod(when, NULL) : 0.0;
		v->n_faults++;
	}
	stacks_read(self, m, "kept", sh->kept, MAX_KEPT);
	stacks_read(self, m, "hold", sh->hold, MAX_HOLD + LANDERS * HOLD);
	if (g_strcmp0(yaml_mapping_get_string_member(m, "place"), "moon") == 0)
		sh->place = CRAFT_DIMENSION_MOON;
	if (yaml_mapping_get_string_member(m, "landers") != NULL)
		sh->landers = whole(yaml_mapping_get_string_member(m, "landers"), 64);
	if (yaml_mapping_get_string_member(m, "legs") != NULL)
		sh->legs = whole(yaml_mapping_get_string_member(m, "legs"), LEGS);
	sh->autopilot = g_strcmp0(yaml_mapping_get_string_member(m, "autopilot"), "true") == 0;
	places_read(m, "site", sh->site, 2);
	for (i = 0; names != NULL && i < yaml_sequence_get_length(names) && i < MAX_CREW; i++)
		if (yaml_sequence_get_string_element(names, i) != NULL)
			g_ptr_array_add(sh->crew, g_strdup(yaml_sequence_get_string_element(names, i)));
	/* Fix: CWE-1284 — a ship of a damaged file must have the sections every
	 * ship has, or there is no engineering to put out a fire in */
	if (sh->id == 0 || sh->n[CRAFT_SHIP_COMMAND] != 1 || sh->n[CRAFT_SHIP_LIVING] < 1 || sh->n[CRAFT_SHIP_ENGINEERING] != 1 ||
	    sh->n[CRAFT_SHIP_ENGINE] != 1 || !craft_voyage_check(v))
	{
		ship_free(sh);
		return NULL;
	}
	return sh;
}

/**
 * craft_ships_load: (skip)
 * @self: the server
 * @error: return location for a #GError
 *
 * Reads ships.yaml; a ship that makes no sense is left out.
 *
 * Returns: %FALSE when the file is there and cannot be read
 */
gboolean
craft_ships_load(
	CraftServer  *self,
	GError      **error
){
	CraftShips *f = self->ships;
	g_autofree gchar *path = g_build_filename(self->world_dir, "ships.yaml", NULL);
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlMapping *top;
	YamlSequence *list;
	guint i;

	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_file(parser, path, &local))
	{
		g_set_error(error, CRAFT_ERROR, CRAFT_ERROR_WORLD, "%s: %s", path, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	top = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING) ? yaml_node_get_mapping(root) : NULL;
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "ships") : NULL;
	g_mutex_lock(&f->lock);
	f->next_id = (top != NULL) ? MAX(whole(yaml_mapping_get_string_member(top, "next"), G_MAXINT), 1u) : 1;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && f->ships->len < MAX_SHIPS; i++)
	{
		YamlNode *node = yaml_sequence_get_element(list, i);
		Ship *sh = (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_MAPPING) ? ship_read(self, yaml_node_get_mapping(node)) : NULL;

		if (sh == NULL)
		{
			g_message("librecraft: ships.yaml: ship %u makes no sense and is left out", i + 1);
			continue;
		}
		f->next_id = MAX(f->next_id, sh->id + 1);
		g_ptr_array_add(f->ships, sh);
	}
	list = (top != NULL) ? yaml_mapping_get_sequence_member(top, "descents") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && i < MAX_SHIPS; i++)
	{
		YamlNode *node = yaml_sequence_get_element(list, i);
		Descent *d = (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_MAPPING) ? descent_read(self, yaml_node_get_mapping(node)) : NULL;

		if (d != NULL)
			g_ptr_array_add(f->descents, d);
	}
	g_mutex_unlock(&f->lock);
	return TRUE;
}

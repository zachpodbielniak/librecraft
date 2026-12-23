/* craft-mobile-grid.c - campers and the motorhome (0.60): the interiors
 * that move with their vehicles, and what is fitted in them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A vehicle whose spec names a `grid:` (data/vehicles.yaml) is a camper:
 * it owns a CraftCamper, an LrgVoxelGrid made from its layout in
 * data/campers.yaml plus its systems (a battery, a fresh water tank, a
 * generator burning the vehicle's own fuel, a heater/AC). The grid's pose
 * follows the vehicle every tick: its floor's centre is the vehicle's base
 * and it turns with the heading (the grid's -Z is the vehicle's front).
 *
 * Players walk around inside on their own clients, which carry them along
 * as the camper moves (src/client/craft-client-rv.c); the server sees
 * them move like anyone on foot. What they do to the interior arrives as
 * RV_DIG, RV_PLACE and RV_USE, with the vehicle's entity id and a cell in
 * its grid, and is checked here: the vehicle is in the player's region,
 * the cell within reach, the camper's owner (or an operator) for anything
 * that changes it or reaches into its cargo.
 *
 * Fittings (craft_camper_fixture_of()):
 *  - a bed is a spawn point that travels with the camper, and sleeps at
 *    night;
 *  - a cabinet or the fridge opens the camper's cargo;
 *  - the stove cooks what the player holds (a furnace recipe whose result
 *    is food), on 25 Wh of the battery;
 *  - the sink fills an empty bottle, or gives a drink, from the tank;
 *  - the workbench is a crafting table;
 *  - the panel tells the battery, the water, the fuel and the systems;
 *    sneaking at it starts or stops the generator (the generator itself
 *    does that too);
 *  - the heater/AC switches the climate: anyone inside is sheltered and
 *    kept at 20 °C (craft-needs.c) while it runs on the battery;
 *  - a door opens and shuts with the cell above or below it;
 *  - a seat (the motorhome's cab) gets the player in to drive or ride;
 *  - anything else (the walls, the floor) uses the vehicle itself, as
 *    clicking its outside did before 0.60: hitch it, fuel it, its cargo.
 *
 * Systems, every tick (craft_mobile_grid_tick(), the vehicle's region):
 * the generator puts 1500 W into the battery and burns its fuel; being
 * towed or driven charges 300 W; the climate draws 800 W and stops when
 * the battery is flat; rain on a camper standing still fills the tank.
 *
 * Saves: the grid (its blocks and states, base64) and the systems go into
 * vehicles.yaml with the vehicle (world format 32).
 */

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#define REACH              (6.0)      /* blocks from the eye to a cell's centre */
#define GENERATOR_W        (1500.0)
#define CHARGE_W           (300.0)    /* an alternator while towed or driven */
#define CLIMATE_W          (800.0)
#define STOVE_WH           (25.0)
#define SINK_MB            (250.0)    /* a bottle or a drink */
#define RAIN_MB_PER_SECOND (15.0)
#define COMFORT_C          (20.0)

/* ── helpers ─────────────────────────────────────────────────────────── */

static void
say(
	CraftSession *s,
	const gchar  *text
){
	craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", text));
}

static void
sayf(
	CraftSession *s,
	const gchar  *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
sayf(
	CraftSession *s,
	const gchar  *format,
	...
){
	va_list args;
	g_autofree gchar *text = NULL;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	say(s, text);
}

/* the camper @id in @region, or NULL */
static CraftVehicle *
camper_in(
	CraftTickRegion *region,
	guint            id
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);

		if (CRAFT_IS_VEHICLE(e) && craft_entity_get_id(e) == id && !craft_entity_is_removed(e) &&
		    craft_vehicle_get_camper(CRAFT_VEHICLE(e)) != NULL)
			return CRAFT_VEHICLE(e);
	}
	return NULL;
}

/* pose: puts a camper's grid where its vehicle is now */
static void
pose(
	CraftVehicle *v
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	CraftVehicleState st;

	craft_vehicle_get_state(v, &st);
	/* the grid's -Z is the front, as the vehicle's heading (forward is -sin, -cos) */
	lrg_voxel_grid_set_pose(c->grid, st.pos[0], st.pos[1] + craft_vehicle_get_spec(v)->grid_y, st.pos[2],
	                        st.yaw * G_PI / 180.0);
}

/* cell_world: the world centre of a grid cell (the camper posed now) */
static void
cell_world(
	CraftCamper *c,
	gint         x,
	gint         y,
	gint         z,
	gdouble     *out
){
	gdouble l[3] = { x + 0.5, y + 0.5, z + 0.5 };

	lrg_voxel_grid_to_world(c->grid, l, out);
}

/* within_reach: the cell is a block the player can touch from where they stand */
static gboolean
within_reach(
	CraftSession *s,
	CraftCamper  *c,
	gint          x,
	gint          y,
	gint          z
){
	gdouble w[3];
	gdouble d[3];

	if (!lrg_voxel_grid_contains(c->grid, x, y, z))
		return FALSE;
	cell_world(c, x, y, z, w);
	d[0] = w[0] - s->pos[0];
	d[1] = w[1] - (s->pos[1] + 1.62);
	d[2] = w[2] - s->pos[2];
	return d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= REACH * REACH;
}

#define MAX_TRUSTED (16)

/* trusted: the owner, an operator, or a player the owner trusts (0.62) */
static gboolean
trusted(
	CraftSession *s,
	CraftCamper  *c
){
	guint i;

	if (c->owner == NULL || s->op || g_strcmp0(c->owner, s->name) == 0)
		return TRUE;
	for (i = 0; c->trusted != NULL && i < c->trusted->len; i++)
		if (g_strcmp0(g_ptr_array_index(c->trusted, i), s->name) == 0)
			return TRUE;
	return FALSE;
}

/* owner_may: only the camper's owner, the players they trust (0.62) or an
 * operator change it or reach into it */
static gboolean
owner_may(
	CraftSession *s,
	CraftCamper  *c
){
	if (trusted(s, c))
		return TRUE;
	sayf(s, "This camper is %s's.", c->owner);
	return FALSE;
}

/* lock_lets: a locked camper (0.62) keeps its door, beds, seats and fittings
 * to the owner and the trusted */
static gboolean
lock_lets(
	CraftSession *s,
	CraftCamper  *c
){
	if (!c->locked || trusted(s, c))
		return TRUE;
	sayf(s, "%s's camper is locked.", c->owner);
	return FALSE;
}

static gboolean
is_night(
	CraftServer *self
){
	guint64 t = craft_server_get_level_time(self) % 24000;

	return t >= 13000 && t < 23000;
}

/* ── lifetime ────────────────────────────────────────────────────────── */

/**
 * craft_camper_free: (skip)
 * @camper: (nullable): a camper's state
 */
void
craft_camper_free(
	CraftCamper *camper
){
	if (camper == NULL)
		return;
	g_clear_object(&camper->grid);
	g_free(camper->owner);
	g_clear_pointer(&camper->trusted, g_ptr_array_unref);
	g_free(camper);
}

/**
 * craft_camper_copy: (skip)
 * @camper: a camper's state
 *
 * Returns: (transfer full): a deep copy (its own grid), for parking and saving
 */
CraftCamper *
craft_camper_copy(
	CraftCamper *camper
){
	CraftCamper *c;
	g_autoptr(GBytes) bytes = NULL;
	LrgVoxelWorld *w;

	g_return_val_if_fail(camper != NULL, NULL);
	c = g_new0(CraftCamper, 1);
	*c = *camper;
	c->owner = g_strdup(camper->owner);
	c->trusted = g_ptr_array_new_with_free_func(g_free);
	{
		guint i;

		for (i = 0; camper->trusted != NULL && i < camper->trusted->len; i++)
			g_ptr_array_add(c->trusted, g_strdup(g_ptr_array_index(camper->trusted, i)));
	}
	bytes = lrg_voxel_grid_to_bytes(camper->grid);
	w = lrg_voxel_grid_get_world(camper->grid);
	c->grid = lrg_voxel_grid_new_from_bytes(lrg_voxel_world_get_registry(w), bytes,
	                                        lrg_voxel_grid_get_voxel_size(camper->grid), NULL);
	if (c->grid == NULL)
	{
		/* cannot happen (our own bytes): keep the original's shape at least */
		c->grid = g_object_ref(camper->grid);
	}
	{
		gdouble p[3];

		lrg_voxel_grid_get_pivot(camper->grid, p);
		lrg_voxel_grid_set_pivot(c->grid, p[0], p[1], p[2]);
	}
	return c;
}

/**
 * craft_mobile_grid_attach: (skip)
 * @self: the server
 * @v: a vehicle just made
 * @owner: (nullable): who set it down
 *
 * Gives a camper its interior from its layout, a battery half charged and
 * a quarter of a tank of water; does nothing for other vehicles.
 */
void
craft_mobile_grid_attach(
	CraftServer  *self,
	CraftVehicle *v,
	const gchar  *owner
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c;
	LrgVoxelGrid *grid;

	if (spec->grid == NULL || self->camper_table == NULL)
		return;
	grid = craft_camper_table_build(self->camper_table, spec->grid);
	if (grid == NULL)
		return;
	c = g_new0(CraftCamper, 1);
	c->grid = grid;
	c->battery = spec->battery * 0.5;
	c->water = spec->water * 0.25;
	c->owner = g_strdup(owner);
	c->trusted = g_ptr_array_new_with_free_func(g_free);
	craft_vehicle_set_camper(v, c);
	pose(v);
}

/**
 * craft_mobile_grid_describe: (skip)
 * @v: a camper
 * @extra: what its ENTITY_ADD / ENTITY_DATA says of it
 *
 * The grid's bytes (the client builds its own copy), and the systems:
 * `camper` is (battery Wh, water mB, generator, climate).
 */
void
craft_mobile_grid_describe(
	CraftVehicle    *v,
	GVariantBuilder *extra
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	g_autoptr(GBytes) bytes = NULL;

	if (c == NULL)
		return;
	bytes = lrg_voxel_grid_to_bytes(c->grid);
	g_variant_builder_add(extra, "{sv}", "grid",
	                      g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, bytes, TRUE));
	g_variant_builder_add(extra, "{sv}", "camper",
	                      g_variant_new("(ddbb)", c->battery, c->water, c->generator, c->climate));
	c->told_serial = lrg_voxel_grid_get_serial(c->grid);
	c->told_battery = c->battery;
}

/* ── systems ─────────────────────────────────────────────────────────── */

/**
 * craft_mobile_grid_tick: (skip)
 * @v: a camper
 * @ctx: its region's tick
 *
 * Its pose, battery, generator, climate and rain water; clients are told
 * (ENTITY_DATA) when the interior changed or the battery moved a quarter
 * of a percent.
 */
void
craft_mobile_grid_tick(
	CraftVehicle    *v,
	CraftEntityTick *ctx
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble dt = craft_entity_tick_get_dt(ctx);
	gdouble hours = dt / 3600.0;
	CraftVehicleState st;
	gboolean moving;

	if (c == NULL)
		return;
	craft_vehicle_get_state(v, &st);
	moving = fabs(st.speed) > 0.2;

	/* 1. the generator: power for the fuel it burns */
	if (c->generator)
	{
		if (spec->generator <= 0.0 || craft_vehicle_get_fuel(v) <= 0.0)
			c->generator = FALSE;
		else
		{
			craft_vehicle_add_fuel(v, -spec->generator * dt);
			c->battery += GENERATOR_W * hours;
		}
	}
	/* 2. an alternator: the tug's while towed, its own engine while driven */
	if ((craft_vehicle_get_towed_by(v) != 0 && moving) || craft_vehicle_get_rider(v, 0) != 0)
		c->battery += CHARGE_W * hours;
	/* 3. the climate draws until the battery is flat */
	if (c->climate)
	{
		c->battery -= CLIMATE_W * hours;
		if (c->battery <= 0.0)
			c->climate = FALSE;
	}
	c->battery = CLAMP(c->battery, 0.0, spec->battery);
	/* 4. rain on a camper standing still runs into its tank */
	if (!moving && c->water < spec->water && ctx->server != NULL && ctx->region != NULL &&
	    ctx->region->ticks % 20 == 0)
	{
		CraftWeather w;

		craft_server_weather_at(ctx->server, (gint)floor(st.pos[0]), (gint)floor(st.pos[2]), &w);
		if (w.kind == CRAFT_WEATHER_RAIN || w.kind == CRAFT_WEATHER_STORM)
			c->water = MIN((gdouble)spec->water, c->water + RAIN_MB_PER_SECOND * dt * 20.0);
	}

	/* 5. the grid follows; clients hear of what changed */
	pose(v);
	if (lrg_voxel_grid_get_serial(c->grid) != c->told_serial ||
	    fabs(c->battery - c->told_battery) >= MAX(spec->battery * 0.0025, 1.0))
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
}

/**
 * craft_mobile_grid_aboard: (skip)
 * @region: a region
 * @feet: a player's feet
 *
 * Returns: (transfer none) (nullable): the camper whose interior they are in
 */
CraftVehicle *
craft_mobile_grid_aboard(
	CraftTickRegion *region,
	const gdouble   *feet
){
	guint i;

	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftCamper *c;
		gdouble l[3];
		guint sx;
		guint sy;
		guint sz;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e))
			continue;
		c = craft_vehicle_get_camper(CRAFT_VEHICLE(e));
		if (c == NULL)
			continue;
		/* inside its walls: above the floor, under the roof, between the walls */
		lrg_voxel_grid_to_local(c->grid, feet, l);
		lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
		if (l[0] > 0.5 && l[0] < sx - 0.5 && l[2] > 0.5 && l[2] < sz - 0.5 && l[1] >= 1.5 && l[1] < sy - 1.0)
			return CRAFT_VEHICLE(e);
	}
	return NULL;
}

/**
 * craft_mobile_grid_comfort: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 * @out_sheltered: (out): whether they are inside a camper (out of the rain)
 *
 * Returns: whether its climate keeps them at a comfortable temperature
 */
gboolean
craft_mobile_grid_comfort(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gboolean        *out_sheltered
){
	CraftVehicle *v = craft_mobile_grid_aboard(region, s->pos);
	CraftCamper *c = (v != NULL) ? craft_vehicle_get_camper(v) : NULL;

	(void)self;
	*out_sheltered = (c != NULL);
	return c != NULL && c->climate;
}

/* ── the bed: a spawn point that travels ────────────────────────────── */

/**
 * craft_mobile_grid_respawn: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player respawning whose spawn is a camper's bed
 * @out: (out caller-allocates): where to put them
 *
 * Returns: whether the camper is here and its bed still there
 */
gboolean
craft_mobile_grid_respawn(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	gdouble         *out
){
	guint i;
	guint16 bed;

	if (s->spawn_vehicle == 0)
		return FALSE;
	bed = lrg_voxel_block_registry_lookup(self->registry, "camper_bed");
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		CraftCamper *c;
		gdouble l[3];

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) ||
		    craft_vehicle_get_uid(CRAFT_VEHICLE(e)) != s->spawn_vehicle)
			continue;
		c = craft_vehicle_get_camper(CRAFT_VEHICLE(e));
		if (c == NULL || lrg_voxel_grid_get_voxel(c->grid, s->spawn_cell[0], s->spawn_cell[1], s->spawn_cell[2], NULL) != bed)
			return FALSE;
		pose(CRAFT_VEHICLE(e));
		/* on the bed (it is 9/16 high) */
		l[0] = s->spawn_cell[0] + 0.5;
		l[1] = s->spawn_cell[1] + 0.6;
		l[2] = s->spawn_cell[2] + 0.5;
		lrg_voxel_grid_to_world(c->grid, l, out);
		return TRUE;
	}
	return FALSE;
}

/* ── using the fittings ──────────────────────────────────────────────── */

/* use_bed: the spawn travels with the camper; sleep at night */
static void
use_bed(
	CraftServer  *self,
	CraftSession *s,
	CraftVehicle *v,
	gint          x,
	gint          y,
	gint          z
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	gdouble l[3] = { x + 0.5, y + 0.6, z + 0.5 };

	s->has_spawn = TRUE;
	lrg_voxel_grid_to_world(c->grid, l, s->spawn);
	s->spawn_vehicle = craft_vehicle_get_uid(v);
	s->spawn_cell[0] = x;
	s->spawn_cell[1] = y;
	s->spawn_cell[2] = z;
	if (is_night(self))
	{
		s->sleeping = TRUE;
		say(s, "You lie down in the camper. Your spawn point goes where it goes.");
	}
	else
		say(s, "Spawn point set: it travels with the camper. You can only sleep at night.");
}

/* use_stove: cooks one of what is held, on the battery */
static void
use_stove(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftCamper     *c
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftSmeltingRecipe *r;
	const CraftItemDef *out;
	CraftItemStack left;
	CraftItemStack food;

	if (held == NULL || craft_item_stack_is_empty(held))
	{
		say(s, "Hold something to cook on the stove.");
		return;
	}
	r = craft_smelting_table_lookup(self->smelting, held->item);
	out = (r != NULL) ? craft_item_registry_get(self->items, r->result) : NULL;
	if (out == NULL || out->kind != CRAFT_ITEM_KIND_FOOD)
	{
		say(s, "That does not cook.");
		return;
	}
	if (c->battery < STOVE_WH)
	{
		say(s, "The battery is too low to light the stove.");
		return;
	}
	c->battery -= STOVE_WH;
	left = *held;
	left.count--;
	craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
	food.item = r->result;
	food.count = MAX(r->count, 1);
	food.damage = 0;
	food.data = 0;
	if (craft_inventory_add(s->inventory, &food) > 0)
		craft_region_spawn_item(self, region, s->pos, &food, NULL);
	s->inv_dirty = TRUE;
	craft_region_sound(self, region, "stove_sizzle", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	sayf(s, "Cooked: %s.", out->name);
}

/* use_sink: a bottle filled, or a drink, from the tank */
static void
use_sink(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftCamper     *c
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held))
	                          ? craft_item_registry_get(self->items, held->item) : NULL;

	if (c->water < SINK_MB)
	{
		say(s, "The water tank is empty.");
		return;
	}
	if (def != NULL && g_strcmp0(def->name, "empty_bottle") == 0)
	{
		CraftItemStack left = *held;
		CraftItemStack full = { craft_item_registry_lookup(self->items, "water_bottle"), 1, 0, 0 };

		left.count--;
		craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
		if (full.item != CRAFT_ITEM_NONE && craft_inventory_add(s->inventory, &full) > 0)
			craft_region_spawn_item(self, region, s->pos, &full, NULL);
		s->inv_dirty = TRUE;
		c->water -= SINK_MB;
		craft_region_sound(self, region, "water_tap", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
		say(s, "You fill a bottle at the sink.");
		return;
	}
	/* a drink from the tap: the tank's water is clean */
	c->water -= SINK_MB;
	s->thirst = MIN(20.0, s->thirst + 6.0);
	s->health_dirty = TRUE;
	craft_region_sound(self, region, "water_tap", s->pos[0], s->pos[1] + 1.0, s->pos[2]);
	say(s, "You drink from the tap.");
}

/* use_panel: the camper's numbers; sneaking starts or stops the generator */
static void
use_panel(
	CraftSession *s,
	CraftVehicle *v,
	gboolean      sneak
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);

	if (sneak && spec->generator > 0.0)
	{
		if (!c->generator && craft_vehicle_get_fuel(v) <= 0.0)
		{
			say(s, "The generator has no fuel: fill the camper's tank.");
			return;
		}
		c->generator = !c->generator;
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
		say(s, c->generator ? "The generator starts." : "The generator stops.");
		return;
	}
	sayf(s, "%s: battery %.0f%% (%.0f of %.0f Wh), water %.0f of %.0f L%s%s",
	     spec->label, spec->battery > 0.0 ? c->battery / spec->battery * 100.0 : 0.0, c->battery, spec->battery,
	     c->water / 1000.0, spec->water / 1000.0,
	     (spec->generator > 0.0) ? (c->generator ? ", generator running" : ", generator off") : ", no generator",
	     spec->climate ? (c->climate ? ", heater/AC on" : ", heater/AC off") : "");
	if (spec->tank > 0)
		sayf(s, "Fuel: %.1f of %.0f L%s", craft_vehicle_get_fuel(v) / 1000.0, spec->tank / 1000.0,
		     spec->generator > 0.0 ? " (sneak and use the panel to start or stop the generator)" : "");
}

/* use_door: opens or shuts a door and the door cell above or below it;
 * TRUE when it opened */
static gboolean
use_door(
	CraftServer *self,
	CraftCamper *c,
	gint         x,
	gint         y,
	gint         z
){
	guint16 shut = lrg_voxel_block_registry_lookup(self->registry, "camper_door");
	guint16 open = lrg_voxel_block_registry_lookup(self->registry, "camper_door_open");
	guint16 state;
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, &state);
	guint16 to = (id == shut) ? open : shut;
	gint dy;

	lrg_voxel_grid_set_voxel(c->grid, x, y, z, to, state);
	for (dy = -1; dy <= 1; dy += 2)
	{
		guint16 st2;
		guint16 other = lrg_voxel_grid_get_voxel(c->grid, x, y + dy, z, &st2);

		if (other == shut || other == open)
			lrg_voxel_grid_set_voxel(c->grid, x, y + dy, z, to, st2);
	}
	return to == open;
}

static void
handle_use(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             x,
	gint             y,
	gint             z,
	gboolean         sneak
){
	const CraftVehicleSpec *spec = craft_vehicle_get_spec(v);
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL);
	CraftCamperFixture f = craft_camper_fixture_of(self->registry, id);
	guint sx;

	/* 0.62: a locked camper (its fittings, its door, and its walls: no one
	 * tows it off) is the owner's and the trusted's */
	if (!lock_lets(s, c))
		return;
	switch (f)
	{
	case CRAFT_CAMPER_FIXTURE_BED:
		use_bed(self, s, v, x, y, z);
		break;
	case CRAFT_CAMPER_FIXTURE_STORAGE:
		if (owner_may(s, c))
			craft_vehicles_open_cargo(self, region, s, v);
		break;
	case CRAFT_CAMPER_FIXTURE_STOVE:
		use_stove(self, region, s, c);
		break;
	case CRAFT_CAMPER_FIXTURE_SINK:
		use_sink(self, region, s, c);
		break;
	case CRAFT_CAMPER_FIXTURE_WORKBENCH:
		/* a crafting table: the 3 x 3 grid */
		craft_player_return_grid(self, region, s);
		s->grid_size = 3;
		s->inv_dirty = TRUE;
		break;
	case CRAFT_CAMPER_FIXTURE_PANEL:
		if (!sneak || owner_may(s, c))
			use_panel(s, v, sneak);
		break;
	case CRAFT_CAMPER_FIXTURE_GENERATOR:
		if (owner_may(s, c))
			use_panel(s, v, TRUE);
		break;
	case CRAFT_CAMPER_FIXTURE_CLIMATE:
		if (!spec->climate || !owner_may(s, c))
			break;
		if (!c->climate && c->battery <= 0.0)
		{
			say(s, "The battery is flat: start the generator or tow the camper to charge it.");
			break;
		}
		c->climate = !c->climate;
		say(s, c->climate ? "The heater/AC hums: inside it stays at 20 °C." : "The heater/AC is off.");
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
		break;
	case CRAFT_CAMPER_FIXTURE_DOOR:
		/* 0.66: heard by everyone near (the player stands at the door) */
		craft_region_sound(self, region, use_door(self, c, x, y, z) ? "door_open" : "door_close",
		                   s->pos[0], s->pos[1] + 1.0, s->pos[2]);
		break;
	case CRAFT_CAMPER_FIXTURE_SEAT:
		if (spec->seats == 0)
			break;
		lrg_voxel_grid_get_size(c->grid, &sx, NULL, NULL);
		/* the left seat drives, the right one rides */
		craft_vehicles_mount(self, region, s, v, ((guint)x < sx / 2 || spec->seats < 2) ? 0 : 1);
		break;
	case CRAFT_CAMPER_FIXTURE_NONE:
	default:
		/* its walls: the vehicle itself (hitch, fuel, repair, cargo) */
		/* Fix: CWE-639 / CWE-862 — sneaking at a wall opens the vehicle's cargo
		 * box and, with a jerry can, draws its fuel out: that went round the
		 * owner check the cabinets and the panel make, so a stranger could
		 * empty a camper from outside. Sneaking is the owner's (or an
		 * operator's); hitching, pouring fuel in and getting in stay open */
		if (sneak && !owner_may(s, c))
			break;
		craft_vehicles_interact(self, region, s, craft_entity_get_id(CRAFT_ENTITY(v)), sneak);
		break;
	}
}

static void
handle_dig(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             x,
	gint             y,
	gint             z
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	guint16 state;
	guint16 id = lrg_voxel_grid_get_voxel(c->grid, x, y, z, &state);
	guint16 shut = lrg_voxel_block_registry_lookup(self->registry, "camper_door");
	guint16 open = lrg_voxel_block_registry_lookup(self->registry, "camper_door_open");
	guint16 item;

	if (id == LRG_VOXEL_AIR)
		return;
	if (craft_camper_is_shell(self->registry, id))
	{
		say(s, "That is part of the camper.");
		return;
	}
	if (!owner_may(s, c))
		return;
	lrg_voxel_grid_set_voxel(c->grid, x, y, z, LRG_VOXEL_AIR, 0);
	/* a door comes out whole (both of its cells, one door) */
	if (id == shut || id == open)
	{
		gint dy;

		for (dy = -1; dy <= 1; dy += 2)
		{
			guint16 other = lrg_voxel_grid_get_voxel(c->grid, x, y + dy, z, NULL);

			if (other == shut || other == open)
				lrg_voxel_grid_set_voxel(c->grid, x, y + dy, z, LRG_VOXEL_AIR, 0);
		}
		id = shut;
	}
	if (s->mode != CRAFT_GAME_MODE_SURVIVAL)
		return;
	item = craft_item_registry_for_block(self->items, id);
	if (item != CRAFT_ITEM_NONE)
	{
		CraftItemStack st = { item, 1, 0, 0 };

		if (craft_inventory_add(s->inventory, &st) > 0)
			craft_region_spawn_item(self, region, s->pos, &st, NULL);
		s->inv_dirty = TRUE;
	}
}

static void
handle_place(
	CraftServer     *self,
	CraftSession    *s,
	CraftVehicle    *v,
	gint             x,
	gint             y,
	gint             z,
	guint16          block
){
	CraftCamper *c = craft_vehicle_get_camper(v);
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	const CraftItemDef *def = (held != NULL && !craft_item_stack_is_empty(held))
	                          ? craft_item_registry_get(self->items, held->item) : NULL;
	CraftVehicleState st;
	guint16 state;

	/* what is held, a block, into an empty cell of the interior */
	if (def == NULL || def->kind != CRAFT_ITEM_KIND_BLOCK || def->block != block || block == LRG_VOXEL_AIR)
		return;
	if (lrg_voxel_grid_get_voxel(c->grid, x, y, z, NULL) != LRG_VOXEL_AIR || !owner_may(s, c))
		return;
	/* Fix: CWE-20 — only the room: above the floor, under the roof, inside the
	 * walls (not under the chassis, nor in the air beside the hull) */
	{
		guint sx;
		guint sy;
		guint sz;

		lrg_voxel_grid_get_size(c->grid, &sx, &sy, &sz);
		if (y < 2 || y > (gint)sy - 2 || x < 1 || x > (gint)sx - 2 || z < 1 || z > (gint)sz - 2)
			return;
	}
	/* the player's heading in the camper decides what a facing block faces */
	craft_vehicle_get_state(v, &st);
	state = craft_blocks_placed_state(self->registry, block, s->yaw - st.yaw);
	lrg_voxel_grid_set_voxel(c->grid, x, y, z, block, state);
	if (s->mode == CRAFT_GAME_MODE_SURVIVAL)
	{
		CraftItemStack left = *held;

		left.count--;
		craft_inventory_set(s->inventory, s->selected, left.count > 0 ? &left : NULL);
		s->inv_dirty = TRUE;
	}
}

/**
 * craft_mobile_grid_handle: (skip)
 * @self: the server
 * @region: the player's region
 * @s: the player
 * @type: the packet's type
 * @body: its body
 *
 * RV_DIG, RV_PLACE and RV_USE: what a player does inside a camper.
 *
 * Returns: whether @type was one of them (handled, or refused quietly)
 */
gboolean
craft_mobile_grid_handle(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s,
	CraftPacketType  type,
	GVariant        *body
){
	guint id;
	gint x;
	gint y;
	gint z;
	guint16 block = 0;
	gboolean sneak = FALSE;
	CraftVehicle *v;
	CraftCamper *c;

	if (type != CRAFT_PACKET_RV_DIG && type != CRAFT_PACKET_RV_PLACE && type != CRAFT_PACKET_RV_USE)
		return FALSE;
	if (type == CRAFT_PACKET_RV_DIG)
		g_variant_get(body, "(uiii)", &id, &x, &y, &z);
	else if (type == CRAFT_PACKET_RV_PLACE)
		g_variant_get(body, "(uiiiq)", &id, &x, &y, &z, &block);
	else
		g_variant_get(body, "(uiiib)", &id, &x, &y, &z, &sneak);
	/* Fix: CWE-20 / CWE-639 — a client names any entity and any cell: the
	 * camper must be in this region, the cell inside its grid and within
	 * reach of where the server has the player, and the player alive and
	 * not a spectator */
	if (s->dead || s->mode == CRAFT_GAME_MODE_SPECTATOR)
		return TRUE;
	v = camper_in(region, id);
	if (v == NULL)
		return TRUE;
	c = craft_vehicle_get_camper(v);
	pose(v);
	if (!within_reach(s, c, x, y, z))
		return TRUE;
	if (type == CRAFT_PACKET_RV_DIG)
		handle_dig(self, region, s, v, x, y, z);
	else if (type == CRAFT_PACKET_RV_PLACE)
		handle_place(self, s, v, x, y, z, block);
	else
		handle_use(self, region, s, v, x, y, z, sneak);
	if (lrg_voxel_grid_get_serial(c->grid) != c->told_serial)
		craft_entity_mark_data_changed(CRAFT_ENTITY(v));
	return TRUE;
}

/* ── saving (vehicles.yaml, world format 32) ─────────────────────────── */

/**
 * craft_mobile_grid_save: (skip)
 * @camper: a camper's state
 * @text: a vehicles.yaml record being written
 *
 * Appends its interior and systems.
 */
void
craft_mobile_grid_save(
	CraftCamper *camper,
	GString     *text
){
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *b64 = NULL;
	gsize n;
	const guint8 *raw;

	if (camper == NULL)
		return;
	bytes = lrg_voxel_grid_to_bytes(camper->grid);
	raw = g_bytes_get_data(bytes, &n);
	b64 = g_base64_encode(raw, n);
	g_string_append_printf(text, "    grid: \"%s\"\n    battery: %.1f\n    water: %.0f\n", b64, camper->battery,
	                       camper->water);
	if (camper->generator)
		g_string_append(text, "    generator: true\n");
	if (camper->climate)
		g_string_append(text, "    climate: true\n");
	if (camper->owner != NULL && craft_claim_name_is_valid(camper->owner))
		g_string_append_printf(text, "    owner: \"%s\"\n", camper->owner);
	/* 0.62 (world format 33): the lock and the trusted */
	if (camper->locked)
		g_string_append(text, "    locked: true\n");
	if (camper->trusted != NULL && camper->trusted->len > 0)
	{
		guint i;

		g_string_append(text, "    trusted: [");
		for (i = 0; i < camper->trusted->len; i++)
			g_string_append_printf(text, "%s\"%s\"", i ? ", " : "", (const gchar *)g_ptr_array_index(camper->trusted, i));
		g_string_append(text, "]\n");
	}
}

/**
 * craft_mobile_grid_load: (skip)
 * @self: the server
 * @camper: a camper's state, fresh from its layout
 * @spec: its vehicle
 * @m: its vehicles.yaml record
 *
 * Takes the saved interior and systems when they are sound (a grid that is
 * not a grid, or of another size than the layout's, keeps the layout).
 */
void
craft_mobile_grid_load(
	CraftServer            *self,
	CraftCamper            *camper,
	const CraftVehicleSpec *spec,
	YamlMapping            *m
){
	const gchar *b64;
	const gchar *owner;

	if (camper == NULL || m == NULL)
		return;
	b64 = yaml_mapping_has_member(m, "grid") ? yaml_mapping_get_string_member(m, "grid") : NULL;
	if (b64 != NULL && strlen(b64) < 4 * 1024 * 1024)
	{
		gsize n = 0;
		g_autofree guchar *raw = g_base64_decode(b64, &n);
		g_autoptr(GBytes) bytes = g_bytes_new(raw, n);
		g_autoptr(GError) error = NULL;
		g_autoptr(LrgVoxelGrid) grid = lrg_voxel_grid_new_from_bytes(self->registry, bytes, 1.0f, &error);
		guint a[3];
		guint b[3];

		/* Fix: CWE-20 — a hand-edited or corrupt grid is refused, and one of
		 * another size than the layout's (a camper is its layout's shape:
		 * collision, seats and the hitch rely on it) is too */
		if (grid != NULL)
		{
			lrg_voxel_grid_get_size(grid, &a[0], &a[1], &a[2]);
			lrg_voxel_grid_get_size(camper->grid, &b[0], &b[1], &b[2]);
		}
		if (grid != NULL && a[0] == b[0] && a[1] == b[1] && a[2] == b[2])
		{
			g_object_unref(camper->grid);
			camper->grid = g_steal_pointer(&grid);
		}
		else
			g_warning("vehicles.yaml: a %s's interior is unreadable (%s): it is as it came", spec->name,
			          error != NULL ? error->message : "another size");
	}
	if (yaml_mapping_has_member(m, "battery"))
		camper->battery = CLAMP(yaml_mapping_get_double_member(m, "battery"), 0.0, spec->battery);
	if (yaml_mapping_has_member(m, "water"))
		camper->water = CLAMP(yaml_mapping_get_double_member(m, "water"), 0.0, (gdouble)spec->water);
	camper->generator = spec->generator > 0.0 && yaml_mapping_has_member(m, "generator") &&
	                    yaml_mapping_get_boolean_member(m, "generator");
	camper->climate = spec->climate && yaml_mapping_has_member(m, "climate") &&
	                  yaml_mapping_get_boolean_member(m, "climate");
	owner = yaml_mapping_has_member(m, "owner") ? yaml_mapping_get_string_member(m, "owner") : NULL;
	if (owner != NULL && craft_claim_name_is_valid(owner))
	{
		g_free(camper->owner);
		camper->owner = g_strdup(owner);
	}
	camper->locked = yaml_mapping_has_member(m, "locked") && yaml_mapping_get_boolean_member(m, "locked");
	{
		YamlSequence *tr = yaml_mapping_has_member(m, "trusted") ? yaml_mapping_get_sequence_member(m, "trusted") : NULL;
		guint i;

		if (camper->trusted == NULL)
			camper->trusted = g_ptr_array_new_with_free_func(g_free);
		/* Fix: CWE-20 — only names a player could have, and no more than the cap */
		for (i = 0; tr != NULL && i < yaml_sequence_get_length(tr) && camper->trusted->len < MAX_TRUSTED; i++)
		{
			const gchar *n = yaml_sequence_get_string_element(tr, i);

			if (n != NULL && craft_claim_name_is_valid(n))
				g_ptr_array_add(camper->trusted, g_strdup(n));
		}
	}
	/* NaN never gets past CLAMP as a number: zero it */
	if (!isfinite(camper->battery))
		camper->battery = 0.0;
	if (!isfinite(camper->water))
		camper->water = 0.0;
}

/**
 * craft_mobile_grid_may_touch: (skip)
 * @v: a vehicle
 * @s: a player
 *
 * Returns: whether the player may use or break it as a vehicle (anything
 *   but a locked camper of someone who does not trust them)
 */
gboolean
craft_mobile_grid_may_touch(
	CraftVehicle *v,
	CraftSession *s
){
	CraftCamper *c = craft_vehicle_get_camper(v);

	return c == NULL || !c->locked || trusted(s, c);
}

/* the camper the player stands in, or the nearest within eight blocks */
static CraftVehicle *
camper_near(
	CraftSession *s
){
	CraftTickRegion *region = s->region;
	CraftVehicle *best;
	gdouble best_d = 8.0 * 8.0;
	guint i;

	if (region == NULL)
		return NULL;
	best = craft_mobile_grid_aboard(region, s->pos);
	if (best != NULL)
		return best;
	for (i = 0; i < region->entities->len; i++)
	{
		CraftEntity *e = g_ptr_array_index(region->entities, i);
		gdouble p[3];
		gdouble d;

		if (!CRAFT_IS_VEHICLE(e) || craft_entity_is_removed(e) || craft_vehicle_get_camper(CRAFT_VEHICLE(e)) == NULL)
			continue;
		craft_entity_get_position(e, p);
		d = (p[0] - s->pos[0]) * (p[0] - s->pos[0]) + (p[2] - s->pos[2]) * (p[2] - s->pos[2]);
		if (d < best_d)
		{
			best_d = d;
			best = CRAFT_VEHICLE(e);
		}
	}
	return best;
}

/**
 * craft_mobile_grid_command: (skip)
 * @self: the server
 * @from: the player
 * @argc: the arguments after /camper
 * @argv: (array length=argc): them
 *
 * /camper: who owns the camper you stand in (or the nearest), whether it is
 * locked, who is trusted; lock, unlock, trust NAME, untrust NAME (the owner).
 *
 * Returns: (transfer full): the reply
 */
gchar *
craft_mobile_grid_command(
	CraftServer   *self,
	CraftSession  *from,
	gint           argc,
	gchar        **argv
){
	CraftVehicle *v = camper_near(from);
	CraftCamper *c = (v != NULL) ? craft_vehicle_get_camper(v) : NULL;
	const CraftVehicleSpec *spec;
	guint i;

	(void)self;
	if (c == NULL)
		return g_strdup("camper: stand in one, or within eight blocks of one");
	spec = craft_vehicle_get_spec(v);
	if (argc == 0)
	{
		GString *t = g_string_new(NULL);

		g_string_append_printf(t, "%s: %s's, %s", spec->label, c->owner != NULL ? c->owner : "nobody",
		                       c->locked ? "locked" : "open");
		if (c->trusted != NULL && c->trusted->len > 0)
		{
			g_string_append(t, "; trusted:");
			for (i = 0; i < c->trusted->len; i++)
				g_string_append_printf(t, " %s", (const gchar *)g_ptr_array_index(c->trusted, i));
		}
		return g_string_free(t, FALSE);
	}
	/* the rest is the owner's (or an operator's) */
	if (!(c->owner == NULL || from->op || g_strcmp0(c->owner, from->name) == 0))
		return g_strdup_printf("camper: it is %s's", c->owner);
	if (c->owner == NULL)
		c->owner = g_strdup(from->name);
	if (g_strcmp0(argv[0], "lock") == 0 || g_strcmp0(argv[0], "unlock") == 0)
	{
		c->locked = g_strcmp0(argv[0], "lock") == 0;
		return g_strdup_printf("The %s is %s.", spec->label, c->locked ? "locked: only you and those you trust get in"
		                                                               : "unlocked");
	}
	if ((g_strcmp0(argv[0], "trust") == 0 || g_strcmp0(argv[0], "untrust") == 0) && argc == 2)
	{
		gboolean add = g_strcmp0(argv[0], "trust") == 0;

		if (!craft_claim_name_is_valid(argv[1]))
			return g_strdup("camper: no such name");
		for (i = 0; i < c->trusted->len; i++)
			if (g_ascii_strcasecmp(g_ptr_array_index(c->trusted, i), argv[1]) == 0)
				break;
		if (add && i == c->trusted->len)
		{
			if (c->trusted->len >= MAX_TRUSTED)
				return g_strdup_printf("camper: %u are trusted already", MAX_TRUSTED);
			g_ptr_array_add(c->trusted, g_strdup(argv[1]));
		}
		else if (!add && i < c->trusted->len)
			g_ptr_array_remove_index(c->trusted, i);
		return g_strdup_printf(add ? "%s may use your camper as you do." : "%s no longer may.", argv[1]);
	}
	return g_strdup("camper: /camper [lock | unlock | trust NAME | untrust NAME]");
}

/* craft-pocket.c - pocket computers: a computer carried in a player's inventory (0.39)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A pocket_computer item is a computer whose id lives in the item stack's
 * data (0 until it is first used).  Using it (with nothing aimed at)
 * opens its screen: the session then owns a running CraftComputer whose
 * host (CraftPocketHost, below) is the player: it is where the player is,
 * has no peripherals, needs no power, and has a radio of its own
 * (server.computers.pocket_radio_range) for the modem and gps.  It keeps
 * running, its screen closed or open, while that item is anywhere in the
 * player's inventory; when it leaves (dropped, stored) it stops.  One
 * pocket computer runs per player: using another switches to it.  Its
 * files are an ordinary computer's (<world>/computers/<id>/), so a pocket
 * computer keeps them however it is carried.
 *
 * Threads: everything here runs on the thread ticking the player's region
 * (the player's own actions and ticks), as the rest of a session.
 */

#define G_LOG_DOMAIN "Librecraft"

#include "librecraft.h"
#include "craft-server-private.h"

#include <math.h>
#include <string.h>

/* ── the host: the player carrying it ────────────────────────────────── */

#define CRAFT_TYPE_POCKET_HOST (craft_pocket_host_get_type())
G_DECLARE_FINAL_TYPE(CraftPocketHost, craft_pocket_host, CRAFT, POCKET_HOST, GObject)

struct _CraftPocketHost
{
	GObject       parent_instance;

	CraftSession *session;   /* (unowned) the session owns the host */
};

static void craft_pocket_host_iface_init (CraftComputerHostInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(CraftPocketHost, craft_pocket_host, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(CRAFT_TYPE_COMPUTER_HOST, craft_pocket_host_iface_init))

static void
pocket_get_position(
	CraftComputerHost *host,
	gint              *x,
	gint              *y,
	gint              *z
){
	CraftSession *s = CRAFT_POCKET_HOST(host)->session;

	*x = (gint)floor(s->pos[0]);
	*y = (gint)floor(s->pos[1] + 1.0);
	*z = (gint)floor(s->pos[2]);
}

static void
pocket_changed(
	CraftComputerHost *host
){
	/* the screen changed: the player's window is sent again */
	CraftPocketHost *self = CRAFT_POCKET_HOST(host);

	if (self->session->container_open && self->session->container_vehicle == CRAFT_CONTAINER_POCKET)
		self->session->container_dirty = TRUE;
}

static void
craft_pocket_host_iface_init(
	CraftComputerHostInterface *iface
){
	iface->get_position = pocket_get_position;
	iface->changed = pocket_changed;
	/* no peripherals, and it runs on its own battery */
}

static void
craft_pocket_host_class_init(
	CraftPocketHostClass *klass
){
	(void)klass;
}

static void
craft_pocket_host_init(
	CraftPocketHost *self
){
	(void)self;
}

/* ── running one ─────────────────────────────────────────────────────── */

/* what a pocket computer's id is claimed under: never a block position's key */
static gint64
pocket_key(
	guint32 id
){
	return -1 - (gint64)id;
}

/* the inventory slot holding the pocket computer @id, or -1 */
static gint
find_pocket(
	CraftServer  *self,
	CraftSession *s,
	guint32       id
){
	guint16 item = craft_item_registry_lookup(self->items, "pocket_computer");
	guint i;

	for (i = 0; i < craft_inventory_get_size(s->inventory); i++)
	{
		const CraftItemStack *st = craft_inventory_get(s->inventory, i);

		if (st->item == item && item != CRAFT_ITEM_NONE && st->data == id)
			return (gint)i;
	}
	return -1;
}

/* stops the running pocket computer (its files stay) */
static void
stop_pocket(
	CraftServer  *self,
	CraftSession *s
){
	if (s->pocket == NULL)
		return;
	if (s->container_open && s->container_vehicle == CRAFT_CONTAINER_POCKET)
	{
		s->container_open = FALSE;
		s->container_vehicle = 0;
		craft_session_send(s, craft_packet_new_printf(CRAFT_PACKET_CONTAINER, "(sa(qqqu)@a{sv})", "", NULL,
		                                              g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)));
	}
	craft_computer_shutdown(s->pocket, FALSE);
	craft_computer_set_host(s->pocket, NULL);
	craft_server_release_computer_id(self, s->pocket, pocket_key(craft_computer_get_id(s->pocket)));
	g_clear_object(&s->pocket);
	g_clear_object(&s->pocket_host);
}

/**
 * craft_pocket_use: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player using the pocket computer in their hand
 *
 * Opens the pocket computer's screen, starting it (and giving a new one
 * its id) when it is not the one running.
 */
void
craft_pocket_use(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	const CraftItemStack *held = craft_inventory_get(s->inventory, s->selected);
	CraftItemStack named;
	guint32 id;

	(void)region;
	if (s->dead || craft_item_stack_is_empty(held))
		return;
	id = held->data;

	/* 1. another one was running: it stops */
	if (s->pocket != NULL && (id == 0 || craft_computer_get_id(s->pocket) != id))
		stop_pocket(self, s);

	/* 2. start it: a new one keeps the id it is given in its item */
	if (s->pocket == NULL)
	{
		g_autofree gchar *rom = g_build_filename(craft_get_data_dir(), "computers", "rom", NULL);
		CraftPocketHost *host = g_object_new(CRAFT_TYPE_POCKET_HOST, NULL);

		host->session = s;
		s->pocket_host = G_OBJECT(host);
		s->pocket = CRAFT_COMPUTER(craft_computer_new(self->items));
		if (id != 0)
			craft_computer_set_id(s->pocket, id);
		craft_server_claim_computer_id(self, s->pocket, pocket_key(craft_computer_get_id(s->pocket)));
		craft_computer_configure(s->pocket, self->world_dir, rom, &self->computer_limits);
		craft_computer_set_host(s->pocket, CRAFT_COMPUTER_HOST(host));
		craft_computer_set_radio_base(s->pocket, self->pocket_radio_range);
		if (craft_computer_get_id(s->pocket) != id)
		{
			named = *held;
			named.data = craft_computer_get_id(s->pocket);
			craft_inventory_set(s->inventory, s->selected, &named);
			s->inv_dirty = TRUE;
		}
	}
	craft_computer_turn_on(s->pocket);

	/* 3. its screen, in place of the crafting grid */
	craft_player_return_grid(self, region, s);
	s->container_open = TRUE;
	s->container_vehicle = CRAFT_CONTAINER_POCKET;
	s->container[0] = (gint)floor(s->pos[0]);
	s->container[1] = (gint)floor(s->pos[1]);
	s->container[2] = (gint)floor(s->pos[2]);
	craft_player_send_container(self, region, s);
}

/**
 * craft_pocket_session_tick: (skip)
 * @self: the server
 * @region: the player's region
 * @s: a player
 *
 * Runs the player's pocket computer one tick while its item is still in
 * the inventory; stops it once it is not.
 */
void
craft_pocket_session_tick(
	CraftServer     *self,
	CraftTickRegion *region,
	CraftSession    *s
){
	CraftEntityTick ctx;

	if (s->pocket == NULL)
		return;
	if (s->dead || find_pocket(self, s, craft_computer_get_id(s->pocket)) < 0)
	{
		stop_pocket(self, s);
		return;
	}
	/* its window follows the player (the window check measures from here) */
	s->container[0] = (gint)floor(s->pos[0]);
	s->container[1] = (gint)floor(s->pos[1]);
	s->container[2] = (gint)floor(s->pos[2]);
	ctx.server = self;
	ctx.region = region;
	ctx.dt = 1.0 / self->tick_rate;
	if (g_strcmp0(craft_block_entity_get_owner(CRAFT_BLOCK_ENTITY(s->pocket)), s->name) != 0)
		craft_block_entity_set_owner(CRAFT_BLOCK_ENTITY(s->pocket), s->name);
	craft_computer_tick_hosted(s->pocket, &ctx);
}

/**
 * craft_pocket_session_left: (skip)
 * @self: the server
 * @s: a player leaving
 *
 * Stops their pocket computer.
 */
void
craft_pocket_session_left(
	CraftServer  *self,
	CraftSession *s
){
	stop_pocket(self, s);
}

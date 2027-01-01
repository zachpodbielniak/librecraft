/* craft-train-leads.c - word of the cars hidden along the line (0.76)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * docs/gameplay/train-sites.org is the player's side of this.
 *
 * In worlds where engines and cars are found (`train.craft_stock: false`) a
 * station's board has a yard clerk's note of the next hidden one on the
 * line, and a radio picks up word of the next two.  What a party hears goes
 * into its train's list (TrainBase.leads, saved with it), shows in the
 * contract list of everyone in the party with its place on the map, and goes
 * once the car is out.  Somebody who has stood at a closed stop for ten
 * minutes is told how its kind of lock works (`train.hints`).
 *
 * The board always tells of the same place: nothing random, nothing to
 * press twice for.
 */

#include "librecraft.h"
#include "craft-server-private.h"
#include "craft-railway-private.h"

#include <math.h>
#include <string.h>

#define LEADS_MAX    (8)
#define LOOK_STOPS   (60)      /* how many stops ahead word travels */
#define HINT_SECONDS (600)
#define HINT_REACH   (140.0)

/* what is said of each kind of site, and what helps when one is stuck */
static const struct
{
	const gchar *lock;
	const gchar *where;
	const gchar *hint;
} kinds[] = {
	{ "key",       "locked in an engine shed",
	  "The yard master hung the key in a cabinet: look round the office and the yard. Or break the tin door, loudly." },
	{ "pumps",     "under water in a cutting",
	  "The pumps only want fuel: use their panel with a canister, or anything that burns, in hand." },
	{ "turntable", "in a stall of a roundhouse",
	  "Fuel the generator, then turn the table from its desk until the rails meet the track." },
	{ "keycard",   "behind a blast door",
	  "Fuel the generator, put the breakers in as the note in the guard post says, then show the reader the card from the key cabinet." },
	{ "code",      "behind a blast door",
	  "Fuel the generator, put the breakers in as the note says. Four torn notes about the post each give one figure of the code." },
	{ "levers",    "behind a blast door",
	  "Generator and breakers first. Both levers must be down at once: alone, hold one down with sandbags, cobblestone or an iron block." },
	{ "vent",      "behind a blast door",
	  "There is a vent in the far side of the hill. Take its grille off, go in, and turn the crank by the door." },
	{ NULL,        "somewhere by the track",
	  "Look for a side track that ends in rubble, trees or a wreck, and clear what lies on it. Then mend the car." }
};

/**
 * craft_train_leads_new: (skip)
 *
 * Returns: (transfer full): an empty list of places, x and z
 */
GArray *
craft_train_leads_new(void)
{
	return g_array_new(FALSE, TRUE, sizeof(CraftTrainLead));
}

static gboolean
told_here(
	CraftServer *self
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);

	return self->railway != NULL && ms != NULL && !ms->craft_stock && craft_rail_line_active(self);
}

/* the hidden stop at (x, z), its lock's kind and what it holds; FALSE when
 * there is none, or all it held is out */
static gboolean
still_there(
	CraftServer         *self,
	CraftRailway        *rail,
	const CraftLineStop *stop,
	guint               *kind,
	const gchar        **stock
){
	CraftLineStock st;
	CraftLineLock lock;
	gboolean any = FALSE;
	guint n;

	*stock = NULL;
	for (n = 0; !any && craft_world_generator_line_stock(self->generator, stop->x, stop->z, 0, n, &st); n++)
	{
		gint64 key = craft_block_key(st.x, st.y, st.z);
		GHashTableIter iter;
		gpointer v;

		*stock = st.kind;
		if (rail->found == NULL || !g_hash_table_contains(rail->found, &key))
			any = TRUE;
		/* set down, and still where it was */
		g_hash_table_iter_init(&iter, rail->trains);
		while (!any && g_hash_table_iter_next(&iter, NULL, &v))
			any = ((Train *)v)->site == key && ((Train *)v)->owner == NULL;
	}
	if (!any)
		return FALSE;
	*kind = G_N_ELEMENTS(kinds) - 1;
	if (craft_world_generator_line_lock(self->generator, stop->x, stop->z, &lock))
		for (n = 0; kinds[n].lock != NULL; n++)
			if (g_strcmp0(kinds[n].lock, lock.kind) == 0)
				*kind = n;
	return TRUE;
}

/* everyone of the party gets the list again */
static void
refresh(
	CraftServer  *self,
	CraftRailway *rail,
	TrainBase    *b
){
	GHashTableIter iter;
	gpointer v;

	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
		if (craft_train_base_of(self, rail, v) == b)
			((CraftSession *)v)->contracts_dirty = TRUE;
}

/**
 * craft_train_leads_ask: (skip)
 * @self: the server
 * @s: a player
 * @name: the block they used
 * @x: where it is
 * @z: where it is
 *
 * A station's board or a radio: word of the next hidden cars, if there is
 * any.  On the player's region's thread.
 */
void
craft_train_leads_ask(
	CraftServer  *self,
	CraftSession *s,
	const gchar  *name,
	gint          x,
	gint          z
){
	gboolean radio = g_strcmp0(name, "radio") == 0;
	CraftRailway *rail = self->railway;
	CraftLineStop stop;
	TrainBase *b;
	guint want = radio ? 2 : 1;
	gboolean told = FALSE;
	gint o;

	if (!radio && g_strcmp0(name, "train_station") != 0)
		return;
	/* (a radio at home, away from any stop, hears music) */
	if (!told_here(self) || !craft_world_generator_line_stop(self->generator, x, z, 0, &stop) || abs(stop.x - x) > 200 || abs(stop.z - z) > 120)
		return;
	g_rec_mutex_lock(&rail->lock);
	b = craft_train_base_of(self, rail, s);
	for (o = 1; b != NULL && o <= LOOK_STOPS && want > 0; o++)
	{
		const gchar *stock;
		guint kind;
		guint i;

		if (!craft_world_generator_line_stop(self->generator, x, z, o, &stop) || !stop.hidden || !still_there(self, rail, &stop, &kind, &stock))
			continue;
		want--;
		told = TRUE;
		craft_rail_tell(s, "%s: \"%s, %d blocks up the line. A %s, %s.\"", radio ? "On the air" : "A clerk's note", stop.name, abs(stop.x - x),
		                stock != NULL ? craft_rolling_stock_table_get(rail->stock, (guint)MAX(0, craft_rolling_stock_table_find(rail->stock, stock)))->label
		                              : "car", kinds[kind].where);
		for (i = 0; i < b->leads->len; i++)
			if (g_array_index(b->leads, CraftTrainLead, i).x == stop.x && g_array_index(b->leads, CraftTrainLead, i).z == stop.z)
				break;
		if (i == b->leads->len)
		{
			CraftTrainLead l;

			memset(&l, 0, sizeof(l));
			l.x = stop.x;
			l.z = stop.z;
			/* (the oldest makes room) */
			if (b->leads->len >= LEADS_MAX)
				g_array_remove_index(b->leads, 0);
			g_array_append_val(b->leads, l);
			b->leads_new = TRUE;
		}
	}
	if (b != NULL && !told)
		craft_rail_tell(s, "%s", radio ? "Static." : "Nothing on the board but old timetables.");
	g_rec_mutex_unlock(&rail->lock);
}

/**
 * craft_train_leads_place: (skip)
 * @self: the server
 * @s: a player
 * @at: (out) (array fixed-size=3): the stop's middle
 *
 * Where the guide's marker for a further car leads (0.122): to one that is
 * mended and theirs but still stands alone, else to the nearest
 * hidden car the party has heard of, and for the first of all, which nobody
 * tells of, to the siding east of the start.  The rest are found by what the
 * boards and the radio say.  On the player's region's thread.
 *
 * Returns: whether there is such a place
 */
gboolean
craft_train_leads_place(
	CraftServer  *self,
	CraftSession *s,
	gdouble      *at
){
	CraftRailway *rail = self->railway;
	CraftLineStop stop;
	const gchar *stock;
	gdouble best = G_MAXDOUBLE;
	GHashTableIter iter;
	gpointer v;
	TrainBase *b;
	guint kind;
	guint i;
	gint o;

	if (!told_here(self) || !craft_train_base_active(self) || rail->bases == NULL)
		return FALSE;
	g_rec_mutex_lock(&rail->lock);
	b = craft_train_base_of(self, rail, s);
	g_hash_table_iter_init(&iter, rail->trains);
	while (b != NULL && best == G_MAXDOUBLE && g_hash_table_iter_next(&iter, NULL, &v))
	{
		Train *t = v;
		gboolean pulls = FALSE;
		gdouble yaw;

		if (t->owner == NULL || t->cars->len == 0 || (g_ascii_strcasecmp(t->owner, b->who) != 0 && g_ascii_strcasecmp(t->owner, s->name) != 0))
			continue;
		for (i = 0; i < t->cars->len; i++)
			pulls |= craft_rolling_stock_table_get(rail->stock, g_array_index(t->cars, TrainCar, i).kind)->traction != CRAFT_TRACTION_NONE;
		if (pulls)
			continue;
		craft_train_car_pose(rail, t, 0, at, &yaw);
		best = 0.0;
	}
	for (i = 0; b != NULL && best > 0.0 && i < b->leads->len; i++)
	{
		const CraftTrainLead *l = &g_array_index(b->leads, CraftTrainLead, i);
		gdouble d = hypot(l->x - s->pos[0], l->z - s->pos[2]);

		if (d >= best || !craft_world_generator_line_stop(self->generator, l->x, l->z, 0, &stop) || !still_there(self, rail, &stop, &kind, &stock))
			continue;
		best = d;
		at[0] = l->x + 0.5;
		at[1] = stop.y;
		at[2] = l->z + 0.5;
	}
	for (o = 1; b != NULL && best == G_MAXDOUBLE && o <= 2; o++)
	{
		if (!craft_world_generator_line_stop(self->generator, (gint)floor(self->level->spawn[0]), (gint)floor(self->level->spawn[2]), o, &stop) ||
		    !stop.hidden || !still_there(self, rail, &stop, &kind, &stock))
			continue;
		best = 0.0;
		at[0] = stop.x + 0.5;
		at[1] = stop.y;
		at[2] = stop.z + 0.5;
	}
	g_rec_mutex_unlock(&rail->lock);
	return best != G_MAXDOUBLE;
}

/**
 * craft_train_leads_second: (skip)
 * @self: the server
 * @rail: the railway (locked)
 * @b: a base
 *
 * Once a second, while the regions rest: crosses off what is out, and helps
 * whoever has been stuck at a stop for long.
 */
void
craft_train_leads_second(
	CraftServer  *self,
	CraftRailway *rail,
	TrainBase    *b
){
	const CraftWorldModeSettings *ms = craft_server_mode_settings(self);
	GHashTableIter iter;
	gpointer v;
	guint i;

	if (!told_here(self))
		return;
	/* 1. those that are out */
	for (i = b->leads->len; rail->ticks % 100 < 20 && i > 0; i--)
	{
		CraftTrainLead *l = &g_array_index(b->leads, CraftTrainLead, i - 1);
		CraftLineStop stop;
		const gchar *stock;
		guint kind;

		if (craft_world_generator_line_stop(self->generator, l->x, l->z, 0, &stop) && stop.hidden && still_there(self, rail, &stop, &kind, &stock))
			continue;
		g_array_remove_index(b->leads, i - 1);
		b->leads_new = TRUE;
	}
	if (b->leads_new)
	{
		b->leads_new = FALSE;
		refresh(self, rail, b);
	}
	/* 2. a hint, once for each stop in a row */
	if (!ms->train_hints)
		return;
	g_hash_table_iter_init(&iter, self->sessions);
	while (g_hash_table_iter_next(&iter, NULL, &v))
	{
		CraftSession *s = v;
		CraftLineStop stop;
		const gchar *stock;
		guint kind;

		if (craft_train_base_of(self, rail, s) != b || s->dead ||
		    !craft_world_generator_line_stop(self->generator, (gint)floor(s->pos[0]), (gint)floor(s->pos[2]), 0, &stop) || !stop.hidden ||
		    fabs(s->pos[0] - stop.x) > HINT_REACH || fabs(s->pos[2] - stop.z) > HINT_REACH)
			continue;
		if (b->hint_x != stop.x)
		{
			b->hint_x = stop.x;
			b->hint_seconds = 0;
		}
		if (++b->hint_seconds == HINT_SECONDS && still_there(self, rail, &stop, &kind, &stock))
			craft_rail_tell(s, "A thought: %s", kinds[kind].hint);
		return;
	}
}

/**
 * craft_train_leads_append: (skip)
 * @self: the server
 * @s: a player
 * @b: (inout): QUESTS' rows
 *
 * What their party has heard of, after their contracts.  On the player's
 * region's thread.
 */
void
craft_train_leads_append(
	CraftServer     *self,
	CraftSession    *s,
	GVariantBuilder *b
){
	TrainBase *base;
	guint i;

	if (!told_here(self) || !craft_train_base_active(self) || self->railway->bases == NULL)
		return;
	g_rec_mutex_lock(&self->railway->lock);
	base = craft_train_base_of(self, self->railway, s);
	for (i = 0; base != NULL && i < base->leads->len; i++)
	{
		const CraftTrainLead *l = &g_array_index(base->leads, CraftTrainLead, i);
		g_autofree gchar *title = NULL;
		CraftLineStop stop;
		const gchar *stock;
		guint kind;

		if (!craft_world_generator_line_stop(self->generator, l->x, l->z, 0, &stop) || !still_there(self, self->railway, &stop, &kind, &stock))
			continue;
		title = g_strdup_printf("%s at %s", stock != NULL ? craft_rolling_stock_table_get(self->railway->stock,
		                        (guint)MAX(0, craft_rolling_stock_table_find(self->railway->stock, stock)))->label : "A car", stop.name);
		g_variant_builder_add(b, "(ssddb)", title, kinds[kind].where, (gdouble)l->x, (gdouble)l->z, TRUE);
	}
	g_rec_mutex_unlock(&self->railway->lock);
}

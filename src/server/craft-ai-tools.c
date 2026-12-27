/* craft-ai-tools.c - what the AI in a computer may do in the game (0.87)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every tool runs on the global tick while the regions rest, so it may look
 * at any of them.  And every tool checks for itself whose the thing is that
 * it is about to touch.
 *
 * Fix: CWE-441 - the AI reads what other people wrote: signs, files, names.
 * Something written there may talk it into anything, so nothing here trusts
 * its judgement: a tool can do no more than the player who asked could do
 * themself, and those that change much (building) wait for that player's
 * own word.
 */
#include "librecraft.h"

#include "craft-server-private.h"

#include <math.h>
#include <string.h>

#ifdef CRAFT_HAVE_AI
#include <json-glib/json-glib.h>

#define FILE_MOST     (65536)     /* bytes read or written at once */
#define LIST_MOST     (60)
#define LOOK_CELLS    (4096)
#define ROBOT_NEAR    (128.0)     /* blocks a robot's own radio reaches */

/* ── arguments ───────────────────────────────────────────────────────── */

/* a text, or %NULL; whatever the program sent */
static const gchar *
text_arg(
	JsonObject  *args,
	const gchar *name
){
	JsonNode *n = (args != NULL && json_object_has_member(args, name)) ? json_object_get_member(args, name) : NULL;

	return (n != NULL && JSON_NODE_HOLDS_VALUE(n) && json_node_get_value_type(n) == G_TYPE_STRING) ? json_node_get_string(n) : NULL;
}

/* a whole number within bounds; FALSE when it is none */
static gboolean
number_arg(
	JsonObject  *args,
	const gchar *name,
	gint64       least,
	gint64       most,
	gint        *out
){
	JsonNode *n = (args != NULL && json_object_has_member(args, name)) ? json_object_get_member(args, name) : NULL;
	gdouble d;

	if (n == NULL || !JSON_NODE_HOLDS_VALUE(n) ||
	    (json_node_get_value_type(n) != G_TYPE_INT64 && json_node_get_value_type(n) != G_TYPE_DOUBLE))
		return FALSE;
	/* Fix: CWE-681 - no huge or odd number becomes a coordinate */
	d = json_node_get_double(n);
	if (!isfinite(d) || d < (gdouble)least || d > (gdouble)most)
		return FALSE;
	*out = (gint)floor(d);
	return TRUE;
}

static gboolean
place_arg(
	JsonObject *args,
	gint       *at,
	GString    *out
){
	if (number_arg(args, "x", -30000000, 30000000, &at[0]) && number_arg(args, "y", -4096, 4096, &at[1]) &&
	    number_arg(args, "z", -30000000, 30000000, &at[2]))
		return TRUE;
	g_string_append(out, "x, y and z are whole numbers");
	return FALSE;
}

/* ── things ──────────────────────────────────────────────────────────── */

typedef struct
{
	guint32        id;
	CraftComputer *found;
} Find;

static void
find_computer(
	CraftComputer *c,
	gpointer       data
){
	Find *f = data;

	if (craft_computer_get_id(c) == f->id)
		f->found = c;
}

/*
 * computer_arg:
 *
 * The computer a tool is about: the one that asked, or another of the same
 * player's by its name on the net, when it can be reached from there.
 */
static CraftComputer *
computer_arg(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	const gchar *name = text_arg(args, "computer");
	Find f = { who->computer, NULL };

	if (name != NULL && *name != '\0')
	{
		g_autofree gchar *why = NULL;

		f.id = craft_internet_own_computer(who->server, CRAFT_NET_COMPUTER_ID(who->computer), name, &why);
		if (f.id == 0)
		{
			g_string_append(out, why != NULL ? why : "no such computer");
			return NULL;
		}
	}
	craft_computer_net_each(who->server, find_computer, &f);
	if (f.found == NULL)
		g_string_append(out, "that computer is not running, or nobody is near it");
	return f.found;
}

/* Fix: CWE-250 - native programs run with the server's own rights: the AI
 * neither writes nor starts any, whoever asks */
static gboolean
native(
	CraftComputer *c,
	GString       *out
){
	if (craft_computer_get_runtime(c) != CRAFT_COMPUTER_RUNTIME_CRISPY)
		return FALSE;
	g_string_append(out, "that computer runs native programs: those the player writes alone");
	return TRUE;
}

/* whether @e is the asker's */
static gboolean
owns(
	const CraftAiAsker *who,
	const gchar        *owner
){
	return owner != NULL && g_ascii_strcasecmp(owner, who->player) == 0;
}

/* the region a block is loaded in, or %NULL */
static CraftTickRegion *
region_of(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	CraftChunkPos c;
	gint64 key;
	CraftTickRegion *r;

	craft_chunk_pos_from_block(x, y, z, &c);
	key = craft_server_section_of_chunk(self, c.x, c.z);
	r = g_hash_table_lookup(self->section_owner, &key);
	return (r != NULL && lrg_voxel_world_has_chunk(r->world, c.x, c.y, c.z)) ? r : NULL;
}

/* the asker's machine at @at; a reason in @out when there is none */
static CraftBlockEntity *
machine_at(
	const CraftAiAsker *who,
	const gint         *at,
	GString            *out
){
	CraftTickRegion *r = region_of(who->server, at[0], at[1], at[2]);
	CraftBlockEntity *e = (r != NULL) ? craft_region_block_entity_at(r, at[0], at[1], at[2]) : NULL;

	/* Fix: CWE-204 - somebody else's and none at all get the same answer */
	if (e == NULL || !owns(who, craft_block_entity_get_owner(e)) ||
	    !craft_claims_allows(who->server, who->player, FALSE, at[0], at[2], CRAFT_CLAIM_ACTION_USE, NULL))
	{
		g_string_append(out, "the player has no machine there (or nobody is near it)");
		return NULL;
	}
	return e;
}

/* ── reading ─────────────────────────────────────────────────────────── */

static gboolean
tool_docs(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	/* Fix: CWE-22 - a topic is one of these, never a path */
	static const gchar *const topics[] = { "lua", "robots", "machines", "net", NULL };
	const gchar *topic = text_arg(args, "topic");
	g_autofree gchar *path = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *text = NULL;

	(void)who;
	if (topic == NULL || !g_strv_contains(topics, topic))
	{
		g_string_append(out, "topics: lua, robots, machines, net");
		return FALSE;
	}
	file = g_strconcat(topic, ".txt", NULL);
	path = g_build_filename(craft_get_data_dir(), "ai", file, NULL);
	if (!g_file_get_contents(path, &text, NULL, NULL))
	{
		g_string_append(out, "that page is missing on this server");
		return FALSE;
	}
	g_string_append(out, text);
	return TRUE;
}

static gboolean
tool_list_files(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftComputer *c = computer_arg(who, args, out);
	const gchar *path = text_arg(args, "path");
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (c == NULL)
		return FALSE;
	names = craft_computer_fs_list(c, path != NULL ? path : "", &error);
	if (names == NULL)
	{
		g_string_append(out, error->message);
		return FALSE;
	}
	for (i = 0; i < names->len && i < 200; i++)
	{
		const gchar *name = g_ptr_array_index(names, i);
		g_autofree gchar *full = g_build_filename(path != NULL ? path : "", name, NULL);

		g_string_append_printf(out, "%s%s\n", name, craft_computer_fs_is_dir(c, full) ? "/" : "");
	}
	if (names->len == 0)
		g_string_append(out, "(no files)");
	return TRUE;
}

static gboolean
tool_read_file(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftComputer *c = computer_arg(who, args, out);
	const gchar *path = text_arg(args, "path");
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	gconstpointer data;
	gsize len;

	if (c == NULL)
		return FALSE;
	if (path == NULL)
	{
		g_string_append(out, "path?");
		return FALSE;
	}
	bytes = craft_computer_fs_read(c, path, &error);
	if (bytes == NULL)
	{
		g_string_append(out, error->message);
		return FALSE;
	}
	data = g_bytes_get_data(bytes, &len);
	if (len == 0)
		g_string_append(out, "(empty)");
	else
		g_string_append_len(out, data, (gssize)MIN(len, (gsize)FILE_MOST));
	return TRUE;
}

static gboolean
tool_read_screen(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftComputer *c = computer_arg(who, args, out);
	g_autofree gchar *screen = NULL;
	g_auto(GStrv) lines = NULL;
	guint i;

	if (c == NULL)
		return FALSE;
	screen = craft_computer_get_screen(c);
	lines = g_strsplit(screen, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
		g_string_append_printf(out, "%s\n", g_strchomp(lines[i]));
	return TRUE;
}

static gboolean
tool_recipe(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftRecipeIndex *index = craft_server_get_recipe_index(who->server);
	const gchar *item = text_arg(args, "item");
	GPtrArray *ways;      /* the index's own */
	guint i;
	guint k;

	if (item == NULL || index == NULL)
	{
		g_string_append(out, "item? (its name, such as iron_ingot)");
		return FALSE;
	}
	ways = craft_recipe_index_making(index, item);
	for (i = 0; ways != NULL && i < ways->len && i < 8; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(ways, i);

		g_string_append_printf(out, "%s:", e->station_label != NULL && *e->station_label != '\0' ? e->station_label : e->station);
		for (k = 0; k < e->inputs->len; k++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->inputs, k);

			g_string_append_printf(out, "%s %u %s", k > 0 ? " +" : "", p->count, p->name);
		}
		g_string_append(out, " ->");
		for (k = 0; k < e->outputs->len; k++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->outputs, k);

			g_string_append_printf(out, " %u %s", p->count, p->name);
		}
		if (e->seconds > 0.0)
			g_string_append_printf(out, " (%.0f s)", e->seconds);
		if (e->note != NULL && *e->note != '\0')
			g_string_append_printf(out, " [%s]", e->note);
		g_string_append_c(out, '\n');
	}
	if (out->len == 0)
	{
		/* a near miss is the usual reason */
		guint found = 0;
		guint n = craft_item_registry_get_count(who->server->items);

		g_string_append(out, "nothing makes that.");
		for (i = 1; i < n && found < 12; i++)
		{
			const CraftItemDef *def = craft_item_registry_get(who->server->items, (guint16)i);

			if (def != NULL && strstr(def->name, item) != NULL)
				g_string_append_printf(out, "%s %s", found++ == 0 ? " Items with such a name:" : ",", def->name);
		}
		return found > 0;
	}
	return TRUE;
}

static gboolean
tool_my_computers(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	(void)args;
	craft_internet_list_computers(who->server, CRAFT_NET_COMPUTER_ID(who->computer), out);
	if (out->len == 0)
		g_string_append(out, "none on a network");
	return TRUE;
}

/* (0.93.2) what it holds and carries: without the right tool a block it digs
 * leaves nothing, and a program cannot be planned without knowing */
static void
robot_hands(
	const CraftAiAsker *who,
	CraftRobot         *robot,
	GString            *out
){
	CraftInventory *inv = craft_robot_get_inventory(robot);
	guint tool = craft_robot_slot_tool(robot);
	const CraftItemStack *held = craft_inventory_get(inv, tool);
	const CraftItemDef *def = (held != NULL && held->count > 0) ? craft_item_registry_get(who->server->items, held->item) : NULL;
	gboolean any = FALSE;
	guint i;

	g_string_append_printf(out, "; tool: %s; cargo:", def != NULL ? def->name : "none");
	/* (the cargo is the slots before the tool's) */
	for (i = 0; i < tool; i++)
	{
		const CraftItemStack *s = craft_inventory_get(inv, i);

		def = (s != NULL && s->count > 0) ? craft_item_registry_get(who->server->items, s->item) : NULL;
		if (def == NULL)
			continue;
		g_string_append_printf(out, "%s %u %s", any ? "," : "", (guint)s->count, def->name);
		any = TRUE;
	}
	if (!any)
		g_string_append(out, " empty");
}

static gboolean
tool_my_robots(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	guint n = 0;
	guint i;
	guint k;

	(void)args;
	for (i = 0; i < who->server->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(who->server->regions, i);

		for (k = 0; k < r->entities->len && n < LIST_MOST; k++)
		{
			CraftEntity *e = g_ptr_array_index(r->entities, k);
			CraftRobot *robot;
			gint at[3];
			guint m;

			if (!CRAFT_IS_ROBOT(e) || craft_entity_is_removed(e) || !owns(who, craft_robot_get_owner(CRAFT_ROBOT(e))))
				continue;
			robot = CRAFT_ROBOT(e);
			craft_robot_get_block(robot, at);
			g_string_append_printf(out, "%016" G_GINT64_MODIFIER "x at %d %d %d, battery %.0f of %.0f Wh, %s, mode %u; programs:", craft_robot_get_uid(robot), at[0], at[1],
			                       at[2], craft_robot_get_battery(robot), craft_robot_get_spec(robot)->battery_wh,
			                       craft_computer_is_on(craft_robot_get_computer(robot)) ? "on" : "off", craft_robot_get_mode(robot));
			for (m = 1; m <= craft_robot_get_spec(robot)->modes; m++)
			{
				const gchar *path = craft_robot_get_mode_program(robot, m);

				if (path != NULL && *path != '\0')
					g_string_append_printf(out, " %u=%s", m, path);
			}
			robot_hands(who, robot, out);
			g_string_append_c(out, '\n');
			n++;
		}
	}
	if (n == 0)
		g_string_append(out, "the player has no robot out in the world (or nobody is near it)");
	return TRUE;
}

/* a machine in one line */
static void
machine_line(
	CraftBlockEntity *e,
	GString          *out
){
	g_autoptr(GVariant) props = g_variant_ref_sink(craft_block_entity_describe(e));
	GVariantIter iter;
	const gchar *key;
	GVariant *value;
	gint x;
	gint y;
	gint z;

	craft_block_entity_get_position(e, &x, &y, &z);
	g_string_append_printf(out, "%s at %d %d %d, %s", craft_block_entity_get_kind(e), x, y, z, craft_block_entity_get_enabled(e) ? "on" : "off");
	g_variant_iter_init(&iter, props);
	while (g_variant_iter_next(&iter, "{&sv}", &key, &value))
	{
		if (g_str_has_prefix(key, "bar:") && g_variant_is_of_type(value, G_VARIANT_TYPE_DOUBLE))
			g_string_append_printf(out, ", %s %.0f %%", key + 4, 100.0 * g_variant_get_double(value));
		else if (g_str_has_prefix(key, "text:"))
			g_string_append_printf(out, "; %s", key + 5);
		g_variant_unref(value);
	}
	g_string_append_c(out, '\n');
}

static gboolean
tool_my_machines(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	const gchar *kind = text_arg(args, "kind");
	guint n = 0;
	guint i;

	for (i = 0; i < who->server->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(who->server->regions, i);
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, r->block_entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			CraftBlockEntity *e = v;

			if (CRAFT_IS_CHEST(e) || CRAFT_IS_COMPUTER(e) || !owns(who, craft_block_entity_get_owner(e)) ||
			    (kind != NULL && *kind != '\0' && strstr(craft_block_entity_get_kind(e), kind) == NULL))
				continue;
			if (++n <= LIST_MOST)
				machine_line(e, out);
		}
	}
	if (n > LIST_MOST)
		g_string_append_printf(out, "... and %u more: ask for one kind\n", n - LIST_MOST);
	else if (n == 0)
		g_string_append(out, "none that is loaded");
	return TRUE;
}

/* the asker's chests that are loaded, those in the claim @id only when it is not 0 */
static GPtrArray *
chests_of(
	CraftServer *self,
	const gchar *player,
	const CraftClaim *in
){
	GPtrArray *chests = g_ptr_array_new();
	guint i;

	for (i = 0; i < self->regions->len; i++)
	{
		CraftTickRegion *r = g_ptr_array_index(self->regions, i);
		GHashTableIter iter;
		gpointer v;

		g_hash_table_iter_init(&iter, r->block_entities);
		while (g_hash_table_iter_next(&iter, NULL, &v))
		{
			const gchar *owner = CRAFT_IS_CHEST(v) ? craft_block_entity_get_owner(v) : NULL;
			gint x;
			gint y;
			gint z;

			if (owner == NULL || g_ascii_strcasecmp(owner, player) != 0 || craft_block_entity_get_inventory(v) == NULL)
				continue;
			craft_block_entity_get_position(v, &x, &y, &z);
			if ((in == NULL || craft_claim_contains(in, x, z)) && craft_claims_allows(self, player, FALSE, x, z, CRAFT_CLAIM_ACTION_USE, NULL))
				g_ptr_array_add(chests, v);
		}
	}
	return chests;
}

static gint
by_count(
	gconstpointer a,
	gconstpointer b
){
	const guint *x = a;
	const guint *y = b;

	return (x[1] < y[1]) - (x[1] > y[1]);
}

static gboolean
tool_my_storage(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	const gchar *item = text_arg(args, "item");
	g_autoptr(GPtrArray) chests = chests_of(who->server, who->player, NULL);
	guint n = craft_item_registry_get_count(who->server->items);
	g_autofree guint *counts = g_new0(guint, n + 1);
	g_autoptr(GArray) rows = g_array_new(FALSE, FALSE, 2 * sizeof(guint));
	guint i;
	guint k;

	for (i = 0; i < chests->len; i++)
	{
		CraftInventory *inv = craft_block_entity_get_inventory(g_ptr_array_index(chests, i));

		for (k = 0; k < craft_inventory_get_size(inv); k++)
		{
			const CraftItemStack *s = craft_inventory_get(inv, k);

			if (s->count > 0 && s->item < n)
				counts[s->item] += s->count;
		}
	}
	for (i = 1; i < n; i++)
	{
		const CraftItemDef *def = (counts[i] > 0) ? craft_item_registry_get(who->server->items, (guint16)i) : NULL;
		guint row[2];

		row[0] = i;
		row[1] = counts[i];
		if (def != NULL && (item == NULL || strstr(def->name, item) != NULL))
			g_array_append_val(rows, row);
	}
	g_array_sort(rows, by_count);
	g_string_append_printf(out, "%u chests", chests->len);
	for (i = 0; i < rows->len && i < 80; i++)
	{
		const guint *row = (const guint *)(gconstpointer)(rows->data + i * 2 * sizeof(guint));

		g_string_append_printf(out, "%s %u %s", i > 0 ? "," : ":", row[1], craft_item_registry_get(who->server->items, (guint16)row[0])->name);
	}
	return TRUE;
}

static gboolean
tool_my_land(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	g_autoptr(CraftClaimSet) set = craft_claims_get(who->server);
	Find f = { who->computer, NULL };
	guint n = 0;
	guint i;

	(void)args;
	craft_computer_net_each(who->server, find_computer, &f);
	if (f.found != NULL)
	{
		gint x;
		gint y;
		gint z;

		craft_computer_get_position(f.found, &x, &y, &z);
		g_string_append_printf(out, "this computer is at %d %d %d. North is -z, east is +x, y is up.\n", x, y, z);
	}
	for (i = 0; i < craft_claim_set_get_count(set) && n < LIST_MOST; i++)
	{
		const CraftClaim *c = craft_claim_set_get(set, i);

		if (!owns(who, c->owner))
			continue;
		g_string_append_printf(out, "claim %u \"%s\": x %d to %d, z %d to %d\n", c->id, c->name, c->x0, c->x1, c->z0, c->z1);
		n++;
	}
	if (n == 0)
		g_string_append(out, "the player has claimed no land");
	return TRUE;
}

/* whether a player standing somewhere could see the block: air or water touches it */
static gboolean
in_sight(
	CraftServer *self,
	gint         x,
	gint         y,
	gint         z
){
	static const gint sides[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	guint i;

	for (i = 0; i < 6; i++)
	{
		gint n[3];
		CraftTickRegion *r;

		n[0] = x + sides[i][0];
		n[1] = y + sides[i][1];
		n[2] = z + sides[i][2];
		r = region_of(self, n[0], n[1], n[2]);
		if (r != NULL && !lrg_voxel_block_registry_is_opaque(self->registry, lrg_voxel_world_get_voxel(r->world, n[0], n[1], n[2])))
			return TRUE;
	}
	return FALSE;
}

static gboolean
tool_look(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftServer *self = who->server;
	gint a[3];
	gint b[3];
	gint x;
	gint y;
	gint z;
	guint k;

	if (!number_arg(args, "x0", -30000000, 30000000, &a[0]) || !number_arg(args, "y0", -4096, 4096, &a[1]) || !number_arg(args, "z0", -30000000, 30000000, &a[2]) ||
	    !number_arg(args, "x1", -30000000, 30000000, &b[0]) || !number_arg(args, "y1", -4096, 4096, &b[1]) || !number_arg(args, "z1", -30000000, 30000000, &b[2]))
	{
		g_string_append(out, "x0 y0 z0 x1 y1 z1 are whole numbers");
		return FALSE;
	}
	for (k = 0; k < 3; k++)
		if (a[k] > b[k])
		{
			gint t = a[k];

			a[k] = b[k];
			b[k] = t;
		}
	/* Fix: CWE-190 / CWE-835 - each side first: the product of three such
	 * numbers wraps, and the loops below would never end */
	if ((gint64)b[0] - a[0] >= LOOK_CELLS || (gint64)b[1] - a[1] >= LOOK_CELLS || (gint64)b[2] - a[2] >= LOOK_CELLS ||
	    (gint64)(b[0] - a[0] + 1) * (b[1] - a[1] + 1) * (b[2] - a[2] + 1) > LOOK_CELLS)
	{
		g_string_append(out, "at most 4096 blocks at a time");
		return FALSE;
	}
	/* rows along x, equal neighbours joined; air is left out */
	for (y = a[1]; y <= b[1]; y++)
		for (z = a[2]; z <= b[2]; z++)
		{
			const gchar *run = NULL;
			gint from = 0;

			for (x = a[0]; x <= b[0] + 1; x++)
			{
				const gchar *name = NULL;

				if (x <= b[0])
				{
					CraftTickRegion *r = region_of(self, x, y, z);
					const CraftClaim *c = NULL;

					/* Fix: CWE-200 - the player's own land only, and what lies
					 * buried in it stays unknown: no ore is found this way */
					if (!craft_claims_allows(self, who->player, FALSE, x, z, CRAFT_CLAIM_ACTION_BUILD, &c) || c == NULL || !owns(who, c->owner))
						name = "?";
					else if (r == NULL)
						name = "?";
					else
					{
						guint16 id = lrg_voxel_world_get_voxel(r->world, x, y, z);

						if (id != LRG_VOXEL_AIR)
							name = in_sight(self, x, y, z) ? lrg_voxel_block_registry_get_name(self->registry, id) : "buried";
					}
				}
				if (g_strcmp0(name, run) == 0)
					continue;
				if (run != NULL && out->len < 20000)
				{
					if (x - 1 > from)
						g_string_append_printf(out, "y%d z%d x%d..%d %s\n", y, z, from, x - 1, run);
					else
						g_string_append_printf(out, "y%d z%d x%d %s\n", y, z, from, run);
				}
				run = name;
				from = x;
			}
		}
	if (out->len == 0)
		g_string_append(out, "only air");
	else
		g_string_append(out, "(? is not the player's land or not loaded; buried is solid and unseen)");
	return TRUE;
}

/* ── programs ────────────────────────────────────────────────────────── */

static gboolean
tool_write_file(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftComputer *c = computer_arg(who, args, out);
	const gchar *path = text_arg(args, "path");
	const gchar *text = text_arg(args, "text");
	g_autoptr(GError) error = NULL;

	if (c == NULL)
		return FALSE;
	if (native(c, out))
		return FALSE;
	if (path == NULL || text == NULL)
	{
		g_string_append(out, "path and text?");
		return FALSE;
	}
	/* Fix: CWE-1188 - what runs by itself at the next start is the player's to decide */
	{
		g_autofree gchar *real = craft_computer_fs_resolve(c, path, TRUE, NULL);
		g_autofree gchar *base = (real != NULL) ? g_path_get_basename(real) : NULL;

		if (base != NULL && (g_ascii_strncasecmp(base, "startup.", 8) == 0 || base[0] == '.'))
		{
			g_string_append(out, "that file runs by itself or is hidden: write it under another name, and tell the player to copy it");
			return FALSE;
		}
	}
	/* Fix: CWE-200 - what everybody can read is written by people */
	{
		g_autofree gchar *real = craft_computer_fs_resolve(c, path, TRUE, NULL);

		if (real != NULL && who->server->computer_shared_dir != NULL && g_str_has_prefix(real, who->server->computer_shared_dir))
		{
			g_string_append(out, "shared/ is everybody's: write it on this computer, and the player can copy it there");
			return FALSE;
		}
	}
	if (strlen(text) > FILE_MOST)
	{
		g_string_append(out, "at most 64 KB in a file");
		return FALSE;
	}
	if (!craft_computer_fs_write(c, path, (const guint8 *)text, strlen(text), FALSE, &error))
	{
		g_string_append(out, error->message);
		return FALSE;
	}
	g_string_append_printf(out, "written: %" G_GSIZE_FORMAT " bytes.", strlen(text));
	/* it hears at once what would not even start */
	if (g_str_has_suffix(path, ".lua"))
	{
		g_autofree gchar *wrong = craft_computer_vm_lua_check(text, path);

		g_string_append(out, wrong != NULL ? " But it does not compile: " : " It compiles.");
		g_string_append(out, wrong != NULL ? wrong : "");
	}
	return TRUE;
}

static gboolean
tool_run_program(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftComputer *c = computer_arg(who, args, out);
	const gchar *line = text_arg(args, "command");
	const gchar *p;

	if (c == NULL)
		return FALSE;
	if (native(c, out))
		return FALSE;
	if (craft_computer_get_id(c) == who->computer)
	{
		g_string_append(out, "this computer is busy with your own answer: run it on another one, or tell the player what to type");
		return FALSE;
	}
	for (p = line; p != NULL && *p != '\0'; p++)
		if ((guchar)*p < 0x20)
			line = NULL;
	if (line == NULL || strlen(line) > 200 || *line == '\0')
	{
		g_string_append(out, "command: one line, as typed at the prompt");
		return FALSE;
	}
	craft_computer_turn_on(c);
	if (!craft_computer_input(c, "paste", line) || !craft_computer_input(c, "key", "enter"))
	{
		g_string_append(out, "it has no power: nothing was typed");
		return FALSE;
	}
	g_string_append(out, "typed. Read its screen to see what came of it.");
	return TRUE;
}

/* the asker's robot @args names, near enough or on the net */
static CraftRobot *
robot_arg(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	const gchar *text = text_arg(args, "robot");
	Find f = { who->computer, NULL };
	guint64 uid = 0;
	CraftRobot *r = NULL;
	gint at[3];
	gint x;
	gint y;
	gint z;
	gdouble d;

	if (text != NULL && g_ascii_string_to_unsigned(text, 16, 1, G_MAXUINT64, &uid, NULL))
		r = craft_robots_find(who->server, uid);
	/* Fix: CWE-862 / CWE-204 - only the player's own; a stranger's is none at all */
	if (r == NULL || !owns(who, craft_robot_get_owner(r)))
	{
		g_string_append(out, "the player has no such robot (my_robots lists them)");
		return NULL;
	}
	craft_computer_net_each(who->server, find_computer, &f);
	if (f.found == NULL)
		return NULL;
	craft_computer_get_position(f.found, &x, &y, &z);
	craft_robot_get_block(r, at);
	d = sqrt((gdouble)(at[0] - x) * (at[0] - x) + (gdouble)(at[1] - y) * (at[1] - y) + (gdouble)(at[2] - z) * (at[2] - z));
	if (d > ROBOT_NEAR && !craft_internet_reaches(who->server, CRAFT_NET_COMPUTER_ID(who->computer),
	                                              CRAFT_NET_COMPUTER_ID(craft_computer_get_id(craft_robot_get_computer(r))), NULL, NULL, NULL))
	{
		g_string_append_printf(out, "the robot is %.0f blocks away: beyond its radio (128) and not near a wireless point of the player's network", d);
		return NULL;
	}
	return r;
}

/* a command to a robot, and its answer */
static gboolean
robot_do(
	CraftRobot  *r,
	const gchar *command,
	GVariant    *args,
	GString     *out
){
	g_autoptr(GVariant) mine = (args != NULL) ? g_variant_ref_sink(args) : NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) answer = craft_robots_command(r, NULL, command, mine, &error);

	if (error != NULL)
	{
		g_string_append(out, error->message);
		return FALSE;
	}
	g_string_append(out, "done");
	return TRUE;
}

static gboolean
tool_load_robot(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftRobot *r = robot_arg(who, args, out);
	const gchar *name = text_arg(args, "name");
	const gchar *text = text_arg(args, "text");
	const gchar *label = text_arg(args, "label");
	g_autofree gchar *wrong = NULL;
	GVariantBuilder b;
	gint mode;

	if (r == NULL || native(craft_robot_get_computer(r), out))
		return FALSE;
	if (name == NULL || text == NULL || !g_str_has_suffix(name, ".lua") || g_ascii_strncasecmp(name, "startup.", 8) == 0 || strchr(name, '/') != NULL ||
	    name[0] == '.' || strlen(text) > FILE_MOST || !number_arg(args, "mode", 1, craft_robot_get_spec(r)->modes, &mode))
	{
		g_string_append_printf(out, "robot, name (NAME.lua, not startup), text and mode (1 to %u)?", craft_robot_get_spec(r)->modes);
		return FALSE;
	}
	wrong = craft_computer_vm_lua_check(text, name);
	if (wrong != NULL)
	{
		g_string_append_printf(out, "not loaded, it does not compile: %s", wrong);
		return FALSE;
	}
	g_variant_builder_init(&b, G_VARIANT_TYPE("av"));
	g_variant_builder_add(&b, "v", g_variant_new_string(text));
	g_variant_builder_add(&b, "v", g_variant_new_string(name));
	g_variant_builder_add(&b, "v", g_variant_new_double(mode));
	g_variant_builder_add(&b, "v", g_variant_new_string(label != NULL && strlen(label) <= 24 ? label : name));
	return robot_do(r, "deploy", g_variant_builder_end(&b), out);
}

static gboolean
tool_robot_screen(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftRobot *r = robot_arg(who, args, out);
	g_autofree gchar *screen = NULL;

	if (r == NULL)
		return FALSE;
	screen = craft_computer_get_screen(craft_robot_get_computer(r));
	g_string_append(out, screen);
	return TRUE;
}

/* ── operating ───────────────────────────────────────────────────────── */

static gboolean
tool_start_robot(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftRobot *r = robot_arg(who, args, out);
	GVariantBuilder b;
	gint mode;

	if (r == NULL)
		return FALSE;
	if (!number_arg(args, "mode", 1, craft_robot_get_spec(r)->modes, &mode))
	{
		g_string_append(out, "mode?");
		return FALSE;
	}
	/* (0.93.2) it would switch on, do nothing and count as at work */
	if (craft_robot_get_mode_program(r, (guint)mode) == NULL)
	{
		g_string_append_printf(out, "mode %d has no program", mode);
		return FALSE;
	}
	g_variant_builder_init(&b, G_VARIANT_TYPE("av"));
	g_variant_builder_add(&b, "v", g_variant_new_double(mode));
	if (!robot_do(r, "setMode", g_variant_builder_end(&b), out))
		return FALSE;
	g_string_truncate(out, 0);
	return robot_do(r, "start", NULL, out);
}

static gboolean
tool_stop_robot(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	CraftRobot *r = robot_arg(who, args, out);

	return r != NULL && robot_do(r, "stop", NULL, out);
}

static gboolean
tool_switch_machine(
	const CraftAiAsker *who,
	JsonObject         *args,
	GString            *out
){
	JsonNode *n = (args != NULL && json_object_has_member(args, "on")) ? json_object_get_member(args, "on") : NULL;
	CraftBlockEntity *e;
	gboolean on;
	gint at[3];

	if (!place_arg(args, at, out))
		return FALSE;
	if (n == NULL || !JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_BOOLEAN)
	{
		g_string_append(out, "on is true or false");
		return FALSE;
	}
	e = machine_at(who, at, out);
	if (e == NULL)
		return FALSE;
	on = json_node_get_boolean(n);
	craft_block_entity_set_enabled(e, on);
	if (CRAFT_IS_POWER_UNIT(e))
		craft_power_unit_set_on(CRAFT_POWER_UNIT(e), on);
	machine_line(e, out);
	return TRUE;
}

/* ── the table ───────────────────────────────────────────────────────── */

#define COMPUTER "\"computer\":{\"type\":\"string\",\"description\":\"another computer of the player's by its network name; leave it out for this one\"}"
#define NOTHING  "{\"type\":\"object\",\"properties\":{}}"
#define XYZ      "\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"z\":{\"type\":\"integer\"}"
#define ROBOT    "\"robot\":{\"type\":\"string\",\"description\":\"its id, 16 hex digits, from my_robots\"}"
#define MODE     "\"mode\":{\"type\":\"integer\",\"description\":\"1 to 4\"}"

static const CraftAiTool tools[] = {
	{ "docs", "The game's documentation for programs. Read the page before writing a program.",
	  "{\"type\":\"object\",\"properties\":{\"topic\":{\"type\":\"string\",\"enum\":[\"lua\",\"robots\",\"machines\",\"net\"]}},\"required\":[\"topic\"]}",
	  CRAFT_AI_TOOLS_READ, tool_docs },
	{ "list_files", "The files in a folder of a computer.",
	  "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}," COMPUTER "}}", CRAFT_AI_TOOLS_READ, tool_list_files },
	{ "read_file", "A file of a computer.",
	  "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}," COMPUTER "},\"required\":[\"path\"]}", CRAFT_AI_TOOLS_READ, tool_read_file },
	{ "read_screen", "What a computer's screen shows now.",
	  "{\"type\":\"object\",\"properties\":{" COMPUTER "}}", CRAFT_AI_TOOLS_READ, tool_read_screen },
	{ "recipe", "How an item is made.",
	  "{\"type\":\"object\",\"properties\":{\"item\":{\"type\":\"string\",\"description\":\"such as iron_ingot\"}},\"required\":[\"item\"]}",
	  CRAFT_AI_TOOLS_READ, tool_recipe },
	{ "my_computers", "The player's computers on the network, by name.", NOTHING, CRAFT_AI_TOOLS_READ, tool_my_computers },
	{ "my_robots", "The player's robots: id, place, battery, programs, the tool it holds and what it carries.", NOTHING, CRAFT_AI_TOOLS_READ, tool_my_robots },
	{ "my_machines", "The player's machines, generators and racks: place, on or off, how full.",
	  "{\"type\":\"object\",\"properties\":{\"kind\":{\"type\":\"string\",\"description\":\"part of a kind's name, such as battery\"}}}",
	  CRAFT_AI_TOOLS_READ, tool_my_machines },
	{ "my_storage", "What the player's chests hold, together.",
	  "{\"type\":\"object\",\"properties\":{\"item\":{\"type\":\"string\",\"description\":\"part of an item's name\"}}}", CRAFT_AI_TOOLS_READ, tool_my_storage },
	{ "my_land", "The land the player has claimed, and where this computer stands.", NOTHING, CRAFT_AI_TOOLS_READ, tool_my_land },
	{ "look", "The blocks in a box on the player's own land, at most 4096.",
	  "{\"type\":\"object\",\"properties\":{\"x0\":{\"type\":\"integer\"},\"y0\":{\"type\":\"integer\"},\"z0\":{\"type\":\"integer\"},"
	  "\"x1\":{\"type\":\"integer\"},\"y1\":{\"type\":\"integer\"},\"z1\":{\"type\":\"integer\"}},\"required\":[\"x0\",\"y0\",\"z0\",\"x1\",\"y1\",\"z1\"]}",
	  CRAFT_AI_TOOLS_READ, tool_look },
	{ "write_file", "Writes a file on a computer (all of it). A .lua file is checked at once.",
	  "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"text\":{\"type\":\"string\"}," COMPUTER "},\"required\":[\"path\",\"text\"]}",
	  CRAFT_AI_TOOLS_CODE, tool_write_file },
	{ "run_program", "Types a line at the prompt of another computer of the player's.",
	  "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"}," COMPUTER "},\"required\":[\"command\",\"computer\"]}",
	  CRAFT_AI_TOOLS_OPERATE, tool_run_program },
	{ "load_robot", "Puts a program into a robot and binds it to a mode; it does not start it.",
	  "{\"type\":\"object\",\"properties\":{" ROBOT ",\"name\":{\"type\":\"string\",\"description\":\"NAME.lua\"},\"text\":{\"type\":\"string\"}," MODE
	  ",\"label\":{\"type\":\"string\"}},\"required\":[\"robot\",\"name\",\"text\",\"mode\"]}", CRAFT_AI_TOOLS_CODE, tool_load_robot },
	{ "robot_screen", "What a robot's screen shows now.",
	  "{\"type\":\"object\",\"properties\":{" ROBOT "},\"required\":[\"robot\"]}", CRAFT_AI_TOOLS_CODE, tool_robot_screen },
	{ "start_robot", "Starts a robot in a mode: the program bound to it runs.",
	  "{\"type\":\"object\",\"properties\":{" ROBOT "," MODE "},\"required\":[\"robot\",\"mode\"]}", CRAFT_AI_TOOLS_OPERATE, tool_start_robot },
	{ "stop_robot", "Stops a robot.",
	  "{\"type\":\"object\",\"properties\":{" ROBOT "},\"required\":[\"robot\"]}", CRAFT_AI_TOOLS_OPERATE, tool_stop_robot },
	{ "switch_machine", "Switches one of the player's machines on or off.",
	  "{\"type\":\"object\",\"properties\":{" XYZ ",\"on\":{\"type\":\"boolean\"}},\"required\":[\"x\",\"y\",\"z\",\"on\"]}",
	  CRAFT_AI_TOOLS_OPERATE, tool_switch_machine },
	{ "propose_build", "Plans blocks to place or remove on the player's own land, out of their chests there. Nothing is built until the player accepts it. "
	  "Look at the place first. Boxes are done in order; block \"air\" removes.",
	  "{\"type\":\"object\",\"properties\":{\"title\":{\"type\":\"string\",\"description\":\"a few words for the player\"},"
	  "\"boxes\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{\"x0\":{\"type\":\"integer\"},\"y0\":{\"type\":\"integer\"},\"z0\":{\"type\":\"integer\"},"
	  "\"x1\":{\"type\":\"integer\"},\"y1\":{\"type\":\"integer\"},\"z1\":{\"type\":\"integer\"},\"block\":{\"type\":\"string\"},"
	  "\"facing\":{\"type\":\"string\",\"enum\":[\"north\",\"east\",\"south\",\"west\"]}},\"required\":[\"x0\",\"y0\",\"z0\",\"x1\",\"y1\",\"z1\",\"block\"]}}},"
	  "\"required\":[\"title\",\"boxes\"]}", CRAFT_AI_TOOLS_BUILD, craft_ai_build_propose }
};

/**
 * craft_ai_tools: (skip)
 * @n: (out): how many
 *
 * Returns: every tool there is
 */
const CraftAiTool *
craft_ai_tools(
	guint *n
){
	*n = G_N_ELEMENTS(tools);
	return tools;
}

/**
 * craft_ai_chests: (skip)
 * @self: the server (its global tick)
 * @player: whose
 * @in: the claim they stand in
 *
 * Returns: (transfer container) (element-type CraftBlockEntity): their
 *   loaded chests there
 */
GPtrArray *
craft_ai_chests(
	CraftServer      *self,
	const gchar      *player,
	const CraftClaim *in
){
	return chests_of(self, player, in);
}
#else

/* (built without AI: there are none) */
const CraftAiTool *
craft_ai_tools(
	guint *n
){
	*n = 0;
	return NULL;
}
#endif /* CRAFT_HAVE_AI */

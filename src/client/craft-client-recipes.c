/* craft-client-recipes.c - the recipe book and the recipe tracker (0.45)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends its recipe index at login (RECIPES).  The book (B, or
 * the button in the inventory) is one screen in three columns:
 *
 *   left    every item in the game: a search box that takes whatever is
 *           typed, category tabs and two filters ("I can make it now",
 *           "unlocked only"), and the matching items as a grid of icons
 *   middle  the selected item: a breadcrumb of how the player got here
 *           with back and forward, "How to make" and "Used in" tabs, one
 *           recipe card at a time drawn the way it is made (a 3 x 3 grid, a
 *           furnace, a machine, a source with where to find it); clicking
 *           any ingredient or output opens it; Track pins it and Fill grid
 *           moves the ingredients into an open crafting grid
 *   right   the tracker: every pinned goal resolved down to raw materials
 *           (craft_recipe_index_plan), a shopping list of what is missing
 *           and the steps in crafting order, each marked ready when its
 *           inputs are in hand
 *
 * Out of the book the tracker is a compact sidebar on the HUD (J toggles
 * it).  Goals are kept per world (or server) in
 * $XDG_DATA_HOME/librecraft/tracked/<world>.yaml.  Everything here runs on
 * the main thread (raylib), like the rest of the client's screens.
 */

#define G_LOG_DOMAIN "Librecraft-Client"

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <yaml-glib.h>
#include <math.h>
#include <string.h>

#define TOAST_SECONDS  (4.0)
#define REPLAN_SECONDS (0.5)
#define MAX_TRACKED    (12)
#define MAX_HISTORY    (64)
#define MAX_QUERY      (48)

/* the categories of the left column's tabs */
typedef enum
{
	CAT_ALL,
	CAT_BUILDING,
	CAT_NATURE,
	CAT_TOOLS,
	CAT_COMBAT,
	CAT_MACHINES,
	CAT_OIL,
	CAT_FOOD,
	CAT_COMPUTERS,
	CAT_VEHICLES,
	N_CATS
} Category;

static const gchar *const cat_names[N_CATS] = {
	"All", "Building", "Nature", "Tools", "Combat", "Machines", "Oil & chem", "Food & farm", "Computers", "Vehicles"
};

/* a tracked goal: what, how many, and the player's recipe picks */
struct _CraftClientTracked
{
	gchar           *goal;
	guint            count;
	gboolean         collapsed;
	GHashTable      *choices;   /* name → GUINT_TO_POINTER(entry index + 1) */
	CraftRecipePlan *plan;      /* (owned) (nullable) */
	gboolean         craftable; /* its last step was ready at the last plan */
};

static void
tracked_free(
	gpointer data
){
	CraftClientTracked *t = data;

	g_free(t->goal);
	g_hash_table_unref(t->choices);
	craft_recipe_plan_free(t->plan);
	g_free(t);
}

static CraftClientTracked *
tracked_new(
	const gchar *goal,
	guint        count
){
	CraftClientTracked *t = g_new0(CraftClientTracked, 1);

	t->goal = g_strdup(goal);
	t->count = CLAMP(count, 1u, 9999u);
	t->choices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	return t;
}

/* ── names, icons and counts ─────────────────────────────────────────── */

/* what players read for @name: tags are "Any planks" */
static gchar *
label_of(
	const gchar *name
){
	return craft_recipe_humanize(name);
}

/* how many of @name the player has: inventory, crafting grid and cursor */
static guint
have_count(
	CraftClient *self,
	const gchar *name
){
	guint16 id = (self->items != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;
	guint n = 0;
	guint i;

	if (id == CRAFT_ITEM_NONE)
		return 0;
	for (i = 0; i < 36; i++)
		if (self->inv[i].item == id)
			n += self->inv[i].count;
	for (i = 0; i < 9; i++)
		if (self->grid[i].item == id)
			n += self->grid[i].count;
	if (self->cursor.item == id)
		n += self->cursor.count;
	return n;
}

/* the player's whole inventory as name → count (for plans) */
static GHashTable *
have_table(
	CraftClient *self
){
	GHashTable *have = g_hash_table_new(g_str_hash, g_str_equal);
	const CraftItemStack *lists[3];
	guint sizes[3];
	guint l;
	guint i;

	lists[0] = self->inv;
	sizes[0] = 36;
	lists[1] = self->grid;
	sizes[1] = 9;
	lists[2] = &self->cursor;
	sizes[2] = 1;
	for (l = 0; l < 3; l++)
		for (i = 0; i < sizes[l]; i++)
		{
			const CraftItemDef *d = craft_item_stack_is_empty(&lists[l][i]) ? NULL
			                        : craft_item_registry_get(self->items, lists[l][i].item);

			if (d != NULL)
				g_hash_table_insert(have, d->name,
				                    GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(have, d->name)) + lists[l][i].count));
		}
	return have;
}

/* the tech tree still locks @name for this player */
static gboolean
is_locked(
	CraftClient *self,
	const gchar *name
){
	const gchar *node;

	if (self->recipe_index == NULL || self->research == NULL || self->research_done == NULL ||
	    self->research_mode == NULL || g_strcmp0(self->research_mode, "off") == 0 ||
	    self->mode == CRAFT_GAME_MODE_CREATIVE)
		return FALSE;
	if (!craft_recipe_index_locked_by(self->recipe_index, name, &node, NULL))
		return FALSE;
	{
		const CraftResearchNode *n = craft_research_table_lookup(self->research, node);

		return n != NULL && self->research_done[n->index] == 0;
	}
}

/* every name the tech tree locks for the player now (a set) */
static GHashTable *
locked_table(
	CraftClient *self
){
	GHashTable *set = g_hash_table_new(g_str_hash, g_str_equal);
	guint i;

	for (i = 1; self->items != NULL && i < craft_item_registry_get_count(self->items); i++)
	{
		const CraftItemDef *d = craft_item_registry_get(self->items, (guint16)i);

		if (d != NULL && is_locked(self, d->name))
			g_hash_table_add(set, d->name);
	}
	return set;
}

/* draws @name's icon in a @size square: the item's art, or for a fluid a
 * coloured drop with its initials */
static void
draw_name_icon(
	CraftClient *self,
	const gchar *name,
	gint         x,
	gint         y,
	gint         size
){
	guint16 id = (self->items != NULL && name != NULL) ? craft_item_registry_lookup(self->items, name) : CRAFT_ITEM_NONE;

	if (id != CRAFT_ITEM_NONE)
	{
		CraftItemStack st;

		memset(&st, 0, sizeof st);
		st.item = id;
		st.count = 1;
		craft_client_draw_stack_icon(self, &st, x, y, size);
		return;
	}
	if (name != NULL && name[0] != '\0')
	{
		/* a fluid: a drop tinted by its name's hash, its first letters on it */
		guint h = g_str_hash(name);
		Color c = { (guint8)(80 + (h & 0x7f)), (guint8)(70 + ((h >> 8) & 0x7f)), (guint8)(60 + ((h >> 16) & 0x7f)), 255 };
		gchar abbr[3] = { 0, 0, 0 };
		gint fs = MAX(8, size / 3);

		DrawCircle(x + size / 2, y + size / 2 + size / 10, (gfloat)size * 0.32f, c);
		DrawTriangle((Vector2){ (gfloat)(x + size / 2), (gfloat)(y + size / 8) },
		             (Vector2){ (gfloat)(x + size / 2) - size * 0.3f, (gfloat)(y + size / 2) },
		             (Vector2){ (gfloat)(x + size / 2) + size * 0.3f, (gfloat)(y + size / 2) }, c);
		abbr[0] = (gchar)g_ascii_toupper(name[0]);
		abbr[1] = (strchr(name, '_') != NULL) ? (gchar)g_ascii_toupper(strchr(name, '_')[1]) : '\0';
		DrawText(abbr, x + (size - MeasureText(abbr, fs)) / 2, y + size / 2 - fs / 3, fs, (Color){ 255, 255, 255, 230 });
	}
}

/* a small count in the corner of an icon */
static void
draw_count(
	gint   x,
	gint   y,
	gint   size,
	guint  count,
	gint   scale,
	Color  color
){
	const gchar *t = count >= 10000 ? TextFormat("%uk", count / 1000) : TextFormat("%u", count);
	gint fs = 8 * scale;

	DrawText(t, x + size - MeasureText(t, fs) - scale + 1, y + size - fs - scale + 1, fs, (Color){ 0, 0, 0, 200 });
	DrawText(t, x + size - MeasureText(t, fs) - scale, y + size - fs - scale, fs, color);
}

/* the category of an item for the left column's tabs (by kind and name) */
static Category
category_of(
	CraftClient        *self,
	const CraftItemDef *d
){
	static const struct { const gchar *word; Category cat; } words[] = {
		{ "robot", CAT_COMPUTERS }, { "computer", CAT_COMPUTERS }, { "monitor", CAT_COMPUTERS }, { "disk", CAT_COMPUTERS },
		{ "floppy", CAT_COMPUTERS }, { "modem", CAT_COMPUTERS }, { "antenna", CAT_COMPUTERS }, { "speaker", CAT_COMPUTERS },
		{ "circuit", CAT_COMPUTERS }, { "printer", CAT_COMPUTERS }, { "relay", CAT_COMPUTERS },
		{ "round_", CAT_COMBAT }, { "shell_", CAT_COMBAT }, { "arrow", CAT_COMBAT }, { "bow", CAT_COMBAT },
		{ "rifle", CAT_COMBAT }, { "pistol", CAT_COMBAT }, { "revolver", CAT_COMBAT }, { "musket", CAT_COMBAT },
		{ "shotgun", CAT_COMBAT }, { "smg", CAT_COMBAT }, { "bullet", CAT_COMBAT }, { "cartridge", CAT_COMBAT },
		{ "helmet", CAT_COMBAT }, { "chestplate", CAT_COMBAT }, { "leggings", CAT_COMBAT }, { "boots", CAT_COMBAT },
		{ "shield", CAT_COMBAT }, { "gun_", CAT_COMBAT }, { "case", CAT_COMBAT }, { "primer", CAT_COMBAT },
		{ "mould", CAT_COMBAT }, { "turret", CAT_COMBAT }, { "powder", CAT_COMBAT }, { "shot", CAT_COMBAT },
		{ "aramid", CAT_COMBAT }, { "plate_carrier", CAT_COMBAT }, { "suppressor", CAT_COMBAT }, { "ear_", CAT_COMBAT }, { "muzzle_", CAT_COMBAT }, { "gas_m", CAT_COMBAT }, { "scope", CAT_COMBAT },
		{ "canister", CAT_OIL }, { "oil", CAT_OIL }, { "plastic", CAT_OIL }, { "rubber", CAT_OIL }, { "bitumen", CAT_OIL },
		{ "acid", CAT_OIL }, { "ammonia", CAT_OIL }, { "refinery", CAT_OIL }, { "pumpjack", CAT_OIL }, { "pipe", CAT_OIL },
		{ "tank", CAT_OIL }, { "crude", CAT_OIL }, { "fiberglass", CAT_OIL }, { "distillation", CAT_OIL },
		{ "cracker", CAT_OIL }, { "chemical", CAT_OIL }, { "frack", CAT_OIL }, { "rdx", CAT_OIL },
		{ "generator", CAT_MACHINES }, { "turbine", CAT_MACHINES }, { "battery", CAT_MACHINES }, { "cable", CAT_MACHINES },
		{ "wire", CAT_MACHINES }, { "solar", CAT_MACHINES }, { "transformer", CAT_MACHINES }, { "inserter", CAT_MACHINES },
		{ "conveyor", CAT_MACHINES }, { "belt", CAT_MACHINES }, { "furnace", CAT_MACHINES }, { "press", CAT_MACHINES },
		{ "bench", CAT_MACHINES }, { "mill", CAT_MACHINES }, { "crusher", CAT_MACHINES }, { "pole", CAT_MACHINES },
		{ "breaker", CAT_MACHINES }, { "crafter", CAT_MACHINES }, { "lamp", CAT_MACHINES }, { "light", CAT_MACHINES },
		{ "motor", CAT_MACHINES }, { "engine", CAT_VEHICLES }, { "tire", CAT_VEHICLES }, { "truck", CAT_VEHICLES },
		{ "boat", CAT_VEHICLES }, { "cart", CAT_VEHICLES }, { "rail", CAT_VEHICLES }, { "atv", CAT_VEHICLES },
		{ "motorcycle", CAT_VEHICLES }, { "trailer", CAT_VEHICLES }, { "rocket", CAT_VEHICLES }, { "locomotive", CAT_VEHICLES },
		{ "seed", CAT_FOOD }, { "wheat", CAT_FOOD }, { "corn", CAT_FOOD }, { "potato", CAT_FOOD }, { "berry", CAT_FOOD },
		{ "pumpkin", CAT_FOOD }, { "cotton", CAT_FOOD }, { "rapeseed", CAT_FOOD }, { "farmland", CAT_FOOD },
		{ "hoe", CAT_FOOD }, { "compost", CAT_FOOD }, { "fertil", CAT_FOOD }, { "egg", CAT_FOOD }, { "milk", CAT_FOOD },
		{ "log", CAT_NATURE }, { "leaves", CAT_NATURE }, { "sapling", CAT_NATURE }, { "ore", CAT_NATURE },
		{ "raw_", CAT_NATURE }, { "dirt", CAT_NATURE }, { "sand", CAT_NATURE }, { "gravel", CAT_NATURE },
		{ "grass", CAT_NATURE }, { "flower", CAT_NATURE }, { "fern", CAT_NATURE }, { "poppy", CAT_NATURE },
		{ "snow", CAT_NATURE }, { "ice", CAT_NATURE }, { "clay", CAT_NATURE }, { "ash", CAT_NATURE }, { "crystal", CAT_NATURE },
	};
	guint i;

	(void)self;
	for (i = 0; i < G_N_ELEMENTS(words); i++)
		if (strstr(d->name, words[i].word) != NULL)
			return words[i].cat;
	if (d->kind == CRAFT_ITEM_KIND_FOOD)
		return CAT_FOOD;
	if (d->kind == CRAFT_ITEM_KIND_TOOL)
		return CAT_TOOLS;
	if (d->kind == CRAFT_ITEM_KIND_BLOCK)
		return CAT_BUILDING;
	return CAT_TOOLS;
}

/* can the player make @name from what they hold now (one run of any
 * crafting recipe for it)? */
static gboolean
can_make_now(
	CraftClient *self,
	GHashTable  *have,
	const gchar *name
){
	GPtrArray *making = craft_recipe_index_making(self->recipe_index, name);
	guint i;
	guint k;

	for (i = 0; making != NULL && i < making->len; i++)
	{
		const CraftRecipeEntry *e = g_ptr_array_index(making, i);
		gboolean ok = !craft_recipe_kind_is_source(e->kind) && e->kind != CRAFT_RECIPE_KIND_REFINE;

		for (k = 0; ok && k < e->inputs->len; k++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->inputs, k);

			if (p->name[0] == '#')
			{
				GPtrArray *m = craft_recipe_index_tag_members(self->recipe_index, p->name);
				guint64 all = 0;
				guint j;

				/* (0.97) two oak and a birch log are three logs */
				for (j = 0; m != NULL && j < m->len; j++)
					all += GPOINTER_TO_UINT(g_hash_table_lookup(have, g_ptr_array_index(m, j)));
				ok = all >= p->count;
			}
			else
				ok = GPOINTER_TO_UINT(g_hash_table_lookup(have, p->name)) >= p->count;
		}
		if (ok && e->tool[0] != '\0')
			ok = GPOINTER_TO_UINT(g_hash_table_lookup(have, e->tool)) > 0;
		if (ok)
			return TRUE;
	}
	return FALSE;
}

/* ── the search results ──────────────────────────────────────────────── */

typedef struct
{
	const gchar *name;
	gint         score;
	guint        order;
} Hit;

static gint
hit_cmp(
	gconstpointer a,
	gconstpointer b
){
	const Hit *x = a;
	const Hit *y = b;

	if (x->score != y->score)
		return y->score - x->score;
	return (gint)x->order - (gint)y->order;
}

/* refills the results from the query, the tab and the filters */
static void
refresh_results(
	CraftClient *self
){
	g_autoptr(GArray) hits = g_array_new(FALSE, FALSE, sizeof(Hit));
	g_autoptr(GHashTable) have = NULL;
	guint i;

	g_ptr_array_set_size(self->book_results, 0);
	if (self->items == NULL || self->recipe_index == NULL)
		return;
	if (self->book_can_make)
		have = have_table(self);
	for (i = 1; i < craft_item_registry_get_count(self->items); i++)
	{
		const CraftItemDef *d = craft_item_registry_get(self->items, (guint16)i);
		g_autofree gchar *label = NULL;
		Hit h;

		if (d == NULL || (self->parts != NULL && craft_parts_whole(self->parts, (guint16)i) != i) || g_str_has_prefix(d->name, "wreck_"))
			continue;
		if (self->book_tab != CAT_ALL && category_of(self, d) != (Category)self->book_tab)
			continue;
		if (self->book_unlocked_only && is_locked(self, d->name))
			continue;
		if (self->book_can_make && !can_make_now(self, have, d->name))
			continue;
		label = label_of(d->name);
		h.name = d->name;
		h.score = craft_recipe_search_score(self->book_query->str, d->name, label);
		h.order = i;
		if (h.score >= 0)
			g_array_append_val(hits, h);
	}
	g_array_sort(hits, hit_cmp);
	for (i = 0; i < hits->len; i++)
		g_ptr_array_add(self->book_results, (gpointer)g_array_index(hits, Hit, i).name);
	self->book_scroll = 0;
	self->book_cursor = 0;
	self->book_results_dirty = FALSE;
}

/* ── navigation ──────────────────────────────────────────────────────── */

/* shows @name in the middle column, remembering where the player was */
static void
navigate(
	CraftClient *self,
	const gchar *name
){
	if (name == NULL || name[0] == '\0' || g_strcmp0(name, self->book_selected) == 0)
		return;
	/* a new branch drops the forward history */
	while (self->book_history->len > self->book_history_pos + 1)
		g_ptr_array_remove_index(self->book_history, self->book_history->len - 1);
	if (self->book_history->len >= MAX_HISTORY)
		g_ptr_array_remove_index(self->book_history, 0);
	g_ptr_array_add(self->book_history, g_strdup(name));
	self->book_history_pos = self->book_history->len - 1;
	g_free(self->book_selected);
	self->book_selected = g_strdup(name);
	self->book_variant = 0;
	self->book_view = 0;
	craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
}

static void
go_history(
	CraftClient *self,
	gint         delta
){
	gint pos = (gint)self->book_history_pos + delta;

	if (pos < 0 || pos >= (gint)self->book_history->len)
		return;
	self->book_history_pos = (guint)pos;
	g_free(self->book_selected);
	self->book_selected = g_strdup(g_ptr_array_index(self->book_history, pos));
	self->book_variant = 0;
}

/**
 * craft_client_recipes_open: (skip)
 * @self: a client
 * @name: (nullable): an item to show, or %NULL for the last one
 *
 * Opens the recipe book.
 */
void
craft_client_recipes_open(
	CraftClient *self,
	const gchar *name
){
	if (self->recipe_index == NULL)
	{
		craft_client_add_chat(self, "The recipe book is not ready yet: this server has not sent its recipes.");
		return;
	}
	self->book_open = TRUE;
	self->book_results_dirty = TRUE;
	if (name != NULL)
		navigate(self, name);
	/* the key that opened the book is not typed into its search */
	while (craft_ui_char() > 0)
		;
}

/* ── the tracker ─────────────────────────────────────────────────────── */

/* where this world's goals are kept: one file per world or server */
static gchar *
tracked_path(
	CraftClient *self
){
	g_autofree gchar *id = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *file = NULL;
	gchar *p;

	if (self->integrated != NULL && craft_server_get_world_dir(self->integrated) != NULL)
		id = g_strconcat("world-", craft_server_get_world_dir(self->integrated), NULL);
	else if (self->address != NULL)
		id = g_strconcat("server-", self->address, NULL);
	else
		id = g_strdup("default");
	/* a file name: the id's last 48 characters made safe (letters, digits,
	 * dot, dash, underscore) and a hash of the whole id, so two worlds whose
	 * long paths look alike never share a file */
	hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, id, -1);
	hash[16] = '\0';
	for (p = id; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_')
			*p = '_';
	file = g_strdup_printf("%s-%s", strlen(id) > 48 ? id + strlen(id) - 48 : id, hash);
	return g_build_filename(g_get_user_data_dir(), "librecraft", "tracked", file, NULL);
}

/* a name we write into the tracker file: identifiers only */
static gboolean
plain_name(
	const gchar *s
){
	const gchar *p;

	if (s == NULL || s[0] == '\0' || strlen(s) > 64)
		return FALSE;
	for (p = s; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '_')
			return FALSE;
	return TRUE;
}

/**
 * craft_client_recipes_save_tracked: (skip)
 * @self: a client
 *
 * Writes the tracked goals (a missing directory is made).  Failures are
 * logged: the tracker is a convenience, never worth stopping play for.
 */
void
craft_client_recipes_save_tracked(
	CraftClient *self
){
	g_autofree gchar *base = tracked_path(self);
	g_autofree gchar *path = g_strconcat(base, ".yaml", NULL);
	g_autofree gchar *dir = g_path_get_dirname(path);
	g_autoptr(GString) out = g_string_new("# librecraft: the recipe tracker's goals for this world (0.45)\ntracked:\n");
	g_autoptr(GError) error = NULL;
	guint i;

	if (self->tracked == NULL)
		return;
	for (i = 0; i < self->tracked->len; i++)
	{
		CraftClientTracked *t = g_ptr_array_index(self->tracked, i);
		GHashTableIter it;
		gpointer key;
		gpointer value;
		gboolean first = TRUE;

		if (!plain_name(t->goal))
			continue;
		g_string_append_printf(out, "  - { goal: %s, count: %u, collapsed: %s, choices: {", t->goal, t->count,
		                       t->collapsed ? "true" : "false");
		g_hash_table_iter_init(&it, t->choices);
		while (g_hash_table_iter_next(&it, &key, &value))
		{
			if (!plain_name(key))
				continue;
			g_string_append_printf(out, "%s %s: %u", first ? "" : ",", (const gchar *)key, GPOINTER_TO_UINT(value));
			first = FALSE;
		}
		g_string_append(out, " } }\n");
	}
	if (g_mkdir_with_parents(dir, 0700) != 0 || !g_file_set_contents(path, out->str, (gssize)out->len, &error))
		g_warning("recipe tracker: cannot save %s: %s", path, error != NULL ? error->message : g_strerror(errno));
}

/**
 * craft_client_recipes_load_tracked: (skip)
 * @self: a client
 *
 * Reads this world's tracked goals.  A broken file is ignored with a
 * warning (the goals start empty).
 */
void
craft_client_recipes_load_tracked(
	CraftClient *self
){
	g_autofree gchar *base = tracked_path(self);
	g_autofree gchar *path = g_strconcat(base, ".yaml", NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) error = NULL;
	YamlNode *root;
	YamlSequence *list;
	guint i;

	g_ptr_array_set_size(self->tracked, 0);
	if (!g_file_test(path, G_FILE_TEST_EXISTS))
		return;
	if (!yaml_parser_load_from_file(parser, path, &error))
	{
		g_warning("recipe tracker: ignoring %s: %s", path, error->message);
		return;
	}
	root = yaml_parser_get_root(parser);
	list = (root != NULL && yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
	       ? yaml_mapping_get_sequence_member(yaml_node_get_mapping(root), "tracked") : NULL;
	for (i = 0; list != NULL && i < yaml_sequence_get_length(list) && self->tracked->len < MAX_TRACKED; i++)
	{
		YamlMapping *m = yaml_sequence_get_mapping_element(list, i);
		YamlMapping *choices = (m != NULL) ? yaml_mapping_get_mapping_member(m, "choices") : NULL;
		const gchar *goal = (m != NULL && yaml_mapping_has_member(m, "goal")) ? yaml_mapping_get_string_member(m, "goal") : NULL;
		CraftClientTracked *t;
		guint k;

		if (!plain_name(goal))
			continue;
		t = tracked_new(goal, (guint)CLAMP(yaml_mapping_get_int_member(m, "count"), 1, 9999));
		t->collapsed = yaml_mapping_has_member(m, "collapsed") && yaml_mapping_get_boolean_member(m, "collapsed");
		for (k = 0; choices != NULL && k < yaml_mapping_get_size(choices); k++)
		{
			YamlNode *v = yaml_mapping_get_value(choices, k);

			if (plain_name(yaml_mapping_get_key(choices, k)) && v != NULL && yaml_node_get_node_type(v) == YAML_NODE_SCALAR)
				g_hash_table_insert(t->choices, g_strdup(yaml_mapping_get_key(choices, k)),
				                    GUINT_TO_POINTER((guint)g_ascii_strtoull(yaml_node_get_string(v), NULL, 10)));
		}
		g_ptr_array_add(self->tracked, t);
	}
	self->replan_at = 0.0;
}

/* pins @count of @name (adding to a goal already tracked) */
static void
track(
	CraftClient *self,
	const gchar *name,
	guint        count
){
	CraftClientTracked *t;
	g_autofree gchar *label = label_of(name);
	guint i;

	for (i = 0; i < self->tracked->len; i++)
	{
		t = g_ptr_array_index(self->tracked, i);
		if (g_strcmp0(t->goal, name) == 0)
		{
			t->count = MIN(t->count + count, 9999u);
			goto saved;
		}
	}
	if (self->tracked->len >= MAX_TRACKED)
	{
		craft_client_add_chat(self, "The tracker is full: finish or remove a goal first.");
		return;
	}
	t = tracked_new(name, count);
	g_ptr_array_add(self->tracked, t);
saved:
	self->replan_at = 0.0;
	craft_client_recipes_save_tracked(self);
	g_free(self->track_toast);
	self->track_toast = g_strdup_printf("Tracking %u x %s", count, label);
	self->track_toast_until = GetTime() + TOAST_SECONDS;
}

/* re-resolves every goal against what the player has now; toasts when a
 * goal becomes craftable or done (a done goal leaves the tracker) */
static void
replan(
	CraftClient *self
){
	g_autoptr(GHashTable) have = NULL;
	g_autoptr(GHashTable) locked = NULL;
	gboolean changed = FALSE;
	guint i;

	if (self->recipe_index == NULL || self->tracked->len == 0 || GetTime() < self->replan_at)
		return;
	self->replan_at = GetTime() + REPLAN_SECONDS;
	have = have_table(self);
	locked = locked_table(self);
	for (i = 0; i < self->tracked->len;)
	{
		CraftClientTracked *t = g_ptr_array_index(self->tracked, i);
		gboolean ready;

		craft_recipe_plan_free(t->plan);
		t->plan = craft_recipe_index_plan(self->recipe_index, t->goal, t->count, have, t->choices, locked);
		if (t->plan->done)
		{
			g_autofree gchar *label = label_of(t->goal);

			g_free(self->track_toast);
			self->track_toast = g_strdup_printf("Done: %u x %s", t->count, label);
			self->track_toast_until = GetTime() + TOAST_SECONDS;
			craft_client_audio_play(self, CRAFT_SOUND_COINS, NULL);
			g_ptr_array_remove_index(self->tracked, i);
			changed = TRUE;
			continue;
		}
		/* the goal's own step (the last) is ready: it can be made now */
		ready = t->plan->steps->len > 0 &&
		        ((CraftRecipePlanStep *)g_ptr_array_index(t->plan->steps, t->plan->steps->len - 1))->ready &&
		        g_strcmp0(((CraftRecipePlanStep *)g_ptr_array_index(t->plan->steps, t->plan->steps->len - 1))->name, t->goal) == 0;
		if (ready && !t->craftable)
		{
			g_autofree gchar *label = label_of(t->goal);

			g_free(self->track_toast);
			self->track_toast = g_strdup_printf("You can make %s now", label);
			self->track_toast_until = GetTime() + TOAST_SECONDS;
			craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
		}
		t->craftable = ready;
		i++;
	}
	if (changed)
		craft_client_recipes_save_tracked(self);
}

/* ── RECIPES ─────────────────────────────────────────────────────────── */

/**
 * craft_client_recipes_packet: (skip)
 * @self: a client
 * @body: a RECIPES body
 *
 * Takes the server's recipe index, and this world's tracked goals.
 */
void
craft_client_recipes_packet(
	CraftClient *self,
	GVariant    *body
){
	g_autoptr(GVariant) index = g_variant_get_child_value(body, 0);
	g_autoptr(GError) error = NULL;
	CraftRecipeIndex *fresh = craft_recipe_index_deserialize(index, &error);

	if (fresh == NULL)
	{
		g_warning("recipe book: %s", error->message);
		return;
	}
	/* the results and plans point into the old index: drop them first */
	g_ptr_array_set_size(self->book_results, 0);
	self->book_cursor = 0;
	self->book_variant = 0;
	g_ptr_array_set_size(self->tracked, 0);
	g_clear_object(&self->recipe_index);
	self->recipe_index = fresh;
	self->book_results_dirty = TRUE;
	if (self->config != NULL)
		self->tracker_hud = craft_config_get_boolean(self->config, "client.recipes.hud_tracker");
	craft_client_recipes_load_tracked(self);
	/* what the command line asked for (scripted screenshots) */
	if (self->pending_track != NULL)
	{
		guint i;

		for (i = 0; self->pending_track[i] != NULL; i++)
			if (plain_name(self->pending_track[i]))
				track(self, self->pending_track[i], 1);
		g_clear_pointer(&self->pending_track, g_strfreev);
		g_clear_pointer(&self->track_toast, g_free);
	}
	if (self->pending_book_item != NULL || self->pending_book_query != NULL)
	{
		craft_client_recipes_open(self, self->pending_book_item);
		if (self->pending_book_query != NULL)
		{
			g_string_assign(self->book_query, self->pending_book_query);
			self->book_results_dirty = TRUE;
		}
		g_clear_pointer(&self->pending_book_item, g_free);
		g_clear_pointer(&self->pending_book_query, g_free);
	}
}

/**
 * craft_client_recipes_init: (skip)
 * @self: a client
 */
void
craft_client_recipes_init(
	CraftClient *self
){
	self->book_query = g_string_new(NULL);
	self->book_results = g_ptr_array_new();
	self->book_history = g_ptr_array_new_with_free_func(g_free);
	self->tracked = g_ptr_array_new_with_free_func(tracked_free);
	self->tracker_hud = TRUE;
	self->book_unlocked_only = FALSE;
}

/**
 * craft_client_recipes_free: (skip)
 * @self: a client
 *
 * Leaving a world: the index and the goals go (the goals were saved).
 */
void
craft_client_recipes_free(
	CraftClient *self
){
	g_clear_object(&self->recipe_index);
	if (self->tracked != NULL)
		g_ptr_array_set_size(self->tracked, 0);
	if (self->book_results != NULL)
		g_ptr_array_set_size(self->book_results, 0);
	if (self->book_history != NULL)
		g_ptr_array_set_size(self->book_history, 0);
	self->book_history_pos = 0;
	g_clear_pointer(&self->book_selected, g_free);
	g_clear_pointer(&self->track_toast, g_free);
	self->book_open = FALSE;
}

/**
 * craft_client_recipes_shutdown: (skip)
 * @self: a client
 */
void
craft_client_recipes_shutdown(
	CraftClient *self
){
	craft_client_recipes_free(self);
	if (self->book_query != NULL)
		g_string_free(self->book_query, TRUE);
	self->book_query = NULL;
	g_clear_pointer(&self->book_results, g_ptr_array_unref);
	g_clear_pointer(&self->book_history, g_ptr_array_unref);
	g_clear_pointer(&self->tracked, g_ptr_array_unref);
}

/* ── keys ────────────────────────────────────────────────────────────── */

/**
 * craft_client_recipes_input: (skip)
 * @self: a client with the book open
 *
 * Typing goes to the search box.  Arrows move through the results and
 * Enter opens one; Escape cancels the count prompt, else goes back one
 * page, else closes; the book key closes it while the search box is empty
 * (otherwise its letter is typed).
 */
void
craft_client_recipes_input(
	CraftClient *self
){
	gint c;
	guint cols = MAX(self->book_cols, 1u);

	/* the count prompt for Track takes digits */
	if (self->book_track_prompt)
	{
		craft_ui_text(TextFormat("%u", self->book_track_count), FALSE);
		while ((c = craft_ui_char()) > 0)
			if (c >= '0' && c <= '9' && self->book_track_count < 1000)
				self->book_track_count = self->book_track_count * 10 + (guint)(c - '0');
		if (craft_ui_key_pressed(KEY_BACKSPACE))
			self->book_track_count /= 10;
		if (craft_ui_key_pressed(KEY_ENTER) || craft_ui_key_pressed(KEY_KP_ENTER))
		{
			if (self->book_selected != NULL)
				track(self, self->book_selected, MAX(self->book_track_count, 1u));
			self->book_track_prompt = FALSE;
		}
		if (craft_ui_key_pressed(KEY_ESCAPE))
			self->book_track_prompt = FALSE;
		return;
	}
	craft_ui_text(self->book_query->str, FALSE);
	/* (0.70) a pad's bumpers go through the categories */
	if (craft_ui_tab() != 0)
	{
		self->book_tab = (self->book_tab + N_CATS + (guint)craft_ui_tab()) % N_CATS;
		self->book_results_dirty = TRUE;
	}
	if (craft_ui_key_pressed(KEY_ESCAPE) || self->dead)
	{
		if (self->book_history_pos > 0 && !self->dead)
			go_history(self, -1);
		else
			self->book_open = FALSE;
		return;
	}
	if (self->book_query->len == 0 && craft_client_key_pressed(self, CRAFT_KEY_RECIPE_BOOK))
	{
		self->book_open = FALSE;
		while (craft_ui_char() > 0)
			;
		return;
	}
	while ((c = craft_ui_char()) > 0)
	{
		if (c >= 32 && c < 127 && self->book_query->len < MAX_QUERY)
		{
			g_string_append_c(self->book_query, (gchar)c);
			self->book_results_dirty = TRUE;
		}
	}
	if ((craft_ui_key_pressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && self->book_query->len > 0)
	{
		g_string_truncate(self->book_query, self->book_query->len - 1);
		self->book_results_dirty = TRUE;
	}
	if (self->book_results->len > 0)
	{
		gint cur = (gint)self->book_cursor;

		if (craft_ui_key_pressed(KEY_RIGHT) || IsKeyPressedRepeat(KEY_RIGHT))
			cur++;
		if (craft_ui_key_pressed(KEY_LEFT) || IsKeyPressedRepeat(KEY_LEFT))
			cur--;
		if (craft_ui_key_pressed(KEY_DOWN) || IsKeyPressedRepeat(KEY_DOWN))
			cur += (gint)cols;
		if (craft_ui_key_pressed(KEY_UP) || IsKeyPressedRepeat(KEY_UP))
			cur -= (gint)cols;
		self->book_cursor = (guint)CLAMP(cur, 0, (gint)self->book_results->len - 1);
		/* keep the cursor's row on screen */
		if (self->book_cursor / cols < self->book_scroll)
			self->book_scroll = self->book_cursor / cols;
		if (self->book_rows > 0 && self->book_cursor / cols >= self->book_scroll + self->book_rows)
			self->book_scroll = self->book_cursor / cols - self->book_rows + 1;
		if (craft_ui_key_pressed(KEY_ENTER) || craft_ui_key_pressed(KEY_KP_ENTER))
			navigate(self, g_ptr_array_index(self->book_results, self->book_cursor));
	}
	if (IsMouseButtonPressed(MOUSE_BUTTON_SIDE))
		go_history(self, -1);
	if (IsMouseButtonPressed(MOUSE_BUTTON_EXTRA))
		go_history(self, 1);
}

/* ── drawing helpers ─────────────────────────────────────────────────── */

/* whether the pointer is on something that can be clicked, which a
 * gamepad's d-pad can then find (0.70) */
static gboolean
over(
	Rectangle r
){
	craft_ui_target(r);
	return CheckCollisionPointRec(craft_ui_mouse(), r);
}

/* a flat button; TRUE when it was clicked this frame */
static gboolean
button(
	const gchar *text,
	gint         x,
	gint         y,
	gint         h,
	gint         scale,
	gboolean     on,
	gint        *out_w
){
	gint fs = 9 * scale;
	gint w = MeasureText(text, fs) + 10 * scale;
	Rectangle r = { (gfloat)x, (gfloat)y, (gfloat)w, (gfloat)h };
	gboolean hover = over(r);

	DrawRectangleRec(r, on ? (Color){ 70, 110, 160, 255 } : hover ? (Color){ 70, 74, 86, 255 } : (Color){ 48, 52, 62, 255 });
	DrawRectangleLinesEx(r, 1.0f, (Color){ 20, 22, 28, 255 });
	DrawText(text, x + 5 * scale, y + (h - fs) / 2, fs, (Color){ 235, 235, 240, 255 });
	if (out_w != NULL)
		*out_w = w;
	return hover && craft_ui_pressed(MOUSE_BUTTON_LEFT);
}

/* an ingredient or output slot: icon, count, have-badge; a click opens it.
 * Tags cycle through their members once a second. */
static void
part_slot(
	CraftClient *self,
	const gchar *name,
	guint        count,
	guint        need,
	gint         x,
	gint         y,
	gint         size,
	gint         scale,
	const gchar **hover_name
){
	Rectangle r = { (gfloat)x, (gfloat)y, (gfloat)size, (gfloat)size };
	const gchar *shown = name;
	gboolean hover;

	DrawRectangleRec(r, (Color){ 36, 38, 46, 255 });
	DrawRectangleLinesEx(r, 1.0f, (Color){ 16, 16, 20, 255 });
	if (name == NULL || name[0] == '\0')
		return;
	if (name[0] == '#')
	{
		GPtrArray *m = craft_recipe_index_tag_members(self->recipe_index, name);

		if (m != NULL && m->len > 0)
			shown = g_ptr_array_index(m, (guint)GetTime() % m->len);
	}
	draw_name_icon(self, shown, x + scale, y + scale, size - 2 * scale);
	if (count > 1)
		draw_count(x, y, size, count, scale, RAYWHITE);
	/* the have-badge: green with enough for this card, red when short */
	if (need > 0)
	{
		guint have = have_count(self, shown);
		Color c = have >= need ? (Color){ 70, 190, 100, 255 } : (Color){ 210, 70, 60, 255 };

		DrawRectangle(x + 1, y + 1, 5 * scale, 5 * scale, c);
	}
	hover = over(r);
	if (hover)
	{
		DrawRectangleLinesEx(r, (gfloat)MAX(1, scale), (Color){ 240, 200, 90, 255 });
		*hover_name = name;
		if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
			navigate(self, shown);
	}
}

/* the name and count of the hovered slot, beside the mouse */
static void
tooltip(
	CraftClient *self,
	const gchar *name,
	gint         scale
){
	g_autofree gchar *label = label_of(name);
	g_autofree gchar *line = NULL;
	Vector2 m = craft_ui_mouse();
	gint fs = 9 * scale;
	guint have;
	gint w;
	gint x;

	if (name == NULL)
		return;
	have = (name[0] == '#') ? 0 : have_count(self, name);
	line = (name[0] == '#') ? g_strdup_printf("%s (click: show one)", label)
	                        : g_strdup_printf("%s   you have %u%s", label, have, is_locked(self, name) ? "   (locked)" : "");
	w = MeasureText(line, fs) + 12;
	x = MIN((gint)m.x + 14, self->width - w);
	DrawRectangle(x, (gint)m.y + 14, w, fs + 10, (Color){ 0, 0, 0, 230 });
	DrawText(line, x + 6, (gint)m.y + 19, fs, (Color){ 250, 240, 200, 255 });
}

/* ── the three columns ───────────────────────────────────────────────── */

static void
draw_left(
	CraftClient  *self,
	Rectangle     col,
	gint          scale,
	const gchar **hover_name
){
	gint fs = 9 * scale;
	gint x = (gint)col.x;
	gint y = (gint)col.y;
	gint bh = 14 * scale;
	gint cell = 24 * scale;
	gint w;
	guint cols;
	guint rows;
	guint i;

	/* the search box: it always has the focus */
	DrawRectangle(x, y, (gint)col.width, 18 * scale, (Color){ 22, 24, 30, 255 });
	DrawRectangleLines(x, y, (gint)col.width, 18 * scale, (Color){ 110, 140, 190, 255 });
	if (over((Rectangle){ (gfloat)x, (gfloat)y, col.width, 18.0f * scale }) && craft_ui_pressed(MOUSE_BUTTON_LEFT))
		craft_ui_keyboard_show();
	if (self->book_query->len == 0)
		DrawText("Type to search every item...", x + 5 * scale, y + 5 * scale, fs, (Color){ 120, 124, 135, 255 });
	else
	{
		DrawText(self->book_query->str, x + 5 * scale, y + 5 * scale, fs, RAYWHITE);
		if (((gint)(GetTime() * 2.0)) % 2 == 0)
			DrawText("_", x + 6 * scale + MeasureText(self->book_query->str, fs), y + 5 * scale, fs, RAYWHITE);
	}
	y += 22 * scale;

	/* the category tabs, wrapping */
	{
		gint tx = x;

		for (i = 0; i < N_CATS; i++)
		{
			gint tw = MeasureText(cat_names[i], fs) + 10 * scale;

			if (tx + tw > x + (gint)col.width)
			{
				tx = x;
				y += bh + 2 * scale;
			}
			if (button(cat_names[i], tx, y, bh, scale, self->book_tab == i, &w))
			{
				self->book_tab = i;
				self->book_results_dirty = TRUE;
			}
			tx += w + 2 * scale;
		}
		y += bh + 4 * scale;
	}
	/* the filters */
	if (button(self->book_can_make ? "[x] I can make it now" : "[ ] I can make it now", x, y, bh, scale, self->book_can_make, &w))
	{
		self->book_can_make = !self->book_can_make;
		self->book_results_dirty = TRUE;
	}
	if (button(self->book_unlocked_only ? "[x] Unlocked only" : "[ ] Unlocked only", x + w + 4 * scale, y, bh, scale,
	           self->book_unlocked_only, NULL))
	{
		self->book_unlocked_only = !self->book_unlocked_only;
		self->book_results_dirty = TRUE;
	}
	y += bh + 4 * scale;
	if (self->book_results_dirty)
		refresh_results(self);
	DrawText(TextFormat("%u items   (arrows + Enter, or click)", self->book_results->len), x, y, 8 * scale,
	         (Color){ 150, 155, 170, 255 });
	y += 12 * scale;

	/* the grid of results */
	cols = MAX(1u, (guint)(col.width / cell));
	rows = MAX(1u, (guint)(((gint)(col.y + col.height) - y) / cell));
	self->book_cols = cols;
	self->book_rows = rows;
	if (CheckCollisionPointRec(craft_ui_mouse(), col) && craft_ui_wheel() != 0.0f)
	{
		gint s = (gint)self->book_scroll - (craft_ui_wheel() > 0.0f ? 1 : -1);
		gint max = MAX(0, (gint)((self->book_results->len + cols - 1) / cols) - (gint)rows);

		self->book_scroll = (guint)CLAMP(s, 0, max);
	}
	for (i = self->book_scroll * cols; i < self->book_results->len && i < (self->book_scroll + rows) * cols; i++)
	{
		const gchar *name = g_ptr_array_index(self->book_results, i);
		guint k = i - self->book_scroll * cols;
		gint cx = x + (gint)(k % cols) * cell;
		gint cy = y + (gint)(k / cols) * cell;
		Rectangle r = { (gfloat)cx, (gfloat)cy, (gfloat)(cell - scale), (gfloat)(cell - scale) };
		gboolean sel = g_strcmp0(name, self->book_selected) == 0;

		DrawRectangleRec(r, sel ? (Color){ 70, 110, 160, 255 } : (Color){ 38, 40, 48, 255 });
		draw_name_icon(self, name, cx + 2 * scale, cy + 2 * scale, cell - 5 * scale);
		if (is_locked(self, name))
			DrawRectangleRec(r, (Color){ 0, 0, 0, 120 });
		if (i == self->book_cursor)
			DrawRectangleLinesEx(r, (gfloat)MAX(1, scale), (Color){ 240, 200, 90, 255 });
		if (over(r))
		{
			*hover_name = name;
			if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
			{
				self->book_cursor = i;
				navigate(self, name);
			}
		}
	}
}

/* one recipe, drawn the way it is made; returns the height used */
static gint
draw_card(
	CraftClient            *self,
	const CraftRecipeEntry *e,
	gint                    x,
	gint                    y,
	gint                    width,
	gint                    scale,
	const gchar           **hover_name
){
	gint fs = 9 * scale;
	gint slot = 22 * scale;
	gint y0 = y;
	guint i;

	/* where it is made */
	DrawText(TextFormat("%s: %s", craft_recipe_kind_is_source(e->kind) ? "From" : "Made at", e->station_label), x, y, fs,
	         (Color){ 150, 200, 255, 255 });
	y += fs + 6 * scale;

	if (e->kind == CRAFT_RECIPE_KIND_SHAPED || e->kind == CRAFT_RECIPE_KIND_SHAPELESS)
	{
		/* the grid as it is laid out: a pattern exactly, ingredients in order */
		guint gw = (e->kind == CRAFT_RECIPE_KIND_SHAPED) ? MAX(e->width, 1u) : (e->inputs->len > 4 ? 3u : 2u);
		guint gh = (e->kind == CRAFT_RECIPE_KIND_SHAPED) ? MAX(e->height, 1u) : (e->inputs->len > 4 ? 3u : 2u);
		guint r;
		guint c;
		guint flat = 0;
		guint flat_k = 0;

		for (r = 0; r < gh; r++)
			for (c = 0; c < gw; c++)
			{
				const gchar *name = "";

				if (e->kind == CRAFT_RECIPE_KIND_SHAPED)
					name = e->cells[r * 3 + c] != NULL ? e->cells[r * 3 + c] : "";
				else
				{
					/* shapeless: each ingredient as many times as it is needed */
					while (flat < e->inputs->len && flat_k >= ((CraftRecipePart *)g_ptr_array_index(e->inputs, flat))->count)
					{
						flat++;
						flat_k = 0;
					}
					if (flat < e->inputs->len)
					{
						name = ((CraftRecipePart *)g_ptr_array_index(e->inputs, flat))->name;
						flat_k++;
					}
				}
				part_slot(self, name, 1, 0, x + (gint)c * slot, y + (gint)r * slot, slot, scale, hover_name);
			}
		/* the arrow and the result */
		{
			const CraftRecipePart *out = g_ptr_array_index(e->outputs, 0);
			gint ax = x + (gint)gw * slot + 6 * scale;
			gint ay = y + (gint)gh * slot / 2;

			DrawTriangle((Vector2){ (gfloat)(ax + 12 * scale), (gfloat)ay }, (Vector2){ (gfloat)ax, (gfloat)(ay - 6 * scale) },
			             (Vector2){ (gfloat)ax, (gfloat)(ay + 6 * scale) }, (Color){ 200, 200, 210, 255 });
			part_slot(self, out->name, out->count, 0, ax + 18 * scale, ay - slot / 2, slot, scale, hover_name);
		}
		y += (gint)gh * slot + 6 * scale;
		/* what it takes in all, with what the player has */
		for (i = 0; i < e->inputs->len; i++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->inputs, i);
			g_autofree gchar *label = label_of(p->name);
			guint have = (p->name[0] == '#') ? 0 : have_count(self, p->name);

			DrawText(TextFormat("%u x %s%s", p->count, label, p->name[0] == '#' ? "" : TextFormat("   (have %u)", have)),
			         x, y, 8 * scale, (p->name[0] == '#' || have >= p->count) ? (Color){ 170, 220, 170, 255 }
			                                                                 : (Color){ 230, 150, 140, 255 });
			y += 10 * scale;
		}
	}
	else if (craft_recipe_kind_is_source(e->kind))
	{
		/* a source: what it gives and where it is */
		gint sx = x;

		for (i = 0; i < e->inputs->len && e->kind != CRAFT_RECIPE_KIND_FOUND; i++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->inputs, i);

			part_slot(self, p->name, p->count, 0, sx, y, slot, scale, hover_name);
			sx += slot + 2 * scale;
		}
		if (e->kind != CRAFT_RECIPE_KIND_FOUND && e->inputs->len > 0)
		{
			DrawText("->", sx + 2 * scale, y + slot / 3, fs, RAYWHITE);
			sx += 16 * scale;
		}
		for (i = 0; i < e->outputs->len; i++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->outputs, i);

			part_slot(self, p->name, p->count, 0, sx, y, slot, scale, hover_name);
			sx += slot + 2 * scale;
		}
		y += slot + 4 * scale;
	}
	else
	{
		/* a machine card: inputs, the machine and its time, outputs */
		gint sx = x;
		gint per_row = MAX(1, (width - 20 * scale) / (slot + 2 * scale));
		gint n = 0;

		for (i = 0; i < e->inputs->len; i++, n++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->inputs, i);

			if (n > 0 && n % per_row == 0)
			{
				sx = x;
				y += slot + 2 * scale;
			}
			part_slot(self, p->name, p->count, p->count, sx, y, slot, scale, hover_name);
			sx += slot + 2 * scale;
		}
		if (e->tool[0] != '\0')
		{
			part_slot(self, e->tool, 1, 1, sx, y, slot, scale, hover_name);
			DrawText("tool", sx, y + slot, 7 * scale, (Color){ 170, 170, 180, 255 });
		}
		y += slot + 10 * scale;
		DrawText(e->seconds > 0.0 ? TextFormat("v  %.1f s%s", e->seconds, e->chance < 1.0 ? TextFormat(", %.0f %% chance", e->chance * 100.0) : "")
		                          : "v", x, y, fs, (Color){ 200, 200, 210, 255 });
		y += fs + 4 * scale;
		sx = x;
		n = 0;
		for (i = 0; i < e->outputs->len; i++, n++)
		{
			const CraftRecipePart *p = g_ptr_array_index(e->outputs, i);

			if (n > 0 && n % per_row == 0)
			{
				sx = x;
				y += slot + 2 * scale;
			}
			part_slot(self, p->name, p->count, 0, sx, y, slot, scale, hover_name);
			sx += slot + 2 * scale;
		}
		y += slot + 4 * scale;
		if (e->kind == CRAFT_RECIPE_KIND_REFINE || e->kind == CRAFT_RECIPE_KIND_FILL)
		{
			DrawText("fluid amounts are in mB (1000 mB fills a canister or a bucket)", x, y, 8 * scale,
			         (Color){ 150, 155, 170, 255 });
			y += 10 * scale;
		}
	}
	/* a note: where a source is, a price, a pour height */
	if (e->note[0] != '\0')
	{
		DrawText(e->note, x, y, 8 * scale, (Color){ 210, 200, 160, 255 });
		y += 11 * scale;
	}
	return y - y0;
}

static void
draw_middle(
	CraftClient  *self,
	Rectangle     col,
	gint          scale,
	const gchar **hover_name
){
	gint fs = 9 * scale;
	gint x = (gint)col.x;
	gint y = (gint)col.y;
	gint bh = 14 * scale;
	g_autofree gchar *label = NULL;
	GPtrArray *list;
	const gchar *node_name = NULL;
	gint w;
	guint i;

	if (self->book_selected == NULL)
	{
		DrawText("Pick an item on the left to see how it is made.", x, y + 4 * scale, fs, (Color){ 190, 190, 200, 255 });
		DrawText("Click any ingredient to open its recipe; Back returns.", x, y + 18 * scale, fs, (Color){ 150, 150, 160, 255 });
		DrawText("Track pins a goal: what to gather, then what to make.", x, y + 32 * scale, fs,
		         (Color){ 150, 150, 160, 255 });
		return;
	}
	/* back, forward and the breadcrumb */
	if (button("<", x, y, bh, scale, FALSE, &w))
		go_history(self, -1);
	if (button(">", x + w + 2 * scale, y, bh, scale, FALSE, NULL))
		go_history(self, 1);
	{
		g_autoptr(GString) crumb = g_string_new(NULL);
		guint start = self->book_history_pos >= 4 ? self->book_history_pos - 4 : 0;

		if (start > 0)
			g_string_append(crumb, "... > ");
		for (i = start; i <= self->book_history_pos && i < self->book_history->len; i++)
		{
			g_autofree gchar *l = label_of(g_ptr_array_index(self->book_history, i));

			g_string_append_printf(crumb, "%s%s", i > start ? " > " : "", l);
		}
		while (crumb->len > 4 && MeasureText(crumb->str, 8 * scale) > (gint)col.width - 2 * w - 10 * scale)
			g_string_erase(crumb, 0, 1);
		DrawText(crumb->str, x + 2 * w + 8 * scale, y + 3 * scale, 8 * scale, (Color){ 170, 175, 190, 255 });
	}
	y += bh + 6 * scale;

	/* the item: big icon, name, what the player has, Track */
	label = label_of(self->book_selected);
	DrawRectangle(x, y, 34 * scale, 34 * scale, (Color){ 36, 38, 46, 255 });
	draw_name_icon(self, self->book_selected, x + 2 * scale, y + 2 * scale, 30 * scale);
	DrawText(label, x + 40 * scale, y + 2 * scale, 12 * scale, RAYWHITE);
	DrawText(TextFormat("you have %u", have_count(self, self->book_selected)), x + 40 * scale, y + 17 * scale, 8 * scale,
	         (Color){ 170, 175, 190, 255 });
	if (button("Track", x + 40 * scale + MAX(MeasureText(label, 12 * scale), 60 * scale) + 10 * scale, y + 2 * scale, bh,
	           scale, TRUE, &w))
	{
		self->book_track_prompt = TRUE;
		self->book_track_count = 1;
		craft_ui_keyboard_show();
	}
	y += 40 * scale;
	if (craft_recipe_index_locked_by(self->recipe_index, self->book_selected, NULL, &node_name) &&
	    is_locked(self, self->book_selected))
	{
		gint lw;

		DrawRectangle(x, y, (gint)col.width, bh + 4 * scale, (Color){ 90, 60, 20, 255 });
		DrawText(TextFormat("Locked: needs research \"%s\"", node_name), x + 4 * scale, y + 4 * scale, fs,
		         (Color){ 255, 220, 150, 255 });
		lw = MeasureText(TextFormat("Locked: needs research \"%s\"", node_name), fs);
		if (button("Open tech tree", x + lw + 12 * scale, y + 2 * scale, bh, scale, FALSE, NULL) && self->research != NULL)
		{
			self->book_open = FALSE;
			self->research_open = TRUE;
		}
		y += bh + 8 * scale;
	}

	/* How to make / Used in */
	{
		GPtrArray *making = craft_recipe_index_making(self->recipe_index, self->book_selected);
		GPtrArray *using = craft_recipe_index_using(self->recipe_index, self->book_selected);

		if (button(TextFormat("How to make (%u)", making != NULL ? making->len : 0), x, y, bh, scale, self->book_view == 0, &w))
		{
			self->book_view = 0;
			self->book_variant = 0;
		}
		if (button(TextFormat("Used in (%u)", using != NULL ? using->len : 0), x + w + 3 * scale, y, bh, scale,
		           self->book_view == 1, NULL))
		{
			self->book_view = 1;
			self->book_variant = 0;
		}
		list = self->book_view == 0 ? making : using;
	}
	y += bh + 6 * scale;
	if (list == NULL || list->len == 0)
	{
		DrawText(self->book_view == 0 ? "Nothing makes this: it is not made, only found or bought."
		                              : "Nothing uses this in a recipe.", x, y, fs, (Color){ 190, 190, 200, 255 });
		return;
	}
	self->book_variant = MIN(self->book_variant, list->len - 1);
	/* several ways: flip between them */
	if (list->len > 1)
	{
		gint nx = x;

		if (button("<", nx, y, bh, scale, FALSE, &w))
			self->book_variant = (self->book_variant + list->len - 1) % list->len;
		nx += w + 3 * scale;
		DrawText(TextFormat("%u of %u", self->book_variant + 1, list->len), nx, y + 3 * scale, fs, RAYWHITE);
		nx += MeasureText(TextFormat("%u of %u", self->book_variant + 1, list->len), fs) + 6 * scale;
		if (button(">", nx, y, bh, scale, FALSE, NULL))
			self->book_variant = (self->book_variant + 1) % list->len;
		if (CheckCollisionPointRec(craft_ui_mouse(), col) && craft_ui_wheel() != 0.0f)
			self->book_variant = (self->book_variant + list->len + (craft_ui_wheel() > 0.0f ? list->len - 1 : 1)) % list->len;
		y += bh + 6 * scale;
	}
	{
		const CraftRecipeEntry *e = g_ptr_array_index(list, self->book_variant);

		y += draw_card(self, e, x, y, (gint)col.width, scale, hover_name);
		/* Fill grid: a crafting recipe while the player's grid is open (2 x 2
		 * recipes fit the inventory's own grid, the rest need a table) */
		if ((e->kind == CRAFT_RECIPE_KIND_SHAPED || e->kind == CRAFT_RECIPE_KIND_SHAPELESS) && self->inventory_open &&
		    self->container_kind == NULL && (self->grid_size == 3 || g_strcmp0(e->station, "inventory") == 0))
		{
			y += 4 * scale;
			if (button("Fill grid  (shift: as many as you can)", x, y, bh, scale, FALSE, NULL))
				craft_client_recipes_fill(self, e, craft_ui_shift());
		}
		else if ((e->kind == CRAFT_RECIPE_KIND_SHAPED || e->kind == CRAFT_RECIPE_KIND_SHAPELESS))
		{
			y += 4 * scale;
			DrawText(g_strcmp0(e->station, "inventory") == 0 ? "Open your inventory (or a crafting table) to fill the grid."
			                                                 : "Open a crafting table to fill the grid.",
			         x, y, 8 * scale, (Color){ 150, 155, 170, 255 });
		}
	}
}

/* a goal's detail: shopping list and steps (in the book) */
static gint
draw_goal(
	CraftClient        *self,
	CraftClientTracked *t,
	guint               index,
	gint                x,
	gint                y,
	gint                width,
	gint                scale,
	const gchar       **hover_name
){
	gint fs = 9 * scale;
	gint y0 = y;
	gint bh = 12 * scale;
	g_autofree gchar *label = label_of(t->goal);
	guint i;
	gint bx;

	/* the header: name, count -/+, order, collapse, remove */
	DrawRectangle(x, y, width, bh + 4 * scale, (Color){ 44, 48, 60, 255 });
	draw_name_icon(self, t->goal, x + 2 * scale, y + 1 * scale, bh + 2 * scale);
	DrawText(TextFormat("%u x %s", t->count, label), x + bh + 8 * scale, y + 4 * scale, fs, RAYWHITE);
	bx = x + width - 2 * scale;
	{
		static const gchar *const labels[] = { "x", "^", "v", "+", "-" };
		guint b;

		for (b = 0; b < G_N_ELEMENTS(labels); b++)
		{
			gint bw = MeasureText(labels[b], fs) + 10 * scale;

			bx -= bw + 2 * scale;
			if (button(labels[b], bx, y + 2 * scale, bh, scale, FALSE, NULL))
			{
				switch (b)
				{
				case 0: /* remove */
					g_ptr_array_remove_index(self->tracked, index);
					craft_client_recipes_save_tracked(self);
					return y - y0 + bh + 6 * scale;
				case 1: /* earlier */
					if (index > 0)
					{
						gpointer tmp = self->tracked->pdata[index - 1];

						self->tracked->pdata[index - 1] = self->tracked->pdata[index];
						self->tracked->pdata[index] = tmp;
					}
					break;
				case 2: /* later */
					if (index + 1 < self->tracked->len)
					{
						gpointer tmp = self->tracked->pdata[index + 1];

						self->tracked->pdata[index + 1] = self->tracked->pdata[index];
						self->tracked->pdata[index] = tmp;
					}
					break;
				case 3:
					t->count = MIN(t->count + 1, 9999u);
					break;
				case 4:
					t->count = MAX(t->count, 2u) - 1;
					break;
				}
				self->replan_at = 0.0;
				craft_client_recipes_save_tracked(self);
				return y - y0 + bh + 6 * scale;
			}
		}
	}
	if (over((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)(bx - x), (gfloat)(bh + 4 * scale) }) &&
	    craft_ui_pressed(MOUSE_BUTTON_LEFT))
	{
		t->collapsed = !t->collapsed;
		craft_client_recipes_save_tracked(self);
	}
	y += bh + 8 * scale;
	if (t->collapsed || t->plan == NULL)
		return y - y0;

	/* the shopping list */
	DrawText("Gather:", x, y, 8 * scale, (Color){ 240, 200, 90, 255 });
	y += 10 * scale;
	for (i = 0; i < t->plan->raw->len; i++)
	{
		const CraftRecipePlanRaw *r = g_ptr_array_index(t->plan->raw, i);
		g_autofree gchar *l = label_of(r->name);
		gboolean ok = r->have >= r->need;
		Rectangle row = { (gfloat)x, (gfloat)y, (gfloat)width, (gfloat)(10 * scale) };

		DrawText(TextFormat("%s %u / %u  %s", ok ? "[x]" : "[ ]", r->have, r->need, l), x + 4 * scale, y, 8 * scale,
		         ok ? (Color){ 140, 210, 140, 255 } : (Color){ 235, 160, 150, 255 });
		if (over(row))
		{
			*hover_name = r->name;
			if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
				navigate(self, r->name);
		}
		y += 10 * scale;
	}
	/* the steps, inputs first */
	DrawText("Then make:", x, y + 2 * scale, 8 * scale, (Color){ 240, 200, 90, 255 });
	y += 12 * scale;
	for (i = 0; i < t->plan->steps->len; i++)
	{
		const CraftRecipePlanStep *s = g_ptr_array_index(t->plan->steps, i);
		g_autofree gchar *l = label_of(s->name);
		GPtrArray *making = craft_recipe_index_making(self->recipe_index, s->name);
		guint ways = 0;
		guint k;
		Rectangle row = { (gfloat)x, (gfloat)y, (gfloat)(width - 40 * scale), (gfloat)(10 * scale) };
		const gchar *verb = (s->entry->kind == CRAFT_RECIPE_KIND_SMELT) ? "Smelt"
		                    : (s->entry->kind == CRAFT_RECIPE_KIND_SHAPED || s->entry->kind == CRAFT_RECIPE_KIND_SHAPELESS) ? "Craft"
		                    : (s->entry->kind == CRAFT_RECIPE_KIND_FILL) ? "Fill" : "Make";

		for (k = 0; making != NULL && k < making->len; k++)
			if (!craft_recipe_kind_is_source(((CraftRecipeEntry *)g_ptr_array_index(making, k))->kind))
				ways++;
		DrawText(TextFormat("%s %s %u x %s  at %s%s", s->ready ? ">>" : "  ", verb, s->makes, l, s->entry->station_label,
		                    s->locked ? "  (locked)" : ""), x + 4 * scale, y, 8 * scale,
		         s->ready ? (Color){ 150, 230, 160, 255 } : s->locked ? (Color){ 220, 170, 90, 255 } : (Color){ 210, 210, 220, 255 });
		if (over(row))
		{
			*hover_name = s->name;
			if (craft_ui_pressed(MOUSE_BUTTON_LEFT))
				navigate(self, s->name);
		}
		/* another way to make it: cycle the player's choice */
		if (ways > 1 && button(TextFormat("%u ways", ways), x + width - 38 * scale, y - scale, 10 * scale, scale, FALSE, NULL))
		{
			guint cur = GPOINTER_TO_UINT(g_hash_table_lookup(t->choices, s->name));
			guint at = 0;
			guint next = 0;

			for (k = 0; k < making->len; k++)
				if (((CraftRecipeEntry *)g_ptr_array_index(making, k))->index + 1 == (cur != 0 ? cur : s->entry->index + 1))
					at = k;
			for (k = 1; k <= making->len; k++)
			{
				const CraftRecipeEntry *e = g_ptr_array_index(making, (at + k) % making->len);

				if (!craft_recipe_kind_is_source(e->kind))
				{
					next = e->index + 1;
					break;
				}
			}
			if (next != 0)
				g_hash_table_replace(t->choices, g_strdup(s->name), GUINT_TO_POINTER(next));
			self->replan_at = 0.0;
			craft_client_recipes_save_tracked(self);
		}
		y += 11 * scale;
	}
	return y - y0 + 4 * scale;
}

static void
draw_right(
	CraftClient  *self,
	Rectangle     col,
	gint          scale,
	const gchar **hover_name
){
	gint x = (gint)col.x;
	gint y = (gint)col.y;
	guint i;

	DrawText("Tracker", x, y, 11 * scale, (Color){ 240, 200, 90, 255 });
	DrawText("(J shows it while playing)", x + MeasureText("Tracker", 11 * scale) + 6 * scale, y + 3 * scale, 8 * scale,
	         (Color){ 150, 155, 170, 255 });
	y += 16 * scale;
	if (self->tracked->len == 0)
	{
		DrawText("Nothing tracked yet.", x, y, 9 * scale, (Color){ 190, 190, 200, 255 });
		DrawText("Open an item and press Track: you get a list", x, y + 14 * scale, 8 * scale, (Color){ 150, 150, 160, 255 });
		DrawText("of what to gather and what to make, in order.", x, y + 24 * scale, 8 * scale, (Color){ 150, 150, 160, 255 });
		return;
	}
	BeginScissorMode(x, y, (gint)col.width, (gint)(col.y + col.height) - y);
	y -= self->tracker_scroll;
	for (i = 0; i < self->tracked->len; i++)
	{
		guint before = self->tracked->len;
		gint h = draw_goal(self, g_ptr_array_index(self->tracked, i), i, x, y, (gint)col.width, scale, hover_name);

		y += h + 4 * scale;
		if (self->tracked->len != before)
			break;
	}
	EndScissorMode();
	if (CheckCollisionPointRec(craft_ui_mouse(), col) && craft_ui_wheel() != 0.0f)
		self->tracker_scroll = MAX(0, self->tracker_scroll - (gint)(craft_ui_wheel() * 30.0f * scale));
}

/* the count prompt for Track */
static void
draw_prompt(
	CraftClient *self,
	gint         scale
){
	g_autofree gchar *label = label_of(self->book_selected);
	const gchar *q = TextFormat("Track how many %s?  %u", label, self->book_track_count);
	gint fs = 11 * scale;
	gint w = MAX(MeasureText(q, fs), MeasureText("type a number, Enter to track, Esc to cancel", 8 * scale)) + 24 * scale;
	gint h = 44 * scale;
	gint x = (self->width - w) / 2;
	gint y = (self->height - h) / 2;
	gint bw;

	DrawRectangle(x, y, w, h, (Color){ 20, 24, 34, 250 });
	DrawRectangleLines(x, y, w, h, (Color){ 240, 200, 90, 255 });
	DrawText(q, x + 12 * scale, y + 8 * scale, fs, RAYWHITE);
	DrawText("type a number, Enter to track, Esc to cancel", x + 12 * scale, y + 24 * scale, 8 * scale,
	         (Color){ 160, 165, 180, 255 });
	if (button("Track", x + w - 40 * scale, y + 22 * scale, 14 * scale, scale, TRUE, &bw))
	{
		track(self, self->book_selected, MAX(self->book_track_count, 1u));
		self->book_track_prompt = FALSE;
	}
}

/* one line of the sidebar */
typedef struct
{
	gchar *text;
	Color  color;
	gint   size;
	gint   indent;
} HudLine;

static void
hud_line_clear(
	gpointer data
){
	g_free(((HudLine *)data)->text);
}

static void
hud_add(
	GArray      *lines,
	gint         size,
	gint         indent,
	Color        color,
	const gchar *text
){
	HudLine l;

	l.text = g_strdup(text);
	l.color = color;
	l.size = size;
	l.indent = indent;
	g_array_append_val(lines, l);
}

/* the compact sidebar while playing: per goal what is missing and next.
 * The lines are gathered first so the box fits the longest one. */
static void
draw_hud_tracker(
	CraftClient *self,
	gint         scale
){
	g_autoptr(GArray) lines = g_array_new(FALSE, FALSE, sizeof(HudLine));
	gint title = 10 * scale;
	gint fs = 9 * scale;
	gint pad = 5 * scale;
	gint w = 150 * scale;
	gint h = 0;
	gint x;
	gint y = 60 * scale;
	guint i;

	if (!self->tracker_hud || self->tracked->len == 0 || self->inventory_open || self->research_open)
		return;
	g_array_set_clear_func(lines, hud_line_clear);
	for (i = 0; i < self->tracked->len && i < 4; i++)
	{
		CraftClientTracked *t = g_ptr_array_index(self->tracked, i);
		g_autofree gchar *label = label_of(t->goal);
		guint shown = 0;
		guint k;

		hud_add(lines, title, 0, t->craftable ? (Color){ 150, 235, 160, 255 } : (Color){ 250, 210, 100, 255 },
		        TextFormat("%u x %s%s", t->count, label, t->craftable ? "  - ready!" : ""));
		for (k = 0; t->plan != NULL && k < t->plan->raw->len && shown < 4; k++)
		{
			const CraftRecipePlanRaw *r = g_ptr_array_index(t->plan->raw, k);
			g_autofree gchar *l = NULL;

			if (r->have >= r->need)
				continue;
			l = label_of(r->name);
			hud_add(lines, fs, pad, (Color){ 255, 175, 160, 255 }, TextFormat("get %u %s", r->need - r->have, l));
			shown++;
		}
		/* the next thing to make: the first ready step, else the first */
		if (t->plan != NULL && t->plan->steps->len > 0)
		{
			const CraftRecipePlanStep *next = g_ptr_array_index(t->plan->steps, 0);
			g_autofree gchar *l = NULL;

			for (k = 0; k < t->plan->steps->len; k++)
				if (((CraftRecipePlanStep *)g_ptr_array_index(t->plan->steps, k))->ready)
				{
					next = g_ptr_array_index(t->plan->steps, k);
					break;
				}
			l = label_of(next->name);
			hud_add(lines, fs, pad, next->ready ? (Color){ 160, 240, 175, 255 } : (Color){ 220, 222, 232, 255 },
			        TextFormat("next: %u %s at %s", next->makes, l, next->entry->station_label));
		}
		hud_add(lines, 4 * scale, 0, BLANK, "");
	}
	if (self->tracked->len > 4)
		hud_add(lines, fs, 0, (Color){ 180, 185, 200, 255 }, TextFormat("and %u more (B: the book)", self->tracked->len - 4));
	/* measure, then a box that fits, never wider than a third of the screen */
	for (i = 0; i < lines->len; i++)
	{
		HudLine *l = &g_array_index(lines, HudLine, i);

		w = MAX(w, MeasureText(l->text, l->size) + l->indent + 2 * pad);
		h += l->size + 3 * scale;
	}
	w = MIN(w, self->width / 3);
	x = self->width - w - 6 * scale;
	/* under the guide (0.71) */
	y = MAX(y, self->guide_bottom);
	DrawRectangle(x, y, w, h + pad, (Color){ 10, 12, 18, 175 });
	DrawRectangleLines(x, y, w, h + pad, (Color){ 250, 210, 100, 90 });
	BeginScissorMode(x, y, w, h + pad);
	y += pad;
	for (i = 0; i < lines->len; i++)
	{
		HudLine *l = &g_array_index(lines, HudLine, i);

		DrawText(l->text, x + pad + l->indent + 1, y + 1, l->size, (Color){ 0, 0, 0, 180 });
		DrawText(l->text, x + pad + l->indent, y, l->size, l->color);
		y += l->size + 3 * scale;
	}
	EndScissorMode();
}

/**
 * craft_client_recipes_draw: (skip)
 * @self: a client
 * @scale: the GUI scale
 *
 * Every frame while playing: the tracker's plans, the toast, the HUD
 * sidebar, the inventory's book button, and the book when it is open.
 */
void
craft_client_recipes_draw(
	CraftClient *self,
	gint         scale
){
	const gchar *hover_name = NULL;
	gint m = 10 * scale;
	gint total;
	Rectangle left;
	Rectangle mid;
	Rectangle right;

	if (self->book_query == NULL)
		return;
	replan(self);
	/* the toast */
	if (self->track_toast != NULL && GetTime() < self->track_toast_until)
	{
		gint fs = 11 * scale;
		gint w = MeasureText(self->track_toast, fs);
		gfloat fade = (gfloat)CLAMP(self->track_toast_until - GetTime(), 0.0, 1.0);

		DrawRectangle((self->width - w) / 2 - 10 * scale, 84 * scale, w + 20 * scale, fs + 10 * scale,
		              (Color){ 40, 70, 110, (guint8)(220 * fade) });
		DrawText(self->track_toast, (self->width - w) / 2, 89 * scale, fs, (Color){ 240, 245, 255, (guint8)(255 * fade) });
	}
	if (!self->book_open)
	{
		draw_hud_tracker(self, scale);
		/* the inventory's way in */
		if (self->inventory_open && self->container_kind == NULL && self->recipe_index != NULL)
		{
			if (button("Recipe book (B)", 8 * scale, 8 * scale, 16 * scale, scale, FALSE, NULL))
				craft_client_recipes_open(self, NULL);
		}
		return;
	}

	/* the book: three columns over a dark backdrop */
	DrawRectangle(0, 0, self->width, self->height, (Color){ 12, 14, 20, 240 });
	DrawText("Recipe book", m, 6 * scale, 12 * scale, RAYWHITE);
	DrawText("type to search - click to open - Esc goes back, then closes - B closes when the search is empty",
	         m + MeasureText("Recipe book", 12 * scale) + 12 * scale, 9 * scale, 8 * scale, (Color){ 150, 155, 170, 255 });
	total = self->width - 4 * m;
	left = (Rectangle){ (gfloat)m, (gfloat)(24 * scale), (gfloat)(total * 0.30), (gfloat)(self->height - 34 * scale) };
	mid = (Rectangle){ left.x + left.width + m, left.y, (gfloat)(total * 0.38), left.height };
	right = (Rectangle){ mid.x + mid.width + m, left.y, (gfloat)(self->width - m) - (mid.x + mid.width + m), left.height };
	DrawRectangleRec((Rectangle){ mid.x - m / 2, mid.y, 1, mid.height }, (Color){ 60, 64, 76, 255 });
	DrawRectangleRec((Rectangle){ right.x - m / 2, right.y, 1, right.height }, (Color){ 60, 64, 76, 255 });
	if (!self->book_track_prompt)
	{
		draw_left(self, left, scale, &hover_name);
		draw_middle(self, mid, scale, &hover_name);
		draw_right(self, right, scale, &hover_name);
	}
	else
	{
		/* behind the prompt the columns are drawn but not clickable */
		const gchar *dummy = NULL;

		(void)dummy;
		draw_prompt(self, scale);
	}
	if (hover_name != NULL)
		tooltip(self, hover_name, scale);
}

/**
 * craft_client_recipes_fill: (skip)
 * @self: a client with a crafting grid open
 * @e: a crafting recipe
 * @all: fill as many runs as the inventory allows
 *
 * Asks the server to fill the grid (#CRAFT_PACKET_RECIPE_FILL): the cells
 * as the grid lays them out, a tag cell as the member the player has most
 * of, or several where one is not enough.  The book closes so the grid and its output show.
 */
void
craft_client_recipes_fill(
	CraftClient            *self,
	const CraftRecipeEntry *e,
	gboolean                all
){
	g_autoptr(GHashTable) taken = g_hash_table_new(g_str_hash, g_str_equal); /* a tag's member → cells it is in */
	GVariantBuilder b;
	guint gs = MAX(self->grid_size, 2u);
	guint r;
	guint c;
	guint flat = 0;
	guint flat_k = 0;

	g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
	for (r = 0; r < gs; r++)
		for (c = 0; c < gs; c++)
		{
			const gchar *name = "";

			if (e->kind == CRAFT_RECIPE_KIND_SHAPED)
				name = (r < e->height && c < e->width && e->cells[r * 3 + c] != NULL) ? e->cells[r * 3 + c] : "";
			else
			{
				while (flat < e->inputs->len && flat_k >= ((CraftRecipePart *)g_ptr_array_index(e->inputs, flat))->count)
				{
					flat++;
					flat_k = 0;
				}
				if (flat < e->inputs->len)
				{
					name = ((CraftRecipePart *)g_ptr_array_index(e->inputs, flat))->name;
					flat_k++;
				}
			}
			/* a tag: the member the player has most of, and where that is not
			 * enough for all its cells what is left of the others (0.97): two
			 * oak and two birch logs made no campfire of three */
			if (name[0] == '#')
			{
				GPtrArray *m = craft_recipe_index_tag_members(self->recipe_index, name);
				guint wants = 0;
				guint best = 0;
				guint k;

				for (k = 0; k < e->inputs->len; k++)
				{
					const CraftRecipePart *p = g_ptr_array_index(e->inputs, k);

					wants += (g_strcmp0(p->name, name) == 0) ? p->count : 0;
				}
				name = (m != NULL && m->len > 0) ? g_ptr_array_index(m, 0) : "";
				for (k = 0; m != NULL && k < m->len; k++)
				{
					const gchar *one = g_ptr_array_index(m, k);
					guint has = have_count(self, one);
					guint used = GPOINTER_TO_UINT(g_hash_table_lookup(taken, one));
					guint left = (has >= wants) ? has : (has > used) ? has - used : 0;

					if (left > best)
					{
						best = left;
						name = one;
					}
				}
				g_hash_table_insert(taken, (gpointer)name, GUINT_TO_POINTER(GPOINTER_TO_UINT(g_hash_table_lookup(taken, name)) + 1));
			}
			g_variant_builder_add(&b, "s", name);
		}
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_RECIPE_FILL, "(@asb)", g_variant_builder_end(&b), all));
	self->book_open = FALSE;
}

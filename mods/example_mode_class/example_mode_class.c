/* example_mode_class.c - an example world mode with code (0.54)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Registers a CraftWorldMode subclass, "example-tree-friendly", which the
 * mode file modes/tree-friendly.yaml names with `class:`.  It overrides
 * two hooks and keeps the rest of the settings-driven defaults:
 *
 *   can_build    logs (any block whose name ends in "_log") cannot be
 *                broken; everything else is up to the game
 *   describe     adds a line to /mode
 *
 * It also listens to the server's mode-player-died signal, which every
 * mode emits, to say something when a player dies.  The server compiles
 * this file with crispy when it loads the mod.
 */

#include <librecraft.h>
#include <gmodule.h>

#define EXAMPLE_TYPE_TREE_FRIENDLY (example_tree_friendly_get_type())
G_DECLARE_FINAL_TYPE(ExampleTreeFriendly, example_tree_friendly, EXAMPLE, TREE_FRIENDLY, CraftWorldMode)

struct _ExampleTreeFriendly
{
	CraftWorldMode parent_instance;
};

G_DEFINE_FINAL_TYPE(ExampleTreeFriendly, example_tree_friendly, CRAFT_TYPE_WORLD_MODE)

/* logs stay; runs on the player's region thread, touching nothing shared */
static gboolean
tree_friendly_can_build(
	CraftWorldMode   *self,
	CraftModeContext *ctx,
	gint              x,
	gint              y,
	gint              z,
	const gchar      *block,
	gboolean          placing
){
	if (!placing && block != NULL && g_str_has_suffix(block, "_log"))
	{
		craft_mode_context_tell(ctx, "The forests are protected here.");
		return FALSE;
	}
	/* everything else: whatever the base class (and its settings) says */
	return CRAFT_WORLD_MODE_CLASS(example_tree_friendly_parent_class)->can_build(self, ctx, x, y, z, block, placing);
}

static gchar *
tree_friendly_describe(
	CraftWorldMode *self
){
	g_autofree gchar *base = CRAFT_WORLD_MODE_CLASS(example_tree_friendly_parent_class)->describe(self);

	return g_strdup_printf("%s (logs cannot be broken)", base);
}

static void
example_tree_friendly_class_init(
	ExampleTreeFriendlyClass *klass
){
	CraftWorldModeClass *mode = CRAFT_WORLD_MODE_CLASS(klass);

	mode->can_build = tree_friendly_can_build;
	mode->describe = tree_friendly_describe;
}

static void
example_tree_friendly_init(
	ExampleTreeFriendly *self
){
	(void)self;
}

/* every mode: a word when someone dies (the global tick, after the mode's rule ran) */
static void
on_died(
	CraftServer *server,
	const gchar *name,
	const gchar *cause,
	gpointer     user_data
){
	g_autofree gchar *line = g_strdup_printf("%s was lost to %s. The forest remembers.", name,
	                                         cause != NULL ? cause : "the wild");

	(void)user_data;
	craft_server_broadcast(server, line);
}

G_MODULE_EXPORT gboolean
craft_mod_init(
	CraftMod  *mod,
	GError   **error
){
	CraftServer *server = CRAFT_SERVER(craft_mod_get_host(mod));

	(void)error;
	/* the class mode files name with `class: example-tree-friendly` */
	craft_world_mode_register_class("example-tree-friendly", EXAMPLE_TYPE_TREE_FRIENDLY);
	g_signal_connect(server, "mode-player-died", G_CALLBACK(on_died), NULL);
	return TRUE;
}

G_MODULE_EXPORT void
craft_mod_shutdown(
	CraftMod *mod
){
	g_signal_handlers_disconnect_by_func(craft_mod_get_host(mod), G_CALLBACK(on_died), NULL);
}

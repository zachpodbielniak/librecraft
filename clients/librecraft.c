/* librecraft.c - the librecraft game client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft-client.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static gchar   *opt_control = NULL;
static gchar    *opt_config = NULL;
static gchar    *opt_world = NULL;
static gchar    *opt_connect = NULL;
static gchar    *opt_name = NULL;
static gchar    *opt_screenshot = NULL;
static gint      opt_frames = 240;
static gint      opt_sequence = 1;
static gint      opt_sequence_step = 4;
static gchar    *opt_view = NULL;
static gchar    *opt_wetness = NULL;
static gchar    *opt_drive = NULL;
static gchar    *opt_photo = NULL;
static gchar    *opt_cutscene = NULL;
static gchar   **opt_exec = NULL;
static gboolean  opt_show_inventory = FALSE;
static gboolean  opt_show_research = FALSE;
static gchar    *opt_show_recipes = NULL;
static gchar    *opt_recipe_search = NULL;
static gchar   **opt_track = NULL;
static gboolean  opt_show_debug = FALSE;
static gboolean  opt_no_audio = FALSE;
static gchar    *opt_generate_key = NULL;
static gboolean  opt_list_keys = FALSE;

static gboolean
take_key_name(
	const gchar  *option,
	const gchar  *value,
	gpointer      data,
	GError      **error
);
static gchar    *opt_menu = NULL;
static gchar    *opt_pad = NULL;
static gboolean  opt_show_pause = FALSE;
static gboolean  opt_generate = FALSE;
static gchar    *opt_install_mod = NULL;
static gboolean  opt_yes = FALSE;
static gboolean  opt_version = FALSE;
static gboolean  opt_license = FALSE;

static GOptionEntry entries[] = {
	{ "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config,
	  "Read FILE instead of ~/.config/librecraft/config.yaml", "FILE" },
	{ "world", 'w', 0, G_OPTION_ARG_STRING, &opt_world,
	  "Play the single-player world NAME (created when missing; default \"world\")", "NAME" },
	{ "connect", 'C', 0, G_OPTION_ARG_STRING, &opt_connect,
	  "Join the server at ADDRESS (host, host:port, [ipv6]:port, or a ws:// / wss:// URL; SRV is looked up without a port)", "ADDRESS" },
	{ "name", 'n', 0, G_OPTION_ARG_STRING, &opt_name, "Play as NAME (overrides client.player.name)", "NAME" },
	{ "exec", 'e', 0, G_OPTION_ARG_STRING_ARRAY, &opt_exec,
	  "Send LINE to chat once joined (a /command or a message; /sleep SECONDS waits before the next); repeatable", "LINE" },
	{ "screenshot", 0, 0, G_OPTION_ARG_FILENAME, &opt_screenshot,
	  "Play --frames frames, save a PNG to FILE and quit", "FILE" },
	{ "frames", 0, 0, G_OPTION_ARG_INT, &opt_frames, "Frames to play before --screenshot, after the last --exec line (default 240)", "N" },
	{ "sequence", 0, 0, G_OPTION_ARG_INT, &opt_sequence,
	  "With --screenshot: write N frames as PATH-000.png, PATH-001.png, ... (for animations)", "N" },
	{ "sequence-step", 0, 0, G_OPTION_ARG_INT, &opt_sequence_step, "Frames between --sequence frames (default 4)", "K" },
	{ "view", 0, 0, G_OPTION_ARG_STRING, &opt_view, "Fix the view direction (for screenshots)", "YAW,PITCH" },
	{ "wetness", 0, 0, G_OPTION_ARG_STRING, &opt_wetness, "Fix how wet the ground is and how full its puddles, 0 to 1 (for screenshots)", "WET,PUDDLES" },
	{ "drive", 0, 0, G_OPTION_ARG_STRING, &opt_drive, "Hold the throttle, steering and (an airship) climb of what is driven (for screenshots)", "THROTTLE,STEER[,LIFT]" },
	{ "photo", 0, 0, G_OPTION_ARG_STRING, &opt_photo, "Open photo mode after the --exec lines and do WORDS there, e.g. \"at=0 70 12,look=180 -10,lens=1.4,hour=19,take\" (for screenshots)", "WORDS" },
	{ "cutscene", 0, 0, G_OPTION_ARG_STRING, &opt_cutscene, "Play the cutscene NAME after the --exec lines, about what is in view; without NAME wait for the one they bring about. --screenshot is taken SECONDS into it (for screenshots)", "NAME[@SECONDS]" },
	{ "show-inventory", 0, 0, G_OPTION_ARG_NONE, &opt_show_inventory, "Open the inventory screen once joined (for screenshots)", NULL },
	{ "show-research", 0, 0, G_OPTION_ARG_NONE, &opt_show_research, "Open the tech tree once joined (for screenshots)", NULL },
	{ "show-recipes", 0, 0, G_OPTION_ARG_STRING, &opt_show_recipes, "Open the recipe book on ITEM once joined (for screenshots)", "ITEM" },
	{ "recipe-search", 0, 0, G_OPTION_ARG_STRING, &opt_recipe_search, "Open the recipe book with TEXT in its search box (for screenshots)", "TEXT" },
	{ "track", 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_track, "Track ITEM in the recipe tracker once joined; repeatable (for screenshots)", "ITEM" },
	{ "show-debug", 0, 0, G_OPTION_ARG_NONE, &opt_show_debug, "Show the F3 debug overlay (for screenshots)", NULL },
	{ "menu", 0, 0, G_OPTION_ARG_STRING, &opt_menu,
	  "Open on a menu screen: title, worlds, new-world, multiplayer, direct-connect, settings, keys, mods, install-mod (for screenshots)", "SCREEN" },
	{ "pad", 0, 0, G_OPTION_ARG_STRING, &opt_pad,
	  "Play with a pretend gamepad that presses BUTTONS, e.g. \"down*2,a,wait,b\" (for screenshots)", "BUTTONS" },
	{ "show-pause", 0, 0, G_OPTION_ARG_NONE, &opt_show_pause, "Open the pause menu once joined (for screenshots)", NULL },
	{ "control", 0, 0, G_OPTION_ARG_STRING, &opt_control,
	  "Let librecraftctl and agents drive this game through a socket: a path, or a NAME under $XDG_RUNTIME_DIR/librecraft (see librecraftctl --help)", "NAME" },
	{ "no-audio", 0, 0, G_OPTION_ARG_NONE, &opt_no_audio, "Open no audio device: play silently (tests, screenshots); the settings are untouched", NULL },
	{ "generate-key", 0, G_OPTION_FLAG_OPTIONAL_ARG, G_OPTION_ARG_CALLBACK, (gpointer)take_key_name,
	  "Make a key (in ~/.config/librecraft/keys; NAME defaults to id_ed25519), print its public line and exit", "NAME" },
	{ "list-keys", 0, 0, G_OPTION_ARG_NONE, &opt_list_keys,
	  "Print the keys offered to servers that ask, in order, and exit", NULL },
	{ "generate-yaml-config", 0, 0, G_OPTION_ARG_NONE, &opt_generate,
	  "Print the complete commented default configuration and exit", NULL },
	{ "install-mod", 0, 0, G_OPTION_ARG_FILENAME, &opt_install_mod,
	  "Install a mod from a folder or an archive, after asking, and exit", "PATH" },
	{ "yes", 0, 0, G_OPTION_ARG_NONE, &opt_yes, "With --install-mod: do not ask", NULL },
	{ "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version, "Print the version and exit", NULL },
	{ "license", 0, 0, G_OPTION_ARG_NONE, &opt_license, "Print the license and exit", NULL },
	{ NULL, 0, 0, G_OPTION_ARG_NONE, NULL, NULL, NULL }
};

/* --generate-key takes an optional NAME */
static gboolean
take_key_name(
	const gchar  *option,
	const gchar  *value,
	gpointer      data,
	GError      **error
){
	(void)option;
	(void)data;
	(void)error;
	g_free(opt_generate_key);
	opt_generate_key = g_strdup(value != NULL ? value : "");
	return TRUE;
}

/* --generate-key: a new key in the keys directory, its public line printed */
static int
generate_key(
	CraftConfig *config,
	const gchar *name
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(LrgAuthKey) key = craft_auth_generate_key(config, name[0] != '\0' ? name : NULL, &path, &error);
	g_autofree gchar *line = NULL;
	g_autofree gchar *fp = NULL;

	if (key == NULL)
	{
		g_printerr("librecraft: %s\n", error->message);
		return EXIT_FAILURE;
	}
	line = lrg_auth_key_get_public_line(key);
	fp = lrg_auth_key_get_fingerprint(key);
	g_printerr("librecraft: made %s (%s)\n"
	           "Send this line to the operator of a server that wants keys (it is public; %s stays private):\n",
	           path, fp, path);
	g_print("%s\n", line);
	return EXIT_SUCCESS;
}

/* --list-keys: what a server that asks will be offered, in order */
static int
list_keys(
	CraftConfig *config
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = craft_auth_get_keys_directory(config);
	g_autoptr(LrgAuthKeyring) ring = craft_auth_load_keyring(config, &error);
	guint i;

	if (ring == NULL)
	{
		g_printerr("librecraft: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (lrg_auth_keyring_get_n_keys(ring) == 0)
	{
		g_printerr("librecraft: no keys in %s (make one with --generate-key)\n", dir);
		return EXIT_SUCCESS;
	}
	for (i = 0; i < lrg_auth_keyring_get_n_keys(ring); i++)
	{
		LrgAuthKey *key = lrg_auth_keyring_get_key(ring, i);
		g_autofree gchar *line = lrg_auth_key_get_public_line(key);
		g_autofree gchar *fp = lrg_auth_key_get_fingerprint(key);
		const gchar *file = lrg_auth_keyring_get_key_name(ring, i);

		g_print("# %u: %s %s\n%s\n", i + 1, file != NULL ? file : "~/.ssh/id_ed25519", fp, line);
	}
	return EXIT_SUCCESS;
}

/*
 * install_mod:
 *
 * --install-mod: shows what a mod is, asks when it is a program (or takes
 * --yes), and puts it where the game looks.
 */
static int
install_mod(
	const gchar *source
){
	g_autofree gchar *dir = craft_mod_install_dup_default_dir();
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftMod) mod = craft_mod_install_stage(source, dir, &error);
	g_autofree gchar *adds = NULL;
	g_autofree gchar *at = NULL;
	g_autofree gchar *to = NULL;
	gboolean there;

	if (mod == NULL)
	{
		g_printerr("librecraft: %s\n", error->message);
		return EXIT_FAILURE;
	}
	adds = craft_mod_dup_contents(mod);
	to = g_build_filename(dir, craft_mod_get_id(mod), NULL);
	there = g_file_test(to, G_FILE_TEST_EXISTS);
	g_print("%s %s (%s)%s%s\nIt adds: %s\n", craft_mod_get_name(mod), craft_mod_get_version(mod), craft_mod_get_id(mod),
	        craft_mod_get_author(mod) != NULL ? ", by " : "", craft_mod_get_author(mod) != NULL ? craft_mod_get_author(mod) : "", adds);
	if (craft_mod_has_code(mod))
		g_print("\n%s\n", CRAFT_MOD_INSTALL_WARNING);
	if (there)
		g_print("\nIt replaces the one in %s (kept in %s/.replaced).\n", to, dir);
	if (!opt_yes)
	{
		gchar answer[16] = "";

		g_print("\nInstall it? [y/N] ");
		if (fgets(answer, sizeof(answer), stdin) == NULL || (*answer != 'y' && *answer != 'Y'))
		{
			craft_mod_install_cancel(mod);
			g_print("Not installed.\n");
			return EXIT_FAILURE;
		}
	}
	at = craft_mod_install_finish(mod, dir, there, &error);
	if (at == NULL)
	{
		g_printerr("librecraft: %s\n", error->message);
		craft_mod_install_cancel(mod);
		return EXIT_FAILURE;
	}
	g_print("Installed in %s\n", at);
	return EXIT_SUCCESS;
}

int
main(
	int   argc,
	char *argv[]
){
	g_autoptr(GOptionContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(CraftConfig) config = NULL;
	g_autoptr(CraftClient) client = NULL;
	GPtrArray *warnings;
	gint bridge;
	guint i;

	/* (0.87) started by the AI program, to talk to a running game */
	if (craft_ai_bridge(argc, argv, &bridge))
		return bridge;
	ctx = g_option_context_new("- play librecraft");
	g_option_context_add_main_entries(ctx, entries, NULL);
	g_option_context_set_description(ctx,
		"Examples:\n"
		"  librecraft                              # the title menu: worlds, servers, settings\n"
		"  librecraft --world castle               # straight into the single-player world \"castle\"\n"
		"  librecraft --connect play.example.com   # SRV: _librecraft._tcp.play.example.com\n"
		"  librecraft --connect 10.0.0.5:30000\n"
		"  librecraft --connect wss://play.example.com/librecraft   # behind an HTTPS proxy\n"
		"  librecraft --generate-yaml-config > ~/.config/librecraft/config.yaml\n"
		"  librecraft --generate-key               # a key for servers that want one; send them the .pub line\n"
		"  librecraft --generate-key=work          # another key, offered after id_ed25519 (name order)\n"
		"  librecraft --list-keys\n"
		"  librecraft --install-mod ~/Downloads/my_mod.tar.gz   # or the Mods screen\n"
		"  librecraft --screenshot shot.png --frames 300 --view 30,-12 --exec \"/gamemode creative\"\n"
		"  librecraft --world castle --photo \"fov=40,hour=19,size=4k,take=castle.png\" --screenshot panel.png\n"
		"  librecraft --world castle --cutscene datacenter@2.5 --screenshot scene.png   # a cutscene, 2.5 s into it\n"
		"  librecraft --world castle --show-recipes bolt_rifle --track bolt_rifle   # the recipe book and tracker\n"
		"  librecraft --exec \"/spill 4000\" --exec \"/sleep 3\" --exec \"/time add 72000\"   # /sleep: a pause between lines\n"
		"\n"
		"In game: WASD move, Space jump (double tap to fly in creative), mouse to look,\n"
		"left click break, right click place, 1-9 or wheel pick a block, T chat,\n"
		"/ command, F3 debug, F2 screenshot, P photo mode, Esc the game menu.\n"
		"\n"
		"License: AGPL-3.0-or-later (see --license)\n");
	if (!g_option_context_parse(ctx, &argc, &argv, &error))
	{
		g_printerr("librecraft: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_version)
	{
		g_print("librecraft %s\n", craft_get_version());
		return EXIT_SUCCESS;
	}
	if (opt_license)
	{
		g_print("%s", craft_get_license_text());
		return EXIT_SUCCESS;
	}
	if (opt_generate)
	{
		g_print("%s", craft_config_get_default_yaml());
		return EXIT_SUCCESS;
	}

	if (opt_install_mod != NULL)
		return install_mod(opt_install_mod);

	config = craft_config_load(CRAFT_CONFIG_ROLE_CLIENT, opt_config, &error);
	if (config == NULL)
	{
		g_printerr("librecraft: %s\n", error->message);
		return EXIT_FAILURE;
	}
	warnings = craft_config_get_warnings(config);
	for (i = 0; i < warnings->len; i++)
		g_printerr("librecraft: %s: %s\n", craft_config_get_path(config), (const gchar *)g_ptr_array_index(warnings, i));
	if (opt_name != NULL && !craft_config_set_string(config, "client.player.name", opt_name, &error))
	{
		g_printerr("librecraft: %s\n", error->message);
		return EXIT_FAILURE;
	}
	if (opt_generate_key != NULL)
		return generate_key(config, opt_generate_key);
	if (opt_list_keys)
		return list_keys(config);

	client = craft_client_new(config);
	for (i = 0; opt_exec != NULL && opt_exec[i] != NULL; i++)
		craft_client_queue_command(client, opt_exec[i]);
	if (opt_screenshot != NULL)
	{
		craft_client_set_screenshot(client, opt_screenshot, (guint)MAX(opt_frames, 1));
		craft_client_set_screenshot_sequence(client, (guint)CLAMP(opt_sequence, 1, 1000), (guint)MAX(opt_sequence_step, 1));
	}
	if (opt_show_inventory)
		craft_client_set_inventory_open(client, TRUE);
	if (opt_show_research)
		craft_client_set_research_open(client, TRUE);
	if (opt_show_recipes != NULL || opt_recipe_search != NULL || opt_track != NULL)
		craft_client_show_recipes(client, opt_show_recipes, opt_recipe_search, (const gchar * const *)opt_track);
	if (opt_show_debug)
		craft_client_set_debug_visible(client, TRUE);
	if (opt_pad != NULL)
		craft_client_set_pad_script(client, opt_pad);
	if (opt_no_audio)
		craft_client_set_audio_enabled(client, FALSE);
	if (opt_show_pause)
		craft_client_set_paused(client, TRUE);
	if (opt_drive != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(opt_drive, ",", 3);

		if (g_strv_length(parts) < 2)
		{
			g_printerr("librecraft: --drive takes THROTTLE,STEER[,LIFT]\n");
			return EXIT_FAILURE;
		}
		craft_client_set_drive(client, g_ascii_strtod(parts[0], NULL), g_ascii_strtod(parts[1], NULL));
		if (g_strv_length(parts) == 3)
			craft_client_set_drive_lift(client, g_ascii_strtod(parts[2], NULL));
	}
	if (opt_photo != NULL)
		craft_client_set_photo(client, opt_photo);
	if (opt_cutscene != NULL && !craft_client_set_cutscene(client, opt_cutscene))
	{
		g_printerr("librecraft: --cutscene takes NAME, NAME@SECONDS or @SECONDS\n");
		return EXIT_FAILURE;
	}
	if (opt_wetness != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(opt_wetness, ",", 2);

		if (g_strv_length(parts) != 2)
		{
			g_printerr("librecraft: --wetness takes WET,PUDDLES\n");
			return EXIT_FAILURE;
		}
		craft_client_set_wetness(client, g_ascii_strtod(parts[0], NULL), g_ascii_strtod(parts[1], NULL));
	}
	if (opt_view != NULL)
	{
		g_auto(GStrv) parts = g_strsplit(opt_view, ",", 2);

		if (g_strv_length(parts) != 2)
		{
			g_printerr("librecraft: --view takes YAW,PITCH\n");
			return EXIT_FAILURE;
		}
		craft_client_set_view(client, g_ascii_strtod(parts[0], NULL), g_ascii_strtod(parts[1], NULL));
	}

	if (opt_control != NULL && !craft_client_serve_control(client, opt_control, &error))
	{
		g_printerr("librecraft: --control: %s\n", error->message);
		return EXIT_FAILURE;
	}

	/* a world or a server named on the command line skips the menu */
	if (opt_connect != NULL)
		craft_client_connect(client, opt_connect);
	else if (opt_world != NULL)
	{
		if (!craft_client_start_singleplayer(client, opt_world, &error))
		{
			g_printerr("librecraft: %s\n", error->message);
			return EXIT_FAILURE;
		}
	}
	else if (opt_menu != NULL)
	{
		if (!craft_client_open_menu(client, opt_menu))
		{
			g_printerr("librecraft: --menu takes title, worlds, new-world, multiplayer, direct-connect, settings, keys, mods or install-mod\n");
			return EXIT_FAILURE;
		}
	}
	else
		craft_client_show_menu(client);
	return craft_client_run(client);
}

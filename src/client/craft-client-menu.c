/* craft-client-menu.c - the title menu, the pause menu and the status screens
 *
 * An immediate-mode interface drawn with raylib after the HUD: every
 * frame each screen lays itself out, draws its widgets and reads the
 * mouse and keys as it goes (a button reports the click that landed on
 * it).  The screens:
 *
 *   title         Continue, Singleplayer, Multiplayer, Settings, Quit
 *   worlds        the saves (craft-saves.c): play, create, edit, delete
 *   new world     name, world mode (0.54), seed, generator, game mode,
 *                 difficulty, hardcore
 *   edit world    rename, back up
 *   servers       the saved servers (client.multiplayer.servers): join,
 *                 add, edit, delete, direct connect
 *   settings      video, audio, controls (key bindings), game
 *   pause         over the world: resume, settings, save and quit
 *
 * and, whatever the screen, the status of a world starting, a server
 * answering, a world saving, or why the game left a world.  Escape goes
 * back one screen; Enter does a screen's main action; Tab moves between
 * text fields.
 *
 * Starting or leaving a world never happens here: the menu asks the
 * client (craft_client_request_world/leave), which shows a status frame
 * first and does the blocking work after it is on screen.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "craft-client-private.h"

#include <math.h>
#include <string.h>

/* the text fields of every screen; one has the keyboard at a time */
typedef enum
{
	FIELD_NONE,
	FIELD_WORLD_NAME,
	FIELD_SEED,
	FIELD_RENAME,
	FIELD_SERVER_NAME,
	FIELD_SERVER_ADDRESS,
	FIELD_DIRECT,
	FIELD_PLAYER_NAME,
	FIELD_MOD_PATH,
	N_FIELDS
} FieldId;

/* the settings tabs */
typedef enum
{
	TAB_VIDEO,
	TAB_AUDIO,
	TAB_CONTROLS,
	TAB_GAME,
	N_TABS
} SettingsTab;

#define DOUBLE_CLICK_S   (0.4)
#define NOTICE_US        (6 * G_USEC_PER_SEC)
#define MAX_NAME_CHARS   (64)
#define MAX_PLAYER_CHARS (16)
#define MAX_ADDRESS_CHARS (255)
#define MAX_PATH_CHARS   (1024)

struct _CraftClientMenu
{
	CraftMenuScreen  screen;
	GArray          *stack;        /* CraftMenuScreen: where Back returns to */
	gboolean         esc_block;    /* the Escape that opened this screen is not ours */
	gboolean         returning;    /* entering a screen by Back: keep its selection */

	/* this frame's input and layout */
	gint             u;            /* the menu's pixel unit (scale) */
	Vector2          mouse;
	gboolean         clicked;      /* the left button went down this frame, not yet used */
	Rectangle        clip;         /* clicks outside are not for the widgets drawn */
	guint            widget_serial; /* sliders are told apart by their order in the frame */
	gint             dragging;     /* the slider held, or 0 */

	/* text fields */
	GString         *fields[N_FIELDS];
	FieldId          focus;

	/* the world list */
	gchar           *saves_dir;
	GPtrArray       *worlds;       /* (element-type CraftWorldSummary) */
	gint             world_sel;
	gfloat           world_scroll;
	gdouble          last_click_at;
	gint             last_click_row;

	/* a new world */
	guint            world_mode_idx;
	gint             pursuit_idx;  /* -1: the mode's (0.76) */
	GPtrArray       *world_modes;  /* (element-type CraftWorldModeSettings) the modes to pick from (0.54) */
	guint            gen_idx;
	guint            mode_idx;
	guint            diff_idx;
	gboolean         hardcore;

	/* the server list */
	GPtrArray       *server_names; /* (element-type utf8) */
	GPtrArray       *server_addrs; /* (element-type utf8) */
	gint             server_sel;
	gfloat           server_scroll;
	gint             server_edit;  /* the server edited, or -1 to add one */

	/* the player's keys (for servers that ask for one) */
	LrgAuthKeyring  *keys;         /* (nullable) read when the screen opens */
	gint             key_sel;
	gfloat           key_scroll;
	gchar           *key_note;     /* (nullable) what the last button did */

	/* mods (0.81) */
	CraftModHost    *mods;         /* (nullable) every mod in either side's directories, none running */
	gint             mod_sel;
	gfloat           mod_scroll;
	CraftWorldMods  *world_choices; /* (nullable) the selected world's mods.yaml */
	CraftMod        *staged;       /* (nullable) one being installed, not yet let in */

	/* settings */
	SettingsTab      tab;
	gfloat           settings_scroll;
	gint             binding;      /* the action waiting for a key, or -1 */
	gboolean         binding_pad;  /* ... for a gamepad's button instead (0.70) */
	gboolean         settings_changed;

	/* a line at the bottom: what an action did, or why it failed */
	gchar           *notice;
	gboolean         notice_error;
	gint64           notice_until;
};

static const gchar *const generators[] = { "mode", "overworld4", "city4", "mainline3", "overworld3", "city3", "mainline2", "city2", "mainline", "overworld2", "city", "overworld", "classic", "flat", "void" };
static const gchar *const generator_names[] = {
	"The mode's own", "Overworld", "Cities", "The endless line", "Overworld (0.67)", "Cities (0.97, first)", "The endless line (0.97, first)", "Cities (0.67)", "The endless line (0.75)", "Overworld (0.46)", "Cities (0.56)", "Overworld (0.45)", "Classic", "Flat", "Void"
};
static const gchar *const generator_help[] = {
	"Whatever the world mode makes its worlds with",
	"Continents, many biomes that blend into each other, vast caves and open oil pools",
	"The overworld with cities, towns, villages, farms, highways and railways",
	"The cities, with a railway through all of them that never ends",
	"The overworld before 0.97: biomes mix column by column, which looks speckled on slopes",
	"The cities on that land",
	"The endless line through that land",
	"The cities before 0.97: no way up to the higher floors of their houses",
	"The endless line before 0.97: likewise",
	"The overworld before 0.67: biomes with hard edges",
	"The cities before 0.67: square grids of streets on a lattice",
	"The overworld before 0.46: one grass everywhere, oil only as seeps",
	"The rolling hills of librecraft 0.14 and earlier",
	"A flat world of grass on dirt: build anywhere",
	"Nothing at all but a platform to stand on"
};
static const gchar *const mode_names[] = { "Survival", "Creative", "Spectator" };
static const gchar *const mode_help[] = {
	"Gather, craft and survive the night",
	"Every block, flight, no damage",
	"Fly through everything; change nothing"
};
static const gchar *const difficulty_names[] = { "Peaceful", "Easy", "Normal", "Hard" };

static void load_world_modes (CraftClient *self);
static void load_mods        (CraftClient *self);

static const gchar *const key_labels[] = {
	"Walk forward", "Walk back", "Strafe left", "Strafe right", "Jump", "Sneak", "Sprint", "Attack / break",
	"Use / place", "Pick block", "Inventory", "Drop item", "Chat", "Command", "Debug overlay", "Screenshot",
	"Fullscreen", "Reload", "Zoom (scope)", "Tech tree", "Recipe book", "Recipe tracker", "Train: reverse",
	"Train: horn", "Party marker", "Photo mode", "Swap hands",
	"View While Driving", "Cab / Inside Train",
	"Train: headlights", "Train: car lights", "Train: left floodlights", "Train: right floodlights"
};
G_STATIC_ASSERT(G_N_ELEMENTS(key_labels) == CRAFT_N_KEYS);

/* ── life cycle ──────────────────────────────────────────────────────── */

/**
 * craft_client_menu_new: (skip)
 *
 * Returns: (transfer full): the menu state, on the title screen
 */
CraftClientMenu *
craft_client_menu_new(void)
{
	CraftClientMenu *m = g_new0(CraftClientMenu, 1);
	guint i;

	m->stack = g_array_new(FALSE, FALSE, sizeof(CraftMenuScreen));
	m->screen = CRAFT_MENU_TITLE;
	for (i = 0; i < N_FIELDS; i++)
		m->fields[i] = g_string_new(NULL);
	m->world_sel = -1;
	m->server_sel = -1;
	m->server_edit = -1;
	m->binding = -1;
	m->last_click_row = -1;
	m->diff_idx = CRAFT_DIFFICULTY_NORMAL;
	return m;
}

/**
 * craft_client_menu_free: (skip)
 * @menu: (nullable): the menu state
 */
void
craft_client_menu_free(
	CraftClientMenu *menu
){
	guint i;

	if (menu == NULL)
		return;
	g_array_unref(menu->stack);
	for (i = 0; i < N_FIELDS; i++)
		g_string_free(menu->fields[i], TRUE);
	g_clear_pointer(&menu->worlds, g_ptr_array_unref);
	g_clear_pointer(&menu->server_names, g_ptr_array_unref);
	g_clear_pointer(&menu->server_addrs, g_ptr_array_unref);
	g_clear_pointer(&menu->world_modes, g_ptr_array_unref);
	g_clear_object(&menu->keys);
	if (menu->staged != NULL)
		craft_mod_install_cancel(menu->staged);
	g_clear_object(&menu->staged);
	g_clear_object(&menu->mods);
	g_clear_pointer(&menu->world_choices, craft_world_mods_free);
	g_free(menu->key_note);
	g_free(menu->saves_dir);
	g_free(menu->notice);
	g_free(menu);
}

/* ── data behind the screens ─────────────────────────────────────────── */

static void
load_keys(
	CraftClient *self
);

static void
set_notice(
	CraftClientMenu *m,
	gboolean         error,
	const gchar     *text
){
	g_free(m->notice);
	m->notice = g_strdup(text);
	m->notice_error = error;
	m->notice_until = g_get_monotonic_time() + NOTICE_US;
}

/*
 * refresh_worlds:
 *
 * Reads the saves directory again (after any change, and whenever the
 * list is opened), keeping the selected world selected.
 */
static void
refresh_worlds(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *selected = NULL;
	GPtrArray *worlds;
	guint i;

	if (m->worlds != NULL && m->world_sel >= 0 && (guint)m->world_sel < m->worlds->len)
		selected = g_strdup(((CraftWorldSummary *)g_ptr_array_index(m->worlds, m->world_sel))->folder);
	g_free(m->saves_dir);
	m->saves_dir = craft_client_saves_dir(self);
	worlds = craft_saves_list(m->saves_dir, &error);
	if (worlds == NULL)
	{
		set_notice(m, TRUE, error->message);
		worlds = g_ptr_array_new_with_free_func((GDestroyNotify)craft_world_summary_free);
	}
	g_clear_pointer(&m->worlds, g_ptr_array_unref);
	m->worlds = worlds;
	/* opened afresh, the world played last (the newest) is selected;
	 * back from editing one, that one stays selected */
	m->world_sel = worlds->len > 0 ? 0 : -1;
	for (i = 0; m->returning && selected != NULL && i < worlds->len; i++)
		if (g_strcmp0(((CraftWorldSummary *)g_ptr_array_index(worlds, i))->folder, selected) == 0)
			m->world_sel = (gint)i;
}

static CraftWorldSummary *
selected_world(
	CraftClientMenu *m
){
	if (m->worlds == NULL || m->world_sel < 0 || (guint)m->world_sel >= m->worlds->len)
		return NULL;
	return g_ptr_array_index(m->worlds, m->world_sel);
}

/*
 * load_servers:
 *
 * client.multiplayer.servers holds `Name=address` entries (an entry
 * without `=` is its own name).
 */
static void
load_servers(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_auto(GStrv) list = craft_config_get_string_list(self->config, "client.multiplayer.servers");
	guint i;

	g_clear_pointer(&m->server_names, g_ptr_array_unref);
	g_clear_pointer(&m->server_addrs, g_ptr_array_unref);
	m->server_names = g_ptr_array_new_with_free_func(g_free);
	m->server_addrs = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; list != NULL && list[i] != NULL; i++)
	{
		const gchar *eq = strchr(list[i], '=');
		g_autofree gchar *name = eq != NULL ? g_strndup(list[i], (gsize)(eq - list[i])) : g_strdup(list[i]);
		g_autofree gchar *addr = g_strdup(eq != NULL ? eq + 1 : list[i]);

		g_strstrip(name);
		g_strstrip(addr);
		if (*addr == '\0')
			continue;
		g_ptr_array_add(m->server_names, g_strdup(*name != '\0' ? name : addr));
		g_ptr_array_add(m->server_addrs, g_steal_pointer(&addr));
	}
	if (m->server_sel >= (gint)m->server_names->len)
		m->server_sel = (gint)m->server_names->len - 1;
}

/* writes the server list back (keeping the file's comments) */
static void
save_servers(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < m->server_names->len; i++)
		g_ptr_array_add(list, g_strdup_printf("%s=%s", (const gchar *)g_ptr_array_index(m->server_names, i),
		                                      (const gchar *)g_ptr_array_index(m->server_addrs, i)));
	g_ptr_array_add(list, NULL);
	if (!craft_config_set_string_list(self->config, "client.multiplayer.servers",
	                                  (const gchar * const *)list->pdata, &error))
	{
		set_notice(m, TRUE, error->message);
		return;
	}
	craft_client_save_settings(self);
}

/* ── navigation ──────────────────────────────────────────────────────── */

/*
 * enter_screen:
 *
 * What a screen needs when it opens: fresh data, cleared fields.
 */
static void
enter_screen(
	CraftClient     *self,
	CraftMenuScreen  screen
){
	CraftClientMenu *m = self->menu;
	CraftWorldSummary *w;

	m->focus = FIELD_NONE;
	m->dragging = 0;
	m->binding = -1;
	switch (screen)
	{
	case CRAFT_MENU_TITLE:
	case CRAFT_MENU_WORLDS:
		refresh_worlds(self);
		if (!m->returning)
			m->world_scroll = 0.0f;
		break;
	case CRAFT_MENU_NEW_WORLD:
		g_string_assign(m->fields[FIELD_WORLD_NAME], "New World");
		g_string_truncate(m->fields[FIELD_SEED], 0);
		m->gen_idx = 0;
		m->mode_idx = 0;
		m->world_mode_idx = 0;
		m->pursuit_idx = -1;
		load_world_modes(self);
		/* starts on the mode the configuration names */
		{
			g_autofree gchar *mode = craft_config_get_string(self->config, "server.world.mode");
			guint i;

			for (i = 0; m->world_modes != NULL && i < m->world_modes->len; i++)
				if (g_strcmp0(((CraftWorldModeSettings *)g_ptr_array_index(m->world_modes, i))->name, mode) == 0)
					m->world_mode_idx = i;
		}
		m->diff_idx = CRAFT_DIFFICULTY_NORMAL;
		m->hardcore = FALSE;
		m->focus = FIELD_WORLD_NAME;
		break;
	case CRAFT_MENU_EDIT_WORLD:
		w = selected_world(m);
		g_string_assign(m->fields[FIELD_RENAME], w != NULL ? w->name : "");
		m->focus = FIELD_RENAME;
		break;
	case CRAFT_MENU_SERVERS:
		load_servers(self);
		break;
	case CRAFT_MENU_EDIT_SERVER:
		if (m->server_edit >= 0 && (guint)m->server_edit < m->server_names->len)
		{
			g_string_assign(m->fields[FIELD_SERVER_NAME], g_ptr_array_index(m->server_names, m->server_edit));
			g_string_assign(m->fields[FIELD_SERVER_ADDRESS], g_ptr_array_index(m->server_addrs, m->server_edit));
		}
		else
		{
			g_string_assign(m->fields[FIELD_SERVER_NAME], "librecraft server");
			g_string_truncate(m->fields[FIELD_SERVER_ADDRESS], 0);
		}
		m->focus = FIELD_SERVER_ADDRESS;
		break;
	case CRAFT_MENU_KEYS:
		load_keys(self);
		m->key_sel = (m->keys != NULL && lrg_auth_keyring_get_n_keys(m->keys) > 0) ? 0 : -1;
		m->key_scroll = 0.0f;
		g_clear_pointer(&m->key_note, g_free);
		break;
	case CRAFT_MENU_WORLD_MODS:
		w = selected_world(m);
		g_clear_pointer(&m->world_choices, craft_world_mods_free);
		if (w != NULL)
		{
			g_autofree gchar *dir = g_build_filename(m->saves_dir, w->folder, NULL);

			m->world_choices = craft_world_mods_load(dir);
		}
		load_mods(self);
		break;
	case CRAFT_MENU_MODS:
		load_mods(self);
		break;
	case CRAFT_MENU_INSTALL_MOD:
		g_string_truncate(m->fields[FIELD_MOD_PATH], 0);
		m->focus = FIELD_MOD_PATH;
		break;
	case CRAFT_MENU_DIRECT_CONNECT:
		{
			g_autofree gchar *last = craft_config_get_string(self->config, "client.multiplayer.last_server");

			g_string_assign(m->fields[FIELD_DIRECT], last);
			m->focus = FIELD_DIRECT;
			break;
		}
	case CRAFT_MENU_SETTINGS:
		{
			g_autofree gchar *name = craft_config_get_string(self->config, "client.player.name");

			g_string_assign(m->fields[FIELD_PLAYER_NAME], name);
			m->settings_scroll = 0.0f;
			m->settings_changed = FALSE;
			break;
		}
	case CRAFT_MENU_DELETE_WORLD:
	case CRAFT_MENU_DELETE_SERVER:
	case CRAFT_MENU_PAUSE:
	case CRAFT_N_MENUS:
	default:
		break;
	}
}

/**
 * craft_client_menu_open: (skip)
 * @self: the client
 * @screen: the screen to show
 *
 * Shows @screen; Back returns to the one shown now.  The title and pause
 * screens start a new history.
 */
void
craft_client_menu_open(
	CraftClient     *self,
	CraftMenuScreen  screen
){
	CraftClientMenu *m = self->menu;

	if (screen == CRAFT_MENU_TITLE || screen == CRAFT_MENU_PAUSE)
		g_array_set_size(m->stack, 0);
	else if (m->screen != screen)
		g_array_append_val(m->stack, m->screen);
	m->screen = screen;
	m->esc_block = TRUE;
	craft_ui_snap();
	/* a message belongs to the screen it was shown on */
	g_clear_pointer(&m->notice, g_free);
	m->returning = FALSE;
	enter_screen(self, screen);
}

/**
 * craft_client_menu_get_screen: (skip)
 * @self: the client
 *
 * Returns: the screen shown (or shown last)
 */
CraftMenuScreen
craft_client_menu_get_screen(
	CraftClient *self
){
	return self->menu->screen;
}

/* leaving settings writes them; the others just go */
static void
leave_screen(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;

	/* a mod looked at and not let in is not kept */
	if (m->screen == CRAFT_MENU_INSTALL_MOD && m->staged != NULL)
	{
		craft_mod_install_cancel(m->staged);
		g_clear_object(&m->staged);
	}
	if (m->screen == CRAFT_MENU_SETTINGS)
	{
		g_autofree gchar *name = g_strstrip(g_strdup(m->fields[FIELD_PLAYER_NAME]->str));

		if (*name != '\0')
			craft_config_set_string(self->config, "client.player.name", name, NULL);
		craft_client_apply_settings(self);
		craft_client_save_settings(self);
	}
}

/* Back: the previous screen (from pause, back into the game) */
static void
go_back(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	CraftMenuScreen prev;

	leave_screen(self);
	if (m->stack->len == 0)
	{
		if (m->screen == CRAFT_MENU_PAUSE)
			self->paused = FALSE;
		return;
	}
	prev = g_array_index(m->stack, CraftMenuScreen, m->stack->len - 1);
	g_array_set_size(m->stack, m->stack->len - 1);
	m->screen = prev;
	m->esc_block = TRUE;
	craft_ui_snap();
	m->returning = TRUE;
	enter_screen(self, prev);
	m->returning = FALSE;
}

/* ── drawing helpers ─────────────────────────────────────────────────── */

static void
text_shadow(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	Color        color
){
	gint off = MAX(1, size / 10);

	DrawText(text, x + off, y + off, size, (Color){ 0, 0, 0, 170 });
	DrawText(text, x, y, size, color);
}

static void
text_centered(
	const gchar *text,
	gint         cx,
	gint         y,
	gint         size,
	Color        color
){
	text_shadow(text, cx - MeasureText(text, size) / 2, y, size, color);
}

/*
 * text_fit:
 *
 * @text cut to fit @width pixels at @size, with "..." when cut.
 */
static gchar *
text_fit(
	const gchar *text,
	gint         size,
	gint         width
){
	glong len = g_utf8_strlen(text, -1);
	glong n;

	if (MeasureText(text, size) <= width)
		return g_strdup(text);
	for (n = len; n > 0; n--)
	{
		g_autofree gchar *head = g_utf8_substring(text, 0, n);
		g_autofree gchar *cut = g_strconcat(head, "...", NULL);

		if (MeasureText(cut, size) <= width)
			return g_steal_pointer(&cut);
	}
	return g_strdup("...");
}

/*
 * text_wrapped:
 *
 * Draws @text centred on @cx in lines of at most @width pixels.
 *
 * Returns: the height used
 */
static gint
text_wrapped(
	const gchar *text,
	gint         cx,
	gint         y,
	gint         width,
	gint         size,
	Color        color
){
	g_auto(GStrv) words = g_strsplit(text, " ", -1);
	g_autoptr(GString) line = g_string_new(NULL);
	gint top = y;
	guint i;

	for (i = 0; words[i] != NULL; i++)
	{
		g_autofree gchar *trial = line->len > 0 ? g_strdup_printf("%s %s", line->str, words[i]) : g_strdup(words[i]);

		if (line->len > 0 && MeasureText(trial, size) > width)
		{
			text_centered(line->str, cx, y, size, color);
			y += size + size / 3;
			g_string_assign(line, words[i]);
		}
		else
			g_string_assign(line, trial);
	}
	if (line->len > 0)
	{
		text_centered(line->str, cx, y, size, color);
		y += size + size / 3;
	}
	return y - top;
}

/* says where a widget is, for a gamepad's d-pad (0.70); one in a scrolled
 * list says so wherever it is, so the d-pad can scroll to it */
static void
target(
	CraftClient *self,
	Rectangle    r
){
	CraftClientMenu *m = self->menu;

	if (m->clip.height < (gfloat)self->height)
		craft_ui_target_in(r, m->clip);
	else
		craft_ui_target(r);
}

/* whether this frame's click landed in @r (and inside the clip area) */
static gboolean
hit(
	CraftClientMenu *m,
	Rectangle        r
){
	return m->clicked && CheckCollisionPointRec(m->mouse, r) && CheckCollisionPointRec(m->mouse, m->clip);
}

static gboolean
hovered(
	CraftClientMenu *m,
	Rectangle        r
){
	return CheckCollisionPointRec(m->mouse, r) && CheckCollisionPointRec(m->mouse, m->clip);
}

static void
panel(
	Rectangle r,
	Color     fill,
	Color     edge,
	gint      u
){
	DrawRectangleRec(r, fill);
	DrawRectangleLinesEx(r, (gfloat)MAX(1, u), edge);
}

/*
 * button:
 *
 * A button with @label; a disabled one is drawn greyed and never fires.
 *
 * Returns: %TRUE when it was clicked this frame
 */
static gboolean
button(
	CraftClient *self,
	Rectangle    r,
	const gchar *label,
	gboolean     enabled
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint size = 10 * u;
	gboolean over = enabled && hovered(m, r);
	g_autofree gchar *fit = text_fit(label, size, (gint)r.width - 8 * u);
	Color fill = !enabled ? (Color){ 40, 40, 44, 220 } : over ? (Color){ 92, 110, 150, 235 } : (Color){ 64, 66, 74, 235 };
	Color edge = over ? (Color){ 235, 235, 245, 255 } : (Color){ 18, 18, 22, 255 };

	if (enabled)
		target(self, r);
	panel(r, fill, edge, u);
	/* a lighter top edge gives the button some depth */
	DrawRectangle((gint)r.x + u, (gint)r.y + u, (gint)r.width - 2 * u, u,
	              enabled ? (Color){ 255, 255, 255, 40 } : (Color){ 255, 255, 255, 10 });
	text_centered(fit, (gint)(r.x + r.width / 2), (gint)(r.y + (r.height - size) / 2), size,
	              enabled ? (over ? (Color){ 255, 255, 160, 255 } : RAYWHITE) : (Color){ 130, 130, 130, 255 });
	if (enabled && hit(m, r))
	{
		m->clicked = FALSE;
		craft_client_audio_play(self, CRAFT_SOUND_CLICK, NULL);
		return TRUE;
	}
	return FALSE;
}

/*
 * text_field:
 *
 * A one-line text field (typing goes to the focused one, see
 * type_into_focus()).  @hint is shown greyed while it is empty.
 */
static void
text_field(
	CraftClient *self,
	Rectangle    r,
	FieldId      id,
	const gchar *hint
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint size = 10 * u;
	gboolean focused = m->focus == id;
	GString *text = m->fields[id];
	gint inner = (gint)r.width - 8 * u;
	const gchar *shown = text->str;
	gint w;

	target(self, r);
	if (hit(m, r))
	{
		m->focus = id;
		m->clicked = FALSE;
		craft_ui_keyboard_show();
	}
	panel(r, (Color){ 0, 0, 0, 220 }, focused ? (Color){ 240, 240, 240, 255 } : (Color){ 140, 140, 140, 255 }, u);
	BeginScissorMode((gint)r.x + u, (gint)r.y, (gint)r.width - 2 * u, (gint)r.height);
	/* long text scrolls left so the end (and the caret) stays in view */
	while (*shown != '\0' && MeasureText(shown, size) > inner)
		shown = g_utf8_next_char(shown);
	if (text->len == 0 && hint != NULL && !focused)
		DrawText(hint, (gint)r.x + 4 * u, (gint)(r.y + (r.height - size) / 2), size, (Color){ 120, 120, 120, 255 });
	else
		DrawText(shown, (gint)r.x + 4 * u, (gint)(r.y + (r.height - size) / 2), size, RAYWHITE);
	if (focused && fmod(GetTime(), 1.0) < 0.55)
	{
		w = MeasureText(shown, size);
		DrawRectangle((gint)r.x + 4 * u + w + u, (gint)(r.y + (r.height - size) / 2), MAX(1, u), size, RAYWHITE);
	}
	EndScissorMode();
}

/*
 * type_into_focus:
 *
 * Feeds this frame's typing to the focused field: characters, Backspace
 * (held, it repeats), Ctrl+V and Ctrl+Backspace (a word).  Fields hold at
 * most @max characters of one line.
 */
static void
type_into_focus(
	CraftClientMenu *m
){
	GString *text;
	gint ch;
	glong max;

	if (m->focus == FIELD_NONE)
	{
		while (craft_ui_char() > 0)
			;
		return;
	}
	text = m->fields[m->focus];
	craft_ui_text(text->str, FALSE);
	max = m->focus == FIELD_PLAYER_NAME ? MAX_PLAYER_CHARS
	      : (m->focus == FIELD_SERVER_ADDRESS || m->focus == FIELD_DIRECT) ? MAX_ADDRESS_CHARS
	      : m->focus == FIELD_MOD_PATH ? MAX_PATH_CHARS : MAX_NAME_CHARS;
	while ((ch = craft_ui_char()) > 0)
	{
		gchar buf[8];
		gint n;

		if (ch < 0x20 || ch == 0x7f || g_utf8_strlen(text->str, -1) >= max)
			continue;
		/* player names travel in chat and file names: keep them plain */
		if (m->focus == FIELD_PLAYER_NAME && !(g_ascii_isalnum(ch) || ch == '_' || ch == '-'))
			continue;
		n = g_unichar_to_utf8((gunichar)ch, buf);
		g_string_append_len(text, buf, n);
	}
	if ((craft_ui_key_pressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && text->len > 0)
	{
		if (IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL))
		{
			/* a word, and the spaces before it */
			while (text->len > 0 && text->str[text->len - 1] == ' ')
				g_string_truncate(text, text->len - 1);
			while (text->len > 0 && text->str[text->len - 1] != ' ')
				g_string_truncate(text, text->len - 1);
		}
		else
		{
			const gchar *last = g_utf8_find_prev_char(text->str, text->str + text->len);

			g_string_truncate(text, last != NULL ? (gsize)(last - text->str) : 0);
		}
	}
	if ((IsKeyDown(KEY_LEFT_CONTROL) || IsKeyDown(KEY_RIGHT_CONTROL)) && craft_ui_key_pressed(KEY_V))
	{
		const gchar *clip = GetClipboardText();
		const gchar *p;

		for (p = clip; p != NULL && *p != '\0' && g_utf8_strlen(text->str, -1) < max; p = g_utf8_next_char(p))
		{
			gunichar c = g_utf8_get_char_validated(p, -1);
			gchar buf[8];

			if (c == (gunichar)-1 || c == (gunichar)-2)
				break;
			if (c < 0x20 || c == 0x7f)
				continue;
			g_string_append_len(text, buf, g_unichar_to_utf8(c, buf));
		}
	}
}

/*
 * slider:
 *
 * A slider over [@min, @max] in steps of @step, labelled with
 * @label_text.  Drag anywhere on it.
 *
 * Returns: %TRUE when *@value changed
 */
static gboolean
slider(
	CraftClient *self,
	Rectangle    r,
	const gchar *label_text,
	gdouble     *value,
	gdouble      min,
	gdouble      max,
	gdouble      step
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint id = (gint)++m->widget_serial;
	gdouble frac = (max > min) ? CLAMP((*value - min) / (max - min), 0.0, 1.0) : 0.0;
	gboolean over = hovered(m, r);
	gdouble before = *value;
	gint knob_w = 8 * u;
	g_autofree gchar *fit = text_fit(label_text, 10 * u, (gint)r.width - 8 * u);

	target(self, r);
	if (hit(m, r))
	{
		m->dragging = id;
		m->clicked = FALSE;
		/* a pad takes the knob where it is; the d-pad or the stick moves it */
		if (craft_ui_pad_mode())
		{
			m->mouse.x = r.x + (gfloat)(frac * (r.width - knob_w)) + (gfloat)knob_w / 2;
			craft_ui_warp(m->mouse.x, m->mouse.y);
		}
	}
	if (m->dragging == id)
	{
		if (!craft_ui_down(MOUSE_BUTTON_LEFT))
			m->dragging = 0;
		else
		{
			gdouble f = CLAMP((m->mouse.x - r.x - knob_w / 2.0) / (r.width - knob_w), 0.0, 1.0);
			gdouble v = min + f * (max - min);

			if (step > 0.0)
				v = min + floor((v - min) / step + 0.5) * step;
			*value = CLAMP(v, min, max);
			frac = (max > min) ? (*value - min) / (max - min) : 0.0;
		}
	}
	panel(r, (Color){ 20, 20, 24, 230 }, over || m->dragging == id ? (Color){ 235, 235, 245, 255 } : (Color){ 18, 18, 22, 255 },
	      u);
	{
		Rectangle k = { r.x + (gfloat)(frac * (r.width - knob_w)), r.y, (gfloat)knob_w, r.height };

		/* see-through, so the label stays readable over it */
		panel(k, (Color){ 140, 150, 175, 140 }, (Color){ 230, 230, 240, 255 }, u);
	}
	text_centered(fit, (gint)(r.x + r.width / 2), (gint)(r.y + (r.height - 10 * u) / 2), 10 * u, RAYWHITE);
	return *value != before;
}

/* a lone line of grey help under a widget */
static void
help_line(
	CraftClientMenu *m,
	const gchar     *text,
	gint             cx,
	gint             y
){
	text_centered(text, cx, y, 8 * m->u, (Color){ 170, 170, 175, 255 });
}

/*
 * draw_tile:
 *
 * One face of a block from the voxel atlas into @dst, tinted.
 *
 * Returns: %FALSE when the atlas or the block has no tile
 */
static gboolean
draw_tile(
	CraftClient  *self,
	guint16       block,
	LrgVoxelFace  face,
	Rectangle     dst,
	Color         tint
){
	guint tiles_x = 1;
	guint16 tile;
	gfloat tw;
	Rectangle src;

	if (block == 0 || !IsTextureValid(self->block_atlas))
		return FALSE;
	tile = lrg_voxel_block_registry_get_tile(self->registry, block, face);
	if (tile == LRG_VOXEL_BLOCK_NO_TILE)
		return FALSE;
	lrg_voxel_block_registry_get_atlas(self->registry, &tiles_x, NULL);
	tiles_x = MAX(tiles_x, 1u);
	tw = (gfloat)self->block_atlas.width / (gfloat)tiles_x;
	src = (Rectangle){ (gfloat)(tile % tiles_x) * tw, (gfloat)(tile / tiles_x) * tw, tw, tw };
	DrawTexturePro(self->block_atlas, src, dst, (Vector2){ 0, 0 }, 0.0f, tint);
	return TRUE;
}

/*
 * draw_background:
 *
 * A slice of ground drifting past: sky, a grass line, dirt, then stone
 * with ores and deep rock, drawn from the block atlas.  @dim darkens it
 * for screens with lists and text.
 */
static void
draw_background(
	CraftClient *self,
	guint8       dim
){
	gint u = self->menu->u;
	gint t = 32 * u;
	gint horizon = self->height * 2 / 5;
	gint rows = (self->height - horizon) / t + 2;
	gint cols = self->width / t + 2;
	gdouble drift = fmod(GetTime() * 6.0 * u, (gdouble)t);
	gint64 first_col = (gint64)(GetTime() * 6.0 * u / t);
	static const gchar *const ores[] = { "coal_ore", "iron_ore", "copper_ore", "tin_ore", "gold_ore", "ruby_ore" };
	guint16 grass = lrg_voxel_block_registry_lookup(self->registry, "grass");
	guint16 dirt = lrg_voxel_block_registry_lookup(self->registry, "dirt");
	guint16 stone = lrg_voxel_block_registry_lookup(self->registry, "stone");
	guint16 deep = lrg_voxel_block_registry_lookup(self->registry, "deepslate");
	gint r;
	gint c;

	ClearBackground((Color){ 24, 26, 32, 255 });
	DrawRectangleGradientV(0, 0, self->width, horizon, (Color){ 74, 120, 190, 255 }, (Color){ 160, 200, 235, 255 });
	for (r = 0; r < rows; r++)
	{
		for (c = 0; c < cols; c++)
		{
			Rectangle dst = { (gfloat)(c * t - drift), (gfloat)(horizon + r * t), (gfloat)t, (gfloat)t };
			guint32 h = (guint32)((first_col + c) * 73856093) ^ (guint32)(r * 19349663);
			guint16 block;
			LrgVoxelFace face = LRG_VOXEL_FACE_NEG_Z;

			h = (h ^ (h >> 13)) * 0x5bd1e995u;
			h ^= h >> 15;
			if (r == 0)
				block = grass;
			else if (r < 4)
				block = dirt;
			else if (r > 9)
				block = deep != 0 ? deep : stone;
			else if (h % 11u == 0)
				block = lrg_voxel_block_registry_lookup(self->registry, ores[(h >> 8) % G_N_ELEMENTS(ores)]);
			else
				block = stone;
			if (!draw_tile(self, block, face, dst, WHITE))
				DrawRectangleRec(dst, r == 0 ? (Color){ 90, 150, 70, 255 } : r < 4 ? (Color){ 120, 85, 60, 255 }
				                                                                     : (Color){ 110, 110, 115, 255 });
		}
	}
	/* darker with depth, and the screen's own dimming over it all */
	DrawRectangleGradientV(0, horizon, self->width, self->height - horizon, (Color){ 0, 0, 0, 40 },
	                       (Color){ 0, 0, 0, 200 });
	if (dim > 0)
		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, dim });
}

static void
draw_logo(
	CraftClient *self,
	gint         y
){
	gint u = self->menu->u;
	gint size = 40 * u;
	const gchar *logo = "librecraft";
	gint w = MeasureText(logo, size);
	gint x = (self->width - w) / 2;

	/* a heavy drop shadow, then the name in two greens */
	DrawText(logo, x + 3 * u, y + 3 * u, size, (Color){ 0, 0, 0, 200 });
	DrawText(logo, x, y, size, (Color){ 96, 190, 90, 255 });
	BeginScissorMode(0, y, self->width, size / 2);
	DrawText(logo, x, y, size, (Color){ 150, 230, 130, 255 });
	EndScissorMode();
	text_centered("oil, machines and code", self->width / 2, y + size + 4 * u, 10 * u, (Color){ 235, 220, 140, 255 });
}

static void
draw_title_bar(
	CraftClient *self,
	const gchar *title
){
	text_centered(title, self->width / 2, 10 * self->menu->u, 10 * self->menu->u, RAYWHITE);
}

static void
draw_notice(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;

	gint u = m->u;
	gint w;
	gint h;

	if (m->notice == NULL || g_get_monotonic_time() > m->notice_until)
		return;
	/* a toast over the top of the screen, sized to its text */
	w = MIN(MeasureText(m->notice, 8 * u) + 16 * u, self->width - 20 * u);
	h = 8 * u * ((MeasureText(m->notice, 8 * u) / MAX(w - 16 * u, 1)) + 1) + 12 * u;
	panel((Rectangle){ (gfloat)((self->width - w) / 2), (gfloat)(4 * u), (gfloat)w, (gfloat)h }, (Color){ 10, 10, 14, 235 },
	      m->notice_error ? (Color){ 200, 80, 70, 255 } : (Color){ 90, 170, 90, 255 }, u);
	text_wrapped(m->notice, self->width / 2, 10 * u, w - 16 * u, 8 * u,
	             m->notice_error ? (Color){ 255, 140, 130, 255 } : (Color){ 170, 235, 160, 255 });
}

/* a row of @n equal buttons, @w wide in all, centred on the screen */
static Rectangle
row_rect(
	CraftClient *self,
	gint         y,
	gint         w,
	gint         n,
	gint         i
){
	gint u = self->menu->u;
	gint gap = 4 * u;
	gint bw = (w - gap * (n - 1)) / n;
	gint x0 = (self->width - w) / 2;

	return (Rectangle){ (gfloat)(x0 + i * (bw + gap)), (gfloat)y, (gfloat)bw, (gfloat)(20 * u) };
}

/* the wheel scrolls a list; returns the clamped scroll */
static gfloat
scroll_list(
	CraftClientMenu *m,
	Rectangle        area,
	gfloat           scroll,
	gfloat           content
){
	gfloat wheel = craft_ui_wheel();

	if (wheel != 0.0f && CheckCollisionPointRec(m->mouse, area))
		scroll -= wheel * 24.0f * m->u;
	/* what the d-pad jumped to is brought into view */
	scroll += craft_ui_take_scroll();
	return CLAMP(scroll, 0.0f, MAX(0.0f, content - area.height));
}

/* ── the screens ─────────────────────────────────────────────────────── */

static void
play_selected(
	CraftClient *self
){
	CraftWorldSummary *w = selected_world(self->menu);

	if (w == NULL)
		return;
	if (w->problem != NULL || w->locked)
	{
		set_notice(self->menu, TRUE, w->problem != NULL ? w->problem : "That world is open in a server or an editor");
		return;
	}
	craft_client_request_world(self, w->folder, NULL);
}

static void
screen_title(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint y = self->height * 2 / 5 + 8 * u;
	gint w = 200 * u;
	gint step = 24 * u;
	CraftWorldSummary *last = (m->worlds != NULL && m->worlds->len > 0) ? g_ptr_array_index(m->worlds, 0) : NULL;

	draw_background(self, 60);
	draw_logo(self, self->height / 7);
	if (last != NULL)
	{
		g_autofree gchar *label = g_strdup_printf("Continue: %s", last->name);

		if (button(self, row_rect(self, y, w, 1, 0), label, last->problem == NULL && !last->locked))
			craft_client_request_world(self, last->folder, NULL);
		y += step;
	}
	if (button(self, row_rect(self, y, w, 1, 0), "Singleplayer", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_WORLDS);
	y += step;
	if (button(self, row_rect(self, y, w, 1, 0), "Multiplayer", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_SERVERS);
	y += step + 8 * u;
	if (button(self, row_rect(self, y, w, 3, 0), "Settings", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_SETTINGS);
	if (button(self, row_rect(self, y, w, 3, 1), "Mods", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_MODS);
	if (button(self, row_rect(self, y, w, 3, 2), "Quit", TRUE))
		self->quit = TRUE;

	{
		g_autofree gchar *version = g_strdup_printf("librecraft %s", CRAFT_VERSION_STRING);
		const gchar *license = "Free software: AGPL-3.0-or-later";

		text_shadow(version, 4 * u, self->height - 12 * u, 8 * u, RAYWHITE);
		text_shadow(license, self->width - MeasureText(license, 8 * u) - 4 * u, self->height - 12 * u, 8 * u,
		            RAYWHITE);
	}
}

/*
 * world_row:
 *
 * One save in the list: its name, folder and date, and how it plays (or
 * why it cannot be played).
 */
static void
world_row(
	CraftClient       *self,
	CraftWorldSummary *w,
	Rectangle          r,
	gboolean           selected
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint icon = (gint)r.height - 8 * u;
	gint tx = (gint)r.x + icon + 10 * u;
	gint tw = (gint)r.width - icon - 14 * u;
	g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(w->last_played);
	g_autofree gchar *date = when != NULL ? g_date_time_format(when, "%Y-%m-%d %H:%M") : g_strdup("?");
	g_autofree gchar *size = g_format_size(w->size);
	g_autofree gchar *line2 = g_strdup_printf("%s  (%s, %s)", w->folder, date, size);
	g_autofree gchar *line3 = NULL;
	g_autofree gchar *fit = NULL;
	Color line3_color = (Color){ 170, 170, 175, 255 };
	guint16 block;
	guint gen;

	if (selected)
		panel(r, (Color){ 0, 0, 0, 150 }, (Color){ 220, 220, 225, 255 }, u);
	else if (hovered(m, r))
		DrawRectangleRec(r, (Color){ 255, 255, 255, 25 });

	/* the world's look: grass for the overworld, stone for the void... */
	block = lrg_voxel_block_registry_lookup(self->registry, g_strcmp0(w->generator, "void") == 0 ? "stone"
	                                        : g_strcmp0(w->generator, "flat") == 0 ? "dirt" : "grass");
	draw_tile(self, block, LRG_VOXEL_FACE_NEG_Z,
	          (Rectangle){ r.x + 4 * u, r.y + 4 * u, (gfloat)icon, (gfloat)icon }, WHITE);

	if (w->problem != NULL)
	{
		line3 = g_strdup_printf("Cannot be played: %s", w->problem);
		line3_color = (Color){ 255, 120, 110, 255 };
	}
	else
	{
		for (gen = 0; gen < G_N_ELEMENTS(generators); gen++)
			if (g_strcmp0(generators[gen], w->generator) == 0)
				break;
		/* (0.54) a world mode other than survival leads the line */
		line3 = g_strdup_printf("%s%s%s%s, %s, %s%s", (w->mode != NULL && g_strcmp0(w->mode, "survival") != 0) ? w->mode : "",
		                        (w->mode != NULL && g_strcmp0(w->mode, "survival") != 0) ? ": " : "",
		                        w->hardcore ? "Hardcore " : "",
		                        mode_names[MIN((guint)w->game_mode, G_N_ELEMENTS(mode_names) - 1)],
		                        difficulty_names[MIN((guint)w->difficulty, G_N_ELEMENTS(difficulty_names) - 1)],
		                        gen < G_N_ELEMENTS(generators) ? generator_names[gen] : w->generator,
		                        w->locked ? "  (open elsewhere)" : "");
		if (w->locked)
			line3_color = (Color){ 240, 210, 110, 255 };
	}
	fit = text_fit(w->name, 10 * u, tw);
	DrawText(fit, tx, (gint)r.y + 4 * u, 10 * u, RAYWHITE);
	g_free(fit);
	fit = text_fit(line2, 8 * u, tw);
	DrawText(fit, tx, (gint)r.y + 16 * u, 8 * u, (Color){ 150, 150, 155, 255 });
	g_free(fit);
	fit = text_fit(line3, 8 * u, tw);
	DrawText(fit, tx, (gint)r.y + 26 * u, 8 * u, line3_color);
}

static void
screen_worlds(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint list_w = MIN(300 * u, self->width - 20 * u);
	gint row_h = 38 * u;
	gint top = 28 * u;
	gint bottom = self->height - 56 * u;
	Rectangle area = { (gfloat)((self->width - list_w) / 2), (gfloat)top, (gfloat)list_w, (gfloat)(bottom - top) };
	gint n = m->worlds != NULL ? (gint)m->worlds->len : 0;
	CraftWorldSummary *sel = selected_world(m);
	gboolean can_play = sel != NULL && sel->problem == NULL && !sel->locked;
	gboolean can_change = sel != NULL && !sel->locked;
	gint i;
	gint y;

	draw_background(self, 150);
	draw_title_bar(self, "Select World");
	m->world_scroll = scroll_list(m, area, m->world_scroll, (gfloat)(n * row_h));

	/* keys: arrows pick, Enter plays, Delete deletes */
	if (n > 0 && craft_ui_key_pressed(KEY_DOWN))
		m->world_sel = MIN(m->world_sel + 1, n - 1);
	if (n > 0 && craft_ui_key_pressed(KEY_UP))
		m->world_sel = MAX(m->world_sel - 1, 0);
	if (craft_ui_key_pressed(KEY_ENTER) && can_play)
	{
		play_selected(self);
		return;
	}
	if (craft_ui_key_pressed(KEY_DELETE) && can_change)
	{
		craft_client_menu_open(self, CRAFT_MENU_DELETE_WORLD);
		return;
	}

	DrawRectangleRec(area, (Color){ 0, 0, 0, 90 });
	if (n == 0)
		text_wrapped("No worlds yet. Create one to start playing.", self->width / 2, top + 40 * u, list_w - 20 * u,
		             10 * u, (Color){ 200, 200, 205, 255 });
	BeginScissorMode((gint)area.x, (gint)area.y, (gint)area.width, (gint)area.height);
	m->clip = area;
	for (i = 0; i < n; i++)
	{
		Rectangle r = { area.x, area.y + (gfloat)(i * row_h) - m->world_scroll, area.width, (gfloat)(row_h - 2 * u) };

		target(self, r);
		if (r.y + r.height < area.y || r.y > area.y + area.height)
			continue;
		world_row(self, g_ptr_array_index(m->worlds, i), r, i == m->world_sel);
		if (hit(m, r))
		{
			gdouble now = GetTime();

			m->clicked = FALSE;
			/* a second click on the same row soon after plays it */
			if (m->last_click_row == i && now - m->last_click_at < DOUBLE_CLICK_S && i == m->world_sel)
			{
				m->world_sel = i;
				EndScissorMode();
				m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };
				play_selected(self);
				return;
			}
			m->world_sel = i;
			m->last_click_row = i;
			m->last_click_at = now;
		}
	}
	EndScissorMode();
	m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };

	y = bottom + 6 * u;
	if (button(self, row_rect(self, y, list_w, 2, 0), "Play Selected World", can_play))
		play_selected(self);
	if (button(self, row_rect(self, y, list_w, 2, 1), "Create New World", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_NEW_WORLD);
	y += 24 * u;
	if (button(self, row_rect(self, y, list_w, 4, 0), "Edit", can_change))
		craft_client_menu_open(self, CRAFT_MENU_EDIT_WORLD);
	if (button(self, row_rect(self, y, list_w, 4, 1), "Delete", can_change))
		craft_client_menu_open(self, CRAFT_MENU_DELETE_WORLD);
	if (button(self, row_rect(self, y, list_w, 4, 2), "Refresh", TRUE))
		refresh_worlds(self);
	if (button(self, row_rect(self, y, list_w, 4, 3), "Back", TRUE) || esc)
		go_back(self);
}

/* the labelled field rows of the forms */
static gint
form_field(
	CraftClient *self,
	gint         y,
	const gchar *label,
	FieldId      id,
	const gchar *hint
){
	gint u = self->menu->u;
	gint w = MIN(200 * u, self->width - 20 * u);
	gint x = (self->width - w) / 2;

	text_shadow(label, x, y, 8 * u, (Color){ 200, 200, 205, 255 });
	text_field(self, (Rectangle){ (gfloat)x, (gfloat)(y + 10 * u), (gfloat)w, (gfloat)(20 * u) }, id, hint);
	return y + 34 * u;
}

/* Tab moves the keyboard to the next field of the screen */
static void
tab_between(
	CraftClientMenu *m,
	const FieldId   *ids,
	guint            n
){
	guint i;

	if (!craft_ui_key_pressed(KEY_TAB) || n == 0)
		return;
	for (i = 0; i < n; i++)
		if (ids[i] == m->focus)
			break;
	m->focus = ids[(i + 1) % n];
}

static void
create_world(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_autofree gchar *name = g_strstrip(g_strdup(m->fields[FIELD_WORLD_NAME]->str));
	g_autofree gchar *seed = g_strstrip(g_strdup(m->fields[FIELD_SEED]->str));
	g_autofree gchar *saves = craft_client_saves_dir(self);
	g_autofree gchar *folder = NULL;
	CraftLevelInfo *level;

	if (*name == '\0')
	{
		g_free(name);
		name = g_strdup("New World");
	}
	folder = craft_saves_folder_for_name(saves, name);
	level = craft_level_info_new();
	g_free(level->name);
	level->name = g_strdup(name);
	level->seed = craft_world_seed_from_string(seed);
	g_free(level->generator);
	level->generator = g_strdup(generators[m->gen_idx]);
	/* (0.54) the world mode; "mode" lets the server pick the mode's generator */
	if (m->world_modes != NULL && m->world_mode_idx < m->world_modes->len)
	{
		const CraftWorldModeSettings *ws = g_ptr_array_index(m->world_modes, m->world_mode_idx);

		g_free(level->mode);
		level->mode = g_strdup(ws->name);
		if (ws->bases == CRAFT_BASE_RULE_TRAIN)
			level->pursuit = m->pursuit_idx;
	}
	level->game_mode = (CraftGameMode)m->mode_idx;
	level->difficulty = (CraftDifficulty)m->diff_idx;
	level->hardcore = m->hardcore;
	craft_client_request_world(self, folder, level);
	craft_level_info_free(level);
}

static void
screen_new_world(
	CraftClient *self,
	gboolean     esc
){
	static const FieldId order[] = { FIELD_WORLD_NAME, FIELD_SEED };
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint w = MIN(200 * u, self->width - 20 * u);
	gint y = 28 * u;
	g_autofree gchar *saves = craft_client_saves_dir(self);
	g_autofree gchar *name = g_strstrip(g_strdup(m->fields[FIELD_WORLD_NAME]->str));
	g_autofree gchar *folder = craft_saves_folder_for_name(saves, *name != '\0' ? name : "New World");
	g_autofree gchar *where = g_strdup_printf("Saved in: %s", folder);
	g_autofree gchar *label = NULL;

	draw_background(self, 150);
	draw_title_bar(self, "Create New World");
	tab_between(m, order, G_N_ELEMENTS(order));

	y = form_field(self, y, "World Name", FIELD_WORLD_NAME, "New World");
	help_line(m, where, self->width / 2, y - 2 * u);
	y += 10 * u;
	/* (0.54) the world mode: its name, and what it is */
	if (m->world_modes != NULL && m->world_modes->len > 0)
	{
		const CraftWorldModeSettings *ws;

		m->world_mode_idx = MIN(m->world_mode_idx, m->world_modes->len - 1);
		ws = g_ptr_array_index(m->world_modes, m->world_mode_idx);
		label = g_strdup_printf("World Mode: %s", ws->label);
		if (button(self, row_rect(self, y, w, 1, 0), label, TRUE))
			m->world_mode_idx = (m->world_mode_idx + 1) % m->world_modes->len;
		help_line(m, ws->description, self->width / 2, y + 22 * u);
		y += 34 * u;
		/* (0.76) how hard the horde follows the train */
		if (ws->bases == CRAFT_BASE_RULE_TRAIN)
		{
			static const gchar *const names[] = { "Off", "Easy", "Normal", "Hard" };
			static const gchar *const help[] = {
				"No horde: only fuel, food and loot move you on",
				"The horde takes a quarter of an hour to catch a standing train",
				"The horde takes ten minutes to catch a standing train; driving shakes it off",
				"The horde takes six minutes to catch a standing train, and there are more of them"
			};
			gint now = (m->pursuit_idx >= 0) ? m->pursuit_idx : (gint)ws->pursuit;

			g_free(label);
			label = g_strdup_printf("The Horde Follows: %s", names[CLAMP(now, 0, 3)]);
			if (button(self, row_rect(self, y, w, 1, 0), label, TRUE))
				m->pursuit_idx = (now + 1) % 4;
			help_line(m, help[CLAMP(now, 0, 3)], self->width / 2, y + 22 * u);
			y += 34 * u;
		}
		g_clear_pointer(&label, g_free);
	}
	y = form_field(self, y, "Seed for the world generator", FIELD_SEED, "Leave blank for a random seed");
	y += 2 * u;

	label = g_strdup_printf("World Type: %s", generator_names[m->gen_idx]);
	if (button(self, row_rect(self, y, w, 1, 0), label, TRUE))
		m->gen_idx = (m->gen_idx + 1) % G_N_ELEMENTS(generators);
	help_line(m, generator_help[m->gen_idx], self->width / 2, y + 22 * u);
	y += 34 * u;
	g_free(label);
	label = g_strdup_printf("Game Mode: %s", mode_names[m->mode_idx]);
	if (button(self, row_rect(self, y, w, 1, 0), label, TRUE))
		m->mode_idx = (m->mode_idx + 1) % G_N_ELEMENTS(mode_names);
	help_line(m, mode_help[m->mode_idx], self->width / 2, y + 22 * u);
	y += 34 * u;
	g_free(label);
	label = g_strdup_printf("Difficulty: %s", difficulty_names[m->diff_idx]);
	if (button(self, row_rect(self, y, w, 2, 0), label, TRUE))
		m->diff_idx = (m->diff_idx + 1) % G_N_ELEMENTS(difficulty_names);
	g_free(label);
	label = g_strdup_printf("Hardcore: %s", m->hardcore ? "On" : "Off");
	if (button(self, row_rect(self, y, w, 2, 1), label, TRUE))
		m->hardcore = !m->hardcore;
	if (m->hardcore)
		help_line(m, "One life: the world is lost when you die", self->width / 2, y + 22 * u);

	y = self->height - 30 * u;
	if (button(self, row_rect(self, y, MIN(310 * u, self->width - 20 * u), 2, 0), "Create New World", TRUE) ||
	    craft_ui_key_pressed(KEY_ENTER))
	{
		create_world(self);
		return;
	}
	if (button(self, row_rect(self, y, MIN(310 * u, self->width - 20 * u), 2, 1), "Cancel", TRUE) || esc)
		go_back(self);
}

static void
screen_edit_world(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	CraftWorldSummary *w = selected_world(m);
	gint u = m->u;
	gint bw = MIN(310 * u, self->width - 20 * u);
	gint y = 28 * u;
	g_autoptr(GError) error = NULL;

	draw_background(self, 150);
	draw_title_bar(self, "Edit World");
	if (w == NULL)
	{
		go_back(self);
		return;
	}
	y = form_field(self, y, "World Name", FIELD_RENAME, w->name);
	{
		g_autofree gchar *size = g_format_size(w->size);
		g_autofree gchar *l1 = g_strdup_printf("Folder: %s", w->folder);
		g_autofree gchar *l2 = g_strdup_printf("Seed: %u    Type: %s    Mode: %s", w->seed, w->generator,
		                                       w->mode != NULL ? w->mode : "survival");
		g_autofree gchar *l3 = g_strdup_printf("Save format %u    %s on disk", w->format, size);

		help_line(m, l1, self->width / 2, y);
		help_line(m, l2, self->width / 2, y + 12 * u);
		help_line(m, l3, self->width / 2, y + 24 * u);
		y += 44 * u;
	}
	if (button(self, row_rect(self, y, MIN(200 * u, bw), 1, 0), "Make a Backup", TRUE))
	{
		g_autofree gchar *archive = craft_saves_backup(m->saves_dir, w->folder, &error);
		g_autofree gchar *base = archive != NULL ? g_path_get_basename(archive) : NULL;
		g_autofree gchar *msg = archive != NULL ? g_strdup_printf("Backed up as backups/%s", base)
		                                        : g_strdup_printf("No backup: %s", error->message);

		set_notice(m, archive == NULL, msg);
	}
	y += 24 * u;
	if (button(self, row_rect(self, y, MIN(200 * u, bw), 1, 0), "Mods in This World...", TRUE))
	{
		craft_client_menu_open(self, CRAFT_MENU_WORLD_MODS);
		return;
	}

	y = self->height - 30 * u;
	if (button(self, row_rect(self, y, bw, 2, 0), "Save", TRUE) || craft_ui_key_pressed(KEY_ENTER))
	{
		if (!craft_saves_rename(m->saves_dir, w->folder, m->fields[FIELD_RENAME]->str, &error))
		{
			set_notice(m, TRUE, error->message);
			return;
		}
		go_back(self);
		return;
	}
	if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
		go_back(self);
}

static void
screen_delete_world(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	CraftWorldSummary *w = selected_world(m);
	gint u = m->u;
	gint bw = MIN(310 * u, self->width - 20 * u);
	gint y = self->height / 3;

	draw_background(self, 170);
	if (w == NULL)
	{
		go_back(self);
		return;
	}
	text_centered("Delete this world?", self->width / 2, y, 10 * u, RAYWHITE);
	{
		g_autofree gchar *msg = g_strdup_printf("\"%s\" will be removed. A backup is kept in the backups folder "
		                                        "of the saves (%s), so it can be restored.", w->name, m->saves_dir);

		text_wrapped(msg, self->width / 2, y + 20 * u, bw, 8 * u, (Color){ 200, 200, 205, 255 });
	}
	y = self->height - 30 * u;
	if (button(self, row_rect(self, y, bw, 2, 0), "Delete", TRUE))
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *backup = NULL;

		if (craft_saves_delete(m->saves_dir, w->folder, &backup, &error))
		{
			g_autofree gchar *base = g_path_get_basename(backup);
			g_autofree gchar *msg = g_strdup_printf("Deleted \"%s\"; its backup is backups/%s", w->name, base);

			go_back(self);
			set_notice(m, FALSE, msg);
		}
		else
			set_notice(m, TRUE, error->message);
		return;
	}
	if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
		go_back(self);
}

static void
join_selected_server(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;

	if (m->server_sel < 0 || (guint)m->server_sel >= m->server_addrs->len)
		return;
	craft_client_connect(self, g_ptr_array_index(m->server_addrs, m->server_sel));
}

static void
screen_servers(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint list_w = MIN(300 * u, self->width - 20 * u);
	gint row_h = 28 * u;
	gint top = 28 * u;
	gint bottom = self->height - 84 * u;
	Rectangle area = { (gfloat)((self->width - list_w) / 2), (gfloat)top, (gfloat)list_w, (gfloat)(bottom - top) };
	gint n = (gint)m->server_names->len;
	gboolean have_sel = m->server_sel >= 0 && m->server_sel < n;
	gint i;
	gint y;

	draw_background(self, 150);
	draw_title_bar(self, "Play Multiplayer");
	m->server_scroll = scroll_list(m, area, m->server_scroll, (gfloat)(n * row_h));
	if (n > 0 && craft_ui_key_pressed(KEY_DOWN))
		m->server_sel = MIN(m->server_sel + 1, n - 1);
	if (n > 0 && craft_ui_key_pressed(KEY_UP))
		m->server_sel = MAX(m->server_sel - 1, 0);
	if (craft_ui_key_pressed(KEY_ENTER) && have_sel)
	{
		join_selected_server(self);
		return;
	}

	DrawRectangleRec(area, (Color){ 0, 0, 0, 90 });
	if (n == 0)
		text_wrapped("No servers saved. Add one, or connect directly.", self->width / 2, top + 40 * u,
		             list_w - 20 * u, 10 * u, (Color){ 200, 200, 205, 255 });
	BeginScissorMode((gint)area.x, (gint)area.y, (gint)area.width, (gint)area.height);
	m->clip = area;
	for (i = 0; i < n; i++)
	{
		Rectangle r = { area.x, area.y + (gfloat)(i * row_h) - m->server_scroll, area.width, (gfloat)(row_h - 2 * u) };
		g_autofree gchar *name = text_fit(g_ptr_array_index(m->server_names, i), 10 * u, (gint)r.width - 12 * u);
		g_autofree gchar *addr = text_fit(g_ptr_array_index(m->server_addrs, i), 8 * u, (gint)r.width - 12 * u);

		target(self, r);
		if (r.y + r.height < area.y || r.y > area.y + area.height)
			continue;
		if (i == m->server_sel)
			panel(r, (Color){ 0, 0, 0, 150 }, (Color){ 220, 220, 225, 255 }, u);
		else if (hovered(m, r))
			DrawRectangleRec(r, (Color){ 255, 255, 255, 25 });
		DrawText(name, (gint)r.x + 6 * u, (gint)r.y + 4 * u, 10 * u, RAYWHITE);
		DrawText(addr, (gint)r.x + 6 * u, (gint)r.y + 15 * u, 8 * u, (Color){ 150, 150, 155, 255 });
		if (hit(m, r))
		{
			gdouble now = GetTime();

			m->clicked = FALSE;
			if (m->last_click_row == i && now - m->last_click_at < DOUBLE_CLICK_S && i == m->server_sel)
			{
				EndScissorMode();
				m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };
				join_selected_server(self);
				return;
			}
			m->server_sel = i;
			m->last_click_row = i;
			m->last_click_at = now;
		}
	}
	EndScissorMode();
	m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };
	text_wrapped("Addresses: host, host:port, [ipv6]:port, or wss://host/path for a server behind an HTTPS proxy. Without a port the _librecraft._tcp SRV record is used.",
	             self->width / 2, bottom + 4 * u, list_w, 8 * u, (Color){ 170, 170, 175, 255 });

	y = bottom + 32 * u;
	if (button(self, row_rect(self, y, list_w, 3, 0), "Join Server", have_sel))
	{
		join_selected_server(self);
		return;
	}
	if (button(self, row_rect(self, y, list_w, 3, 1), "Direct Connect", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_DIRECT_CONNECT);
	if (button(self, row_rect(self, y, list_w, 3, 2), "Add Server", TRUE))
	{
		m->server_edit = -1;
		craft_client_menu_open(self, CRAFT_MENU_EDIT_SERVER);
	}
	y += 24 * u;
	if (button(self, row_rect(self, y, list_w, 4, 0), "Edit", have_sel))
	{
		m->server_edit = m->server_sel;
		craft_client_menu_open(self, CRAFT_MENU_EDIT_SERVER);
	}
	if (button(self, row_rect(self, y, list_w, 4, 1), "Delete", have_sel))
		craft_client_menu_open(self, CRAFT_MENU_DELETE_SERVER);
	if (button(self, row_rect(self, y, list_w, 4, 2), "Keys...", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_KEYS);
	if (button(self, row_rect(self, y, list_w, 4, 3), "Back", TRUE) || esc)
		go_back(self);
}

/* ── keys ────────────────────────────────────────────────────────────── */

/* (re)reads the keys a server that asks will be offered, in order */
static void
load_keys(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_autoptr(GError) error = NULL;

	g_clear_object(&m->keys);
	m->keys = craft_auth_load_keyring(self->config, &error);
	if (m->keys == NULL)
	{
		g_free(m->key_note);
		m->key_note = g_strdup(error->message);
		m->keys = lrg_auth_keyring_new();
	}
}

/* a key file name not taken yet: id_ed25519, then key2, key3 ... */
static gchar *
free_key_name(
	CraftClient *self
){
	g_autofree gchar *dir = craft_auth_get_keys_directory(self->config);
	gint n;

	for (n = 1; n < 1000; n++)
	{
		g_autofree gchar *name = (n == 1) ? g_strdup(CRAFT_AUTH_DEFAULT_KEY) : g_strdup_printf("key%d", n);
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		if (!g_file_test(path, G_FILE_TEST_EXISTS))
			return g_steal_pointer(&name);
	}
	return NULL;
}

/*
 * screen_keys:
 *
 * The keys offered to servers that ask for one (in this order), a button
 * that makes a new one and one that copies the selected key's public
 * line, which is what a server's operator adds.
 */
static void
screen_keys(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint list_w = MIN(340 * u, self->width - 20 * u);
	gint row_h = 28 * u;
	gint top = 28 * u;
	gint bottom = self->height - 84 * u;
	Rectangle area = { (gfloat)((self->width - list_w) / 2), (gfloat)top, (gfloat)list_w, (gfloat)(bottom - top) };
	gint n = (m->keys != NULL) ? (gint)lrg_auth_keyring_get_n_keys(m->keys) : 0;
	gboolean have_sel = m->key_sel >= 0 && m->key_sel < n;
	g_autofree gchar *dir = craft_auth_get_keys_directory(self->config);
	g_autofree gchar *help = NULL;
	gint i;
	gint y;

	draw_background(self, 150);
	draw_title_bar(self, "Your Keys");
	m->key_scroll = scroll_list(m, area, m->key_scroll, (gfloat)(n * row_h));
	if (n > 0 && craft_ui_key_pressed(KEY_DOWN))
		m->key_sel = MIN(m->key_sel + 1, n - 1);
	if (n > 0 && craft_ui_key_pressed(KEY_UP))
		m->key_sel = MAX(m->key_sel - 1, 0);

	DrawRectangleRec(area, (Color){ 0, 0, 0, 90 });
	if (n == 0)
		text_wrapped("No keys yet. Servers that ask for a key need one: generate it, then send the public key to "
		             "the server's operator.", self->width / 2, top + 40 * u, list_w - 20 * u, 10 * u,
		             (Color){ 200, 200, 205, 255 });
	BeginScissorMode((gint)area.x, (gint)area.y, (gint)area.width, (gint)area.height);
	m->clip = area;
	for (i = 0; i < n; i++)
	{
		Rectangle r = { area.x, area.y + (gfloat)(i * row_h) - m->key_scroll, area.width, (gfloat)(row_h - 2 * u) };
		LrgAuthKey *key = lrg_auth_keyring_get_key(m->keys, (guint)i);
		const gchar *file = lrg_auth_keyring_get_key_name(m->keys, (guint)i);
		const gchar *comment = lrg_auth_key_get_comment(key);
		g_autofree gchar *fp = lrg_auth_key_get_fingerprint(key);
		g_autofree gchar *head = g_strdup_printf("%u. %s%s%s", i + 1, file != NULL ? file : "~/.ssh/id_ed25519",
		                                         comment != NULL ? "  " : "", comment != NULL ? comment : "");
		g_autofree gchar *line1 = text_fit(head, 10 * u, (gint)r.width - 12 * u);
		g_autofree gchar *line2 = text_fit(fp, 8 * u, (gint)r.width - 12 * u);

		target(self, r);
		if (r.y + r.height < area.y || r.y > area.y + area.height)
			continue;
		if (i == m->key_sel)
			panel(r, (Color){ 0, 0, 0, 150 }, (Color){ 220, 220, 225, 255 }, u);
		else if (hovered(m, r))
			DrawRectangleRec(r, (Color){ 255, 255, 255, 25 });
		DrawText(line1, (gint)r.x + 6 * u, (gint)r.y + 4 * u, 10 * u, RAYWHITE);
		DrawText(line2, (gint)r.x + 6 * u, (gint)r.y + 15 * u, 8 * u, (Color){ 150, 150, 155, 255 });
		if (hit(m, r))
		{
			m->clicked = FALSE;
			m->key_sel = i;
		}
	}
	EndScissorMode();
	m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };
	help = g_strdup_printf("%s%sKeys live in %s and are offered in this order, like SSH keys. Servers never see the "
	                       "private half.", m->key_note != NULL ? m->key_note : "", m->key_note != NULL ? " " : "", dir);
	text_wrapped(help, self->width / 2, bottom + 4 * u, list_w, 8 * u, (Color){ 170, 170, 175, 255 });

	y = bottom + 32 * u;
	if (button(self, row_rect(self, y, list_w, 3, 0), "Generate Key", TRUE))
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *name = free_key_name(self);
		g_autoptr(LrgAuthKey) key = (name != NULL) ? craft_auth_generate_key(self->config, name, NULL, &error) : NULL;

		g_free(m->key_note);
		if (key != NULL)
		{
			g_autofree gchar *line = lrg_auth_key_get_public_line(key);

			SetClipboardText(line);
			m->key_note = g_strdup_printf("Made %s; its public key is on the clipboard.", name);
		}
		else
		{
			m->key_note = g_strdup_printf("No key made: %s", error != NULL ? error->message : "no free name");
		}
		load_keys(self);
		m->key_sel = (gint)lrg_auth_keyring_get_n_keys(m->keys) - 1;
	}
	if (button(self, row_rect(self, y, list_w, 3, 1), "Copy Public Key", have_sel))
	{
		g_autofree gchar *line = lrg_auth_key_get_public_line(lrg_auth_keyring_get_key(m->keys, (guint)m->key_sel));

		SetClipboardText(line);
		g_free(m->key_note);
		m->key_note = g_strdup("Copied the public key: send it to the server's operator.");
	}
	if (button(self, row_rect(self, y, list_w, 3, 2), "Back", TRUE) || esc)
		go_back(self);
}

static void
screen_edit_server(
	CraftClient *self,
	gboolean     esc
){
	static const FieldId order[] = { FIELD_SERVER_NAME, FIELD_SERVER_ADDRESS };
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint bw = MIN(310 * u, self->width - 20 * u);
	gint y = 40 * u;
	g_autofree gchar *name = g_strstrip(g_strdup(m->fields[FIELD_SERVER_NAME]->str));
	g_autofree gchar *addr = g_strstrip(g_strdup(m->fields[FIELD_SERVER_ADDRESS]->str));

	draw_background(self, 150);
	draw_title_bar(self, m->server_edit >= 0 ? "Edit Server" : "Add Server");
	tab_between(m, order, G_N_ELEMENTS(order));
	y = form_field(self, y, "Server Name", FIELD_SERVER_NAME, "librecraft server");
	y = form_field(self, y, "Server Address", FIELD_SERVER_ADDRESS, "play.example.com");
	help_line(m, "A hostname alone uses its SRV record; wss://host/path goes through HTTPS", self->width / 2, y);

	y = self->height - 30 * u;
	if ((button(self, row_rect(self, y, bw, 2, 0), "Done", *addr != '\0') || (craft_ui_key_pressed(KEY_ENTER) && *addr != '\0')))
	{
		if (strchr(name, '=') != NULL || strchr(addr, '=') != NULL || strchr(addr, ',') != NULL ||
		    strchr(name, ',') != NULL)
		{
			set_notice(m, TRUE, "Server names and addresses cannot hold '=' or ','");
			return;
		}
		if (m->server_edit >= 0 && (guint)m->server_edit < m->server_names->len)
		{
			g_free(m->server_names->pdata[m->server_edit]);
			g_free(m->server_addrs->pdata[m->server_edit]);
			m->server_names->pdata[m->server_edit] = g_strdup(*name != '\0' ? name : addr);
			m->server_addrs->pdata[m->server_edit] = g_strdup(addr);
		}
		else
		{
			g_ptr_array_add(m->server_names, g_strdup(*name != '\0' ? name : addr));
			g_ptr_array_add(m->server_addrs, g_strdup(addr));
			m->server_sel = (gint)m->server_names->len - 1;
		}
		save_servers(self);
		go_back(self);
		return;
	}
	if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
		go_back(self);
}

static void
screen_delete_server(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint bw = MIN(310 * u, self->width - 20 * u);
	gint y = self->height / 3;

	draw_background(self, 170);
	if (m->server_sel < 0 || (guint)m->server_sel >= m->server_names->len)
	{
		go_back(self);
		return;
	}
	text_centered("Remove this server from the list?", self->width / 2, y, 10 * u, RAYWHITE);
	{
		g_autofree gchar *msg = g_strdup_printf("\"%s\" (%s)", (const gchar *)g_ptr_array_index(m->server_names, m->server_sel),
		                                        (const gchar *)g_ptr_array_index(m->server_addrs, m->server_sel));

		text_wrapped(msg, self->width / 2, y + 20 * u, bw, 8 * u, (Color){ 200, 200, 205, 255 });
	}
	y = self->height - 30 * u;
	if (button(self, row_rect(self, y, bw, 2, 0), "Remove", TRUE))
	{
		g_ptr_array_remove_index(m->server_names, (guint)m->server_sel);
		g_ptr_array_remove_index(m->server_addrs, (guint)m->server_sel);
		m->server_sel = MIN(m->server_sel, (gint)m->server_names->len - 1);
		save_servers(self);
		go_back(self);
		return;
	}
	if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
		go_back(self);
}

static void
screen_direct_connect(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint bw = MIN(310 * u, self->width - 20 * u);
	gint y = self->height / 3;
	g_autofree gchar *addr = g_strstrip(g_strdup(m->fields[FIELD_DIRECT]->str));

	draw_background(self, 150);
	draw_title_bar(self, "Direct Connect");
	y = form_field(self, y, "Server Address", FIELD_DIRECT, "play.example.com");
	help_line(m, "host, host:port, [ipv6]:port or wss://host/path", self->width / 2, y);

	y = self->height - 30 * u;
	if ((button(self, row_rect(self, y, bw, 2, 0), "Join Server", *addr != '\0') ||
	     (craft_ui_key_pressed(KEY_ENTER) && *addr != '\0')))
	{
		craft_client_connect(self, addr);
		return;
	}
	if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
		go_back(self);
}

/* ── settings ────────────────────────────────────────────────────────── */

/*
 * The widgets of a setting: each changes one configuration key, applies
 * at once (craft_client_apply_settings) and is written to the file when
 * the screen closes.
 */

static void
changed(
	CraftClient *self
){
	self->menu->settings_changed = TRUE;
	craft_client_apply_settings(self);
}

static void
set_int_slider(
	CraftClient *self,
	Rectangle    r,
	const gchar *label,
	const gchar *key,
	gint         min,
	gint         max,
	const gchar *unit
){
	gdouble v = (gdouble)craft_config_get_int(self->config, key);
	g_autofree gchar *text = g_strdup_printf("%s: %d%s", label, (gint)v, unit);

	if (slider(self, r, text, &v, min, max, 1.0) &&
	    craft_config_set_int(self->config, key, (gint64)v, NULL))
		changed(self);
}

static void
set_percent_slider(
	CraftClient *self,
	Rectangle    r,
	const gchar *label,
	const gchar *key,
	gdouble      min,
	gdouble      max
){
	gdouble v = craft_config_get_double(self->config, key);
	g_autofree gchar *text = v <= 0.0 ? g_strdup_printf("%s: Off", label)
	                                  : g_strdup_printf("%s: %d%%", label, (gint)floor(v * 100.0 + 0.5));

	if (slider(self, r, text, &v, min, max, 0.01) && craft_config_set_double(self->config, key, v, NULL))
		changed(self);
}

/* a speed in degrees a second */
static void
set_degrees_slider(
	CraftClient *self,
	Rectangle    r,
	const gchar *label,
	const gchar *key,
	gdouble      min,
	gdouble      max
){
	gdouble v = craft_config_get_double(self->config, key);
	g_autofree gchar *text = g_strdup_printf("%s: %d/s", label, (gint)v);

	if (slider(self, r, text, &v, min, max, 5.0) && craft_config_set_double(self->config, key, v, NULL))
		changed(self);
}

static void
set_toggle(
	CraftClient *self,
	Rectangle    r,
	const gchar *label,
	const gchar *key,
	gboolean     restart
){
	gboolean v = craft_config_get_boolean(self->config, key);
	g_autofree gchar *text = g_strdup_printf("%s: %s%s", label, v ? "On" : "Off", restart ? " (restart)" : "");

	if (button(self, r, text, TRUE) && craft_config_set_boolean(self->config, key, !v, NULL))
		changed(self);
}

/* an integer setting with a few named values, cycled by clicks */
static void
set_int_choice(
	CraftClient        *self,
	Rectangle           r,
	const gchar        *label,
	const gchar        *key,
	const gint         *values,
	const gchar *const *names,
	guint               n
){
	gint64 v = craft_config_get_int(self->config, key);
	guint i;
	guint at = 0;
	g_autofree gchar *text = NULL;

	for (i = 0; i < n; i++)
		if (values[i] == v)
			at = i;
	text = g_strdup_printf("%s: %s", label, names[at]);
	if (button(self, r, text, TRUE) && craft_config_set_int(self->config, key, values[(at + 1) % n], NULL))
		changed(self);
}

/* shadows: off, or on at a quality (two keys, one button) */
static void
set_shadows(
	CraftClient *self,
	Rectangle    r
){
	static const gchar *const qualities[] = { "low", "medium", "high" };
	static const gchar *const names[] = { "Low", "Medium", "High" };
	gboolean on = craft_config_get_boolean(self->config, "client.graphics.shadows");
	g_autofree gchar *q = craft_config_get_string(self->config, "client.graphics.shadow_quality");
	guint at = 1;
	guint i;
	g_autofree gchar *text = NULL;

	for (i = 0; i < G_N_ELEMENTS(qualities); i++)
		if (g_strcmp0(q, qualities[i]) == 0)
			at = i;
	text = g_strdup_printf("Shadows: %s", on ? names[at] : "Off");
	if (!button(self, r, text, TRUE))
		return;
	/* off -> low -> medium -> high -> off */
	if (!on)
	{
		craft_config_set_boolean(self->config, "client.graphics.shadows", TRUE, NULL);
		craft_config_set_string(self->config, "client.graphics.shadow_quality", "low", NULL);
	}
	else if (at + 1 < G_N_ELEMENTS(qualities))
		craft_config_set_string(self->config, "client.graphics.shadow_quality", qualities[at + 1], NULL);
	else
		craft_config_set_boolean(self->config, "client.graphics.shadows", FALSE, NULL);
	changed(self);
}

/* the particles button: all -> decreased -> minimal -> off -> all */
static void
set_particles(
	CraftClient *self,
	Rectangle    r
){
	static const gchar *const levels[] = { "all", "decreased", "minimal", "off" };
	static const gchar *const names[] = { "All", "Decreased", "Minimal", "Off" };
	g_autofree gchar *v = craft_config_get_string(self->config, "client.graphics.particles");
	g_autofree gchar *text = NULL;
	guint at = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(levels); i++)
		if (g_strcmp0(v, levels[i]) == 0)
			at = i;
	text = g_strdup_printf("Particles: %s", names[at]);
	if (!button(self, r, text, TRUE))
		return;
	craft_config_set_string(self->config, "client.graphics.particles", levels[(at + 1) % G_N_ELEMENTS(levels)], NULL);
	changed(self);
}

/* the picture button: off -> low -> medium -> high -> off; it shows
 * at once, behind the menu */
static void
set_quality(
	CraftClient *self,
	Rectangle    r
){
	static const gchar *const levels[] = { "auto", "off", "low", "medium", "high" };
	static const gchar *const names[] = { "Auto", "Off", "Low", "Medium", "High" };
	g_autofree gchar *v = craft_config_get_string(self->config, "client.graphics.quality");
	g_autofree gchar *text = NULL;
	guint at = 0;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(levels); i++)
		if (g_strcmp0(v, levels[i]) == 0)
			at = i;
	text = g_strdup_printf("Picture: %s", names[at]);
	if (!button(self, r, text, TRUE))
		return;
	craft_config_set_string(self->config, "client.graphics.quality", levels[(at + 1) % G_N_ELEMENTS(levels)], NULL);
	changed(self);
}

/* the palette button: vivid <-> classic (0.32); the sky and light follow
 * at once, the art and shading at the next start (the hint says so) */
static void
set_palette(
	CraftClient *self,
	Rectangle    r
){
	g_autofree gchar *v = craft_config_get_string(self->config, "client.graphics.palette");
	gboolean classic = (g_strcmp0(v, "classic") == 0);

	if (!button(self, r, classic ? "Colours: Classic" : "Colours: Vivid", TRUE))
		return;
	craft_config_set_string(self->config, "client.graphics.palette", classic ? "vivid" : "classic", NULL);
	changed(self);
}

/* the place of the @i'th widget of a tab: two columns when they fit */
static Rectangle
grid_cell(
	CraftClient *self,
	gint         top,
	gint         i
){
	gint u = self->menu->u;
	gboolean two = self->width >= 330 * u;
	gint cw = two ? 150 * u : MIN(200 * u, self->width - 20 * u);
	gint x0 = two ? self->width / 2 - 155 * u : (self->width - cw) / 2;
	gint col = two ? i % 2 : 0;
	gint row = two ? i / 2 : i;

	return (Rectangle){ (gfloat)(x0 + col * (cw + 10 * u)), (gfloat)(top + row * 24 * u) - self->menu->settings_scroll,
	                    (gfloat)cw, (gfloat)(20 * u) };
}

static gint
tab_video(
	CraftClient *self,
	gint         top
){
	static const gint fps_values[] = { 0, 30, 60, 120, 144, 240 };
	static const gchar *const fps_names[] = { "Unlimited", "30", "60", "120", "144", "240" };
	static const gint gui_values[] = { 0, 1, 2, 3, 4, 5, 6 };
	static const gchar *const gui_names[] = { "Auto", "1", "2", "3", "4", "5", "6" };
	static const gint lod_values[] = { 0, 1, 2, 3 };
	static const gchar *const lod_names[] = { "Full", "Simpler", "Simplest", "Lowest" };
	gint i = 0;

	set_int_slider(self, grid_cell(self, top, i++), "View Distance", "client.graphics.view_distance", 2, 32, " chunks");
	set_int_slider(self, grid_cell(self, top, i++), "Vertical View", "client.graphics.vertical_view_distance", 1, 12,
	               " chunks");
	set_int_slider(self, grid_cell(self, top, i++), "Field of View", "client.graphics.fov", 30, 120, "");
	set_int_choice(self, grid_cell(self, top, i++), "GUI Scale", "client.display.gui_scale", gui_values, gui_names,
	               G_N_ELEMENTS(gui_values));
	set_int_choice(self, grid_cell(self, top, i++), "Max Frame Rate", "client.display.fps_limit", fps_values, fps_names,
	               G_N_ELEMENTS(fps_values));
	set_toggle(self, grid_cell(self, top, i++), "V-Sync", "client.display.vsync", TRUE);
	set_toggle(self, grid_cell(self, top, i++), "Fullscreen", "client.display.fullscreen", FALSE);
	set_quality(self, grid_cell(self, top, i++));
	set_shadows(self, grid_cell(self, top, i++));
	set_toggle(self, grid_cell(self, top, i++), "Ambient Occlusion", "client.graphics.ambient_occlusion", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Smooth Lighting", "client.graphics.smooth_lighting", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Flowing Fluids", "client.graphics.animated_fluids", FALSE);
	set_palette(self, grid_cell(self, top, i++));
	set_particles(self, grid_cell(self, top, i++));
	set_int_choice(self, grid_cell(self, top, i++), "Distant Terrain", "client.graphics.lod_levels", lod_values,
	               lod_names, G_N_ELEMENTS(lod_values));
	set_int_slider(self, grid_cell(self, top, i++), "Full Detail Within", "client.graphics.lod_distance", 1, 16,
	               " chunks");
	set_toggle(self, grid_cell(self, top, i++), "Show FPS", "client.graphics.show_fps", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Hide Unseen Caves", "client.graphics.occlusion_culling", FALSE);
	return (i + 1) / 2 * 24 * self->menu->u;
}

static gint
tab_audio(
	CraftClient *self,
	gint         top
){
	gint i = 0;

	set_percent_slider(self, grid_cell(self, top, i++), "Master Volume", "client.audio.master_volume", 0.0, 1.0);
	set_percent_slider(self, grid_cell(self, top, i++), "Music", "client.audio.music_volume", 0.0, 1.0);
	set_percent_slider(self, grid_cell(self, top, i++), "Effects", "client.audio.effects_volume", 0.0, 1.0);
	set_percent_slider(self, grid_cell(self, top, i++), "Machines", "client.audio.ambient_volume", 0.0, 1.0);
	if (self->audio == NULL)
		help_line(self->menu, "No sound device is open: the volumes apply when one is.", self->width / 2,
		          (gint)grid_cell(self, top, i + 1).y);
	return (i + 1) / 2 * 24 * self->menu->u + 24 * self->menu->u;
}

/* whether two actions can be asked for at once, so that one button for both
 * is a mistake: on a train some buttons mean something else on purpose */
static gboolean
same_context(
	CraftKey a,
	CraftKey b
){
	gboolean train_a = (a == CRAFT_KEY_TRAIN_REVERSE || a == CRAFT_KEY_HORN || a == CRAFT_KEY_DRIVE_VIEW || a == CRAFT_KEY_GO_INSIDE ||
	                    (a >= CRAFT_KEY_LIGHT_HEAD && a <= CRAFT_KEY_LIGHT_RIGHT));
	gboolean train_b = (b == CRAFT_KEY_TRAIN_REVERSE || b == CRAFT_KEY_HORN || b == CRAFT_KEY_DRIVE_VIEW || b == CRAFT_KEY_GO_INSIDE ||
	                    (b >= CRAFT_KEY_LIGHT_HEAD && b <= CRAFT_KEY_LIGHT_RIGHT));

	/* jump is the train's brake, and sneak gets out of it */
	return train_a == train_b || a == CRAFT_KEY_JUMP || b == CRAFT_KEY_JUMP || a == CRAFT_KEY_SNEAK || b == CRAFT_KEY_SNEAK;
}

/* the other action on the same key (or pad button), or -1 */
static gint
conflict_of(
	CraftClient *self,
	guint        k,
	gboolean     pad
){
	guint o;

	for (o = 0; o < CRAFT_N_KEYS; o++)
	{
		if (o == k || !same_context((CraftKey)k, (CraftKey)o))
			continue;
		if (pad)
		{
			const gchar *mine = craft_pad_get_role(self->pad, (CraftKey)k);

			if (mine != NULL && *mine != '\0' && g_strcmp0(mine, craft_pad_get_role(self->pad, (CraftKey)o)) == 0)
				return (gint)o;
		}
		else if (self->keys[k] != CRAFT_KEY_CODE_NONE && self->keys[k] == self->keys[o])
			return (gint)o;
	}
	return -1;
}

/*
 * binding_cell:
 *
 * One binding: a button that waits for a key (or a pad's button) when it
 * is clicked, red when another action has the same, and an x that clears
 * it.
 */
static void
binding_cell(
	CraftClient *self,
	gint         x,
	gint         y,
	guint        k,
	gboolean     pad
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	Rectangle b = { (gfloat)x, (gfloat)y, (gfloat)(82 * u), (gfloat)(20 * u) };
	Rectangle c = { (gfloat)(x + 84 * u), (gfloat)y, (gfloat)(14 * u), (gfloat)(20 * u) };
	const gchar *option = pad ? craft_pad_option((CraftKey)k) : craft_client_key_option((CraftKey)k);
	gboolean waiting = m->binding == (gint)k && m->binding_pad == pad;
	gboolean usable = !pad || craft_pad_connected(self->pad);
	g_autofree gchar *label = NULL;
	gint other;

	/* walking is the left stick; the pad has no button for some */
	if (option == NULL)
	{
		text_centered(k <= CRAFT_KEY_RIGHT ? "left stick" : "-", x + 41 * u, y + 6 * u, 8 * u, (Color){ 150, 150, 155, 255 });
		return;
	}
	if (waiting)
		label = g_strdup(pad ? "> press <" : "> press a key <");
	else if (!pad)
		label = (self->keys[k] == CRAFT_KEY_CODE_NONE) ? g_strdup("-") : craft_client_key_name(self->keys[k]);
	else
	{
		/* with no pad switched on there is only the file to ask */
		g_autofree gchar *role = craft_config_get_string(self->config, option);

		label = g_strdup(craft_pad_role_label(self->pad, role));
	}
	other = waiting ? -1 : conflict_of(self, k, pad);
	if (other >= 0)
		DrawRectangleLinesEx((Rectangle){ b.x - 2 * u, b.y - 2 * u, b.width + 4 * u, b.height + 4 * u }, (gfloat)u,
		                     (Color){ 230, 80, 70, 255 });
	if (button(self, b, label != NULL ? label : "?", usable))
	{
		m->binding = (gint)k;
		m->binding_pad = pad;
		if (pad)
			craft_pad_capture_begin(self->pad);
	}
	if (button(self, c, "x", TRUE))
	{
		craft_config_set_string(self->config, option, pad ? "" : "NONE", NULL);
		m->binding = -1;
		changed(self);
	}
	if (other >= 0 && hovered(m, b))
	{
		g_autofree gchar *also = g_strdup_printf("%s is also %s", label, key_labels[other]);

		set_notice(m, TRUE, also);
	}
}

/* every key and pad button back to what the game comes with */
static void
reset_bindings(
	CraftClient *self
){
	guint k;

	for (k = 0; k < CRAFT_N_KEYS; k++)
	{
		const gchar *key = craft_client_key_option((CraftKey)k);
		const gchar *pad = craft_pad_option((CraftKey)k);

		craft_config_set_string(self->config, key, craft_config_schema_lookup(key)->default_value, NULL);
		if (pad != NULL)
			craft_config_set_string(self->config, pad, craft_config_schema_lookup(pad)->default_value, NULL);
	}
	changed(self);
}

/* looking about, then the bindings: one row an action, its key and its
 * gamepad button (0.70) */
static gint
tab_controls(
	CraftClient *self,
	gint         top
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint w = MIN(302 * u, self->width - 20 * u);
	gint x = (self->width - w) / 2;
	gint keys_x = x + w - 202 * u;
	gint pad_x = x + w - 98 * u;
	gint y;
	gint i = 0;
	guint k;

	set_percent_slider(self, grid_cell(self, top, i++), "Mouse Sensitivity", "client.controls.mouse_sensitivity", 0.05,
	                   5.0);
	set_toggle(self, grid_cell(self, top, i++), "Invert Mouse", "client.controls.invert_y", FALSE);
	set_degrees_slider(self, grid_cell(self, top, i++), "Stick Look", "client.controls.pad.look_speed", 10, 720);
	set_toggle(self, grid_cell(self, top, i++), "Invert Stick", "client.controls.pad.invert_y", FALSE);
	set_percent_slider(self, grid_cell(self, top, i++), "Stick Dead Zone", "client.controls.pad.deadzone", 0.0, 0.9);
	set_toggle(self, grid_cell(self, top, i++), "Rumble", "client.controls.pad.rumble", FALSE);
	y = (gint)grid_cell(self, top, i).y + 2 * u;
	text_centered("Keyboard, mouse", keys_x + 41 * u, y, 8 * u, (Color){ 200, 200, 205, 255 });
	text_centered(craft_pad_connected(self->pad) ? lrg_controller_family_get_display_name(craft_pad_family(self->pad))
	                                             : "Gamepad (none)", pad_x + 41 * u, y, 8 * u, (Color){ 200, 200, 205, 255 });
	y += 14 * u;
	for (k = 0; k < CRAFT_N_KEYS; k++)
	{
		text_shadow(key_labels[k], x, y + 6 * u, 10 * u, RAYWHITE);
		binding_cell(self, keys_x, y, k, FALSE);
		binding_cell(self, pad_x, y, k, TRUE);
		y += 24 * u;
	}
	if (button(self, (Rectangle){ (gfloat)(x + (w - 150 * u) / 2), (gfloat)(y + 6 * u), (gfloat)(150 * u), (gfloat)(20 * u) },
	           "Reset All Bindings", TRUE))
		reset_bindings(self);
	return y + 32 * u - top + (gint)m->settings_scroll;
}

static gint
tab_game(
	CraftClient *self,
	gint         top
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint w = MIN(200 * u, self->width - 20 * u);
	gint x = (self->width - w) / 2;
	gint y = top - (gint)m->settings_scroll;
	gint i;

	text_shadow("Player Name", x, y, 8 * u, (Color){ 200, 200, 205, 255 });
	text_field(self, (Rectangle){ (gfloat)x, (gfloat)(y + 10 * u), (gfloat)w, (gfloat)(20 * u) }, FIELD_PLAYER_NAME,
	           "Player");
	help_line(m, "Letters, digits, - and _; used from the next world you join", self->width / 2, y + 32 * u);
	i = 4;
	set_toggle(self, grid_cell(self, top, i++), "Open Worlds to LAN", "client.integrated_server.open_to_lan", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Use SRV Records", "client.multiplayer.resolve_srv", FALSE);
	set_int_slider(self, grid_cell(self, top, i++), "Connect Timeout", "client.multiplayer.connect_timeout", 1, 60, " s");
	set_toggle(self, grid_cell(self, top, i++), "Client Mods", "client.mods.enabled", TRUE);
	set_toggle(self, grid_cell(self, top, i++), "Show the Guide", "client.guide.show", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Cutscenes", "client.cutscenes.enabled", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Cutscene Bars", "client.cutscenes.letterbox", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Cutscene Text", "client.cutscenes.subtitles", FALSE);
	set_toggle(self, grid_cell(self, top, i++), "Each Scene Once", "client.cutscenes.once", FALSE);
	return (i + 1) / 2 * 24 * u;
}

static void
screen_settings(
	CraftClient *self,
	gboolean     esc
){
	static const gchar *const tab_names[N_TABS] = { "Video", "Audio", "Controls", "Game" };
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint tabs_w = MIN(310 * u, self->width - 20 * u);
	gint top = 54 * u;
	gint bottom = self->height - 34 * u;
	Rectangle area = { 0, (gfloat)top, (gfloat)self->width, (gfloat)(bottom - top) };
	gint content;
	guint t;

	/* a key being bound takes the next key or button (Escape cancels) */
	if (m->binding >= 0)
	{
		const gchar *role;
		gint code;

		if (esc)
		{
			m->binding = -1;
			esc = FALSE;
		}
		else if (m->binding_pad)
		{
			/* (0.70) a gamepad's button; its menu button cancels too */
			if (craft_pad_nav_down(self->pad, CRAFT_PAD_NAV_MENU) || !craft_pad_connected(self->pad))
				m->binding = -1;
			else if ((role = craft_pad_capture(self->pad)) != NULL)
			{
				craft_config_set_string(self->config, craft_pad_option((CraftKey)m->binding), role, NULL);
				m->binding = -1;
				changed(self);
			}
		}
		else if ((code = craft_client_poll_binding()) >= 0)
		{
			g_autofree gchar *name = craft_client_key_name(code);

			craft_config_set_string(self->config, craft_client_key_option((CraftKey)m->binding), name, NULL);
			m->binding = -1;
			m->clicked = FALSE;
			changed(self);
		}
	}

	if (self->state == CRAFT_CLIENT_PLAYING)
		DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 170 });
	else
		draw_background(self, 150);
	draw_title_bar(self, "Settings");
	/* (0.70) a pad's bumpers change tabs */
	if (craft_ui_tab() != 0)
	{
		m->tab = (SettingsTab)((m->tab + N_TABS + craft_ui_tab()) % N_TABS);
		m->settings_scroll = 0.0f;
		m->binding = -1;
		craft_ui_snap();
	}
	for (t = 0; t < N_TABS; t++)
	{
		Rectangle r = row_rect(self, 26 * u, tabs_w, N_TABS, (gint)t);

		if (t == m->tab)
			DrawRectangleLinesEx((Rectangle){ r.x - u, r.y - u, r.width + 2 * u, r.height + 2 * u }, (gfloat)u,
			                     (Color){ 255, 255, 160, 255 });
		if (button(self, r, tab_names[t], TRUE) && m->tab != (SettingsTab)t)
		{
			m->tab = (SettingsTab)t;
			m->settings_scroll = 0.0f;
			m->binding = -1;
		}
	}

	BeginScissorMode(0, top, self->width, bottom - top);
	m->clip = area;
	switch (m->tab)
	{
	case TAB_AUDIO:
		content = tab_audio(self, top + 4 * u);
		break;
	case TAB_CONTROLS:
		content = tab_controls(self, top + 4 * u);
		break;
	case TAB_GAME:
		content = tab_game(self, top + 4 * u);
		break;
	case TAB_VIDEO:
	case N_TABS:
	default:
		content = tab_video(self, top + 4 * u);
		break;
	}
	EndScissorMode();
	m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };
	if (m->dragging == 0)
		m->settings_scroll = scroll_list(m, area, m->settings_scroll, (gfloat)(content + 8 * u));

	if (button(self, row_rect(self, bottom + 8 * u, MIN(200 * u, self->width - 20 * u), 1, 0), "Done", TRUE) || esc)
		go_back(self);
	/* waiting for a pad's button, none of them work the menu */
	craft_ui_set_capture(m->binding >= 0 && m->binding_pad);
}

/* ── mods (0.81) ─────────────────────────────────────────────────────── */

/* every mod in the client's and the server's directories, once each */
static void
load_mods(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_auto(GStrv) a = craft_config_get_string_list(self->config, "client.mods.paths");
	g_auto(GStrv) b = craft_config_get_string_list(self->config, "server.mods.paths");
	g_autoptr(GPtrArray) all = g_ptr_array_new();
	g_auto(GStrv) paths = NULL;
	guint i;

	for (i = 0; a != NULL && a[i] != NULL; i++)
		g_ptr_array_add(all, a[i]);
	for (i = 0; b != NULL && b[i] != NULL; i++)
		if (a == NULL || !g_strv_contains((const gchar * const *)a, b[i]))
			g_ptr_array_add(all, b[i]);
	g_ptr_array_add(all, NULL);
	paths = craft_mod_dup_search_paths((const gchar * const *)all->pdata);
	g_clear_object(&m->mods);
	m->mods = craft_mod_host_new(CRAFT_MOD_SIDE_BOTH, NULL, g_get_user_cache_dir());
	craft_mod_host_discover(m->mods, (const gchar * const *)paths, NULL);
	if (!m->returning)
	{
		m->mod_sel = 0;
		m->mod_scroll = 0.0f;
	}
	m->mod_sel = MIN(m->mod_sel, (gint)craft_mod_host_get_found(m->mods)->len - 1);
}

/* which `disabled` lists speak of a mod */
static gboolean
in_list(
	CraftClient *self,
	const gchar *key,
	const gchar *id
){
	g_auto(GStrv) list = craft_config_get_string_list(self->config, key);

	return list != NULL && g_strv_contains((const gchar * const *)list, id);
}

static void
put_in_list(
	CraftClient *self,
	const gchar *key,
	const gchar *id,
	gboolean     in
){
	g_auto(GStrv) list = craft_config_get_string_list(self->config, key);
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	guint i;

	for (i = 0; list != NULL && list[i] != NULL; i++)
		if (g_strcmp0(list[i], id) != 0)
			g_ptr_array_add(out, list[i]);
	if (in)
		g_ptr_array_add(out, (gpointer)id);
	g_ptr_array_add(out, NULL);
	craft_config_set_string_list(self->config, key, (const gchar * const *)out->pdata, NULL);
}

static gboolean
mod_is_on(
	CraftClient *self,
	CraftMod    *mod
){
	const gchar *id = craft_mod_get_id(mod);

	/* off means off on every side it has */
	return !((craft_mod_get_side(mod) & CRAFT_MOD_SIDE_SERVER) != 0 && in_list(self, "server.mods.disabled", id)) &&
	       !((craft_mod_get_side(mod) & CRAFT_MOD_SIDE_CLIENT) != 0 && in_list(self, "client.mods.disabled", id));
}

/* switches a mod for every world; its client half at once */
static void
switch_mod(
	CraftClient *self,
	CraftMod    *mod,
	gboolean     on
){
	const gchar *id = craft_mod_get_id(mod);
	g_autoptr(GError) error = NULL;

	if ((craft_mod_get_side(mod) & CRAFT_MOD_SIDE_SERVER) != 0)
		put_in_list(self, "server.mods.disabled", id, !on);
	if ((craft_mod_get_side(mod) & CRAFT_MOD_SIDE_CLIENT) != 0)
	{
		put_in_list(self, "client.mods.disabled", id, !on);
		if (self->mods != NULL && craft_mod_host_find(self->mods, id) != NULL &&
		    !craft_mod_host_set_enabled(self->mods, id, on, &error))
			set_notice(self->menu, TRUE, error->message);
	}
	craft_client_save_settings(self);
}

/* what is wrong with a mod, from whoever tried it last */
static const gchar *
mod_problem(
	CraftClient *self,
	CraftMod    *mod
){
	CraftMod *running = (self->mods != NULL) ? craft_mod_host_find(self->mods, craft_mod_get_id(mod)) : NULL;

	if (craft_mod_get_error(mod) != NULL)
		return craft_mod_get_error(mod);
	return (running != NULL) ? craft_mod_get_error(running) : NULL;
}

static const gchar *
side_label(
	CraftMod *mod
){
	return craft_mod_get_side(mod) == CRAFT_MOD_SIDE_BOTH ? "client and server"
	       : craft_mod_get_side(mod) == CRAFT_MOD_SIDE_CLIENT ? "client" : "server";
}

static void
mod_row(
	CraftClient *self,
	CraftMod    *mod,
	Rectangle    r,
	gboolean     selected,
	const gchar *state,
	Color        state_color
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint sw = MeasureText(state, 8 * u);
	gint tw = (gint)r.width - 12 * u;
	const gchar *problem = mod_problem(self, mod);
	g_autofree gchar *adds = craft_mod_dup_contents(mod);
	g_autofree gchar *l1 = g_strdup_printf("%s %s", craft_mod_get_name(mod), craft_mod_get_version(mod));
	g_autofree gchar *l2 = g_strdup_printf("%s, %s%s%s: %s", craft_mod_get_id(mod), side_label(mod),
	                                       craft_mod_get_author(mod) != NULL ? ", by " : "",
	                                       craft_mod_get_author(mod) != NULL ? craft_mod_get_author(mod) : "", adds);
	const gchar *l3 = problem != NULL ? problem : craft_mod_get_description(mod) != NULL ? craft_mod_get_description(mod) : "";
	g_autofree gchar *f1 = text_fit(l1, 10 * u, tw - sw - 6 * u);
	g_autofree gchar *f2 = text_fit(l2, 8 * u, tw);
	g_autofree gchar *f3 = text_fit(l3, 8 * u, tw);

	if (selected)
		panel(r, (Color){ 0, 0, 0, 150 }, (Color){ 220, 220, 225, 255 }, u);
	else if (hovered(m, r))
		DrawRectangleRec(r, (Color){ 255, 255, 255, 25 });
	DrawText(f1, (gint)r.x + 6 * u, (gint)r.y + 4 * u, 10 * u, RAYWHITE);
	DrawText(state, (gint)(r.x + r.width) - sw - 6 * u, (gint)r.y + 5 * u, 8 * u, state_color);
	DrawText(f2, (gint)r.x + 6 * u, (gint)r.y + 16 * u, 8 * u, (Color){ 150, 150, 155, 255 });
	DrawText(f3, (gint)r.x + 6 * u, (gint)r.y + 26 * u, 8 * u,
	         problem != NULL ? (Color){ 255, 120, 110, 255 } : (Color){ 185, 185, 190, 255 });
}

/*
 * screen_mods:
 *
 * Every mod found, what it adds and what is wrong with it.  With
 * @of_world, what the selected world says about each: as everywhere, on
 * or off; client mods are not the world's to choose.
 */
static void
screen_mods(
	CraftClient *self,
	gboolean     esc,
	gboolean     of_world
){
	CraftClientMenu *m = self->menu;
	CraftWorldSummary *w = of_world ? selected_world(m) : NULL;
	gint u = m->u;
	gint list_w = MIN(340 * u, self->width - 20 * u);
	gint row_h = 38 * u;
	gint top = 28 * u;
	gint bottom = self->height - 56 * u;
	Rectangle area = { (gfloat)((self->width - list_w) / 2), (gfloat)top, (gfloat)list_w, (gfloat)(bottom - top) };
	GPtrArray *found = (m->mods != NULL) ? craft_mod_host_get_found(m->mods) : NULL;
	gint n = (found != NULL) ? (gint)found->len : 0;
	CraftMod *sel;
	gint i;
	gint y;

	draw_background(self, 150);
	if (of_world && (w == NULL || m->world_choices == NULL))
	{
		go_back(self);
		return;
	}
	{
		g_autofree gchar *title = of_world ? g_strdup_printf("Mods in %s", w->name) : g_strdup("Mods");

		draw_title_bar(self, title);
	}
	m->mod_scroll = scroll_list(m, area, m->mod_scroll, (gfloat)(n * row_h));
	if (n > 0 && craft_ui_key_pressed(KEY_DOWN))
		m->mod_sel = MIN(m->mod_sel + 1, n - 1);
	if (n > 0 && craft_ui_key_pressed(KEY_UP))
		m->mod_sel = MAX(m->mod_sel - 1, 0);
	DrawRectangleRec(area, (Color){ 0, 0, 0, 90 });
	if (n == 0)
		text_wrapped("No mods here. Install one from a folder or an archive you have.", self->width / 2, top + 40 * u,
		             list_w - 20 * u, 10 * u, (Color){ 200, 200, 205, 255 });
	BeginScissorMode((gint)area.x, (gint)area.y, (gint)area.width, (gint)area.height);
	m->clip = area;
	for (i = 0; i < n; i++)
	{
		CraftMod *mod = g_ptr_array_index(found, i);
		Rectangle r = { area.x, area.y + (gfloat)(i * row_h) - m->mod_scroll, area.width, (gfloat)(row_h - 2 * u) };
		CraftWorldModChoice c = of_world ? craft_world_mods_get(m->world_choices, craft_mod_get_id(mod)) : CRAFT_WORLD_MOD_DEFAULT;
		gboolean on = (c == CRAFT_WORLD_MOD_DEFAULT) ? mod_is_on(self, mod) : c == CRAFT_WORLD_MOD_ON;
		const gchar *state = craft_mod_get_status(mod) == CRAFT_MOD_STATUS_FAILED ? "broken"
		                     : (of_world && craft_mod_get_side(mod) == CRAFT_MOD_SIDE_CLIENT) ? "yours, not the world's"
		                     : (of_world && c == CRAFT_WORLD_MOD_DEFAULT) ? (on ? "as everywhere: on" : "as everywhere: off")
		                     : on ? "on" : "off";

		target(self, r);
		if (r.y + r.height < area.y || r.y > area.y + area.height)
			continue;
		mod_row(self, mod, r, i == m->mod_sel, state,
		        craft_mod_get_status(mod) == CRAFT_MOD_STATUS_FAILED ? (Color){ 255, 120, 110, 255 }
		        : on ? (Color){ 160, 235, 150, 255 } : (Color){ 170, 170, 175, 255 });
		if (hit(m, r))
		{
			m->clicked = FALSE;
			m->mod_sel = i;
		}
	}
	EndScissorMode();
	m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };

	sel = (m->mod_sel >= 0 && m->mod_sel < n) ? g_ptr_array_index(found, m->mod_sel) : NULL;
	if (sel != NULL && craft_mod_get_status(sel) == CRAFT_MOD_STATUS_FAILED)
		sel = NULL;
	y = bottom + 6 * u;
	if (of_world)
	{
		gboolean mine = sel != NULL && (craft_mod_get_side(sel) & CRAFT_MOD_SIDE_SERVER) != 0;
		CraftWorldModChoice pick = CRAFT_WORLD_MOD_DEFAULT;
		gboolean picked = FALSE;

		if (button(self, row_rect(self, y, list_w, 3, 0), "On in This World", mine))
		{
			pick = CRAFT_WORLD_MOD_ON;
			picked = TRUE;
		}
		if (button(self, row_rect(self, y, list_w, 3, 1), "Off in This World", mine))
		{
			pick = CRAFT_WORLD_MOD_OFF;
			picked = TRUE;
		}
		if (button(self, row_rect(self, y, list_w, 3, 2), "As Everywhere", mine))
			picked = TRUE;
		if (picked)
		{
			g_autofree gchar *dir = g_build_filename(m->saves_dir, w->folder, NULL);
			g_autoptr(GError) error = NULL;

			g_autofree gchar *need = (pick == CRAFT_WORLD_MOD_OFF || (pick == CRAFT_WORLD_MOD_DEFAULT && !mod_is_on(self, sel)))
			                         ? craft_world_mods_dup_need(dir, sel) : NULL;

			if (need != NULL)
			{
				g_autofree gchar *msg = g_strdup_printf("%s stays on: %s.", craft_mod_get_name(sel), need);

				set_notice(m, TRUE, msg);
				return;
			}
			craft_world_mods_set(m->world_choices, craft_mod_get_id(sel), pick);
			if (!craft_world_mods_save(m->world_choices, dir, &error))
				set_notice(m, TRUE, error->message);
		}
		y += 24 * u;
		if (button(self, row_rect(self, y, MIN(200 * u, list_w), 1, 0), "Done", TRUE) || esc)
			go_back(self);
		return;
	}
	{
		gboolean on = sel != NULL && mod_is_on(self, sel);

		if (button(self, row_rect(self, y, list_w, 2, 0), on ? "Switch Off" : "Switch On", sel != NULL))
			switch_mod(self, sel, !on);
		if (button(self, row_rect(self, y, list_w, 2, 1), "Check for Mistakes", sel != NULL))
		{
			g_autoptr(GPtrArray) problems = g_ptr_array_new_with_free_func(g_free);
			g_autoptr(CraftMod) checked = craft_server_check_mod(self->config, craft_mod_get_directory(sel), problems);
			g_autofree gchar *msg = problems->len == 0 ? g_strdup_printf("%s is fine", craft_mod_get_name(sel))
			                        : g_strdup_printf("%s (%u found)", (const gchar *)g_ptr_array_index(problems, 0), problems->len);

			(void)checked;
			set_notice(m, problems->len > 0, msg);
		}
	}
	y += 24 * u;
	if (button(self, row_rect(self, y, list_w, 3, 0), "Install...", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_INSTALL_MOD);
	else if (button(self, row_rect(self, y, list_w, 3, 1), "Refresh", TRUE))
		load_mods(self);
	else if (button(self, row_rect(self, y, list_w, 3, 2), "Back", TRUE) || esc)
		go_back(self);
}

/*
 * screen_install_mod:
 *
 * First the folder or archive; then what is in it and, when it is a
 * program, what that means.  Only then is it let in.
 */
static void
screen_install_mod(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint bw = MIN(340 * u, self->width - 20 * u);
	gint y = 32 * u;
	g_autofree gchar *dir = craft_mod_install_dup_default_dir();
	g_autoptr(GError) error = NULL;

	draw_background(self, 150);
	draw_title_bar(self, "Install a Mod");
	if (m->staged == NULL)
	{
		y = form_field(self, y, "Folder or archive (.tar.gz, .zip)", FIELD_MOD_PATH, "/home/you/Downloads/my_mod.tar.gz");
		text_wrapped("librecraft downloads no mods. Get one from someone you trust, then type where it is (Ctrl+V pastes).",
		             self->width / 2, y + 6 * u, bw, 8 * u, (Color){ 170, 170, 175, 255 });
		y = self->height - 30 * u;
		if (button(self, row_rect(self, y, bw, 2, 0), "Look at It", m->fields[FIELD_MOD_PATH]->len > 0) ||
		    (m->fields[FIELD_MOD_PATH]->len > 0 && craft_ui_key_pressed(KEY_ENTER)))
		{
			g_autofree gchar *typed = g_strstrip(g_strdup(m->fields[FIELD_MOD_PATH]->str));
			g_autofree gchar *path = g_str_has_prefix(typed, "~/") ? g_build_filename(g_get_home_dir(), typed + 2, NULL) : g_strdup(typed);

			m->staged = craft_mod_install_stage(path, dir, &error);
			if (m->staged == NULL)
				set_notice(m, TRUE, error->message);
			else
				m->focus = FIELD_NONE;
			return;
		}
		if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
			go_back(self);
		return;
	}
	{
		CraftMod *mod = m->staged;
		g_autofree gchar *adds = craft_mod_dup_contents(mod);
		g_autofree gchar *to = g_build_filename(dir, craft_mod_get_id(mod), NULL);
		gboolean there = g_file_test(to, G_FILE_TEST_EXISTS);
		g_autofree gchar *l1 = g_strdup_printf("%s %s", craft_mod_get_name(mod), craft_mod_get_version(mod));
		g_autofree gchar *l2 = g_strdup_printf("%s, %s%s%s", craft_mod_get_id(mod), side_label(mod),
		                                       craft_mod_get_author(mod) != NULL ? ", by " : "",
		                                       craft_mod_get_author(mod) != NULL ? craft_mod_get_author(mod) : "");
		g_autofree gchar *l3 = g_strdup_printf("It adds: %s", adds);
		Color grey = (Color){ 190, 190, 195, 255 };

		text_centered(l1, self->width / 2, y, 10 * u, RAYWHITE);
		y += 16 * u;
		y += text_wrapped(l2, self->width / 2, y, bw, 8 * u, grey) + 2 * u;
		if (craft_mod_get_description(mod) != NULL)
			y += text_wrapped(craft_mod_get_description(mod), self->width / 2, y, bw, 8 * u, grey) + 2 * u;
		y += text_wrapped(l3, self->width / 2, y, bw, 8 * u, grey) + 8 * u;
		if (craft_mod_has_code(mod))
			y += text_wrapped(CRAFT_MOD_INSTALL_WARNING, self->width / 2, y, bw, 10 * u, (Color){ 255, 170, 90, 255 }) + 8 * u;
		else
			y += text_wrapped("It is only data: no part of it runs as a program.", self->width / 2, y, bw, 8 * u,
			                  (Color){ 160, 235, 150, 255 }) + 8 * u;
		if (there)
			text_wrapped("A mod with this id is installed already. It is replaced, and the old one kept in mods/.replaced.",
			             self->width / 2, y, bw, 8 * u, (Color){ 240, 210, 110, 255 });
		y = self->height - 30 * u;
		if (button(self, row_rect(self, y, bw, 2, 0), there ? "Replace It" : "Install", TRUE))
		{
			g_autofree gchar *at = craft_mod_install_finish(mod, dir, there, &error);
			g_autofree gchar *msg = at != NULL ? g_strdup_printf("Installed %s. Worlds opened from now on have it%s", l1,
			                                                     (craft_mod_get_side(mod) & CRAFT_MOD_SIDE_CLIENT) != 0
			                                                     ? "; its client part starts with the game." : ".")
			                                   : g_strdup(error->message);

			if (at != NULL)
			{
				g_clear_object(&m->staged);
				go_back(self);
			}
			set_notice(m, at == NULL, msg);
			return;
		}
		if (button(self, row_rect(self, y, bw, 2, 1), "Cancel", TRUE) || esc)
			go_back(self);
	}
}

static void
screen_pause(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint w = 200 * u;
	gint y = self->height / 3;

	DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 140 });
	text_centered("Game Menu", self->width / 2, y - 30 * u, 10 * u, RAYWHITE);
	if (button(self, row_rect(self, y, w, 1, 0), "Back to Game", TRUE) || esc)
	{
		self->paused = FALSE;
		return;
	}
	y += 24 * u;
	if (button(self, row_rect(self, y, w, 1, 0), "Settings...", TRUE))
		craft_client_menu_open(self, CRAFT_MENU_SETTINGS);
	/* (0.88) here for the pads that have no button left for it */
	y += 24 * u;
	if (button(self, row_rect(self, y, w, 1, 0), "Photo Mode", !self->dead))
	{
		self->paused = FALSE;
		craft_client_photo_enter(self);
		return;
	}
	/* the guide (0.71), without typing /guide */
	if (craft_client_guide_active(self))
	{
		y += 24 * u;
		if (button(self, row_rect(self, y, w, 2, 0), "Skip This Step", TRUE))
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/guide skip"));
		if (button(self, row_rect(self, y, w, 2, 1), "Guide Off", TRUE))
			craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", "/guide off"));
	}
	y += 32 * u;
	if (button(self, row_rect(self, y, w, 1, 0), self->integrated != NULL ? "Save and Quit to Title" : "Disconnect",
	           TRUE))
	{
		self->paused = FALSE;
		craft_client_request_leave(self);
	}
	if (craft_client_world_paused(self))
		help_line(m, "The world is paused", self->width / 2, y + 26 * u);
	else if (self->integrated != NULL)
	{
		CraftServerStats stats;

		/* a moment passes between opening the menu and the world pausing */
		craft_server_get_stats(self->integrated, &stats);
		if (stats.players > 1)
			help_line(m, "The world keeps running while others are playing", self->width / 2, y + 26 * u);
	}
}

/*
 * screen_status:
 *
 * Whatever the menu screen: a world starting or a server answering
 * (Cancel goes back to the title), saving on the way out, or the reason a
 * world ended (Back to Title).
 */
static void
screen_status(
	CraftClient *self,
	gboolean     esc
){
	CraftClientMenu *m = self->menu;
	gint u = m->u;
	gint w = MIN(200 * u, self->width - 20 * u);
	gint y = self->height / 3;
	const gchar *status = self->status != NULL ? self->status : "";

	draw_background(self, 150);
	if (self->state == CRAFT_CLIENT_DISCONNECTED)
	{
		text_centered(self->integrated != NULL ? "The world stopped" : "Disconnected", self->width / 2, y, 10 * u,
		              (Color){ 255, 200, 120, 255 });
		y += 20 * u + text_wrapped(status, self->width / 2, y + 20 * u, self->width - 40 * u, 10 * u, RAYWHITE);
		/* (0.97) most of the time one wants back in */
		if (self->integrated == NULL && self->address != NULL)
		{
			if (button(self, row_rect(self, y + 20 * u, w, 1, 0), "Join Again", TRUE))
			{
				craft_client_request_rejoin(self);
				return;
			}
			y += 24 * u;
		}
		if (button(self, row_rect(self, y + 20 * u, w, 1, 0), "Back to Title Screen", TRUE) || esc ||
		    craft_ui_key_pressed(KEY_ENTER))
			craft_client_request_leave(self);
		return;
	}
	/* a little spinner of three blocks says it has not stalled */
	text_wrapped(status, self->width / 2, y, self->width - 40 * u, 10 * u, RAYWHITE);
	{
		gint dots = (gint)(GetTime() * 3.0) % 3;
		gint i;

		for (i = 0; i < 3; i++)
			DrawRectangle(self->width / 2 - 14 * u + i * 10 * u, y + 20 * u, 6 * u, 6 * u,
			              i == dots ? (Color){ 150, 230, 130, 255 } : (Color){ 80, 90, 80, 255 });
	}
	if (self->state == CRAFT_CLIENT_CONNECTING &&
	    (button(self, row_rect(self, self->height - 40 * u, w, 1, 0), "Cancel", TRUE) || esc))
		craft_client_request_leave(self);
}

/**
 * craft_client_menu_draw: (skip)
 * @self: the client
 *
 * Draws (and runs) the menu for this frame: the screen shown when out of
 * a world, the pause menu over it, or a status screen.  Nothing while
 * playing unpaused.
 */
void
craft_client_menu_draw(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	gboolean esc;

	if (self->state == CRAFT_CLIENT_PLAYING && !self->paused)
	{
		/* the pause menu shows from the screen it was left on next time */
		m->esc_block = FALSE;
		return;
	}
	/* this frame's input: a click is used by at most one widget */
	m->u = (gint)craft_config_get_int(self->config, "client.display.gui_scale");
	if (m->u <= 0)
		m->u = MAX(1, (self->height + 179) / 360);   /* 720 px: 2, 1080: 3 */
	m->mouse = craft_ui_mouse();
	m->clicked = craft_ui_pressed(MOUSE_BUTTON_LEFT);
	m->clip = (Rectangle){ 0, 0, (gfloat)self->width, (gfloat)self->height };
	m->widget_serial = 0;
	esc = craft_ui_key_pressed(KEY_ESCAPE) && !m->esc_block;
	m->esc_block = FALSE;
	/* a click anywhere takes the keyboard from a field; the field clicked
	 * takes it back as it is drawn */
	if (m->clicked)
		m->focus = FIELD_NONE;
	if (m->binding < 0)
		type_into_focus(m);

	if (self->state == CRAFT_CLIENT_CONNECTING || self->state == CRAFT_CLIENT_DISCONNECTED ||
	    self->state == CRAFT_CLIENT_LEAVING)
	{
		screen_status(self, esc);
		return;
	}
	if (self->state == CRAFT_CLIENT_PLAYING && m->screen != CRAFT_MENU_PAUSE && m->screen != CRAFT_MENU_SETTINGS)
		craft_client_menu_open(self, CRAFT_MENU_PAUSE);

	switch (m->screen)
	{
	case CRAFT_MENU_WORLDS:
		screen_worlds(self, esc);
		break;
	case CRAFT_MENU_NEW_WORLD:
		screen_new_world(self, esc);
		break;
	case CRAFT_MENU_EDIT_WORLD:
		screen_edit_world(self, esc);
		break;
	case CRAFT_MENU_DELETE_WORLD:
		screen_delete_world(self, esc);
		break;
	case CRAFT_MENU_SERVERS:
		screen_servers(self, esc);
		break;
	case CRAFT_MENU_EDIT_SERVER:
		screen_edit_server(self, esc);
		break;
	case CRAFT_MENU_DELETE_SERVER:
		screen_delete_server(self, esc);
		break;
	case CRAFT_MENU_DIRECT_CONNECT:
		screen_direct_connect(self, esc);
		break;
	case CRAFT_MENU_KEYS:
		screen_keys(self, esc);
		break;
	case CRAFT_MENU_MODS:
		screen_mods(self, esc, FALSE);
		break;
	case CRAFT_MENU_WORLD_MODS:
		screen_mods(self, esc, TRUE);
		break;
	case CRAFT_MENU_INSTALL_MOD:
		screen_install_mod(self, esc);
		break;
	case CRAFT_MENU_SETTINGS:
		screen_settings(self, esc);
		break;
	case CRAFT_MENU_PAUSE:
		screen_pause(self, esc);
		break;
	case CRAFT_MENU_TITLE:
	case CRAFT_N_MENUS:
	default:
		screen_title(self);
		break;
	}
	draw_notice(self);
}

/*
 * load_world_modes:
 *
 * The world modes a new world may have (0.54): data/modes, then the
 * modes/ of every mod in server.mods.paths (the integrated server loads the
 * same mods), resolved; one that will not resolve is left out with a
 * warning.  Survival comes first.
 */
static void
load_world_modes(
	CraftClient *self
){
	CraftClientMenu *m = self->menu;
	g_autoptr(CraftWorldModeTable) table = craft_world_mode_table_new();
	g_autofree gchar *dir = g_build_filename(craft_get_data_dir(), "modes", NULL);
	g_auto(GStrv) names = NULL;
	GPtrArray *found;
	guint i;

	g_clear_pointer(&m->world_modes, g_ptr_array_unref);
	m->world_modes = g_ptr_array_new_with_free_func((GDestroyNotify)craft_world_mode_settings_unref);
	if (!craft_world_mode_table_load_dir(table, dir, NULL))
		g_warning("world modes: %s will not load", dir);
	load_mods(self);
	found = craft_mod_host_get_found(m->mods);
	for (i = 0; i < found->len; i++)
	{
		CraftMod *mod = g_ptr_array_index(found, i);
		g_autofree gchar *mdir = g_build_filename(craft_mod_get_directory(mod), "modes", NULL);

		if ((craft_mod_get_side(mod) & CRAFT_MOD_SIDE_SERVER) != 0 && mod_is_on(self, mod) &&
		    craft_mod_get_status(mod) != CRAFT_MOD_STATUS_FAILED)
			craft_world_mode_table_load_dir(table, mdir, NULL);
	}
	names = craft_world_mode_table_list(table);
	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		CraftWorldModeSettings *s = craft_world_mode_table_resolve(table, names[i], &error);

		if (s != NULL)
			g_ptr_array_add(m->world_modes, s);
		else
			g_warning("world mode %s: %s", names[i], error->message);
	}
}

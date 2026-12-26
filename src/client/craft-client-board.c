/* craft-client-board.c - the job board's window (0.78)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server sends the board as BOARD when a job board is used and after
 * every /job or /rent (src/server/craft-jobs.c).  The window has four
 * tabs: the jobs, a form to post one, the places to rent and what the
 * board keeps for the player.  Its buttons type the commands anyone could
 * type: the server decides, and its answer shows at the bottom.
 */

#include "librecraft-client.h"
#include "craft-client-private.h"

#include <string.h>

#define ROWS       (7)
#define MAX_FIELD  (100u)

enum
{
	TAB_JOBS,
	TAB_POST,
	TAB_RENT,
	TAB_KEPT,
	N_TABS
};

static const gchar *const tab_names[N_TABS] = { "Jobs", "Post a job", "To rent", "Kept for you" };
static const gchar *const kinds[4] = { "fetch", "deliver", "build", "other" };
static const gchar *const states[4] = { "open", "taken", "waiting for approval", "disputed" };

/* the form's fields; which are asked depends on the kind of job */
enum
{
	FIELD_REWARD,
	FIELD_ITEM,
	FIELD_COUNT,
	FIELD_X,
	FIELD_Z,
	FIELD_WHO,
	FIELD_WORDS,
	N_FIELDS
};

static const gchar *const field_names[N_FIELDS] = { "Reward (coins, or: held)", "Item to bring", "How many", "To X", "To Z",
	                                                "For (a player, or empty for you)", "What is to be done" };

struct _CraftClientBoard
{
	GVariant *body;       /* (owned) the last BOARD */
	guint     tab;
	guint     first;      /* the first row shown */
	guint     kind;
	guint     focus;
	GString  *field[N_FIELDS];
};

static gboolean
field_asked(
	guint kind,
	guint field
){
	if (field == FIELD_REWARD || field == FIELD_WORDS)
		return TRUE;
	if (kind == 0)
		return field == FIELD_ITEM || field == FIELD_COUNT;
	return kind == 1 && (field == FIELD_X || field == FIELD_Z || field == FIELD_WHO);
}

/**
 * craft_client_board_packet: (skip)
 * @self: a client
 * @body: a BOARD body
 */
void
craft_client_board_packet(
	CraftClient *self,
	GVariant    *body
){
	CraftClientBoard *b = self->board;
	gboolean open;
	guint i;

	if (b == NULL)
	{
		b = g_new0(CraftClientBoard, 1);
		for (i = 0; i < N_FIELDS; i++)
			b->field[i] = g_string_new(NULL);
		self->board = b;
	}
	g_clear_pointer(&b->body, g_variant_unref);
	b->body = g_variant_ref(body);
	g_variant_get_child(body, 0, "b", &open);
	craft_client_choices_close(self);
	if (open && !self->board_open)
	{
		self->board_open = TRUE;
		b->first = 0;
		while (craft_ui_char() > 0)
			;
	}
}

/**
 * craft_client_board_reset: (skip)
 * @self: a client
 */
void
craft_client_board_reset(
	CraftClient *self
){
	CraftClientBoard *b = self->board;
	guint i;

	craft_client_choices_close(self);
	self->board_open = FALSE;
	if (b == NULL)
		return;
	g_clear_pointer(&b->body, g_variant_unref);
	for (i = 0; i < N_FIELDS; i++)
		g_string_free(b->field[i], TRUE);
	g_free(b);
	self->board = NULL;
}

static void
command(
	CraftClient *self,
	const gchar *line
){
	craft_client_send(self, craft_packet_new_printf(CRAFT_PACKET_CHAT, "(s)", line));
}

/* the form as the command it stands for */
static void
send_form(
	CraftClient *self
){
	CraftClientBoard *b = self->board;
	g_autoptr(GString) line = g_string_new("/job post ");
	guint i;

	g_string_append(line, kinds[b->kind]);
	for (i = 0; i < N_FIELDS; i++)
	{
		const gchar *t = b->field[i]->str;

		if (!field_asked(b->kind, i))
			continue;
		/* an empty place in the middle would shift the ones after it */
		if (t[0] == '\0' && i == FIELD_WHO)
			t = (b->field[FIELD_WORDS]->len > 0) ? self->player_name : "";
		else if (t[0] == '\0' && i != FIELD_WORDS)
			t = "?";
		if (t[0] != '\0')
			g_string_append_printf(line, " %s", t);
	}
	command(self, line->str);
	for (i = 0; i < N_FIELDS; i++)
		g_string_truncate(b->field[i], 0);
	b->tab = TAB_JOBS;
}

/**
 * craft_client_board_input: (skip)
 * @self: a client
 *
 * The keys while the window is open: Escape closes it, a pad's bumpers go
 * through the tabs, everything typed goes into the form.
 */
void
craft_client_board_input(
	CraftClient *self
){
	CraftClientBoard *b = self->board;
	gint c;

	if (self->choices != NULL)
	{
		craft_client_choices_input(self);
		return;
	}
	if (b == NULL || craft_ui_key_pressed(KEY_ESCAPE) || self->dead)
	{
		self->board_open = FALSE;
		return;
	}
	if (craft_ui_tab() != 0)
	{
		b->tab = (b->tab + N_TABS + (guint)craft_ui_tab()) % N_TABS;
		b->first = 0;
	}
	if (b->tab != TAB_POST)
	{
		if (craft_client_key_pressed(self, CRAFT_KEY_INVENTORY))
			self->board_open = FALSE;
		return;
	}
	craft_ui_text(b->field[b->focus]->str, FALSE);
	while ((c = craft_ui_char()) > 0)
		if (c >= 32 && c < 127 && b->field[b->focus]->len < MAX_FIELD)
			g_string_append_c(b->field[b->focus], (gchar)c);
	if ((craft_ui_key_pressed(KEY_BACKSPACE) || IsKeyPressedRepeat(KEY_BACKSPACE)) && b->field[b->focus]->len > 0)
		g_string_truncate(b->field[b->focus], b->field[b->focus]->len - 1);
	if (craft_ui_key_pressed(KEY_TAB))
		do
			b->focus = (b->focus + 1) % N_FIELDS;
		while (!field_asked(b->kind, b->focus));
	if (craft_ui_key_pressed(KEY_ENTER) || craft_ui_key_pressed(KEY_KP_ENTER))
		send_form(self);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static gboolean
button(
	const gchar *text,
	gint         x,
	gint         y,
	gint         scale,
	gboolean     on,
	gint        *width
){
	gint size = 9 * scale;
	gint w = MeasureText(text, size) + 12 * scale;
	Rectangle r = { (gfloat)x, (gfloat)y, (gfloat)w, (gfloat)(15 * scale) };
	gboolean hover = CheckCollisionPointRec(craft_ui_mouse(), r);

	craft_ui_target(r);
	DrawRectangleRec(r, on ? (Color){ 150, 110, 40, 255 } : hover ? (Color){ 92, 80, 62, 255 } : (Color){ 64, 56, 44, 255 });
	DrawRectangleLinesEx(r, (gfloat)scale, (Color){ 30, 24, 16, 255 });
	DrawText(text, x + 6 * scale, y + 3 * scale, size, (Color){ 245, 238, 220, 255 });
	if (width != NULL)
		*width = w + 4 * scale;
	return hover && craft_ui_pressed(MOUSE_BUTTON_LEFT);
}

/* text cut to fit, "…" for the rest */
static void
fit(
	const gchar *text,
	gint         x,
	gint         y,
	gint         size,
	gint         width,
	Color        color
){
	g_autoptr(GString) t = g_string_new(text);

	if (MeasureText(t->str, size) > width)
	{
		while (t->len > 0 && MeasureText(TextFormat("%s...", t->str), size) > width)
			g_string_truncate(t, (gsize)(g_utf8_find_prev_char(t->str, t->str + t->len) - t->str));
		g_string_append(t, "...");
	}
	DrawText(t->str, x, y, size, color);
}

static gchar *
time_left(
	gint64 seconds
){
	/* a game day is twenty minutes of running */
	if (seconds >= 1200)
		return g_strdup_printf("%" G_GINT64_FORMAT " days", (seconds + 600) / 1200);
	return g_strdup_printf("%" G_GINT64_FORMAT " min", (seconds + 59) / 60);
}

static gboolean
is_me(
	CraftClient *self,
	const gchar *name
){
	return self->player_name != NULL && g_ascii_strcasecmp(self->player_name, name) == 0;
}

static void
draw_jobs(
	CraftClient *self,
	GVariant    *jobs,
	gint         x,
	gint         y,
	gint         w,
	gint         scale
){
	CraftClientBoard *b = self->board;
	guint n = (guint)g_variant_n_children(jobs);
	guint i;

	if (n == 0)
		DrawText("Nothing on the board. Post a job: its reward is held here until it is done.", x, y, 9 * scale, (Color){ 210, 200, 180, 255 });
	for (i = b->first; i < n && i < b->first + ROWS; i++)
	{
		guint32 id;
		guint8 kind;
		guint8 state;
		const gchar *poster;
		const gchar *worker;
		const gchar *work;
		const gchar *pays;
		gint64 left;
		g_autofree gchar *when = NULL;
		g_autofree gchar *line = NULL;
		g_autofree gchar *words = NULL;
		g_autofree gchar *price = NULL;
		gint by = x + w;
		gint pay = x + w - 205 * scale;
		gint bw = 0;
		const gchar *label[2] = { NULL, NULL };
		const gchar *verb[2] = { NULL, NULL };
		guint k;

		g_variant_get_child(jobs, i, "(uyy&s&s&s&sx)", &id, &kind, &state, &poster, &worker, &work, &pays, &left);
		kind = MIN(kind, 3);
		state = MIN(state, 3);
		when = time_left(left);
		words = g_strdelimit(g_strdup(work), "_", ' ');
		price = g_strdelimit(g_strdup(pays), "_", ' ');
		DrawRectangle(x, y, w, 25 * scale, (Color){ 44, 38, 30, 255 });
		/* what this player can do with it */
		if (is_me(self, poster) && state == 0)
			label[0] = "Take down", verb[0] = "cancel";
		else if (is_me(self, poster) && state == 2)
			label[0] = "Approve", verb[0] = "approve", label[1] = "Dispute", verb[1] = "dispute";
		else if (is_me(self, worker) && state == 1)
			label[0] = kind == 0 ? "Hand in" : "Done", verb[0] = "done", label[1] = "Give up", verb[1] = "drop";
		else if (!is_me(self, poster) && state == 0)
			label[0] = "Take", verb[0] = "take";
		for (k = 0; k < 2 && label[k] != NULL; k++)
		{
			g_autofree gchar *cmd = g_strdup_printf("/job %s %u", verb[k], id);

			bw = MeasureText(label[k], 9 * scale) + 16 * scale;
			by -= bw;
			if (button(label[k], by, y + 5 * scale, scale, FALSE, NULL))
				command(self, cmd);
		}
		line = g_strdup_printf("#%u by %s, %s%s%s, %s left", id, poster, states[state], worker[0] != '\0' ? " by " : "", worker, when);
		fit(words, x + 5 * scale, y + 3 * scale, 10 * scale, pay - x - 10 * scale, (Color){ 250, 244, 228, 255 });
		fit(line, x + 5 * scale, y + 15 * scale, 7 * scale, pay - x - 10 * scale, (Color){ 176, 166, 146, 255 });
		fit(price, pay, y + 8 * scale, 9 * scale, by - pay - 4 * scale, (Color){ 255, 214, 96, 255 });
		y += 28 * scale;
	}
}

static void
draw_post(
	CraftClient *self,
	gint         x,
	gint         y,
	gint         w,
	gint         scale
){
	CraftClientBoard *b = self->board;
	gint at = x;
	gint bw;
	guint i;
	static const gchar *const help[4] = {
		"The things go into what the board keeps for you; the reward is paid at once.",
		"Hold the goods in your hand: the board keeps them and the worker carries a sealed parcel.",
		"The worker says when it is done; you approve it, or dispute it within three days.",
		"The worker says when it is done; you approve it, or dispute it within three days."
	};

	for (i = 0; i < 4; i++)
	{
		if (button(kinds[i], at, y, scale, b->kind == i, &bw))
		{
			b->kind = i;
			b->focus = FIELD_REWARD;
		}
		at += bw;
	}
	DrawText(help[b->kind], x, y + 20 * scale, 8 * scale, (Color){ 210, 200, 180, 255 });
	y += 34 * scale;
	for (i = 0; i < N_FIELDS; i++)
	{
		Rectangle r = { (gfloat)(x + 150 * scale), (gfloat)y, (gfloat)(w - 150 * scale), (gfloat)(15 * scale) };

		if (!field_asked(b->kind, i))
			continue;
		DrawText(field_names[i], x, y + 4 * scale, 8 * scale, (Color){ 230, 222, 204, 255 });
		DrawRectangleRec(r, (Color){ 26, 22, 17, 255 });
		DrawRectangleLinesEx(r, (gfloat)scale, b->focus == i ? (Color){ 255, 214, 96, 255 } : (Color){ 80, 70, 54, 255 });
		fit(b->field[i]->str, (gint)r.x + 4 * scale, y + 4 * scale, 8 * scale, (gint)r.width - 8 * scale, (Color){ 250, 244, 228, 255 });
		craft_ui_target(r);
		if (CheckCollisionPointRec(craft_ui_mouse(), r) && craft_ui_pressed(MOUSE_BUTTON_LEFT))
		{
			b->focus = i;
			craft_ui_text(b->field[i]->str, TRUE);
		}
		y += 19 * scale;
	}
	if (button("Post it: the reward is taken now", x, y + 4 * scale, scale, TRUE, NULL))
		send_form(self);
}

static void
draw_rent(
	CraftClient *self,
	GVariant    *plots,
	gint         x,
	gint         y,
	gint         w,
	gint         scale
){
	CraftClientBoard *b = self->board;
	guint n = (guint)g_variant_n_children(plots);
	guint i;

	if (n == 0)
		DrawText("Nothing is to rent. In a town, /rent here tells you about the building you stand in.", x, y, 9 * scale,
		         (Color){ 210, 200, 180, 255 });
	for (i = b->first; i < n && i < b->first + ROWS; i++)
	{
		guint32 id;
		guint32 days;
		const gchar *name;
		const gchar *landlord;
		const gchar *tenant;
		const gchar *state;
		const gchar *where;
		gint64 price;
		gint64 deposit;
		gint64 due;
		g_autofree gchar *when = NULL;
		g_autofree gchar *line = NULL;
		g_autofree gchar *cost = NULL;
		const gchar *label = NULL;
		const gchar *verb = NULL;
		gint by = x + w;

		g_variant_get_child(plots, i, "(u&s&s&s&sxuxx&s)", &id, &name, &landlord, &tenant, &state, &price, &days, &deposit, &due, &where);
		when = time_left(due);
		DrawRectangle(x, y, w, 25 * scale, (Color){ 44, 38, 30, 255 });
		if (is_me(self, tenant) && strcmp(state, "sealed") != 0)
			label = "Move out", verb = "leave";
		else if (is_me(self, landlord) && strcmp(state, "let") == 0)
			label = "Give notice", verb = "end";
		else if (is_me(self, landlord) && strcmp(state, "free") == 0)
			label = "Withdraw", verb = "withdraw";
		else if (strcmp(state, "free") == 0)
			label = "Rent it", verb = "take";
		if (label != NULL)
		{
			g_autofree gchar *cmd = g_strdup_printf("/rent %s %u", verb, id);

			by -= MeasureText(label, 9 * scale) + 16 * scale;
			if (button(label, by, y + 5 * scale, scale, FALSE, NULL))
				command(self, cmd);
		}
		line = (tenant[0] != '\0')
		       ? g_strdup_printf("#%u of %s at %s, %s: %s, rent due in %s", id, landlord, where, state, tenant, when)
		       : g_strdup_printf("#%u of %s at %s, %s", id, landlord, where, state);
		cost = g_strdup_printf("%" G_GINT64_FORMAT " per %u days, %" G_GINT64_FORMAT " deposit", price, days, deposit);
		fit(name, x + 5 * scale, y + 3 * scale, 10 * scale, by - x - 160 * scale, (Color){ 250, 244, 228, 255 });
		fit(line, x + 5 * scale, y + 15 * scale, 7 * scale, by - x - 160 * scale, (Color){ 176, 166, 146, 255 });
		fit(cost, by - 150 * scale, y + 8 * scale, 8 * scale, 142 * scale, (Color){ 255, 214, 96, 255 });
		y += 28 * scale;
	}
}

static void
draw_kept(
	CraftClient *self,
	GVariant    *kept,
	gint         x,
	gint         y,
	gint         w,
	gint         scale
){
	guint n = (guint)g_variant_n_children(kept);
	guint i;

	(void)w;
	if (n == 0)
	{
		DrawText("Nothing. What others bring you, rewards and what was in a place you rented wait here.", x, y, 9 * scale,
		         (Color){ 210, 200, 180, 255 });
		return;
	}
	if (button("Take what fits", x, y, scale, TRUE, NULL))
		command(self, "/job collect");
	y += 20 * scale;
	for (i = 0; i < n && i < 45; i++)
	{
		const gchar *name;
		guint32 count;
		g_autofree gchar *line = NULL;

		g_variant_get_child(kept, i, "(&su)", &name, &count);
		line = g_strdelimit(g_strdup_printf("%u %s", count, name), "_", ' ');
		fit(line, x + (gint)(i % 3) * w / 3, y + (gint)(i / 3) * 12 * scale, 9 * scale, w / 3 - 6 * scale, (Color){ 250, 244, 228, 255 });
	}
}

/**
 * craft_client_board_draw: (skip)
 * @self: a client
 * @scale: the HUD scale
 */
void
craft_client_board_draw(
	CraftClient *self,
	gint         scale
){
	CraftClientBoard *b = self->board;
	gint w;
	gint h;
	gint x;
	gint y;
	gint at;
	gint64 coins;
	guint i;
	guint n = 0;
	g_autoptr(GVariant) list = NULL;
	g_autofree gchar *purse = NULL;

	if (self->board_open && self->choices != NULL)
	{
		craft_client_choices_draw(self, scale);
		return;
	}
	if (!self->board_open || b == NULL || b->body == NULL)
		return;
	/* a page of text: as large as the window lets it be, whatever the HUD's scale */
	scale = MAX(MAX(scale, 1), MIN(self->width / 476, self->height / 270));
	w = MIN(self->width - 8 * scale, 460 * scale);
	h = MIN(self->height - 8 * scale, 256 * scale);
	x = (self->width - w) / 2;
	y = (self->height - h) / 2;
	at = x + 8 * scale;
	DrawRectangle(0, 0, self->width, self->height, (Color){ 0, 0, 0, 120 });
	DrawRectangle(x, y, w, h, (Color){ 34, 29, 22, 250 });
	DrawRectangleLinesEx((Rectangle){ (gfloat)x, (gfloat)y, (gfloat)w, (gfloat)h }, (gfloat)(2 * scale), (Color){ 120, 88, 48, 255 });
	for (i = 0; i < N_TABS; i++)
	{
		gint bw;

		if (button(tab_names[i], at, y + 8 * scale, scale, b->tab == i, &bw))
		{
			b->tab = i;
			b->first = 0;
		}
		at += bw;
	}
	g_variant_get_child(b->body, 1, "x", &coins);
	purse = g_strdup_printf("%" G_GINT64_FORMAT " coins", coins);
	DrawText(purse, x + w - 8 * scale - MeasureText(purse, 9 * scale), y + 11 * scale, 9 * scale, (Color){ 255, 214, 96, 255 });
	at = y + 30 * scale;
	if (b->tab == TAB_POST)
		draw_post(self, x + 8 * scale, at, w - 16 * scale, scale);
	else
	{
		list = g_variant_get_child_value(b->body, b->tab == TAB_JOBS ? 2 : b->tab == TAB_RENT ? 3 : 4);
		n = (b->tab == TAB_KEPT) ? 0 : (guint)g_variant_n_children(list);
		if (craft_ui_wheel() < 0.0f && b->first + ROWS < n)
			b->first++;
		else if (craft_ui_wheel() > 0.0f && b->first > 0)
			b->first--;
		b->first = MIN(b->first, n > ROWS ? n - ROWS : 0);
		if (b->tab == TAB_JOBS)
			draw_jobs(self, list, x + 8 * scale, at, w - 16 * scale, scale);
		else if (b->tab == TAB_RENT)
			draw_rent(self, list, x + 8 * scale, at, w - 16 * scale, scale);
		else
			draw_kept(self, list, x + 8 * scale, at, w - 16 * scale, scale);
	}
	if (n > ROWS)
		DrawText(TextFormat("%u to %u of %u: the wheel goes on", b->first + 1, MIN(b->first + ROWS, n), n), x + 8 * scale,
		         y + h - 24 * scale, 7 * scale, (Color){ 176, 166, 146, 255 });
	/* the server's last word: why something was refused */
	if (self->board_said != NULL)
		fit(self->board_said, x + 8 * scale, y + h - 13 * scale, 8 * scale, w - 16 * scale, (Color){ 230, 222, 204, 255 });
}

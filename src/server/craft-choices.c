/* craft-choices.c - what a player may choose, in a window (0.97)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Many things could only be done by typing a command one had to know.  This
 * puts such commands into a window (MENU): a line of what each does, and the
 * command its button says.  Nothing is trusted that comes of it: the client
 * sends the command as if it had been typed.
 */

#include "craft-server-private.h"

struct _CraftChoices
{
	GVariantBuilder rows;
	guint           n;
};

/**
 * craft_choices_new: (skip)
 *
 * Returns: (transfer full): an empty list, for craft_choices_send()
 */
CraftChoices *
craft_choices_new(void)
{
	CraftChoices *c = g_new0(CraftChoices, 1);

	g_variant_builder_init(&c->rows, G_VARIANT_TYPE("a(ssb)"));
	return c;
}

/**
 * craft_choices_add: (skip)
 * @c: a list
 * @may: whether it can be chosen now (else it is shown dimmed)
 * @command: what choosing it says, a command with its slash
 * @format: what is on the button, printf style
 * @...: its arguments
 */
void
craft_choices_add(
	CraftChoices *c,
	gboolean      may,
	const gchar  *command,
	const gchar  *format,
	...
){
	g_autofree gchar *label = NULL;
	va_list args;

	g_return_if_fail(command[0] == '/');
	va_start(args, format);
	label = g_strdup_vprintf(format, args);
	va_end(args);
	g_variant_builder_add(&c->rows, "(ssb)", label, command, may);
	c->n++;
}

/**
 * craft_choices_send: (skip)
 * @c: (transfer full): a list
 * @s: who chooses
 * @title: the window's title
 * @words: (nullable): a line or two under it
 */
void
craft_choices_send(
	CraftChoices *c,
	CraftSession *s,
	const gchar  *title,
	const gchar  *words
){
	craft_session_send(s, craft_packet_new(CRAFT_PACKET_MENU, g_variant_new("(ssa(ssb))", title, words != NULL ? words : "", &c->rows)));
	g_free(c);
}

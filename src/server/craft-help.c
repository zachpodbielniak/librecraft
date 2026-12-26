/* craft-help.c - what the chat's commands are, by topic (0.97)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * /help was one line of two thousand letters.  Now it names the topics,
 * /help TOPIC the commands of one, and /help COMMAND how one is written.
 * Whoever is no operator is shown only what they may use.
 */

#include "craft-server-private.h"

typedef struct
{
	const gchar *topic;
	const gchar *name;
	gboolean     op;      /* for operators */
	const gchar *usage;   /* what comes after its name */
	const gchar *does;
} Help;

static const Help helps[] = {
	{ "you", "guide", FALSE, "[on|off|skip|restart|chapter NAME]", "the steps shown at the top right" },
	{ "you", "spawn", TRUE, "", "back to where the world begins" },
	{ "you", "forecast", FALSE, "", "the weather to come" },
	{ "you", "wear", TRUE, "ITEM", "puts armour or a suit on" },
	{ "people", "list", FALSE, "", "who is online" },
	{ "people", "party", FALSE, "[invite|join|kick NAME] [leave] [mark [NAME]] [fire on|off]", "play together: shared markers, no friendly fire" },
	{ "people", "p", FALSE, "WORDS", "to your party alone" },
	{ "people", "team", FALSE, "create|invite|join|leave|list", "research together" },
	{ "people", "talk", FALSE, "WORDS", "to a townsperson or trader next to you" },
	{ "people", "contract", FALSE, "offers|accept N|abandon N", "work traders and villagers have" },
	{ "people", "rep", FALSE, "", "what the factions think of you" },
	{ "people", "job", FALSE, "list|post|take|done|collect|approve|dispute", "work players have for each other" },
	{ "money", "balance", FALSE, "[NAME]", "your coins" },
	{ "money", "pay", FALSE, "PLAYER COINS", "from your account to theirs" },
	{ "money", "bank", FALSE, "deposit|withdraw COINS", "at a bank terminal" },
	{ "money", "vend", FALSE, "price|stock|take", "at your own vending machine" },
	{ "money", "rent", FALSE, "[list|take|leave|corner|offer|withdraw|guest NAME]", "places and plots to let" },
	{ "money", "librecoin", FALSE, "[mine on|off] [send NAME N] [buy|sell N] [dealers]", "the coin your spare compute earns" },
	{ "money", "economy", TRUE, "freeze|thaw|grant NAME COINS", "stops an account, or fills it" },
	{ "land", "claim", FALSE, "[create|info|trust NAME|untrust NAME|flag|buy|help]", "land that is yours alone" },
	{ "land", "hideout", FALSE, "[travel|trust NAME]", "your base in haul-or-nothing" },
	{ "land", "town", FALSE, "", "the town you stand in" },
	{ "land", "biome", TRUE, "", "the biome you stand in" },
	{ "land", "locate", TRUE, "structure|biome NAME", "the nearest one" },
	{ "machines", "net", FALSE, "[hosts|name|peer|public|rule|trust NAME]", "your network and who it is joined to" },
	{ "machines", "compute", FALSE, "[offers|lease|let|share|projects|contracts]", "your racks, and compute to rent" },
	{ "machines", "bay", FALSE, "[list|offer|take|mend|end]", "space in racks for other players' servers" },
	{ "machines", "ai", FALSE, "[accept|reject|undo]", "what you asked the AI for" },
	{ "machines", "reactor", TRUE, "X Y Z [rods N|water N|auto on|off]", "a nuclear reactor from afar" },
	{ "machines", "research", FALSE, "[list|info NODE]", "what there is to find out" },
	{ "travel", "camper", FALSE, "[lock|unlock|trust NAME|untrust NAME]", "who may use the camper next to you" },
	{ "travel", "track", TRUE, "info|lay|remove|points", "railway track" },
	{ "travel", "train", FALSE, "list|schedule|auto|go|stop|reverse", "your trains" },
	{ "travel", "station", FALSE, "list|name|mode", "where trains stop" },
	{ "travel", "ship", TRUE, "", "a ship to Mars: without parts, trouble aboard, time skipped" },
	{ "travel", "ride", TRUE, "KIND [SEAT]", "into the nearest vehicle of a kind" },
	{ "travel", "tp", TRUE, "[WHO] X Y Z | [WHO] PLAYER", "there at once (~ is where they are)" },
	{ "world", "seed", FALSE, "", "the number this world is made of" },
	{ "world", "mode", FALSE, "[list|info NAME]", "the ways to play a world" },
	{ "world", "horde", TRUE, "[N]", "a horde comes for you now" },
	{ "world", "pursuit", FALSE, "", "how hard the horde follows the train" },
	{ "world", "pollution", FALSE, "", "the air and the ground here" },
	{ "world", "time", TRUE, "set day|noon|sunset|night|midnight|TICKS", "the time of day" },
	{ "world", "weather", TRUE, "[clear|rain|storm|snow] [SECONDS]", "the weather" },
	{ "world", "lightning", TRUE, "[X Z]", "a bolt" },
	{ "world", "difficulty", TRUE, "peaceful|easy|normal|hard", "how hard the monsters are" },
	{ "world", "gamemode", TRUE, "survival|creative|spectator [PLAYER]", "how a player plays" },
	{ "world", "cutscene", TRUE, "NAME", "shows one" },
	{ "building", "give", TRUE, "PLAYER ITEM [COUNT]", "an item" },
	{ "building", "summon", TRUE, "KIND [X Y Z [YAW]]", "an animal, a monster, a person, a vehicle, a robot or a rocket by its name (cow, raider, truck, worker_robot)" },
	{ "building", "fill", TRUE, "X1 Y1 Z1 X2 Y2 Z2 BLOCK [FACING|STATE]", "a box of blocks" },
	{ "building", "wire", TRUE, "X1 Y1 Z1 X2 Y2 Z2", "a cable" },
	{ "building", "put", TRUE, "X Y Z ITEM [COUNT] [SLOT]", "into a container" },
	{ "building", "own", TRUE, "X Y Z [PLAYER]", "gives a machine or a chest to a player" },
	{ "building", "use", TRUE, "X Y Z", "as a right click there" },
	{ "building", "type", TRUE, "X Y Z TEXT", "a line at a computer" },
	{ "building", "grow", TRUE, "X Y Z", "a crop or a sapling at once" },
	{ "building", "kill", TRUE, "[PLAYER | mobs|people [RADIUS]]", "you, somebody else, or everyone of those about" },
	{ "server", "portal", FALSE, "code|password NEW", "signs you in to the web portal" },
	{ "server", "mods", FALSE, "[list|on|off|reload ID]", "the mods of this world" },
	{ "server", "say", TRUE, "TEXT", "to everyone" },
	{ "server", "kick", TRUE, "PLAYER [REASON]", "out" },
	{ "server", "auth", TRUE, "[keys|add NAME KEY|reload]", "who may join" },
	{ "server", "save", TRUE, "", "the world, now" },
	{ "server", "stop", TRUE, "", "the server" },
	{ "server", "regions", FALSE, "", "how busy the server is" },
	{ "server", "help", FALSE, "[TOPIC|COMMAND]", "this" },
};

/**
 * craft_help_lines: (skip)
 * @what: (nullable): a topic, or a command with or without its slash
 * @op: whether an operator asks
 *
 * Returns: (transfer full) (array zero-terminated=1): what to say
 */
gchar **
craft_help_lines(
	const gchar *what,
	gboolean     op
){
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
	const gchar *topic = NULL;
	guint i;

	if (what != NULL && *what == '/')
		what++;
	/* 1. how one is written */
	for (i = 0; what != NULL && i < G_N_ELEMENTS(helps); i++)
		if (g_ascii_strcasecmp(helps[i].name, what) == 0 && (op || !helps[i].op))
		{
			g_ptr_array_add(out, g_strdup_printf("/%s %s%s%s", helps[i].name, helps[i].usage, *helps[i].usage != '\0' ? ": " : "- ", helps[i].does));
			g_ptr_array_add(out, NULL);
			return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
		}
	/* 2. the commands of a topic */
	for (i = 0; what != NULL && i < G_N_ELEMENTS(helps); i++)
		if (g_ascii_strcasecmp(helps[i].topic, what) == 0 && (op || !helps[i].op))
			g_ptr_array_add(out, g_strdup_printf("/%s: %s", helps[i].name, helps[i].does));
	/* 3. the topics, each with its commands' names */
	if (out->len == 0)
	{
		GString *line = NULL;

		if (what != NULL)
			g_ptr_array_add(out, g_strdup_printf("There is no command or topic %s.", what));
		else
			g_ptr_array_add(out, g_strdup("Commands by topic; /help TOPIC or /help COMMAND says more."));
		for (i = 0; i < G_N_ELEMENTS(helps); i++)
		{
			if (helps[i].op && !op)
				continue;
			if (g_strcmp0(topic, helps[i].topic) != 0)
			{
				if (line != NULL)
					g_ptr_array_add(out, g_string_free(line, FALSE));
				topic = helps[i].topic;
				line = g_string_new(topic);
				g_string_append_c(line, ':');
			}
			g_string_append_printf(line, " %s", helps[i].name);
		}
		if (line != NULL)
			g_ptr_array_add(out, g_string_free(line, FALSE));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

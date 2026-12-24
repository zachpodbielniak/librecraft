#!/usr/bin/env bash
# craft-newmod.sh - starts a librecraft mod from a template
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Writes a directory with a mod.yaml and a small, working example of what
# was asked for; `make check-mod MOD=DIR` then checks it.

set -euo pipefail

usage () {
	cat <<'USAGE'
usage: craft-newmod.sh [options] ID

Starts a mod: a directory called ID with a mod.yaml and an example to change.
ID is 1 to 48 of a-z, 0-9 and _.

options:
  -k, --kind KIND     data      a recipe (the default)
                      code      C: a chat command and a greeting (server)
                      hud       C: a line on the HUD (client)
                      mode      a world mode built on another
                      building  a building for the cities of new worlds
  -d, --dir DIR       make it in DIR (default: ./mods)
  -a, --author NAME   put NAME in its mod.yaml
      --license       print the license and exit
  -h, --help          show this help

examples:
  tools/craft-newmod.sh my_recipes
  tools/craft-newmod.sh --kind code --author "Ada" my_commands
  tools/craft-newmod.sh -k building -d ~/.local/share/librecraft/mods my_houses
  make check-mod MOD=mods/my_recipes
USAGE
}

die () {
	printf 'craft-newmod.sh: %s\n' "${1}" >&2
	exit 1
}

# mod.yaml: $1 directory, $2 id, $3 side, $4 author, $5 extra line
write_manifest () {
	local dir="${1}"
	local id="${2}"
	local side="${3}"
	local author="${4}"
	local extra="${5}"

	{
		printf 'id: %s\n' "${id}"
		printf 'name: %s\n' "${id//_/ }"
		printf 'version: "0.1"\n'
		printf 'side: %s\n' "${side}"
		printf 'api: 1\n'
		if [[ -n "${author}" ]]
		then
			# a quoted YAML scalar: only \\ and " need care
			author="${author//\\/\\\\}"
			printf 'author: "%s"\n' "${author//\"/\\\"}"
		fi
		printf 'description: What it does, in a line\n'
		if [[ -n "${extra}" ]]
		then
			printf '%s\n' "${extra}"
		fi
	} > "${dir}/mod.yaml"
}

write_data () {
	mkdir -p "${1}/recipes"
	cat > "${1}/recipes/${2}.yaml" <<'EOF_DATA'
# Three gravel make a flint.  docs/modding/index.org has every kind.
recipes:
  - { type: shapeless, ingredients: [gravel, gravel, gravel], result: flint }
EOF_DATA
}

write_code () {
	cat > "${1}/${2}.c" <<EOF_CODE
/* ${2}.c - a librecraft server mod
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The server compiles this when it loads the mod.  It runs inside the
 * server, with the server's rights.
 */

#include <librecraft.h>
#include <gmodule.h>

/* /${2} */
static gchar *
answer(
	CraftServer         *server,
	const gchar         *player,
	const gchar * const *args,
	gpointer             user_data
){
	(void)server;
	(void)args;
	(void)user_data;
	return g_strdup_printf("Hello from ${2}, %s!", player != NULL ? player : "console");
}

static void
on_joined(
	CraftServer *server,
	const gchar *name,
	gpointer     user_data
){
	g_autofree gchar *text = g_strdup_printf("%s, try /${2}.", name);

	(void)user_data;
	craft_server_broadcast(server, text);
}

G_MODULE_EXPORT gboolean
craft_mod_init(
	CraftMod  *mod,
	GError   **error
){
	CraftServer *server = CRAFT_SERVER(craft_mod_get_host(mod));

	(void)error;
	/* both are gone by themselves when the mod is reloaded */
	craft_server_add_command(server, "${2}", "says hello", answer, NULL, NULL);
	craft_mod_connect(mod, server, "player-joined", G_CALLBACK(on_joined), NULL);
	return TRUE;
}
EOF_CODE
}

write_hud () {
	cat > "${1}/${2}.c" <<EOF_HUD
/* ${2}.c - a librecraft client mod
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <librecraft-client.h>
#include <raylib.h>
#include <gmodule.h>

/* after the HUD is drawn, every frame; scale is the interface's */
static void
on_draw(
	CraftClient *client,
	gint         width,
	gint         height,
	gint         scale,
	gpointer     user_data
){
	(void)client;
	(void)height;
	(void)user_data;
	DrawText("${2}", width - MeasureText("${2}", 8 * scale) - 4 * scale, 4 * scale, 8 * scale, (Color){ 255, 255, 255, 255 });
}

G_MODULE_EXPORT gboolean
craft_mod_init(
	CraftMod  *mod,
	GError   **error
){
	(void)error;
	craft_mod_connect(mod, craft_mod_get_host(mod), "draw-hud", G_CALLBACK(on_draw), NULL);
	return TRUE;
}
EOF_HUD
}

write_mode () {
	mkdir -p "${1}/modes"
	cat > "${1}/modes/${2//_/-}.yaml" <<EOF_MODE
# Everything not named here is wilderness's (docs/modding/modes.org).
extends: wilderness
label: ${2//_/ }
description: Wilderness, thirstier
needs:
  water_rate: 1.5
EOF_MODE
}

write_building () {
	mkdir -p "${1}/buildings"
	cat > "${1}/buildings/${2}.yaml" <<EOF_BUILDING
# A hut (docs/modding/buildings.org): rows go from the street back,
# layers from the floor slab up.  lrgeditor writes such files too.
name: ${2}
like: house
zones: [village, farm]
weight: 4
size: [5, 5, 5]
door: [2, 0]
legend:
  p: oak_planks
  D: { block: door, face: street }
  B: { block: bed, face: back }
  L: { block: loot_chest, face: left, loot: bedroom }
layers:
  - ["ppppp", "ppppp", "ppppp", "ppppp", "ppppp"]
  - ["ppDpp", "p...p", "pB..p", "p..Lp", "ppppp"]
  - ["ppDpp", "p...p", "p...p", "p...p", "ppppp"]
  - ["ppppp", "p...p", "p...p", "p...p", "ppppp"]
  - ["ppppp", "ppppp", "ppppp", "ppppp", "ppppp"]
EOF_BUILDING
}

main () {
	local kind="data"
	local parent="mods"
	local author=""
	local id=""
	local side="server"
	local extra=""
	local dir

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			-h|--help) usage; exit 0 ;;
			--license) echo "AGPL-3.0-or-later: https://www.gnu.org/licenses/agpl-3.0.html"; exit 0 ;;
			-k|--kind) [[ $# -ge 2 ]] || die "${1} needs a kind"; kind="${2}"; shift 2 ;;
			-d|--dir) [[ $# -ge 2 ]] || die "${1} needs a directory"; parent="${2}"; shift 2 ;;
			-a|--author) [[ $# -ge 2 ]] || die "${1} needs a name"; author="${2}"; shift 2 ;;
			-*) die "unknown option ${1} (see --help)" ;;
			*) [[ -z "${id}" ]] || die "one ID at a time"; id="${1}"; shift ;;
		esac
	done
	[[ -n "${id}" ]] || { usage >&2; exit 1; }
	[[ "${id}" =~ ^[a-z0-9_]{1,48}$ ]] || die "an ID is 1 to 48 of a-z, 0-9 and _"
	[[ "${author}" != *$'\n'* ]] || die "an author is one line"
	case "${kind}" in
		data|mode|building) ;;
		code) extra="source: ${id}.c" ;;
		hud) extra="source: ${id}.c"; side="client" ;;
		*) die "no kind called ${kind} (data, code, hud, mode or building)" ;;
	esac
	dir="${parent}/${id}"
	[[ ! -e "${dir}" ]] || die "${dir} is there already"
	mkdir -p "${dir}"
	write_manifest "${dir}" "${id}" "${side}" "${author}" "${extra}"
	"write_${kind}" "${dir}" "${id}"
	printf 'Made %s. Check it with: make check-mod MOD=%q\n' "${dir}" "${dir}"
}

main "$@"

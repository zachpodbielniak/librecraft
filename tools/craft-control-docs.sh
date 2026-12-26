#!/bin/bash
# craft-control-docs.sh: writes docs/control/tools.org from a running game (0.97)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Every tool of the control surface, as the game itself describes it, in org
# markup.  A tool's description lives in the code (craft-control-acts.c and
# its neighbours); this page is only its print-out.

usage () {
	cat <<'END'
craft-control-docs.sh [-s SOCKET] > docs/control/tools.org

Prints the tools of a running game (librecraft --control) as an org page.

  -s, --socket NAME   the game: a --control name or a socket's path
  -h, --help          this
  --license           the license

Example:
  librecraft --control docs &
  tools/craft-control-docs.sh -s docs > docs/control/tools.org
END
}

main () {
	local ctl="${LIBRECRAFTCTL:-build/release/librecraftctl}"
	local -a socket=()
	local tool

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			-h|--help) usage; return 0 ;;
			--license) echo "AGPL-3.0-or-later: https://www.gnu.org/licenses/agpl-3.0.html"; return 0 ;;
			-s|--socket) socket=(-s "${2:?--socket needs a name}"); shift 2 ;;
			*) usage >&2; return 2 ;;
		esac
	done

	cat <<'END'
#+title: The tools of the control surface
#+description: Every tool librecraftctl and the MCP server offer, with its arguments: looking, moving, digging, building, fighting, crafting, driving, windows and worlds
#+authors: Zach Podbielniak
#+categories: librecraft control mcp reference
#+created: 2026-12-26T00:10:00-0500
#+updated: 2026-12-26T00:10:00-0500
#+version: 0.1.0

*[[file:../index.org][Docs]]* > *[[file:index.org][Driving the game]]* > The tools

This page is printed by the game: =tools/craft-control-docs.sh= writes it from a running one. How to call them is in [[file:index.org][Driving the game]]. An argument in square brackets may be left out.

END
	# a tool's head line stands at the margin, what it does is indented
	"${ctl}" "${socket[@]}" tools | while IFS= read -r tool
	do
		[[ -z "${tool}" || "${tool}" == " "* ]] && continue
		"${ctl}" "${socket[@]}" help "${tool%% *}" < /dev/null | awk '
			NR == 1 { printf "* %s\n#+begin_example\n%s\n#+end_example\n", $1, $0; next }
			NR == 2 { sub(/^ +/, ""); print; print ""; next }
			/^ +[a-z_]+ +[a-z]+/ {
				if (!table++) print "| Argument | Type | Meaning |\n|----------+------+---------|"
				name = $1; type = $2; $1 = ""; $2 = ""; sub(/^ +/, ""); gsub(/\|/, "or")
				printf "| =%s= | %s | %s |\n", name, type, $0
			}
			END { if (table) print "" }'
	done
}

main "$@"

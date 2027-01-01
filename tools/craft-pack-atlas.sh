#!/usr/bin/env bash
# craft-pack-atlas.sh: packs the generated 32x32 tiles and icons under
# assets/src/ into the atlases the game loads (data/textures/*.png).
#
# The atlas index of a tile is fixed by its sheet and position, and
# data/blocks.yaml / data/items.yaml refer to tiles by that index, so the
# sheet order below never changes: new sheets are appended.  The first
# four sheets, power_a/power_b (tiles 128-159, 0.25) and power_c (160-175,
# 0.26) and power_d (176-191, 0.28) were generated
# (PixelLab); nature, stone, plants and crafted (tiles 64-127) and icons
# 40 onwards are derived from them by
# tools/craft-derive-textures.py, so run that first when those change.
#
# SPDX-License-Identifier: AGPL-3.0-or-later

set -euo pipefail

readonly BLOCK_SHEETS=(terrain wood_ores building industry nature stone plants crafted power_a power_b power_c power_d weather decor computing munitions crops farm kitchen endgame grass spills pollution railway nuclear economy moon camp city_a city_b city_c city_d hideout camper train_cars train_sites boards ship mars space mars_base tall racks gplstone)
readonly TILE=32

usage () {
	cat <<'EOF'
usage: craft-pack-atlas.sh [--help|--license] [ROOT]

Packs assets/src/blocks/<sheet>/tile_N.png (16 per sheet, sheets in a
fixed order: terrain wood_ores building industry nature stone plants
crafted power_a power_b power_c power_d) into data/textures/blocks.png,
8 tiles across (256 tiles, 8x32, 256x1024 px), and assets/src/items/frame_N.png (0, 1, ... up to the first
missing one) into data/textures/items.png, 8 across.
ROOT is the source tree (default: the directory above this script).

Needs ImageMagick 7 (magick).  Only run when assets change: the packed
atlases are committed, so building the game never needs it.

examples:
  tools/craft-pack-atlas.sh
  tools/craft-derive-textures.py && tools/craft-pack-atlas.sh
  tools/craft-pack-atlas.sh ~/source/projects/librecraft
EOF
}

license () {
	echo 'craft-pack-atlas.sh is part of librecraft.'
	echo 'License: AGPL-3.0-or-later <https://www.gnu.org/licenses/agpl-3.0.html>'
}

# pack OUT ACROSS FILE...: lays FILEs out row by row, ACROSS per row.
pack () {
	if [[ $# -lt 3 ]]
	then
		echo 'pack() requires an output, a width and at least one file' >&2
		exit 1
	fi

	local out="${1}"
	local across="${2}"
	shift 2

	magick montage "$@" -tile "${across}x" -geometry "${TILE}x${TILE}+0+0" \
		-background none -filter point "png32:${out}"
}

# tile_exists ROOT SHEET N: 1 when the sheet has a tile N, else 0
tile_exists () {
	if [[ -f "${1}/assets/src/blocks/${2}/tile_${3}.png" ]]
	then
		echo 1
	else
		echo 0
	fi
}

main () {
	local root
	local sheet
	local i
	local -a tiles=()
	local -a icons=()

	case "${1:-}" in
		-h|--help) usage; exit 0 ;;
		--license) license; exit 0 ;;
	esac

	root="${1:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." >/dev/null && pwd)}"
	command -v magick >/dev/null || { echo 'craft-pack-atlas.sh: magick (ImageMagick 7) not found' >&2; exit 1; }

	for sheet in "${BLOCK_SHEETS[@]}"
	do
		# sixteen, or as many as it has (the newer, derived sheets)
		for ((i = 0; i < 16 || $(tile_exists "${root}" "${sheet}" "${i}"); i++))
		do
			tiles+=("${root}/assets/src/blocks/${sheet}/tile_${i}.png")
		done
	done
	i=0
	while [[ -f "${root}/assets/src/items/frame_${i}.png" ]]
	do
		icons+=("${root}/assets/src/items/frame_${i}.png")
		i=$((i + 1))
	done

	mkdir -p "${root}/data/textures"
	pack "${root}/data/textures/blocks.png" 8 "${tiles[@]}"
	pack "${root}/data/textures/items.png" 8 "${icons[@]}"
	echo "packed ${#tiles[@]} block tiles and ${#icons[@]} item icons"
	# blocks.yaml's atlas grid must match what was packed (8 across)
	local rows=$(( (${#tiles[@]} + 7) / 8 ))
	local declared
	declared="$(grep -m1 -E '^  tiles-y:' "${root}/data/blocks.yaml" | grep -oE '[0-9]+')"
	if [[ "${declared}" != "${rows}" ]]
	then
		echo "craft-pack-atlas.sh: data/blocks.yaml says tiles-y: ${declared}, the atlas has ${rows} rows: update it" >&2
		exit 1
	fi
}

main "$@"

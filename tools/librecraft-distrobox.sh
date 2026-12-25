#!/bin/bash
# librecraft-distrobox.sh - build librecraft inside a distrobox (`make distrobox`)
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The box is made when there is none of its name, gets the build packages, and
# builds librecraft.
#
# Where it builds: not in the checkout.  Objects linked against another
# distribution's libraries would take the place of the host's, so each box has
# a copy of the sources alone at build/distrobox/BOX/ (what git knows or would
# add, of this repository and its submodules).  The box sees it because it
# shares the home directory.
#
# Running it again is how it is updated: only changed files are copied, the
# packages are skipped while their list is the same, and make does the rest.
#
# The build runs with a plain environment: distrobox hands the host's on, and
# a PATH or PKG_CONFIG_PATH that reaches into linuxbrew, nix or ~/.local would
# make it find the host's libraries.

set -euo pipefail

# with a CDPATH, cd prints where it went, into every $(cd ... && pwd)
unset CDPATH

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" >/dev/null && pwd -P)"
SRC_ROOT="$(cd -- "${SCRIPT_DIR}/.." >/dev/null && pwd -P)"

DEFAULT_BOX="games"
DEFAULT_IMAGE="registry.fedoraproject.org/fedora:45"

BOX="${DEFAULT_BOX}"
IMAGE=""
JOBS=""
DRY_RUN=0
INSIDE=0
FORCE_PACKAGES=0
INSTALL=0
MAKE_ARGS=()

usage () {
	cat <<EOF2
Usage: tools/librecraft-distrobox.sh [OPTIONS] [-- MAKE_ARGS...]

Build librecraft inside a distrobox, making the box if it does not exist.

  --box NAME          The box (default: ${DEFAULT_BOX})
  --image IMAGE       What a new box is made from
                      (default: ${DEFAULT_IMAGE})
  --jobs N            How many compilers at once (default: every core)
  --install           Also install into the box's own /usr
  --force-packages    Install the packages even if the box has them
  --dry-run           Say what would be done; change nothing
  -h, --help          Show this help
  --license           Show the license

What follows -- goes to make, such as AI=0 or CLIENT=0.

Examples:
  make distrobox                              # the box "${DEFAULT_BOX}"
  make distrobox BOX=dev                      # a box you have
  make distrobox BOX=arch IMAGE=docker.io/library/archlinux:latest
  make distrobox DISTROBOX_ARGS="--install"
  tools/librecraft-distrobox.sh --box dev --jobs 4 -- AI=0
  distrobox enter ${DEFAULT_BOX} -- build/distrobox/${DEFAULT_BOX}/build/release/librecraft
EOF2
}

license () {
	echo "Copyright (C) 2026 Zach Podbielniak"
	echo "librecraft is free software: AGPL-3.0-or-later, without any warranty."
	echo "See LICENSE, or <https://www.gnu.org/licenses/>."
}

log () {
	echo "==> [${BOX}] $*"
}

die () {
	echo "librecraft-distrobox: $*" >&2
	exit 1
}

# ── the host's side ───────────────────────────────────────────────────

box_exists () {
	distrobox list --no-color 2>/dev/null \
		| awk -F'|' 'NR > 1 { gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2 }' \
		| grep -Fxq -- "${BOX}"
}

# The files of a repository and its submodules, each ended by a NUL: those git
# tracks and those it would add.
list_repo () {
	if [[ $# -ne 2 ]]
	then
		echo "\`list_repo()\` requires 2 positional arguments" >&2
		echo 'list_repo <repository> <prefix>' >&2
		exit 1
	fi

	local dir="${1}"
	local prefix="${2}"
	local entry=""
	local path=""

	while IFS= read -r -d '' entry
	do
		path="${entry#*$'\t'}"
		if [[ "${entry%% *}" == "160000" ]]
		then
			# a submodule that was not fetched is left out
			if [[ -e "${dir}/${path}/.git" ]]
			then
				list_repo "${dir}/${path}" "${prefix}${path}/"
			fi
		elif [[ -e "${dir}/${path}" || -L "${dir}/${path}" ]]
		then
			printf '%s\0' "${prefix}${path}"
		fi
	done < <(git -C "${dir}" ls-files -s -z)

	while IFS= read -r -d '' path
	do
		# (a directory here is another repository, not ours to copy)
		if [[ -f "${dir}/${path}" ]]
		then
			printf '%s\0' "${prefix}${path}"
		fi
	done < <(git -C "${dir}" ls-files -z --others --exclude-standard)
}

# Copies the sources into the box's tree, and removes what an earlier copy had
# and the sources no longer do.  By content, not by time: a file that changed
# gets the time of the copy, so make sees it whichever branch it came from.
sync_sources () {
	if [[ $# -ne 1 ]]
	then
		echo "\`sync_sources()\` requires 1 positional argument" >&2
		echo 'sync_sources <tree>' >&2
		exit 1
	fi

	local tree="${1}"
	local new="${tree}.sources.new"
	local old="${tree}.sources"
	local path=""

	list_repo "${SRC_ROOT}" "" | LC_ALL=C sort -z -u > "${new}"
	rsync -rlpD --checksum --from0 --files-from="${new}" "${SRC_ROOT}/" "${tree}/"
	if [[ -f "${old}" ]]
	then
		while IFS= read -r -d '' path
		do
			rm -f -- "${tree:?}/${path:?}"
		done < <(LC_ALL=C comm -z -23 "${old}" "${new}")
	fi
	mv -f -- "${new}" "${old}"
}

run_host () {
	local tree="${SRC_ROOT}/build/distrobox/${BOX}"
	local there=0
	local -a inside=()

	command -v distrobox >/dev/null 2>&1 || die "distrobox is not installed"
	command -v rsync >/dev/null 2>&1 || die "rsync is not installed"
	command -v git >/dev/null 2>&1 || die "git is not installed"

	if box_exists
	then
		there=1
	fi
	if [[ "${DRY_RUN}" -eq 1 ]]
	then
		if [[ "${there}" -eq 1 ]]
		then
			echo "box:   ${BOX} (there: it would be used)"
		else
			echo "box:   ${BOX} (missing: it would be made from ${IMAGE:-${DEFAULT_IMAGE}})"
		fi
		echo "tree:  ${tree}"
		echo "make:  all ${MAKE_ARGS[*]}"
		return
	fi
	[[ -e "${SRC_ROOT}/deps/libregnum/deps/graylib/Makefile" ]] \
		|| die "the submodules are missing: git submodule update --init --recursive"

	mkdir -p "${tree}"
	# one build a box at a time; other boxes may build meanwhile
	exec 9>"${tree}.lock"
	flock -n 9 || die "another build in ${BOX} is running"

	# (9>&-: the first enter starts the container, which would hold the lock
	# for as long as it runs)
	if [[ "${there}" -eq 1 ]]
	then
		log "using the box that is there"
		if [[ -n "${IMAGE}" ]]
		then
			log "note: an image is for new boxes; ${BOX} keeps the one it has"
		fi
	else
		log "making the box from ${IMAGE:-${DEFAULT_IMAGE}}"
		distrobox create --yes --name "${BOX}" --image "${IMAGE:-${DEFAULT_IMAGE}}" 9>&-
	fi

	log "copying the sources to build/distrobox/${BOX}"
	sync_sources "${tree}"

	inside=(--inside --box "${BOX}")
	[[ -z "${JOBS}" ]] || inside+=(--jobs "${JOBS}")
	[[ "${INSTALL}" -eq 0 ]] || inside+=(--install)
	[[ "${FORCE_PACKAGES}" -eq 0 ]] || inside+=(--force-packages)
	distrobox enter "${BOX}" 9>&- -- env -i \
		HOME="${HOME}" \
		USER="${USER:-$(id -un)}" \
		LOGNAME="${LOGNAME:-$(id -un)}" \
		TERM="${TERM:-xterm}" \
		LANG=C.UTF-8 \
		PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
		bash "${tree}/tools/librecraft-distrobox.sh" "${inside[@]}" -- "${MAKE_ARGS[@]}"

	log "done.  To play:"
	if [[ "${INSTALL}" -eq 1 ]]
	then
		echo "    distrobox enter ${BOX} -- librecraft"
	else
		echo "    distrobox enter ${BOX} -- ${tree}/build/release/librecraft"
	fi
}

# ── the box's side, from the copy ─────────────────────────────────────

# The packages librecraft-install-deps.sh lists for the box's distribution, and
# the sound library a bare image lacks (raylib looks for it when it starts).
# Skipped while these two scripts are the ones that installed them last.  The
# mark is in the box, not in the tree: a box made anew has no packages.
install_packages () {
	local mark="/var/lib/librecraft-distrobox-packages"
	local want=""

	want="$(cat "${SCRIPT_DIR}/librecraft-install-deps.sh" "${BASH_SOURCE[0]}" | sha256sum)"
	if [[ "${FORCE_PACKAGES}" -eq 0 && -f "${mark}" && "$(<"${mark}")" == "${want}" ]]
	then
		log "packages: as before"
		return
	fi
	log "packages"
	# (fresh indexes: a new Debian box has none, and Arch upgrades as a whole)
	if command -v dnf >/dev/null 2>&1
	then
		sudo dnf install -y pulseaudio-libs
	elif command -v apt-get >/dev/null 2>&1
	then
		sudo apt-get update
		sudo apt-get install -y libpulse0
	elif command -v pacman >/dev/null 2>&1
	then
		sudo pacman -Syu --needed --noconfirm libpulse
	fi
	bash "${SCRIPT_DIR}/librecraft-install-deps.sh" install
	echo "${want}" | sudo tee "${mark}" >/dev/null
}

# Into the box's /usr by way of a folder of ours: run as root, make would
# leave files in the home directory that only root can remove.
install_into_box () {
	local stage="${SRC_ROOT}/build/stage"

	log "installing into the box's /usr"
	rm -rf -- "${stage:?}"
	make install DESTDIR="${stage}" PREFIX=/usr "${MAKE_ARGS[@]}" >/dev/null
	# (a lib64 that is a link stays one)
	tar -C "${stage}" -cf - . | sudo tar -C / -xf - --keep-directory-symlink --no-same-owner --no-overwrite-dir
	sudo ldconfig
}

run_inside () {
	[[ -f /run/.containerenv || -f /.dockerenv ]] || die "--inside is for the box, not the host"
	[[ -n "${JOBS}" ]] || JOBS="$(nproc)"
	cd -- "${SRC_ROOT}"

	install_packages
	log "make -j${JOBS} all ${MAKE_ARGS[*]}"
	# (the prefix is compiled in: always the same, or --install builds twice)
	make -j"${JOBS}" all PREFIX=/usr "${MAKE_ARGS[@]}"
	if [[ "${INSTALL}" -eq 1 ]]
	then
		install_into_box
	fi
}

main () {
	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			-h|--help) usage; exit 0 ;;
			--license) license; exit 0 ;;
			--box) BOX="${2:?--box needs a name}"; shift ;;
			--image) IMAGE="${2:?--image needs an image}"; shift ;;
			--jobs) JOBS="${2:?--jobs needs a number}"; shift ;;
			--install) INSTALL=1 ;;
			--force-packages) FORCE_PACKAGES=1 ;;
			--dry-run) DRY_RUN=1 ;;
			--inside) INSIDE=1 ;;
			--) shift; MAKE_ARGS=("$@"); break ;;
			*) usage >&2; die "unknown option '${1}'" ;;
		esac
		shift
	done
	# (it becomes part of a path)
	[[ "${BOX}" =~ ^[A-Za-z0-9][A-Za-z0-9_.-]*$ ]] || die "'${BOX}' is no name for a box"
	[[ -z "${JOBS}" || "${JOBS}" =~ ^[1-9][0-9]*$ ]] || die "--jobs takes a number, not '${JOBS}'"

	if [[ "${INSIDE}" -eq 1 ]]
	then
		run_inside
	else
		run_host
	fi
}

main "$@"

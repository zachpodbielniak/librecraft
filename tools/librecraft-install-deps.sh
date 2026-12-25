#!/usr/bin/env bash
# librecraft-install-deps.sh - install or list librecraft build packages
#
# Copyright (C) 2026 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: librecraft-install-deps.sh <install|list> [fedora|debian|arch]
#
# The distribution is detected from /etc/os-release (ID, then ID_LIKE)
# unless given.  `install` refuses on an ostree/bootc host (Silverblue,
# Immutablue, ...): there the packages belong in the image build, and
# `list` prints them for that purpose.
#
# The sets cover librecraft, libregnum (and its graylib/raylib, crispy and
# yaml-glib), and tallow's suet VM.

set -euo pipefail

packages_for () {
	if [[ $# -ne 1 ]]
	then
		echo "\`packages_for()\` requires 1 positional argument"
		echo 'packages_for <distro>'
		exit 1
	fi

	local distro="${1}"

	case "${distro}" in
		fedora)
			echo "gcc make pkgconf-pkg-config git ShellCheck glib2-devel libdex-devel json-glib-devel" \
				"libyaml-devel libarchive-devel zlib-ng-compat-devel openssl-devel libpq-devel sqlite-devel readline-devel" \
				"libsoup3-devel fribidi-devel luajit-devel libffi-devel gobject-introspection-devel" \
				"mesa-libGL-devel libX11-devel libXrandr-devel libXinerama-devel libXcursor-devel" \
				"libXi-devel wayland-devel wayland-protocols-devel harfbuzz-devel libxkbcommon-devel alsa-lib-devel openxr-devel" \
				"glib-networking libxml2-devel gstreamer1-devel gstreamer1-plugins-base-devel"
			;;
		debian)
			echo "build-essential pkg-config git shellcheck libglib2.0-dev libdex-dev libjson-glib-dev" \
				"libyaml-dev libarchive-dev zlib1g-dev libssl-dev libpq-dev libsqlite3-dev libreadline-dev" \
				"libsoup-3.0-dev libfribidi-dev libluajit-5.1-dev libffi-dev gobject-introspection" \
				"libgirepository-2.0-dev libgl-dev libx11-dev libxrandr-dev libxinerama-dev" \
				"libxcursor-dev libxi-dev libwayland-dev wayland-protocols libharfbuzz-dev libxkbcommon-dev libasound2-dev" \
				"glib-networking libxml2-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev"
			;;
		arch)
			echo "base-devel pkgconf git shellcheck glib2 libdex json-glib libyaml libarchive zlib openssl" \
				"postgresql-libs sqlite readline libsoup3 fribidi luajit libffi gobject-introspection" \
				"mesa libx11 libxrandr libxinerama libxcursor libxi wayland wayland-protocols harfbuzz libxkbcommon alsa-lib glib-networking libxml2 gstreamer gst-plugins-base-libs"
			;;
		*)
			return 1
			;;
	esac
}

detect_distro () {
	local id=""
	local id_like=""
	local candidate=""

	if [[ -r /etc/os-release ]]
	then
		# shellcheck disable=SC1091
		. /etc/os-release
		id="${ID:-}"
		id_like="${ID_LIKE:-}"
	fi

	for candidate in ${id} ${id_like}
	do
		case "${candidate}" in
			fedora|rhel|centos|rocky|almalinux) echo fedora; return 0 ;;
			debian|ubuntu|linuxmint|pop) echo debian; return 0 ;;
			arch|manjaro|endeavouros|cachyos) echo arch; return 0 ;;
		esac
	done
	return 1
}

# An ostree/bootc system has a read-only /usr: packages go into the image.
is_ostree_host () {
	[[ -e /run/ostree-booted ]]
}

install_packages () {
	if [[ $# -ne 2 ]]
	then
		echo "\`install_packages()\` requires 2 positional arguments"
		echo 'install_packages <distro> <packages>'
		exit 1
	fi

	local distro="${1}"
	local packages="${2}"
	local -a pkgs=()

	read -r -a pkgs <<< "${packages}"

	if is_ostree_host
	then
		echo "librecraft-install-deps: this is an ostree/bootc host; not installing anything." >&2
		echo "Add these packages to your image build (or test them with a temporary overlay):" >&2
		echo "${packages}"
		exit 1
	fi

	case "${distro}" in
		fedora) sudo dnf install -y "${pkgs[@]}" ;;
		debian) sudo apt-get install -y "${pkgs[@]}" ;;
		arch) sudo pacman -S --needed --noconfirm "${pkgs[@]}" ;;
	esac
}

main () {
	if [[ $# -lt 1 || $# -gt 2 ]]
	then
		echo "\`main()\` requires 1 or 2 positional arguments"
		echo 'librecraft-install-deps.sh <install|list> [fedora|debian|arch]'
		exit 1
	fi

	local action="${1}"
	local distro="${2:-}"
	local packages=""

	if [[ -z "${distro}" ]]
	then
		if ! distro="$(detect_distro)"
		then
			echo "librecraft-install-deps: unknown distribution; pass DISTRO=fedora|debian|arch" >&2
			exit 1
		fi
	fi

	if ! packages="$(packages_for "${distro}")"
	then
		echo "librecraft-install-deps: no package list for '${distro}'" >&2
		exit 1
	fi

	case "${action}" in
		list) echo "${packages}" ;;
		install) install_packages "${distro}" "${packages}" ;;
		*)
			echo "librecraft-install-deps: unknown action '${action}' (install or list)" >&2
			exit 1
			;;
	esac
}

main "$@"

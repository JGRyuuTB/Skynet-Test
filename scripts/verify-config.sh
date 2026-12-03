#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# verify-config.sh -- sanity-check the resolved kernel .config before building.
#
#   verify-config.sh <out/.config> [<defconfig>]
#
# 1. REQUIRED: every option in scripts/config-required.txt must have exactly the
#    listed value in the resolved .config, otherwise the build fails. These are
#    the options whose silent loss would produce a kernel that is not the one
#    that was intended (scheduler, governors, memory hacks, LTO).
# 2. DRIFT (only when a defconfig is passed): options that the defconfig sets but
#    that Kconfig changed or dropped while resolving dependencies are reported as
#    warnings. Options listed in scripts/config-drift-known.txt are skipped.
#    Drift never fails the build.
#
# Value syntax in both lists: CONFIG_NAME=y | m | n | "string" | number
# ("n" means "# CONFIG_NAME is not set"). Text after '#' is a comment.

set -euo pipefail

CONFIG="${1:?usage: verify-config.sh <.config> [<defconfig>]}"
DEFCONFIG="${2:-}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REQUIRED="$HERE/config-required.txt"
KNOWN="$HERE/config-drift-known.txt"
MAX_WARNINGS=40

[ -s "$CONFIG" ] || { echo "::error::verify-config: $CONFIG is missing or empty"; exit 1; }
[ -f "$REQUIRED" ] || { echo "::error::verify-config: $REQUIRED not found"; exit 1; }

# Print "CONFIG_X=value" for every set option; "# CONFIG_X is not set" -> "CONFIG_X=n".
norm() {
	awk '
		/^CONFIG_[A-Za-z0-9_]+=/ { print; next }
		/^# CONFIG_[A-Za-z0-9_]+ is not set$/ { print $2 "=n" }
	' "$1"
}

# Strip comments and blanks from a list file.
strip() {
	sed -e 's/[[:space:]]*#.*$//' -e '/^[[:space:]]*$/d' "$1"
}

declare -A have=()
while IFS='=' read -r k v; do
	have["$k"]="$v"
done < <(norm "$CONFIG")

# ---- 1. required options -------------------------------------------------
fail=0
checked=0
while IFS='=' read -r k v; do
	[ -n "$k" ] || continue
	checked=$((checked + 1))
	got="${have[$k]:-<missing>}"
	# "n" also matches an option that is absent from .config
	if [ "$v" = "n" ] && [ "$got" = "<missing>" ]; then continue; fi
	if [ "$got" != "$v" ]; then
		echo "::error::verify-config: $k expected '$v' but the resolved .config has '$got'"
		fail=1
	fi
done < <(strip "$REQUIRED")

if [ "$fail" -ne 0 ]; then
	echo "verify-config: required options do not match (see errors above)"
	exit 1
fi
echo "verify-config: $checked required options OK"

# ---- 2. drift between defconfig and resolved .config ----------------------
[ -n "$DEFCONFIG" ] || exit 0
if [ ! -s "$DEFCONFIG" ]; then
	echo "::warning::verify-config: defconfig $DEFCONFIG not found, drift check skipped"
	exit 0
fi

declare -A known=()
if [ -f "$KNOWN" ]; then
	while IFS='=' read -r k _; do
		[ -n "$k" ] && known["$k"]=1
	done < <(strip "$KNOWN")
fi

# Last assignment wins, like Kconfig.
declare -A want=()
while IFS='=' read -r k v; do
	want["$k"]="$v"
done < <(norm "$DEFCONFIG")

drift=0
shown=0
while IFS= read -r k; do
	v="${want[$k]}"
	got="${have[$k]:-<missing>}"
	[ "$got" = "$v" ] && continue
	if [ "$v" = "n" ] && [ "$got" = "<missing>" ]; then continue; fi
	[ -n "${known[$k]:-}" ] && continue
	drift=$((drift + 1))
	if [ "$shown" -lt "$MAX_WARNINGS" ]; then
		echo "::warning::verify-config: defconfig sets $k='$v' but the resolved .config has '$got'"
		shown=$((shown + 1))
	fi
done < <(printf '%s\n' "${!want[@]}" | sort)

if [ "$drift" -gt "$shown" ]; then
	echo "::warning::verify-config: $((drift - shown)) more drifted options not shown"
fi
echo "verify-config: $drift new drifted option(s) (warnings only)"

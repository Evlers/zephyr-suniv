#!/usr/bin/env bash
# Apply or revert the ARMv5/ARM9 patch series on a stock Zephyr v4.5.0 tree.
#
# Usage:
#   patches/arm9/apply.sh [zephyr-dir] [apply|revert]
#
# zephyr-dir defaults to $ZEPHYR_BASE (set by env.sh), then to the sibling
# checkout at <west-root>/zephyr. This repository is <west-root>/zephyr-suniv.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd "$here/../../.." && pwd)"
west_root="$(cd "$repo_root/.." && pwd)"
zephyr_dir="${1:-${ZEPHYR_BASE:-$west_root/zephyr}}"
action="${2:-apply}"

if ! git -C "$zephyr_dir" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
	echo "not a Zephyr git checkout: $zephyr_dir" >&2
	exit 1
fi

shopt -s nullglob
patches=("$here"/[0-9]*.patch)
if [ "${#patches[@]}" -eq 0 ]; then
	echo "no patch files found in $here" >&2
	exit 1
fi

case "$action" in
apply)
	for patch in "${patches[@]}"; do
		git -C "$zephyr_dir" apply --3way "$patch"
		echo "applied $(basename "$patch")"
	done
	;;
revert)
	for ((i = ${#patches[@]} - 1; i >= 0; i--)); do
		patch="${patches[$i]}"
		git -C "$zephyr_dir" apply --reverse --3way "$patch"
		echo "reverted $(basename "$patch")"
	done
	;;
*)
	echo "usage: $0 [zephyr-dir] [apply|revert]" >&2
	exit 2
	;;
esac

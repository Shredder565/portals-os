#!/bin/sh
# Every Portals patch to Wine must carry an "Upstream-MR:" line linking its
# merge request on gitlab.winehq.org. Fixes go upstream; nothing is a private fork.
set -eu

dir=${1:?usage: check-patches.sh PATCH_DIR}
bad=0
for p in "$dir"/*.patch; do
	[ -e "$p" ] || continue
	if ! grep -Eq '^Upstream-MR: https://gitlab\.winehq\.org/wine/wine/-/merge_requests/[0-9]+' "$p"; then
		echo "patch $(basename "$p") has no Upstream-MR line" >&2
		bad=1
	fi
done
[ "$bad" -eq 0 ] && echo "patch queue ok"
exit "$bad"

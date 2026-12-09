#!/bin/sh
# Check that a merged kernel .config really contains the Portals settings.
#
#   check-config.sh FINAL_CONFIG [FRAGMENT] [BASE_CONFIG]
#
# FINAL_CONFIG  the .config after merge_config.sh + make olddefconfig
# FRAGMENT      the Portals fragment (default: portals.config next to this script)
# BASE_CONFIG   optional: Debian's original config. If given, also report what
#               olddefconfig dropped that the fragment did not ask for:
#               a lost module (=m) fails the check (Portals must keep every
#               driver Debian ships), a lost built-in option is only listed.
#               Symbols matching the extended regex in $KCHECK_ALLOW_LOST are
#               accepted as lost.
#
# Rules for each fragment line:
#   CONFIG_X=value          must appear exactly like that in FINAL_CONFIG
#                           (CONFIG_X="" also passes if the symbol is absent)
#   # CONFIG_X is not set   passes if FINAL_CONFIG says so or has no CONFIG_X
# Exit status 0 = all good, 1 = mismatch, 2 = usage error.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
final=${1:-}
fragment=${2:-$here/portals.config}
base=${3:-}

if [ -z "$final" ] || [ ! -r "$final" ] || [ ! -r "$fragment" ]; then
	echo "usage: $0 FINAL_CONFIG [FRAGMENT] [BASE_CONFIG]" >&2
	exit 2
fi
if [ -n "$base" ] && [ ! -r "$base" ]; then
	echo "check-config: cannot read base config $base" >&2
	exit 2
fi

awk -v allow="${KCHECK_ALLOW_LOST:-}" -v havebase="${base:+1}" '
	# Parse one config line into sym/val; returns 1 if it is a config line.
	function parse(line) {
		if (line ~ /^CONFIG_[A-Za-z0-9_]+=/) {
			sym = line; sub(/=.*/, "", sym)
			val = line; sub(/^[^=]*=/, "", val)
			return 1
		}
		if (line ~ /^# CONFIG_[A-Za-z0-9_]+ is not set$/) {
			sym = line; sub(/^# /, "", sym); sub(/ is not set$/, "", sym)
			val = "n"
			return 1
		}
		return 0
	}
	FILENAME == ARGV[1] {
		if (parse($0)) {
			if (sym in want && want[sym] != val) {
				printf "FRAGMENT ERROR: %s is set twice (%s and %s)\n", sym, want[sym], val
				bad++
			}
			if (!(sym in want)) order[++n] = sym
			want[sym] = val
		}
		next
	}
	FILENAME == ARGV[2] { if (parse($0)) final[sym] = val; next }
	{ if (parse($0)) basev[sym] = val }
	END {
		for (i = 1; i <= n; i++) {
			s = order[i]; w = want[s]
			got = (s in final) ? final[s] : "n"
			ok = (got == w) || (w == "\"\"" && got == "n")
			if (ok) {
				printf "ok    %s=%s\n", s, w
			} else {
				printf "WRONG %s: wanted %s, got %s\n", s, w, ((s in final) ? got : "(absent)")
				bad++
			}
		}
		if (havebase) {
			lostm = 0; losty = 0
			for (s in basev) {
				b = basev[s]
				if (b != "m" && b != "y") continue
				if (s in want) continue
				g = (s in final) ? final[s] : "n"
				if (g == "y" || g == "m") continue
				if (allow != "" && s ~ allow) continue
				if (b == "m") { printf "LOST  module %s (was m, now %s)\n", s, g; lostm++ }
				else { lostlist = lostlist " " s; losty++ }
			}
			if (losty) printf "note: %d built-in option(s) from the base config are now off:%s\n", losty, lostlist
			if (lostm) { printf "%d module(s) from the base config were dropped\n", lostm; bad++ }
		}
		if (bad) { printf "check-config: FAILED (%d problem(s))\n", bad; exit 1 }
		printf "check-config: all %d Portals settings are in place\n", n
	}
' "$fragment" "$final" ${base:+"$base"}

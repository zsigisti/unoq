#!/bin/sh
# Compare the kernel's OpenBSD-derived files ($OpenBSD$ tag) with upstream.
#   tools/upstream-diff.sh            summary: identical / patched / not upstream
#   tools/upstream-diff.sh FILE...    unified diff upstream -> ours for FILEs
# Upstream copies are cached in obj/upstream/<commit>/. The pinned commit is
# the one recorded in sys/UPSTREAM.md (UPSTREAM env overrides it).
set -eu
cd "$(dirname "$0")/.."
C=${UPSTREAM:-$(sed -n 's/^Commit: *\([0-9a-f]\{40\}\).*/\1/p' sys/UPSTREAM.md)}
D=obj/upstream/$C
URL=https://raw.githubusercontent.com/openbsd/src/$C

fetch() {
	[ -e "$D/$1" ] || [ -e "$D/$1.missing" ] && return 0
	mkdir -p "$D/$(dirname "$1")"
	curl -sf -o "$D/$1" "$URL/$1" || { rm -f "$D/$1"; : > "$D/$1.missing"; }
}

if [ $# -gt 0 ]; then
	for f; do
		fetch "$f"
		[ -e "$D/$f" ] || { echo "$f: not upstream" >&2; continue; }
		diff -u --label "upstream/$f" --label "$f" "$D/$f" "$f" || true
	done
	exit 0
fi

files=$(grep -rl '\$OpenBSD:' sys --include='*.[chS]' | sort)
for f in $files; do echo "$f"; done | xargs -P 16 -n 1 sh -c '
	D='"$D"'; URL='"$URL"'
	[ -e "$D/$0" ] || [ -e "$D/$0.missing" ] && exit 0
	mkdir -p "$D/$(dirname "$0")"
	curl -sf -o "$D/$0" "$URL/$0" || { rm -f "$D/$0"; : > "$D/$0.missing"; }'

same=0; patched=0; gone=0
for f in $files; do
	if [ ! -e "$D/$f" ]; then
		gone=$((gone + 1)); echo "not upstream  $f"
	elif cmp -s "$f" "$D/$f"; then
		same=$((same + 1))
	else
		patched=$((patched + 1))
		n=$(diff "$D/$f" "$f" | grep -c '^[<>]' || true)
		a=$(grep -m1 -o '\$OpenBSD:[^$]*' "$f" | awk '{print $3}')
		b=$(grep -m1 -o '\$OpenBSD:[^$]*' "$D/$f" | awk '{print $3}')
		[ "$a" = "$b" ] && r="" || r="  (ours $a, upstream $b)"
		printf 'patched %5d  %s%s\n' "$n" "$f" "$r"
	fi
done
echo "upstream $C: $same identical, $patched patched, $gone not upstream"

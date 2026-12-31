#!/bin/ksh
# Unpacks an update on the board without touching what the user changed.
# usage: unpack.sh BASE.TGZ
#
# A file is replaced only while it is as a release shipped it (by the hashes in
# /etc/unoq.manifest).  One the user edited or removed stays that way; if the
# release changed it too, its version goes next to it as FILE.new.  A symlink
# that exists stays, and so do the owner and mode of everything in /etc and of
# every directory.  Each of the user's files is printed as "keep PATH", each
# new version as "new PATH.new".
set -e
tgz=$1
W=/var/unoq-update
M=/etc/unoq.manifest
P=/var/db/unoq-update.manifest	# left behind by an update that was interrupted

[ -f $M ] || { echo "no $M: can't tell your files from the release's" >&2; exit 1; }
rm -rf $W
mkdir -p $W/new
(cd $W/new && tar -xzpf $tgz)
: >$W/add
: >$W/modes
[ -f $P ] || : >$P

known() { cut -c18- $M | grep -qxF "$1"; }
shipped() {
	h=$(hassh64 -f "$1" 2>/dev/null) || return 1
	grep -qxF "${h%% *} $1" $M $P
}
add() {
	printf '.%s\n' "$f" >>$W/add
	case $f in
	/etc/*) [ ! -e "$f" ] || [ -L "$f" ] ||
		printf '%s %s\n' "$(stat -f '%Lp %u:%g' "$f")" "$f" >>$W/modes ;;
	esac
}
keep() { echo "keep $f"; }

(cd $W/new && find .) >$W/all
while IFS= read -r p; do
	f=${p#.}
	n=$W/new$f
	case $f in ''|$M) continue ;; esac
	if [ -L "$n" ]; then
		if [ -L "$f" ]; then
			:
		elif [ -e "$f" ]; then
			if shipped "$f"; then add; else keep; fi
		elif known "$f"; then
			keep
		else
			add
		fi
	elif [ -d "$n" ]; then
		[ -e "$f" ] || [ -L "$f" ] || add
	elif [ ! -e "$f" ] && [ ! -L "$f" ]; then
		if known "$f"; then keep; else add; fi
	elif cmp -s "$n" "$f"; then
		:
	elif [ ! -L "$f" ] && shipped "$f"; then
		add
	else
		keep
		h=$(hassh64 -f "$n")
		if ! grep -qxF "${h%% *} $f" $M; then
			cp -p "$n" "$f.new"
			echo "new $f.new"
		fi
	fi
done <$W/all

cp $W/new$M $P
(cd $W/new && pax -rw -l -d -pe / <$W/add)
while read -r mode own f; do
	# chown is not part of the base system; whoever gave a file away has it
	[ "$own" = 0:0 ] || chown "$own" "$f"
	chmod "$mode" "$f"
done <$W/modes
cp $W/new$M $M
sync
rm -rf $W $P $tgz

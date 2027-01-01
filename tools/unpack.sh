#!/bin/ksh
# Unpacks an update on the board without touching what the user changed.
# usage: unpack.sh BASE.TGZ [ID]	ID: the release's "uname -v"
#        unpack.sh -u			undo it: put the old files back
#
# A file is replaced only while it is as a release shipped it (by the hashes in
# /etc/unoq.manifest).  One the user edited or removed stays that way; if the
# release changed it too, its version goes next to it as FILE.new.  A symlink
# that exists stays, and so do the owner and mode of everything in /etc and of
# every directory.  Each of the user's files is printed as "keep PATH", each
# new version as "new PATH.new".
#
# What is replaced is kept in /var/unoq-old until the new kernel has proved
# itself; the installer then removes that.
set -e
W=/var/unoq-update
O=/var/unoq-old		# tree/, made, manifest, manifest.new, id; "ready" when complete
M=/etc/unoq.manifest
P=/var/db/unoq-update.manifest	# left behind by an update that was interrupted

# as the release that is being undone shipped it (FILE.new: as FILE)
isnew() {
	h=$(hassh64 -f "$1" 2>/dev/null) || return 1
	grep -qxF -e "${h%% *} $1" -e "${h%% *} ${1%.new}" $O/manifest.new
}
undo() {
	# not ready: nothing had been replaced yet
	[ -f $O/ready ] || { rm -rf $W $P $O; return 0; }
	: >$O/back
	(cd $O/tree && find . ! -type d) >$O/all
	while IFS= read -r p; do
		f=${p#.}
		if [ -L "$f" ] || [ ! -e "$f" ] || isnew "$f"; then
			printf '%s\n' "$p" >>$O/back
		elif [ -L "$O/tree$f" ] || ! cmp -s "$O/tree$f" "$f"; then
			echo "keep $f"	# edited since
		fi
	done <$O/all
	(cd $O/tree && pax -rw -l -d -pe / <$O/back)
	# what the update added, a directory after what is in it
	sort -r $O/made >$O/made.r
	while IFS= read -r f; do
		if [ -L "$f" ]; then rm -f "$f"
		elif [ -d "$f" ]; then rmdir "$f" 2>/dev/null || :
		elif [ -e "$f" ]; then
			if isnew "$f"; then rm -f "$f"; else echo "keep $f"; fi
		fi
	done <$O/made.r
	cp $O/manifest $M
	sync
	rm -rf $W $P
	rm -f $O/ready
	rm -rf $O
	sync
}
if [ "$1" = -u ]; then undo; exit 0; fi

tgz=$1 id=$2
[ -f $M ] || { echo "no $M: can't tell your files from the release's" >&2; exit 1; }
rm -rf $W $O
mkdir -p $W/new $O/tree
(cd $W/new && tar -xzpf $tgz)
: >$W/add
: >$W/modes
: >$W/news
: >$W/save
: >$O/made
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
			printf '%s\n' "$f" >>$W/news
			echo "new $f.new"
		fi
	fi
done <$W/all

# the old files: hard links, which the new ones don't write through
save() {
	if [ -e "$1" ] || [ -L "$1" ]; then
		printf '.%s\n' "$1" >>$W/save
	else
		printf '%s\n' "$1" >>$O/made
	fi
}
while IFS= read -r p; do save "${p#.}"; done <$W/add
while IFS= read -r f; do save "$f.new"; done <$W/news
(cd / && pax -rw -l -d -pe $O/tree <$W/save)
cp $M $O/manifest
cp $W/new$M $O/manifest.new
echo "$id" >$O/id
sync
: >$O/ready
sync

cp $W/new$M $P
while IFS= read -r f; do
	rm -f "$f.new"		# never into the saved one
	cp -p "$W/new$f" "$f.new"
done <$W/news
(cd $W/new && pax -rw -l -d -pe / <$W/add)
while read -r mode own f; do
	# chown is not part of the base system; whoever gave a file away has it
	[ "$own" = 0:0 ] || chown "$own" "$f"
	chmod "$mode" "$f"
done <$W/modes
cp $W/new$M $M
sync
rm -rf $W $P $tgz

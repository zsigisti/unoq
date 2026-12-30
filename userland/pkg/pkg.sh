#!/bin/ksh
# pkg: programs from OpenBSD's package mirror.  unoq speaks OpenBSD's arm64
# syscall interface, so its prebuilt packages run here as they are.  The
# work is done by OpenBSD's own pkg_add(1) and friends; this puts them (and
# the shared libraries packages expect) on the board, and gives them short
# names.
REL=$(cat /usr/share/pkg/release)	# the release whose libc is ours
ARCH=arm64
DB=/var/db/pkg-setup
[ -s /etc/installurl ] ||
    echo https://cdn.openbsd.org/pub/OpenBSD 2>/dev/null > /etc/installurl
MIRROR=$(grep -v '^#' /etc/installurl 2>/dev/null | head -1)
MIRROR=${MIRROR:-https://cdn.openbsd.org/pub/OpenBSD}
PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin
export PATH

die() { echo "pkg: $*" >&2; exit 1; }
usage() {
	cat <<-U
	usage: pkg install NAME...   install packages and what they need
	       pkg remove NAME...    remove packages (and what needs them: -d)
	       pkg search WORD       names in the mirror that contain WORD
	       pkg list              what is installed
	       pkg info NAME         what a package is, installed or not
	       pkg files NAME        the files an installed package brought
	       pkg which FILE        the package a file belongs to
	       pkg upgrade           newer builds of what is installed
	       pkg clean             remove what only removed packages needed
	       pkg setup [comp]      OpenBSD's libraries and tools (done by the
	                             first install); comp: a C and C++ compiler
	Services: rcctl enable NAME, rcctl start NAME.
	U
	exit ${1:-1}
}
need_root() { [ "$(id -u)" = 0 ] || die "$cmd needs root"; }

# --- setup: files from OpenBSD's release sets ----------------------------
patterns() { grep '^\.' "$1"; }

# a directory for the downloads: /tmp is memory, so only while there is
# plenty of it
workdir() {
	set -- $(df -k /tmp | tail -1)
	d=/var/tmp
	[ "${4:-0}" -gt 1000000 ] && d=/tmp
	mkdir -p $d && WORK=$(umask 077; d=$d/pkg-setup.$$; mkdir $d && echo $d) ||
	    die "no directory for the downloads"
	trap 'rm -rf "$WORK"' EXIT
	trap 'exit 1' INT TERM HUP
}

space() {	# space MIB: is there room for it below /usr?
	need=$1
	set -- $(df -k /usr | tail -1)
	[ "${4:-0}" -ge $((need * 1024)) ] ||
	    die "needs $need MiB free on $6, there are $((${4:-0} / 1024))"
}

fetch_sums() {
	echo "pkg: OpenBSD $REL from $MIRROR"
	ftp -V -o $WORK/SHA256.sig $MIRROR/$REL/$ARCH/SHA256.sig ||
	    die "can't reach the mirror (/etc/installurl)"
}

fetch_set() {	# fetch_set NAME: download it and check OpenBSD's signature
	[ -f $WORK/$1.ok ] && return
	echo "pkg: getting $1"
	ftp $quiet -o $WORK/$1 $MIRROR/$REL/$ARCH/$1 || die "$1: download failed"
	(cd $WORK && signify -Cq -p /etc/signify/openbsd-$rel-base.pub \
	    -x SHA256.sig $1) || die "$1: BAD SIGNATURE, nothing installed"
	: > $WORK/$1.ok
}

# unpack SET LIST: what LIST names and is not there yet
unpack() {
	echo "pkg: unpacking $1"
	set -f; set -- "$1" "$2" $(patterns "$2"); set +f
	s=$1; shift 2
	# not to be interrupted: a file cut short would stay, because the next
	# setup replaces nothing (-k)
	(trap '' INT TERM HUP; cd / &&
	    pax -rvz -k -pe -s ',^.*_p\.a$,,' -f $WORK/$s "$@") 2>$WORK/log
	# pax's status also counts names that matched nothing and files that
	# were there already; what must not pass for success is a full disk
	if grep -q 'No space left' $WORK/log; then
		sed -n 's/^pax: Failed write to file \(.*\): No space left.*/\1/p' \
		    $WORK/log | while IFS= read -r f; do rm -f "/$f"; done
		die "the disk is full; make room, then run pkg setup again"
	fi
	# a name that matched nothing is only worth a word
	grep '^pax: ' $WORK/log |
	    grep -v -e 'Unable to link' -e 'not found' -e 'not matched' \
	    -e '^pax: [a-z]* vol' >&2
	return 0	# grep's own status means nothing
}

# accounts and groups OpenBSD's base has and ours lacks: packages give
# files to them (www, games, _pkgfetch)
accounts() {
	[ -f /var/sysmerge/etc.tgz ] || return 0
	(cd $WORK && tar xzf /var/sysmerge/etc.tgz)
	for f in ssl/openssl.cnf ssl/x509v3.cnf man.conf; do
		[ -f /etc/$f ] || [ ! -f $WORK/etc/$f ] || cp $WORK/etc/$f /etc/$f
	done
	umask 077
	while IFS= read -r l; do
		n=${l%%:*}
		case $n in ''|\#*|root) continue;; esac
		grep -q "^$n:" /etc/master.passwd || echo "$l" >> /etc/master.passwd
	done < $WORK/etc/master.passwd
	umask 022
	while IFS= read -r l; do
		n=${l%%:*}
		case $n in ''|\#*) continue;; esac
		grep -q "^$n:" /etc/group || echo "$l" >> /etc/group
	done < $WORK/etc/group
	pwd_mkdb -p /etc/master.passwd
}

# OpenBSD's directories that packages take for granted
dirs() {
	while read -r mode own dir; do
		[ -d $dir ] || install -d -m $mode -o ${own%:*} -g ${own#*:} $dir
	done <<-D
	755 root:wheel /etc/skel
	755 root:wheel /etc/ssl
	700 root:wheel /etc/ssl/private
	755 root:wheel /usr/local/bin
	755 root:wheel /usr/local/include
	755 root:wheel /usr/local/info
	755 root:wheel /usr/local/lib/pkgconfig
	755 root:wheel /usr/local/libdata/perl5/site_perl
	755 root:wheel /usr/local/libexec
	755 root:wheel /usr/local/man/man1
	755 root:wheel /usr/local/sbin
	755 root:wheel /usr/local/share/doc/pkg-readmes
	755 root:wheel /usr/local/share/examples
	755 root:wheel /usr/local/share/misc
	755 root:wheel /var/cache
	755 root:wheel /var/db/pkg
	775 root:games /var/games
	755 root:wheel /var/mail
	755 root:wheel /var/spool
	1775 root:dialer /var/spool/lock
	755 root:wheel /var/spool/output
	1777 root:wheel /var/tmp
	755 root:daemon /var/www
	1700 www:daemon /var/www/cache
	755 root:daemon /var/www/cgi-bin
	755 root:daemon /var/www/conf
	755 root:daemon /var/www/htdocs
	755 root:daemon /var/www/logs
	755 root:daemon /var/www/run
	D
}

setup_base() {
	[ -s $DB/base ] || space 250
	workdir; fetch_sums
	fetch_set base$rel.tgz & fetch_set xbase$rel.tgz & wait
	[ -f $WORK/base$rel.tgz.ok ] && [ -f $WORK/xbase$rel.tgz.ok ] || exit 1
	unpack base$rel.tgz /usr/share/pkg/base.list
	unpack xbase$rel.tgz /usr/share/pkg/xbase.list
	accounts
	dirs
	# pkg_add reads the release from kern.version; ours says unoq
	p=/usr/libdata/perl5/OpenBSD/Paths.pm
	grep -q unoq $p || {
		sed "s,^my (\$machine_arch.*osdirectory);,&	# unoq: fixed," $p |
		    sed "/^sub compute_osversion/,/^}/{
			s/^{/{ # unoq: the release its packages come from\\
	(\$osversion, \$osdirectory) = ('$REL', '$REL'); return;/
			}" > $WORK/Paths.pm && cat $WORK/Paths.pm > $p
	}
	/sbin/ldconfig /usr/local/lib /usr/X11R6/lib
	[ -x /usr/bin/perl ] && [ -x /usr/sbin/pkg_add ] && perl -e 1 ||
	    die "setup is not complete"
	mkdir -p $DB; echo $REL > $DB/base
	echo "pkg: ready"
}

setup_comp() {
	[ -s $DB/base ] || setup_base
	[ -s $DB/comp ] || space 700
	[ -n "$WORK" ] || { workdir; fetch_sums; }
	fetch_set base$rel.tgz & fetch_set comp$rel.tgz & wait
	[ -f $WORK/base$rel.tgz.ok ] && [ -f $WORK/comp$rel.tgz.ok ] || exit 1
	unpack comp$rel.tgz /usr/share/pkg/comp.list
	unpack base$rel.tgz /usr/share/pkg/cc.list
	mkdir -p $DB; echo $REL > $DB/comp
	echo "pkg: cc, c++, ld and the headers are ready"
}

ready() {
	[ "$(cat $DB/base 2>/dev/null)" = "$REL" ] && return
	need_root
	echo "pkg: first use: OpenBSD's libraries and package tools, once"
	setup_base
}

rel=$(echo $REL | tr -d .)
quiet=; [ -t 1 ] || quiet=-V
cmd=$1; [ $# -gt 0 ] && shift
case $cmd in
install|add)
	[ $# -gt 0 ] || usage
	need_root; ready
	# pkg_add's status is 0 even for a name that does not exist, or
	# that several packages have
	t=$(mktemp -d /tmp/pkg.XXXXXXXXXX) || exit 1
	trap 'rm -rf $t' EXIT
	exec 3>&1
	{ pkg_add "$@" 2>&1 >&3 3>&-; echo $? > $t/rc; } | tee $t/err >&2
	rc=$(cat $t/rc)
	/sbin/ldconfig -R
	grep -q '^Ambiguous: ' $t/err &&
	    echo "pkg: name one of them in full (pkg install NAME-VERSION)" >&2
	[ "$rc" = 0 ] && grep -qE "^(Can't find|Ambiguous:) " $t/err && exit 1
	[ "$rc" = 0 ] || echo "pkg: not everything is installed. What is, stays;" \
	    "the same command again continues." >&2
	exit $rc ;;
remove|delete)
	[ $# -gt 0 ] || usage
	need_root; ready; pkg_delete "$@" ;;
search)	[ $# = 1 ] || usage
	ready; pkg_info -Q "$1" ;;
list)	ready; pkg_info -A "$@" ;;
info)	[ $# -gt 0 ] || usage
	ready; pkg_info "$@" ;;
files)	[ $# = 1 ] || usage
	ready; pkg_info -L "$1" ;;
which)	[ $# = 1 ] || usage
	ready; pkg_info -E "$1" ;;
upgrade) need_root; ready; pkg_add -u "$@"; rc=$?; /sbin/ldconfig -R; exit $rc ;;
clean)	need_root; ready; pkg_delete -a ;;
setup)	need_root
	case $1 in
	'')	setup_base ;;
	comp)	setup_comp ;;
	*)	usage ;;
	esac ;;
help|-h|--help) usage 0 ;;
*)	usage ;;
esac

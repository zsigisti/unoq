#!/bin/sh
# Puts unoq on an Arduino UNO Q that is plugged into this PC, or updates it:
#
#   curl -fsSL https://raw.githubusercontent.com/zsigisti/unoq/main/install.sh | bash
#
# Options go behind "bash -s --", for example "| bash -s -- --check"; --help
# lists them.  The work is done by tools/install.py, fetched from the same place.
set -eu

# all of it in a function: a download that breaks off runs nothing
main() {
	say() { echo "unoq: $*" >&2; }

	[ "$(uname -s)" = Linux ] || { say "this installer needs a Linux PC"; exit 1; }
	command -v python3 >/dev/null || { say "please install python3 first"; exit 1; }
	python3 -c 'import sys; sys.exit(sys.version_info < (3, 8))' ||
	    { say "python3 is too old, 3.8 is needed"; exit 1; }

	# from a checkout: its own files
	here=$(dirname "$0")
	if [ "${0##*/}" = install.sh ] && [ -f "$here/tools/install.py" ]; then
		exec python3 "$here/tools/install.py" "$@"
	fi

	tmp=$(mktemp -d)
	trap 'rm -rf "$tmp"' EXIT
	trap 'exit 130' INT TERM
	# by commit: what GitHub serves for "main" can be 5 minutes old
	repo=zsigisti/unoq
	sha=$(curl -fsSL "https://github.com/$repo.git/info/refs?service=git-upload-pack" |
	    tr -d '\0' | sed -n 's/^.*\([0-9a-f]\{40\}\) refs\/heads\/main$/\1/p') || sha=
	raw=${UNOQ_RAW:-https://raw.githubusercontent.com/$repo/${sha:-main}}
	for f in install.py con.py unpack.sh; do
		curl -fsSL "$raw/tools/$f" -o "$tmp/$f" ||
		    { say "can't download $f"; exit 1; }
	done
	# stdin is this script; questions are for the terminal
	if (: </dev/tty) 2>/dev/null; then
		python3 "$tmp/install.py" "$@" </dev/tty
	else
		python3 "$tmp/install.py" "$@" </dev/null
	fi
}
main "$@"

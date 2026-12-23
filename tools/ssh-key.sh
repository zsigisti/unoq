#!/bin/sh
# Let a public key log in as root on the board, over the USB console.
# usage: tools/ssh-key.sh [KEY.pub ...]   (default ~/.ssh/id_ed25519.pub)
set -eu
cd "$(dirname "$0")/.."
[ $# -gt 0 ] || set -- "$HOME/.ssh/id_ed25519.pub"
t=$(mktemp); trap 'rm -f "$t"' EXIT
for k; do ssh-keygen -lf "$k" >/dev/null; cat "$k" >> "$t"; done
grep -q PRIVATE "$t" && { echo "that is a private key" >&2; exit 1; }
tools/con.py put "$t" /tmp/newkeys >/dev/null
tools/con.py sh 'umask 077; mkdir -p /root/.ssh; f=/root/.ssh/authorized_keys; touch $f
cat $f /tmp/newkeys | sort -u > $f.new && mv $f.new $f; rm /tmp/newkeys; wc -l $f
[ -f /var/run/sshd.pid ] || echo "sshd starts at the next boot"' 10

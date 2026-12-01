#!/bin/sh
set -eu

test "$(id -u)" -eq 0
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
key=/var/lib/codexlink/web-ssh-key
authorized=/etc/ssh/codexlink-web-authorized
dropin=/etc/systemd/system/codexlink-sshd.service.d
umask 077
if [ ! -f "$key" ]; then
    ssh-keygen -q -t ed25519 -N '' -C codexlink-web -f "$key"
fi
chmod 0600 "$key"
public=$(ssh-keygen -y -f "$key")
tmp=$(mktemp /etc/ssh/.codexlink-web-authorized.XXXXXX)
trap 'if [ -e "$tmp" ]; then unlink "$tmp"; fi' EXIT
printf 'restrict,pty,from="127.0.0.1" %s\n' "$public" > "$tmp"
chmod 0644 "$tmp"
mv -f "$tmp" "$authorized"
install -d -m 0755 "$dropin"
install -m 0644 "$here/codexlink-sshd-web.conf" "$dropin/90-web-key.conf"
systemctl daemon-reload
systemctl restart codexlink-sshd.service

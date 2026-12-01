#!/bin/sh
set -eu
cd "$(dirname "$0")"
printf 'Allow codexlink on this USB connection to use your SSH account? [y/N] '
read answer
case "$answer" in y|Y) ;; *) exit 1 ;; esac
if [ "$(id -u)" -eq 0 ]; then
    echo 'Run this script from the regular account you want to authorize.'
    exit 1
fi
if [ "$(uname -s)" = Darwin ]; then
    echo 'Enable Remote Login in System Settings > General > Sharing and allow this account.'
    printf 'Press Enter when Remote Login is on. '
    read unused
else
    if [ ! -x /usr/sbin/sshd ]; then
        if command -v apt-get >/dev/null 2>&1; then sudo apt-get install openssh-server
        elif command -v dnf >/dev/null 2>&1; then sudo dnf install openssh-server
        elif command -v pacman >/dev/null 2>&1; then sudo pacman -S --needed openssh
        elif command -v zypper >/dev/null 2>&1; then sudo zypper install openssh
        else
            echo 'Install your distribution’s OpenSSH server package, then run this script again.'
            exit 1
        fi
    fi
    sudo ssh-keygen -A
    sudo systemctl start ssh.service 2>/dev/null ||
        sudo systemctl start sshd.service 2>/dev/null ||
        sudo service ssh start
fi
fingerprint=$(ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub | awk '{ print $2 }')
public_key=$(sed -n '1p' PAIR.PUB)
ssh-keygen -lf PAIR.PUB >/dev/null
umask 077
mkdir -p "$HOME/.ssh"
chmod 700 "$HOME/.ssh"
keys="$HOME/.ssh/authorized_keys"
touch "$keys"
chmod 600 "$keys"
entry="from=\"192.168.74.1\",no-agent-forwarding,no-port-forwarding,no-X11-forwarding $public_key"
grep -qxF "$entry" "$keys" || printf '%s\n' "$entry" >>"$keys"
printf '\nCopy this entire line to codexlink to confirm pairing:\n%s %s\n' "$(id -un)" "$fingerprint"

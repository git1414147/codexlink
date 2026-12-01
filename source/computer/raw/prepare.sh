#!/bin/sh
set -eu
d=/run/codexlink-control
g=/sys/kernel/config/usb_gadget/g1/functions
install -d -m 0750 -o root -g codex "$d"
mkdir -p "$d/ffs" "$g/ffs.clraw" "$g/mass_storage.clmedia"
if ! mountpoint -q "$d/ffs"; then mount -t functionfs clraw "$d/ffs"; fi
if [ ! -e /sys/kernel/config/usb_gadget/g1/configs/c1.1/mass_storage.clmedia ]; then
    printf 1 >"$g/mass_storage.clmedia/lun.0/removable"
    printf 1 >"$g/mass_storage.clmedia/lun.0/ro"
fi


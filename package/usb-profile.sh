#!/bin/sh
set -eu
gadget=/sys/kernel/config/usb_gadget/g1
config=$gadget/configs/c1.1
state=/var/lib/codexlink/install-usb
attrs='idProduct bDeviceClass bDeviceSubClass bDeviceProtocol os_desc/use os_desc/qw_sign os_desc/b_vendor_code'

case "$1" in
prepare)
    test -L "$config/adb"
    test "$(readlink -f "$config/adb")" = "$gadget/functions/ffs.adb"
    if [ ! -f "$state/UDC" ]; then
        install -d -m 0700 "$state"
        for attr in $attrs; do
            key=$(printf '%s' "$attr" | tr / _)
            cat "$gadget/$attr" > "$state/$key"
        done
        if [ -L "$config/rndis.1" ]; then
            test "$(readlink -f "$config/rndis.1")" = "$gadget/functions/rndis.rndis.1"
            : > "$state/rndis"
        fi
        if [ -L "$gadget/os_desc/c1.1" ]; then : > "$state/os-desc-link"; fi
        cat "$gadget/UDC" > "$state/UDC"
    fi
    [ -L "$config/rndis.1" ] || exit 0
    test "$(readlink -f "$config/rndis.1")" = "$gadget/functions/rndis.rndis.1"
    udc=$(cat "$gadget/UDC")
    if [ -n "$udc" ]; then printf '\n' > "$gadget/UDC"; fi
    printf '0\n' > "$gadget/os_desc/use"
    unlink "$config/rndis.1"
    if [ -n "$udc" ]; then printf '%s\n' "$udc" > "$gadget/UDC"; fi
    ;;
restore)
    [ -f "$state/UDC" ] || exit 0
    test -L "$config/adb"
    if [ -n "$(cat "$gadget/UDC")" ]; then printf '\n' > "$gadget/UDC"; fi
    for name in ncm.codexlink ecm.codexlink rndis.codexlink mass_storage.codexlink mass_storage.clmedia ffs.clraw; do
        if [ -L "$config/$name" ]; then unlink "$config/$name"; fi
    done
    if mountpoint -q /run/codexlink-control/ffs; then umount /run/codexlink-control/ffs; fi
    for name in ncm.codexlink ecm.codexlink rndis.codexlink mass_storage.codexlink mass_storage.clmedia ffs.clraw; do
        if [ -d "$gadget/functions/$name" ]; then rmdir "$gadget/functions/$name"; fi
    done
    if [ -f "$state/rndis" ] && [ ! -L "$config/rndis.1" ]; then
        ln -s "$gadget/functions/rndis.rndis.1" "$config/rndis.1"
    fi
    if [ ! -f "$state/os-desc-link" ] && [ -L "$gadget/os_desc/c1.1" ]; then unlink "$gadget/os_desc/c1.1"; fi
    for attr in $attrs; do
        key=$(printf '%s' "$attr" | tr / _)
        cat "$state/$key" > "$gadget/$attr"
    done
    udc=$(cat "$state/UDC")
    if [ -n "$udc" ]; then printf '%s\n' "$udc" > "$gadget/UDC"; fi
    ;;
*) exit 2 ;;
esac

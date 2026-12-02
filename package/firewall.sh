#!/bin/sh
set -eu
state=/run/codexlink-usb-net/ip-forward
ipt() { /usr/sbin/iptables -w 3 "$@"; }
rule() {
    table=$1 verb=$2 chain=$3
    shift 3
    if ipt -t "$table" -C "$chain" "$@" >/dev/null 2>&1; then
        if [ "$verb" = stop ]; then ipt -t "$table" -D "$chain" "$@"; fi
    elif [ "$verb" = start ]; then
        ipt -t "$table" -I "$chain" "$@"
    fi
}
case "$1" in
start) cat /proc/sys/net/ipv4/ip_forward > "$state" ;;
stop) ;;
*) exit 2 ;;
esac
rule nat "$1" POSTROUTING -s 192.168.74.0/24 -o wlan0 -m comment --comment codexlink-usb -j MASQUERADE
rule filter "$1" FORWARD -s 192.168.74.0/24 -i cxusb0 -o wlan0 -m conntrack --ctstate NEW,RELATED,ESTABLISHED -m comment --comment codexlink-usb -j ACCEPT
rule filter "$1" FORWARD -d 192.168.74.0/24 -i wlan0 -o cxusb0 -m conntrack --ctstate RELATED,ESTABLISHED -m comment --comment codexlink-usb -j ACCEPT
if [ "$1" = start ]; then
    printf '1\n' > /proc/sys/net/ipv4/ip_forward
elif [ -f "$state" ] && [ "$(cat /proc/sys/net/ipv4/ip_forward)" = 1 ]; then
    cat "$state" > /proc/sys/net/ipv4/ip_forward
fi

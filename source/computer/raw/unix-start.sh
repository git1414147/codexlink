#!/bin/sh
set -eu
cd "$(dirname "$0")"
case "$(uname -m)" in x86_64|amd64) arch=X64;; arm64|aarch64) arch=ARM64;; *) echo "不支持此处理器"; exit 1;; esac
tmp=$(mktemp -d "${TMPDIR:-/tmp}/codexlink.XXXXXXXX")
trap 'rm -f "$tmp/client" "$tmp/PAIR.CFG"; rmdir "$tmp"' EXIT
gzip -dc "$arch.GZ" > "$tmp/client"
chmod 700 "$tmp/client"
cp PAIR.CFG "$tmp/"
cd "$tmp"
./client


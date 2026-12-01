#!/bin/sh
set -eu
root=${CODEXLINK_BUILD_SDK:-/usr/local/lib/codexlink-c-build}
l="$root/sdk/usr/lib/aarch64-linux-gnu"
inc="$root/sdk/usr/include"
compiler="$root/sdk/usr/bin/tcc"
sed 's/data_len > (uint64_t)0x7FFF0000ul/data_len > (uint64_t)262144/' "$root/civet/src/civetweb.c" > .civetweb-site.c
cat listener.inc >> .civetweb-site.c
trap 'rm -f .civetweb-site.c' EXIT
"$compiler" -nostdlib -B"$l/tcc" -I"$inc" -I"$inc/aarch64-linux-gnu" -I"$root/civet/include" -Iinclude \
  -I"$root/civet/src" -D_GNU_SOURCE -DUSE_WEBSOCKET -DOPENSSL_API_1_1 -DNO_ATOMICS -DNO_FILES -DNO_CGI -DUSE_IPV6 \
  '-DSSL_LIB="libssl.so.1.1"' '-DCRYPTO_LIB="libcrypto.so.1.1"' -L"$l" -o codexlink-c \
  "$l/crt1.o" "$l/crti.o" server.c auth.c files.c device.c usb.c sockets.c qq_bots.c qq_wire.c qq_codex.c proxy_domains.c .civetweb-site.c compat.c \
  "$l/tcc/libtcc1.a" "$l/libc_nonshared.a" /usr/lib/aarch64-linux-gnu/libjson-c.so.5 \
  /lib/aarch64-linux-gnu/libutil.so.1 /lib/aarch64-linux-gnu/libcurl-gnutls.so.4 -lpthread -ldl -lc "$l/crtn.o"

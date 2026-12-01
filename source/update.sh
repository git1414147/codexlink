#!/bin/sh
set -eu

target=/usr/local/lib/codexlink-c/codexlink-c
source=${1:-./codexlink-c}
test -f "$source"
test -x "$target"
test "$(id -u)" -eq 0
test "$source" != "$target"
backup=$(mktemp /usr/local/lib/codexlink-c/.rollback.XXXXXX)
candidate=$(mktemp /usr/local/lib/codexlink-c/.update.XXXXXX)
trap 'rm -f "$backup" "$candidate"' EXIT
cp -p "$target" "$backup"
install -m 0755 "$source" "$candidate"
mv -f "$candidate" "$target"

healthy() {
    systemctl is-active --quiet codexlink.service &&
        python3 - <<'PY'
import http.client
import ssl
client = http.client.HTTPSConnection("127.0.0.1", timeout=2, context=ssl._create_unverified_context())
client.request("GET", "/")
response = client.getresponse()
assert response.status == 401 and b'id="login"' in response.read(), response.status
client.request("GET", "/api/status")
response = client.getresponse()
assert response.status == 401 and response.getheader("WWW-Authenticate"), response.status
PY
}

if systemctl restart codexlink.service; then
    for n in 1 2 3 4 5; do
        if healthy; then
            exit 0
        fi
        sleep 1
    done
fi
mv -f "$backup" "$target"
systemctl restart codexlink.service
echo '新程序未通过启动检查，已恢复上一版。' >&2
exit 1

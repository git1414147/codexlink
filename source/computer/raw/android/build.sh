#!/bin/sh
set -eu
: "${ANDROID_JAR:?Set ANDROID_JAR to the Android 34 platform jar}"
: "${R8_JAR:?Set R8_JAR to the Android D8/R8 jar}"
: "${APK_KEYSTORE:?Set APK_KEYSTORE to the persistent Codex Link signing key}"
src=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/classes" "$work/dex"
"${AAPT:-aapt}" package -f -M "$src/AndroidManifest.xml" -S "$src/res" -I "$ANDROID_JAR" -F "$work/app.apk"
find "$src/src" -name '*.java' > "$work/sources"
"${JAVAC:-javac}" --release 8 -classpath "$ANDROID_JAR" -d "$work/classes" @"$work/sources"
"${JAR:-jar}" cf "$work/classes.jar" -C "$work/classes" .
"${JAVA:-java}" -Xmx128m -cp "$R8_JAR" com.android.tools.r8.D8 --lib "$ANDROID_JAR" --min-api 30 \
    --output "$work/dex" "$work/classes.jar"
python3 - "$work" <<'PY'
import sys
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED

work = Path(sys.argv[1])
with ZipFile(work / "app.apk", "a", ZIP_DEFLATED) as apk:
    apk.write(work / "dex/classes.dex", "classes.dex")
PY
"${APKSIGNER:-apksigner}" sign --ks "$APK_KEYSTORE" --ks-key-alias codexlink \
    --ks-pass "${APK_KEYSTORE_PASSWORD_SOURCE:-stdin}" \
    --out "${1:-$src/../SETUP.APK}" "$work/app.apk"
"${APKSIGNER:-apksigner}" verify "${1:-$src/../SETUP.APK}"

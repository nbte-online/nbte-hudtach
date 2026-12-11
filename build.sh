#!/usr/bin/env bash
# Build HUD Tach: the QNX daemon (hudtach-qnx), the HMI screen plugin (libHudTach.so -> HudTach) once
# src/hudtach_app.cpp exists, and stage the plugin folder with hudsend (sdk/native/hudsend) for the installer.
# Host builds for tests: build/hudtach-host, build/test_core.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build
SRC=(src/hudtach.c src/ht_core.c vendor/rcbridge/src/hsfz.c)
HOSTCC=(cc -std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I vendor/nbte/c -I vendor/rcbridge/src -I src)
"${HOSTCC[@]}" "${SRC[@]}" -o build/hudtach-host
"${HOSTCC[@]}" tests/test_core.c src/ht_core.c -o build/test_core
echo "built build/hudtach-host, build/test_core (host test builds)"
[[ ${1:-} == --host-only ]] && exit 0
source vendor/nbte/c/qnx-build.sh
QNX_CFLAGS+=(-I vendor/rcbridge/src)
qnx_exe build/hudtach-qnx "${SRC[@]}"
vendor/hudsend/build.sh > /dev/null
OUT=${1:-../../packages/HudTach}
if [[ -f src/hudtach_app.cpp ]]; then
    qnx_plugin build/HudTach libHudTach.so src/hudtach_app.cpp src/ht_core.c
    mkdir -p "$OUT"
    cp build/HudTach build/hudtach-qnx vendor/hudsend/build/hudsend res/HudTach.xml res/HudTach.manifest res/nbtapp.ini "$OUT/"
    sed -n 's/^#define HT_APP_VERSION "\(.*\)"/\1/p' src/hudtach_app.cpp > "$OUT/version.txt"
    chmod 755 "$OUT/HudTach" "$OUT/hudtach-qnx" "$OUT/hudsend"
    echo "staged in $OUT"
fi

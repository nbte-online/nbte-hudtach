#!/usr/bin/env bash
# Build RCBridge: the QNX server (rcbridge-qnx), and - once src/rcbridge_app.cpp exists - the HMI status plugin,
# then stage the plugin folder. Host build for tests: build/rcbridge-host.
set -euo pipefail
cd "$(dirname "$0")"
source vendor/nbte/c/qnx-build.sh
mkdir -p build
qnx_exe build/rcbridge-qnx src/rcbridge.c src/elm.c src/hsfz.c
cc -std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I vendor/nbte/c -I src \
   src/rcbridge.c src/elm.c src/hsfz.c -o build/rcbridge-host
echo "built build/rcbridge-host (host test build)"
OUT=${1:-../../packages/RCBridge}
if [[ -f src/rcbridge_app.cpp ]]; then
    qnx_plugin build/RCBridge libRCBridge.so src/rcbridge_app.cpp
    mkdir -p "$OUT"
    cp build/RCBridge build/rcbridge-qnx res/RCBridge.xml res/RCBridge.manifest res/nbtapp.ini "$OUT/"
    sed -n 's/^#define RCB_APP_VERSION "\(.*\)"/\1/p' src/rcbridge_app.cpp > "$OUT/version.txt"
    chmod 755 "$OUT/RCBridge" "$OUT/rcbridge-qnx"
    echo "staged in $OUT"
fi

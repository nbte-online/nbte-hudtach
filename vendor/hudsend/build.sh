#!/usr/bin/env bash
# Build HudSend: the QNX command line tool (build/hudsend) and the host test (build/test_hudsend, run here).
set -euo pipefail
cd "$(dirname "$0")"
# the nbte SDK: two levels up inside the SDK, a sibling vendor/nbte where an app ships hudsend in its vendor/
for NBTE in ../../nbte ../nbte; do [ -f "$NBTE/c/qnx-build.sh" ] && break; done
[ -f "$NBTE/c/qnx-build.sh" ] || { echo "hudsend: nbte SDK not found (../../nbte or ../nbte)" >&2; exit 2; }
source "$NBTE/c/qnx-build.sh"
mkdir -p build
cc -std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I "$NBTE/c" -I src \
   src/hudsend.c tests/test_hudsend.c -o build/test_hudsend
build/test_hudsend
# libsys_dsi_servicebroker calls socket() without listing libsocket: the process has to load it.
QNX_LINK_SOCKET=1 qnx_exe build/hudsend src/hudsend.c src/main.c

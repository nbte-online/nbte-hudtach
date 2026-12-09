#!/usr/bin/env bash
# Build HudSend: the QNX command line tool (build/hudsend) and the host test (build/test_hudsend, run here).
set -euo pipefail
cd "$(dirname "$0")"
source vendor/nbte/c/qnx-build.sh
mkdir -p build
cc -std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I vendor/nbte/c -I src \
   src/hudsend.c tests/test_hudsend.c -o build/test_hudsend
build/test_hudsend
# libsys_dsi_servicebroker calls socket() without listing libsocket: the process has to load it.
QNX_LINK_SOCKET=1 qnx_exe build/hudsend src/hudsend.c src/main.c

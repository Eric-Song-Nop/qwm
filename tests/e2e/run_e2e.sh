#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "${ROOT_DIR}"

make clean && make all
XCB_CFLAGS="$(pkg-config --cflags xcb xcb-icccm xcb-keysyms)"
XCB_LIBS="$(pkg-config --libs xcb xcb-icccm xcb-keysyms)"
gcc -std=c17 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror ${XCB_CFLAGS} \
    tests/e2e/apps/test_x11_app.c -o build/test_x11_app ${XCB_LIBS}
gcc -std=c17 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    tests/e2e/apps/stateful_snap_app.c -o build/stateful_snap_app

python3 tests/e2e/run_e2e.py

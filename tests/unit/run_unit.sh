#!/usr/bin/env bash
# Compiles and runs qwm core unit tests under ASan + UBSan.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT_DIR="${ROOT_DIR}/build/unit"
mkdir -p "${OUT_DIR}"

BIN="${OUT_DIR}/test_core"
COMMON_FLAGS=(
    -std=c17
    -Wall -Wextra -Werror
    -O1 -g
    -fsanitize=address,undefined
    -I "${ROOT_DIR}/include"
    -I "${ROOT_DIR}/src"
)

# Compile test_core.c with strict -Wall -Wextra -Werror
gcc "${COMMON_FLAGS[@]}" -c "${ROOT_DIR}/tests/unit/test_core.c" -o "${OUT_DIR}/test_core.o"

# Compile core sources (frame_h in qwm_redact_fill_rect_u32 is used by ACSL contracts)
CORE_OBJS=()
for src in \
    "${ROOT_DIR}/src/core/qwm_proto.c" \
    "${ROOT_DIR}/src/core/qwm_geom.c" \
    "${ROOT_DIR}/src/core/qwm_redact.c" \
    "${ROOT_DIR}/src/core/qwm_state.c"; do
    obj="${OUT_DIR}/$(basename "${src}" .c).o"
    gcc "${COMMON_FLAGS[@]}" -Wno-unused-parameter -c "${src}" -o "${obj}"
    CORE_OBJS+=("${obj}")
done

gcc -fsanitize=address,undefined "${OUT_DIR}/test_core.o" "${CORE_OBJS[@]}" -o "${BIN}"

"${BIN}"

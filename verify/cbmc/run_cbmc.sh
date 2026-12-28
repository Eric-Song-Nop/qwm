#!/usr/bin/env bash
# CBMC Bounded Model Checking runner for qwm verified core state machines.
# Runs all 4 CBMC harnesses directly against production src/core/*.c.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT_DIR="${ROOT_DIR}/build/cbmc"
mkdir -p "${OUT_DIR}"

CBMC_FLAGS=(
    --bounds-check
    --pointer-check
    --signed-overflow-check
    --unsigned-overflow-check
    --unwinding-assertions
    -DQWM_MAX_HANDLES=4u
    -DQWM_MAX_INPUT_SLOTS=4u
    -DQWM_MAX_MASKS=4u
    -DQWM_MAX_SECRETS=4u
    -DQWM_MAX_SECRET_LEN=4u
    -I "${ROOT_DIR}/include"
    -I "${ROOT_DIR}/src"
)

run_harness() {
    local name="$1"
    local unwind="$2"
    shift 2
    local log="${OUT_DIR}/${name}.log"

    echo "=== [CBMC] ${name} (unwind=${unwind}) ==="
    {
        echo "# CBMC Harness: ${name}"
        echo "# Unwind bound: ${unwind}"
        echo "# Sources: $*"
        echo "# Flags: ${CBMC_FLAGS[*]}"
        echo ""
    } > "${log}"

    if ! cbmc "${CBMC_FLAGS[@]}" --unwind "${unwind}" "$@" >> "${log}" 2>&1; then
        echo "FAIL: CBMC violation in ${name}! See ${log}" >&2
        grep -E 'VERIFICATION FAILED|Violated property|FAILURE' "${log}" | head -n 20 >&2 || true
        exit 1
    fi

    if ! grep -q "VERIFICATION SUCCESSFUL" "${log}"; then
        echo "FAIL: CBMC did not report VERIFICATION SUCCESSFUL for ${name}!" >&2
        exit 1
    fi

    local summary
    summary="$(grep -E '^\*\* [0-9]+ of [0-9]+ failed' "${log}" | tail -n 1 || true)"
    if [[ -z "${summary}" ]]; then
        echo "FAIL: Could not extract assertion count summary for ${name}!" >&2
        exit 1
    fi

    local failed_cnt total_cnt
    failed_cnt="$(echo "${summary}" | sed -E 's/^\*\* ([0-9]+) of ([0-9]+) failed.*/\1/')"
    total_cnt="$(echo "${summary}" | sed -E 's/^\*\* ([0-9]+) of ([0-9]+) failed.*/\2/')"
    if [[ "${failed_cnt}" -ne 0 || "${total_cnt}" -le 0 ]]; then
        echo "FAIL: Unexpected assertion counts for ${name}: ${summary}" >&2
        exit 1
    fi

    {
        echo ""
        echo "# SUMMARY: harness=${name} unwind=${unwind} failed=${failed_cnt} total_assertions=${total_cnt} result=PASS"
    } >> "${log}"

    echo "PASS: ${name} — unwind=${unwind}, ${failed_cnt}/${total_cnt} failed (${total_cnt} assertions proved)"
}

echo "CBMC version: $(cbmc --version)"

run_harness "cbmc_handles" 7 \
    "${ROOT_DIR}/verify/cbmc/cbmc_handles.c" \
    "${ROOT_DIR}/src/core/qwm_state.c"

run_harness "cbmc_input_router" 7 \
    "${ROOT_DIR}/verify/cbmc/cbmc_input_router.c" \
    "${ROOT_DIR}/src/core/qwm_state.c"

run_harness "cbmc_settle" 7 \
    "${ROOT_DIR}/verify/cbmc/cbmc_settle.c" \
    "${ROOT_DIR}/src/core/qwm_state.c"

run_harness "cbmc_redact" 6 \
    "${ROOT_DIR}/verify/cbmc/cbmc_redact.c" \
    "${ROOT_DIR}/src/core/qwm_redact.c" \
    "${ROOT_DIR}/src/core/qwm_geom.c"

echo ""
echo "=== ALL 4 CBMC HARNESSES VERIFIED SUCCESSFULLY ==="

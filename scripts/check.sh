#!/usr/bin/env bash
# Unified one-click & granular verification runner for qwm.
# Automatically uses qwm-verify:bookworm Docker container if formal tools are not on host.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${QWM_VERIFY_IMAGE:-qwm-verify:bookworm}"
CMD="${1:-all}"

in_container() {
    command -v frama-c >/dev/null 2>&1 && command -v cbmc >/dev/null 2>&1 && command -v clang >/dev/null 2>&1
}

run_in_verify_env() {
    if in_container; then
        export HOME="${HOME:-/tmp}"
        if [[ ! -f "${HOME}/.why3.conf" ]]; then why3 config detect >/dev/null 2>&1 || true; fi
        bash -c "$1"
    else
        docker run --rm -u "$(id -u):$(id -g)" \
            -e HOME=/tmp \
            -v "${ROOT_DIR}:/workspace" -w /workspace \
            "${IMAGE}" bash -c "if [ ! -f /tmp/.why3.conf ]; then why3 config detect >/dev/null 2>&1; fi; $1"
    fi
}

case "${CMD}" in
    phase0)
        run_in_verify_env "bash verify/phase0/run_phase0.sh"
        ;;
    static)
        run_in_verify_env "make static-check"
        ;;
    unit)
        run_in_verify_env "make test-unit"
        ;;
    framac)
        run_in_verify_env "bash verify/framac/run_framac.sh"
        ;;
    cbmc)
        run_in_verify_env "bash verify/cbmc/run_cbmc.sh"
        ;;
    fuzz)
        run_in_verify_env "bash fuzz/run_fuzz.sh"
        ;;
    e2e)
        if in_container; then
            bash tests/e2e/run_e2e.sh
        else
            docker run --rm --privileged \
                -v "${ROOT_DIR}:/workspace" -w /workspace \
                "${IMAGE}" bash tests/e2e/run_e2e.sh
        fi
        ;;
    all)
        run_in_verify_env "bash verify/phase0/run_phase0.sh"
        if [[ -f "${ROOT_DIR}/verify/framac/run_framac.sh" ]]; then
            run_in_verify_env "bash verify/framac/run_framac.sh"
        fi
        if [[ -f "${ROOT_DIR}/verify/cbmc/run_cbmc.sh" ]]; then
            run_in_verify_env "bash verify/cbmc/run_cbmc.sh"
        fi
        if [[ -d "${ROOT_DIR}/src/core" ]]; then
            run_in_verify_env "make static-check && make test-unit"
        fi
        if [[ -f "${ROOT_DIR}/fuzz/run_fuzz.sh" ]]; then
            run_in_verify_env "bash fuzz/run_fuzz.sh"
        fi
        if [[ -f "${ROOT_DIR}/tests/e2e/run_e2e.sh" ]]; then
            run_in_verify_env "bash tests/e2e/run_e2e.sh"
        fi
        ;;
    *)
        echo "Usage: $0 {phase0|static|unit|framac|cbmc|fuzz|e2e|all}" >&2
        exit 2
        ;;
esac

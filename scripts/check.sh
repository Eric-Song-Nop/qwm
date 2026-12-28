#!/usr/bin/env bash
# Unified one-click & granular verification runner for qwm.
# - Runs each stage directly on host when that stage's own dependencies exist;
#   otherwise falls back to unprivileged Docker (qwm-verify:bookworm).
# - Never silently skips missing entrypoints, core sources, or tools.
# - Never auto-escalates container privileges (e.g., no --privileged).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${QWM_VERIFY_IMAGE:-qwm-verify:bookworm}"
CC_BIN="${CC:-gcc}"
STAGE_TIMEOUT_DEFAULT="${QWM_STAGE_TIMEOUT:-0}"

ALL_STAGES=(phase0 framac cbmc static unit fuzz e2e)

usage() {
    echo "Usage: $0 [phase0|framac|cbmc|static|unit|fuzz|e2e|all]" >&2
}

if [[ $# -eq 0 ]]; then
    CMD="all"
elif [[ $# -eq 1 ]]; then
    CMD="$1"
else
    usage
    exit 2
fi

if [[ -z "${CMD}" ]]; then
    usage
    exit 2
fi

if ! [[ "${STAGE_TIMEOUT_DEFAULT}" =~ ^[0-9]+$ ]]; then
    echo "[check] FAIL: invalid QWM_STAGE_TIMEOUT='${STAGE_TIMEOUT_DEFAULT}' (must be non-negative integer seconds)" >&2
    exit 2
fi

stage_needs_core_srcs() {
    case "$1" in
        phase0) return 1 ;;
        framac|cbmc|static|unit|fuzz|e2e) return 0 ;;
        *) return 1 ;;
    esac
}

stage_needs_why3() {
    case "$1" in
        phase0|framac) return 0 ;;
        *) return 1 ;;
    esac
}

stage_required_files() {
    case "$1" in
        phase0) echo "verify/phase0/run_phase0.sh" ;;
        framac) echo "verify/framac/run_framac.sh verify/framac/eva_core_harness.c" ;;
        cbmc)   echo "verify/cbmc/run_cbmc.sh" ;;
        static) echo "Makefile" ;;
        unit)   echo "Makefile tests/unit/run_unit.sh" ;;
        fuzz)   echo "fuzz/run_fuzz.sh" ;;
        e2e)    echo "Makefile tests/e2e/run_e2e.sh tests/e2e/run_e2e.py" ;;
        *)      return 1 ;;
    esac
}

stage_required_tools() {
    case "$1" in
        phase0) echo "bash frama-c why3 z3 cvc4 cbmc ${CC_BIN} clang cppcheck" ;;
        framac) echo "bash frama-c why3 z3 cvc4" ;;
        cbmc)   echo "bash cbmc" ;;
        static) echo "make ${CC_BIN} cppcheck" ;;
        unit)   echo "make bash ${CC_BIN}" ;;
        fuzz)   echo "bash clang" ;;
        e2e)    echo "bash make ${CC_BIN} pkg-config python3 Xvfb xdotool" ;;
        *)      return 1 ;;
    esac
}

stage_command() {
    case "$1" in
        phase0) echo "bash verify/phase0/run_phase0.sh" ;;
        framac) echo "bash verify/framac/run_framac.sh" ;;
        cbmc)   echo "bash verify/cbmc/run_cbmc.sh" ;;
        static) echo "make static-check" ;;
        unit)   echo "make test-unit" ;;
        fuzz)   echo "bash fuzz/run_fuzz.sh" ;;
        e2e)    echo "bash tests/e2e/run_e2e.sh" ;;
        *)      return 1 ;;
    esac
}

stage_timeout_seconds() {
    local stage="$1"
    local upper_stage="${stage^^}"
    local var_name="QWM_STAGE_TIMEOUT_${upper_stage}"
    local val="${!var_name:-${STAGE_TIMEOUT_DEFAULT}}"
    if ! [[ "${val}" =~ ^[0-9]+$ ]]; then
        echo "[check:${stage}] FAIL: invalid timeout '${val}' (must be non-negative integer seconds)" >&2
        return 2
    fi
    echo "${val}"
}

check_stage_inputs() {
    local stage="$1"
    local rel_files
    rel_files="$(stage_required_files "${stage}")"
    local missing_files=()
    local f
    for f in ${rel_files}; do
        if [[ ! -f "${ROOT_DIR}/${f}" ]]; then
            missing_files+=("${f}")
        fi
    done
    if [[ ${#missing_files[@]} -gt 0 ]]; then
        echo "[check:${stage}] FAIL: missing required entrypoint file(s): ${missing_files[*]}" >&2
        return 1
    fi

    if stage_needs_core_srcs "${stage}"; then
        if [[ ! -d "${ROOT_DIR}/src/core" ]]; then
            echo "[check:${stage}] FAIL: missing required core source directory: src/core" >&2
            return 1
        fi
        local core_c_files=()
        shopt -s nullglob
        core_c_files=("${ROOT_DIR}/src/core"/*.c)
        shopt -u nullglob
        if [[ ${#core_c_files[@]} -eq 0 ]]; then
            echo "[check:${stage}] FAIL: missing required core sources: no .c files in src/core/" >&2
            return 1
        fi
    fi

    return 0
}

find_timeout_bin() {
    if command -v timeout >/dev/null 2>&1; then
        command -v timeout
        return 0
    fi
    if [[ -x /usr/bin/timeout ]]; then
        echo "/usr/bin/timeout"
        return 0
    fi
    return 1
}

exec_with_optional_timeout() {
    local stage="$1"
    local timeout_s="$2"
    shift 2

    if [[ "${timeout_s}" -gt 0 ]]; then
        local timeout_bin=""
        if ! timeout_bin="$(find_timeout_bin)"; then
            echo "[check:${stage}] FAIL: timeout=${timeout_s}s configured but 'timeout' utility is not available" >&2
            return 1
        fi
        "${timeout_bin}" --kill-after=5 "${timeout_s}" "$@"
        return $?
    fi

    "$@"
}

run_stage() {
    local stage="$1"
    local req_tools cmd timeout_s
    req_tools="$(stage_required_tools "${stage}")"
    cmd="$(stage_command "${stage}")"
    timeout_s="$(stage_timeout_seconds "${stage}")" || return $?

    echo "=== [check:${stage}] Starting ==="
    if ! check_stage_inputs "${stage}"; then
        return 1
    fi

    local missing_host_tools=()
    local t
    for t in ${req_tools}; do
        if ! command -v "${t}" >/dev/null 2>&1; then
            missing_host_tools+=("${t}")
        fi
    done

    local rc=0
    if [[ ${#missing_host_tools[@]} -eq 0 && "${QWM_FORCE_DOCKER:-0}" != "1" ]]; then
        local host_script="set -euo pipefail; cd \"\${QWM_ROOT_DIR}\""
        if stage_needs_why3 "${stage}"; then
            host_script="${host_script}; export HOME=\"\${HOME:-/tmp}\"; if [ ! -f \"\${HOME}/.why3.conf\" ]; then why3 config detect >/dev/null 2>&1 || { echo \"[check:${stage}] FAIL: why3 config detect failed on host\" >&2; exit 1; }; fi"
        fi
        host_script="${host_script}; ${cmd}"

        if QWM_ROOT_DIR="${ROOT_DIR}" exec_with_optional_timeout "${stage}" "${timeout_s}" "${BASH:-bash}" -c "${host_script}"; then
            rc=0
        else
            rc=$?
        fi
    else
        if ! command -v docker >/dev/null 2>&1; then
            if [[ ${#missing_host_tools[@]} -gt 0 ]]; then
                echo "[check:${stage}] FAIL: missing required host tool(s): ${missing_host_tools[*]}; docker fallback unavailable (docker not found)" >&2
            else
                echo "[check:${stage}] FAIL: QWM_FORCE_DOCKER=1 requested but docker not found" >&2
            fi
            return 1
        fi

        local container_tool_check=""
        for t in ${req_tools}; do
            container_tool_check="${container_tool_check} command -v ${t} >/dev/null 2>&1 || { echo \"[check:${stage}] FAIL: missing required tool '${t}' in container image '${IMAGE}'\" >&2; exit 127; };"
        done

        local container_script="set -euo pipefail;${container_tool_check}"
        if stage_needs_why3 "${stage}"; then
            container_script="${container_script} if [ ! -f /tmp/.why3.conf ]; then why3 config detect >/dev/null 2>&1 || { echo \"[check:${stage}] FAIL: why3 config detect failed in container image '${IMAGE}'\" >&2; exit 1; }; fi;"
        fi
        container_script="${container_script} ${cmd}"

        local docker_args=(
            run --rm
            -u "$(id -u):$(id -g)"
            -e HOME=/tmp
            -v "${ROOT_DIR}:/workspace"
            -w /workspace
        )
        if [[ -n "${CC:-}" ]]; then
            docker_args+=(-e "CC=${CC}")
        fi
        if [[ -n "${QWM_FUZZ_RUNS:-}" ]]; then
            docker_args+=(-e "QWM_FUZZ_RUNS=${QWM_FUZZ_RUNS}")
        fi
        if [[ -n "${QWM_FUZZ_MAX_TIME:-}" ]]; then
            docker_args+=(-e "QWM_FUZZ_MAX_TIME=${QWM_FUZZ_MAX_TIME}")
        fi
        if [[ -n "${QWM_FUZZ_SEED:-}" ]]; then
            docker_args+=(-e "QWM_FUZZ_SEED=${QWM_FUZZ_SEED}")
        fi
        docker_args+=("${IMAGE}" bash -c "${container_script}")

        if exec_with_optional_timeout "${stage}" "${timeout_s}" docker "${docker_args[@]}"; then
            rc=0
        else
            rc=$?
        fi
    fi

    if [[ "${rc}" -eq 124 || ( "${timeout_s}" -gt 0 && "${rc}" -eq 137 ) ]]; then
        if [[ "${timeout_s}" -gt 0 ]]; then
            echo "[check:${stage}] FAIL: stage '${stage}' timed out after ${timeout_s}s (exit ${rc})" >&2
        else
            echo "[check:${stage}] FAIL: stage '${stage}' timed out (exit ${rc})" >&2
        fi
        return 124
    fi
    if [[ "${rc}" -ne 0 ]]; then
        echo "[check:${stage}] FAIL: stage '${stage}' failed (exit ${rc})" >&2
        return "${rc}"
    fi

    echo "=== [check:${stage}] PASS ==="
    return 0
}

case "${CMD}" in
    phase0|framac|cbmc|static|unit|fuzz|e2e)
        run_stage "${CMD}"
        ;;
    all)
        completed=()
        total="${#ALL_STAGES[@]}"
        for ((i = 0; i < total; i++)); do
            stage="${ALL_STAGES[i]}"
            if run_stage "${stage}"; then
                rc=0
            else
                rc=$?
            fi
            if [[ "${rc}" -ne 0 ]]; then
                remaining=("${ALL_STAGES[@]:i+1}")
                echo "[check:all] FAIL: stage '${stage}' did not pass (exit ${rc}); completed=[${completed[*]:-none}]; not_run=[${remaining[*]:-none}]" >&2
                exit "${rc}"
            fi
            completed+=("${stage}")
        done

        if [[ "${#completed[@]}" -ne "${total}" ]]; then
            echo "[check:all] FAIL: incomplete stage coverage (${#completed[@]}/${total} stages completed)" >&2
            exit 1
        fi
        echo "=== [check:all] PASS: all ${total}/${total} stages passed (${completed[*]}) ==="
        ;;
    *)
        echo "[check] FAIL: unknown verification command '${CMD}'" >&2
        usage
        exit 2
        ;;
esac

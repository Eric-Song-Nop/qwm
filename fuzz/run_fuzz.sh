#!/usr/bin/env bash
# Build and run all libFuzzer targets against src/core/*.c with ASan + UBSan.
# Seeds are copied into a temporary runtime corpus under build/fuzz/corpus/ so
# the repository working tree stays completely clean.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FUZZ_DIR="${ROOT_DIR}/fuzz"
OUT_DIR="${ROOT_DIR}/build/fuzz"

RUNS="${QWM_FUZZ_RUNS:-20000}"
MAX_TIME="${QWM_FUZZ_MAX_TIME:-10}"
SEED="${QWM_FUZZ_SEED:-1}"

CORE_SRCS=(
    "${ROOT_DIR}/src/core/qwm_proto.c"
    "${ROOT_DIR}/src/core/qwm_geom.c"
    "${ROOT_DIR}/src/core/qwm_redact.c"
    "${ROOT_DIR}/src/core/qwm_state.c"
)

CFLAGS=(
    -std=c17
    -O1
    -g
    -Wall
    -Wextra
    -Werror
    -Wno-unused-parameter
    -fsanitize=fuzzer,address,undefined
    -fno-omit-frame-pointer
    -I"${ROOT_DIR}/include"
    -I"${ROOT_DIR}/src"
)

TARGETS=(
    "fuzz_proto:proto"
    "fuzz_geom_redact:geom_redact"
    "fuzz_state:state"
)

mkdir -p "${OUT_DIR}"

echo "=== [Fuzz] Building and running libFuzzer targets (runs=${RUNS}, max_total_time=${MAX_TIME}s, seed=${SEED}) ==="
clang --version | head -n 1

for entry in "${TARGETS[@]}"; do
    target="${entry%%:*}"
    seed_sub="${entry##*:}"
    src_file="${FUZZ_DIR}/${target}.c"
    bin_file="${OUT_DIR}/${target}"
    log_file="${OUT_DIR}/${target}.log"
    seed_dir="${FUZZ_DIR}/seeds/${seed_sub}"
    reg_dir="${FUZZ_DIR}/regressions/${seed_sub}"
    corpus_dir="${OUT_DIR}/corpus/${seed_sub}"
    crash_dir="${OUT_DIR}/crashes/${seed_sub}"

    echo ""
    echo "--- [${target}] Compiling ---"
    clang "${CFLAGS[@]}" "${src_file}" "${CORE_SRCS[@]}" -o "${bin_file}"

    rm -rf "${corpus_dir}" "${crash_dir}"
    mkdir -p "${corpus_dir}" "${crash_dir}"

    if [[ -d "${seed_dir}" ]]; then
        cp -a "${seed_dir}/." "${corpus_dir}/" 2>/dev/null || true
    fi

    # Replay any archived regression reproducers first (if present)
    if [[ -d "${reg_dir}" ]]; then
        shopt -s nullglob
        reg_files=("${reg_dir}"/*)
        shopt -u nullglob
        if [[ ${#reg_files[@]} -gt 0 ]]; then
            echo "--- [${target}] Replaying ${#reg_files[@]} regression reproducer(s) ---"
            "${bin_file}" "${reg_files[@]}"
        fi
    fi

    echo "--- [${target}] Fuzzing (corpus=$(find "${corpus_dir}" -type f | wc -l) seeds) ---"
    t0_ms="$(date +%s%3N)"
    if ! ASAN_OPTIONS="detect_leaks=1:abort_on_error=1:halt_on_error=1" \
         UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
         "${bin_file}" \
         "${corpus_dir}" \
         -seed="${SEED}" \
         -runs="${RUNS}" \
         -max_total_time="${MAX_TIME}" \
         -print_final_stats=1 \
         -artifact_prefix="${crash_dir}/" \
         > "${log_file}" 2>&1; then
        echo "FAIL: ${target} crashed or triggered a sanitizer error! Tail of ${log_file}:" >&2
        tail -n 40 "${log_file}" >&2
        exit 1
    fi
    t1_ms="$(date +%s%3N)"
    elapsed_ms=$(( t1_ms - t0_ms ))
    if [[ "${elapsed_ms}" -le 0 ]]; then elapsed_ms=1; fi

    # Verify zero crash/oom/timeout artifacts were generated
    if find "${crash_dir}" -maxdepth 1 -type f | grep -q .; then
        echo "FAIL: ${target} produced crash artifacts in ${crash_dir}!" >&2
        ls -la "${crash_dir}" >&2
        exit 1
    fi

    # Extract key metrics from libFuzzer log
    exec_units="$(grep -E '^stat::number_of_executed_units:' "${log_file}" | awk '{print $2}' || echo 0)"
    exec_per_s="$(grep -E '^stat::average_exec_per_sec:' "${log_file}" | awk '{print $2}' || echo 0)"
    if [[ -z "${exec_per_s}" || "${exec_per_s}" -eq 0 ]]; then
        exec_per_s=$(( exec_units * 1000 / elapsed_ms ))
    fi
    done_line="$(grep -E '^#[0-9]+[[:space:]]+DONE' "${log_file}" | tail -n 1 || true)"
    cov="$(echo "${done_line}" | sed -nE 's/.*cov: ([0-9]+).*/\1/p')"
    ft="$(echo "${done_line}" | sed -nE 's/.*ft: ([0-9]+).*/\1/p')"
    corp="$(echo "${done_line}" | sed -nE 's/.*corp: ([^[:space:]]+).*/\1/p')"

    if [[ -z "${exec_units}" || "${exec_units}" -le 0 ]]; then
        echo "FAIL: ${target} recorded 0 executed units in ${log_file}!" >&2
        exit 1
    fi

    echo "PASS: ${target} | runs=${exec_units} | cov=${cov:-?} | ft=${ft:-?} | exec/s=${exec_per_s} | elapsed=${elapsed_ms}ms | corp=${corp:-?} | log=build/fuzz/${target}.log"
done

echo ""
echo "=== ALL FUZZ TARGETS PASSED (0 crashes, 0 sanitizer errors) ==="

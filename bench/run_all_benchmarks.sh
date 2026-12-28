#!/usr/bin/env bash
# Reproducible 6-Dimension 3-Way Benchmark Suite for qwm.
# Runs:
#   1. Debian 12 3-way (Xorg+XFCE vs Xvfb+Openbox vs Xvfb+qwm) in qwm-bench:debian
#   2. Alpine 3.20 comparison in existing qwm-x11-env:alpine
#   3. Real QEMU/KVM MicroVM Dim 5 (N=5 samples: incremental snapshot size & restore latency)
#   4. Generates bench/results/bench_summary.csv & bench/results/bench_combined.json
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "${ROOT_DIR}"
mkdir -p bench/results

echo "=== [Bench 1/3] Building Debian 12 binaries & running 3-way benchmark ==="
docker run --rm --ipc=host -v "${ROOT_DIR}:/workspace" -w /workspace \
    -e QWM_BENCH_IDLE_SECS="${QWM_BENCH_IDLE_SECS:-60}" \
    qwm-bench:debian bash -c '
set -euo pipefail
mkdir -p build-debian
XCB_PKGS="xcb xcb-composite xcb-damage xcb-shm xcb-xfixes xcb-xinput xcb-xtest xcb-sync xcb-icccm xcb-ewmh xcb-keysyms"
XCB_CFLAGS="$(pkg-config --cflags ${XCB_PKGS})"
XCB_LIBS="$(pkg-config --libs ${XCB_PKGS})"
CFLAGS="-std=c17 -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -Iinclude -Isrc -O2 -DNDEBUG -Wall -Wextra -Werror"

gcc ${CFLAGS} ${XCB_CFLAGS} src/core/*.c src/sys/*.c src/x11/*.c src/ext/*.c src/daemon/*.c -o build-debian/qwmd ${XCB_LIBS} -lrt
strip --strip-all -o build-debian/qwmd.stripped build-debian/qwmd

mkdir -p build-debian/objs
for f in src/core/*.c src/sys/*.c src/client/*.c; do
    gcc ${CFLAGS} -c "$f" -o "build-debian/objs/$(basename "$f" .c).o"
done
ar rcs build-debian/libqwm.a build-debian/objs/*.o
gcc ${CFLAGS} src/cli/qwm_cli.c build-debian/libqwm.a -o build-debian/qwm -lrt
gcc ${CFLAGS} bench/bench_latency_c.c build-debian/libqwm.a -o build-debian/bench_latency_c -lrt

APP_CFLAGS="$(pkg-config --cflags xcb xcb-icccm xcb-keysyms)"
APP_LIBS="$(pkg-config --libs xcb xcb-icccm xcb-keysyms)"
gcc -std=c17 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror ${APP_CFLAGS} \
    tests/e2e/apps/test_x11_app.c -o build-debian/test_x11_app ${APP_LIBS}

python3 bench/run_bench_debian.py
'

echo ""
echo "=== [Bench 2/3] Running existing qwm-x11-env:alpine comparison ==="
docker run --rm -v "${ROOT_DIR}:/workspace" -w /workspace \
    qwm-x11-env:alpine python3 /workspace/bench/run_bench_alpine.py

echo ""
echo "=== [Bench 3/3] Running Dim 5 QEMU/KVM MicroVM snapshot & restore benchmark (N=5) ==="
python3 - <<'PY'
import json, math, os, statistics, subprocess, tempfile, shutil

samples = 5
results = []
for i in range(samples):
    wd = tempfile.mkdtemp(prefix=f"qwm-kvm-b5-{i}-")
    try:
        p = subprocess.run(
            ["python3", "scripts/qwm-kvm-snapshot.py", "selftest", "--work-dir", wd],
            capture_output=True, text=True, check=True
        )
        results.append(json.loads(p.stdout))
    finally:
        shutil.rmtree(wd, ignore_errors=True)

def pct(vals, p):
    s = sorted(vals)
    idx = min(len(s)-1, max(0, int(math.ceil(p/100.0*len(s)))-1))
    return round(s[idx], 2)

deltas = [r["incremental_delta_mib"] for r in results]
restores = [r["restore_to_interactive_ms"] for r in results]
saves = [r["incr_snapshot_ms"] for r in results]
boots = [r["cold_boot_ms"] for r in results]

dim5 = {
    "backend": "qemu-kvm-microvm",
    "samples": samples,
    "guest_ram_mib": results[0]["guest_ram_mib"],
    "kernel": results[0]["kernel"],
    "cold_boot_ms_mean": round(statistics.mean(boots), 2),
    "incr_snapshot_save_ms": {"p50": pct(saves, 50), "p99": pct(saves, 99), "mean": round(statistics.mean(saves), 2), "raw": saves},
    "incremental_delta_mib": {"p50": pct(deltas, 50), "p99": pct(deltas, 99), "mean": round(statistics.mean(deltas), 3), "raw": deltas},
    "restore_to_interactive_ms": {"p50": pct(restores, 50), "p99": pct(restores, 99), "mean": round(statistics.mean(restores), 2), "raw": restores},
    "branch_isolation_verified": all(r["verdict"] == "PASS" for r in results),
    "external_rollback_boundary": results[0]["external_rollback_boundary"],
    "criu_note": "CRIU 3.17.1 in Debian 12 fails kerndat_vdso_fill_symtable on host Linux 7.2.14 vDSO; measured via real QEMU/KVM MicroVM backend instead."
}
with open("bench/results/kvm_dim5.json", "w") as f:
    json.dump(dim5, f, indent=2)

# Merge all results into combined JSON + CSV
deb = json.load(open("bench/results/debian_3way.json"))
alp = json.load(open("bench/results/alpine_env_compare.json"))
combined = {"debian_3way": deb, "alpine_env_compare": alp, "kvm_dim5": dim5}
with open("bench/results/bench_combined.json", "w") as f:
    json.dump(combined, f, indent=2)

# Write clean CSV summary
d13 = deb["dim1_and_dim3_memory_and_idle"]
rows = [
    ["dimension", "metric", "debian_xorg_xfce", "debian_xvfb_openbox", "debian_xvfb_qwm", "target", "status_vs_target"],
    ["Dim1_Memory", "Full_Stack_PSS_MiB", d13["debian_xorg_xfce"]["full_stack_pss_mib"], d13["debian_xvfb_openbox"]["full_stack_pss_mib"], d13["debian_xvfb_qwm"]["full_stack_pss_mib"], "10-15 MiB", "measured"],
    ["Dim1_Memory", "Full_Stack_USS_MiB", d13["debian_xorg_xfce"]["full_stack_uss_mib"], d13["debian_xvfb_openbox"]["full_stack_uss_mib"], d13["debian_xvfb_qwm"]["full_stack_uss_mib"], "-", "measured"],
    ["Dim1_Memory", "Process_Count", d13["debian_xorg_xfce"]["process_count"], d13["debian_xvfb_openbox"]["process_count"], d13["debian_xvfb_qwm"]["process_count"], "-", "measured"],
    ["Dim1_Memory", "Projected_64GiB_Density_Sessions", d13["debian_xorg_xfce"]["projected_64gib_density_sessions"], d13["debian_xvfb_openbox"]["projected_64gib_density_sessions"], d13["debian_xvfb_qwm"]["projected_64gib_density_sessions"], "4000-6500", "derived"],
    ["Dim2_Startup", "Cold_Sandbox_First_Frame_P50_ms", "N/A", deb["dim2_startup_first_frame"]["openbox_cold_sandbox_to_window_ready_ms"]["p50"], deb["dim2_startup_first_frame"]["qwm_cold_sandbox_to_first_frame_ms"]["p50"], "30-60 ms", "measured"],
    ["Dim2_Startup", "Warm_App_First_Frame_P50_ms", "N/A", "N/A", deb["dim2_startup_first_frame"]["qwm_app_spawn_to_first_frame_ms"]["p50"], "30-60 ms", "measured"],
    ["Dim3_Idle60s", "Full_Stack_Idle_CPU_ms", d13["debian_xorg_xfce"]["idle_total_cpu_ms"], d13["debian_xvfb_openbox"]["idle_total_cpu_ms"], d13["debian_xvfb_qwm"]["idle_total_cpu_ms"], "~0 ms", "measured"],
    ["Dim3_Idle60s", "Full_Stack_Idle_Wakeups", d13["debian_xorg_xfce"]["idle_total_wakeups"], d13["debian_xvfb_openbox"]["idle_total_wakeups"], d13["debian_xvfb_qwm"]["idle_total_wakeups"], "~0", "measured"],
    ["Dim4_Latency", "C_Client_Changed_Frame_P50_ms", "N/A", "N/A", deb["dim4_input_to_changed_frame"]["libqwm_c_client_input_to_read_changed_frame_ms"].get("input_to_changed_frame_p50_ms", ""), "2-5 ms", "measured"],
    ["Dim4_Latency", "C_Client_Changed_Frame_P99_ms", "N/A", "N/A", deb["dim4_input_to_changed_frame"]["libqwm_c_client_input_to_read_changed_frame_ms"].get("input_to_changed_frame_p99_ms", ""), "2-5 ms", "measured"],
    ["Dim4_Latency", "Settle_With_30ms_Quiet_P50_ms", "N/A", "N/A", deb["dim4_input_to_changed_frame"]["libqwm_c_client_input_to_read_changed_frame_ms"].get("settle_30ms_total_p50_ms", ""), "~32-35 ms", "measured"],
    ["Dim5_Snapshot", "KVM_Incremental_Delta_MiB_P50", "N/A", "N/A", dim5["incremental_delta_mib"]["p50"], "few MiB", "measured"],
    ["Dim5_Snapshot", "KVM_Restore_Interactive_ms_P50", "N/A", "N/A", dim5["restore_to_interactive_ms"]["p50"], "tens of ms", "measured_gap_explained"],
    ["Dim6_Parallel", "4Win_Form_Serial_Mean_ms", "N/A", "N/A", deb["dim6_four_window_forms"]["serial_ms"]["mean"], "-", "measured"],
    ["Dim6_Parallel", "4Win_Form_Parallel_Mean_ms", "N/A", "N/A", deb["dim6_four_window_forms"]["parallel_ms"]["mean"], "-", "measured"],
    ["Dim6_Parallel", "4Win_Form_Speedup_Ratio", "N/A", "N/A", deb["dim6_four_window_forms"]["speedup_ratio"], "~4.0x", "measured"],
]
import csv
with open("bench/results/bench_summary.csv", "w", newline="") as f:
    csv.writer(f).writerows(rows)
print("[BENCH] ALL 6 DIMENSIONS COMPLETE! Summary written to bench/results/bench_summary.csv")
PY

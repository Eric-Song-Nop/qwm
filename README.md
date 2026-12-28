# qwm — Ultra-Lightweight C17 X11 Agent Window Scheduler (Zero-DE)

`qwm` is a single-threaded, event-driven, demand-allocated C17 X11 window scheduler built for headless AI Agent sandboxes. It hosts unmodified Chromium, native GTK/Qt GUIs, and system dialogs without a desktop environment (Zero-DE), delivering occluded window capture, XI2/MPX multi-window parallel input, XDamage/XSync settle synchronization, fail-closed privacy separation, semantic anchors, on-demand human takeover, and MicroVM snapshot/branching.

## Highlights & Measured Numbers

| Dimension | Measured Result (`qwm`) | Comparison Baselines | Target |
|---|---|---|---|
| **ELF & Runtime Footprint (`qwmd`)** | **73.0 KiB** stripped ELF (Debian) / **73.8 KiB** (Alpine), **1 thread**, **0.85 MiB PSS** (Alpine) / **1.33 MiB PSS** (Debian), **0 MiB** idle framebuffer | `openbox` 15.7 MiB PSS; `XFCE 4.18` 11 rows / 117.3 MiB PSS (excl. Xorg) | Ultra-light |
| **Dim 1: Empty Session Full-Stack PSS / 64 GiB Density** | **10.46 MiB PSS** (**6,267 sessions**) on Alpine 3.20 `Xvfb+qwmd`; **61.49 MiB PSS** (**1,065 sessions**) on Debian 12 `Xvfb+qwmd` (60.16 MiB is Debian Mesa/LLVM-linked `Xvfb`) | Debian `Xorg+XFCE`: **180.58 MiB** (362); Debian `Xvfb+Openbox`: **75.69 MiB** (865); Alpine `Xvfb+Openbox`: **23.53 MiB** (2,784) | 10–15 MiB |
| **Dim 2: Sandbox Startup -> Valid First Frame (N=10)** | **43.53 ms** P50 (`46.19 ms` P99) cold sandbox; **3.34 ms** P50 warm app spawn | Debian `Xvfb+Openbox`: **60.57 ms** P50 | 30–60 ms |
| **Dim 3: Static 60s Idle CPU & Wakeups** | **0.0 ms CPU**, **0 wakeups** (both `qwmd` and `Xvfb` — and **0 wakeups** in `qwmd` even under 33 FPS continuous background app repaint!) | Debian `Xorg+XFCE`: **80.0 ms CPU**, **721 wakeups** | ~0 |
| **Dim 4: Input -> Agent Reads Changed Frame (N=30)** | **0.885 ms** P50 (`1.700 ms` P99) via `libqwm.a`; **32.55 ms** P50 total with `quiet_window=30 ms` | Traditional polling capture incurs full poll interval | 2–5 ms |
| **Dim 5: Incremental Snapshot & Restore (N=5, QEMU/KVM)** | **1.56 MiB** P50 compressed 4 KiB page delta (`49.13 ms` save), **265.45 ms** P50 restore-to-interactive (vs `634.96 ms` cold boot), dual hardware-isolated branches PASS | CRIU 3.17.1 incompatible with host Linux 7.2 vDSO (probed honestly as unsupported; measured on real QEMU/KVM) | Few MiB / tens ms (gap explained) |
| **Dim 6: 4-Window Form Fill Serial vs Parallel (N=5)** | Serial **339.05 ms** vs Parallel **88.90 ms** = **3.81× speedup**, **5/5 (100%) accuracy**, 0 cross-keystrokes | Single-focus legacy apps explicitly degraded & separately metered (`QWM_FLAG_FOCUS_DEGRADED`) | ~4× |

## Architecture & Key Files

- [DESIGN.md](DESIGN.md) — Phase 0 architecture, trust boundaries, IPC/SHM protocol, buffer copy accounting, state machines, failure semantics, verification matrix
- [DEPS.md](DEPS.md) — Direct/transitive runtime & dev dependency inventory, trust assumptions, missing-dep behavior
- [VERIFY.md](VERIFY.md) — Complete formal verification (Frama-C WP/Eva, CBMC), static analysis, ASan/UBSan unit, libFuzzer, and E2E evidence
- `include/qwm/` — Public C17 ABI (`qwm_types.h`, `qwm_proto.h`, `qwm_client.h`)
- `src/core/` — Pure C17 verified core (`qwm_proto.c`, `qwm_geom.c`, `qwm_redact.c`, `qwm_state.c`) — zero syscalls, zero X11, zero heap
- `src/sys/` — Linux primitives (`epoll`, `timerfd`, `AF_UNIX`/`SOCK_SEQPACKET` + `SCM_RIGHTS`, `F_SEAL_WRITE` `memfd`)
- `src/x11/` — `libxcb` Zero-DE WM, XComposite manual redirect, reusable MIT-SHM staging, `NON_EMPTY` zero-idle XDamage, XSync barrier, XI2/MPX input
- `src/ext/` + `scripts/` — On-demand human takeover sidecar, AT-SPI2 + Chromium CDP semantic anchor fusion, CRIU & QEMU/KVM MicroVM snapshot/branching
- `src/daemon/qwmd.c`, `src/client/qwm_client.c`, `src/cli/qwm_cli.c`, `examples/minimal_c_client.c`

## Quick Start

```bash
# Build native binaries (qwmd, libc-only libqwm.a, qwm CLI)
make all

# Build reproducible verification container (Frama-C 25.0 + Z3/CVC4 + CBMC 6.11 + Clang 14 libFuzzer + Xvfb)
docker build -f docker/Dockerfile.verify -t qwm-verify:bookworm .

# One-click & granular engineering verification
./scripts/check.sh phase0   # Phase 0 positive + negative counterexample gate
./scripts/check.sh framac   # Frama-C WP (1,395/1,395 Valid) + Eva (0 alarms)
./scripts/check.sh cbmc     # CBMC 4 FSM harnesses (3,902/3,902 assertions)
./scripts/check.sh static   # GCC -fanalyzer + Cppcheck
./scripts/check.sh unit     # Unit tests under ASan + UBSan (13 suites, 2,808 assertions)
./scripts/check.sh fuzz     # Clang libFuzzer (3 targets x 20,000 runs, 0 crashes)
./scripts/check.sh e2e      # Live Xvfb + qwmd E2E suite

# Live QEMU/KVM MicroVM Capability 6 selftest (requires /dev/kvm + readable host vmlinuz)
python3 scripts/qwm-kvm-snapshot.py selftest --work-dir /tmp/qwm-kvm-test

# Full 6-dimension 3-way benchmarks (Debian 12 + Alpine 3.20 + QEMU/KVM)
docker build -f docker/Dockerfile.bench-debian -t qwm-bench:debian .
./bench/run_all_benchmarks.sh
```

## Protocol & Client Usage Example

```bash
# Start qwmd on headless display :99
./build/qwmd --display :99 --run-dir /tmp/qwm --scripts-dir ./scripts &

# Agent channel (restricted: receives F_SEAL_WRITE redacted memfd & scrubbed anchors; denied policy/takeover/snapshot)
./build/qwm --sock /tmp/qwm/agent.sock windows
./build/qwm --sock /tmp/qwm/agent.sock settle --win 4194305 --quiet-ms 40 --timeout-ms 1000 --click 40,40 --capture out.ppm
./build/qwm --sock /tmp/qwm/agent.sock anchors --win 4194305

# Trusted policy channel (0600 + SO_PEERCRED)
./build/qwm --sock /tmp/qwm/policy.sock policy-secret --secret SYNTH_SECRET_9F3A7C
./build/qwm --sock /tmp/qwm/policy.sock policy-mask --win 4194305 --mask-id 1 --rect 40,40,100,60 --fail full

# Human channel (0600 + SO_PEERCRED; unredacted raw view + on-demand takeover)
./build/qwm --sock /tmp/qwm/human.sock takeover-start --port 8765 --fps 15
./build/qwm --sock /tmp/qwm/human.sock takeover-stop
```

See [examples/minimal_c_client.c](examples/minimal_c_client.c) for the minimal `libc`-only C17 client example (`ldd` shows only `libc.so.6`).

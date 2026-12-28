# qwm — Dependency Inventory, Trust Assumptions & Reproducible Build Guide

## 1. Runtime Dependencies of `qwmd` (Core Scheduler Daemon)

The core `qwmd` binary links **only** against `libc` and minimal `libxcb` protocol libraries. No desktop toolkit (GTK/Qt/GLib), no C++ runtime, no JavaScript/Python runtime, no heavy image/video libraries are linked into `qwmd`.

| Dependency | Type | Rationale | Trust Assumption | Behavior When Missing |
|---|---|---|---|---|
| `libc` (`glibc` or `musl`) + Linux kernel (`>= 5.4`) | Direct | POSIX/Linux primitives (`epoll`, `timerfd`, `eventfd`, `memfd_create`, `AF_UNIX`, `SCM_RIGHTS`, `CLOCK_MONOTONIC`, `shmget`/`shmat`) | Trusted kernel/OS TCB | Fatal at build/startup (required OS base) |
| `libxcb` | Direct | Lightweight asynchronous X11 wire protocol (replaces bloated Xlib) | X11 server on local Unix socket is session TCB | Fatal at build/startup |
| `libxcb-composite` | Direct | Manual subwindow redirection & `NameWindowPixmap` for occluded window capture | X11 server implements Composite >= 0.4 | Startup fails cleanly (`QWM_ERR_X11_EXT`) |
| `libxcb-damage` | Direct | Event-driven window repaint notifications for `act_and_wait_settle` without polling | X11 server implements Damage >= 1.1 | Startup fails cleanly (`QWM_ERR_X11_EXT`) |
| `libxcb-shm` | Direct | MIT-SHM fast readback (`xcb_shm_get_image`) into reusable shared memory | X11 server shares SysV SHM namespace | Explicit fallback to `xcb_get_image` (recorded in stats) |
| `libxcb-xfixes` | Direct | Damage region subtraction & cursor/shape utilities | X11 server implements XFixes >= 4.0 | Startup fails cleanly (`QWM_ERR_X11_EXT`) |
| `libxcb-xinput` | Direct | XI2/MPX multi-pointer / multi-keyboard independent input devices | X11 server supports XInput >= 2.0 | Explicit degradation to single-focus serialized input (`QWM_FLAG_FOCUS_DEGRADED`, metered) |
| `libxcb-xtest` | Direct | Synthetic input injection when XI2 direct event delivery or fallback requires it | X11 server implements XTest >= 2.2 | Input injection returns `QWM_ERR_UNSUPPORTED` |
| `libxcb-sync` | Direct | XSync barrier / counters to order input injection with resulting frame damage | X11 server implements SYNC >= 3.1 | Falls back to `xcb_get_input_focus` round-trip sync barrier (metered) |
| `libxcb-icccm` | Direct | Minimal ICCCM WM hints (`WM_CLASS`, `WM_NAME`, `WM_PROTOCOLS`, `WM_TRANSIENT_FOR`) | Standard X11 client hints (untrusted strings, bounded length) | Built-in raw property fallback if omitted |
| `libxcb-ewmh` | Direct | Minimal EWMH support (`_NET_ACTIVE_WINDOW`, `_NET_CLIENT_LIST`, `_NET_WM_NAME`) | Untrusted client properties (sanitized) | Built-in raw property fallback if omitted |
| `libXau`, `libXdmcp` | Transitive (via `libxcb`) | Standard XCB auth/transport dependencies | Part of libxcb packaging | Managed by distro package |

### `libqwm.a` (Minimal C Client Library) & `qwm` CLI
- **Dependencies**: `libc` ONLY! Zero X11 dependencies, zero third-party libraries. Agent containers only need `libqwm.a` / `qwm` CLI and access to `agent.sock`.

---

## 2. Optional On-Demand Out-of-Process Adapters (Zero Overhead When Idle)

Heavy integrations are **never linked into `qwmd`** and **never run when unused**:

| Adapter | Trigger | External Tool / Library | Trust Assumption | Behavior When Missing |
|---|---|---|---|---|
| **Human Takeover Streamer** (`scripts/qwm-takeover-webrtc.py` / `gst-launch-1.0` / `ffmpeg`) | Only spawned on `TAKEOVER_START`; `SIGTERM`d immediately on `TAKEOVER_STOP` | `ffmpeg` or `gst-launch-1.0` (GStreamer WebRTC/RTP) or pure-Python MJPEG/WebRTC signaling bridge connecting to `human.sock` | Authorized via `human.sock` (`0600`) | Returns `QWM_ERR_UNSUPPORTED` with missing binary name; `qwmd` unaffected |
| **AT-SPI2 Semantic Anchor Adapter** (`scripts/qwm-atspi-helper.py` or `libdbus-1`) | Invoked on `GET_ANCHORS` when AT-SPI2 bus is present | `at-spi2-core`, `dbus-daemon`, `python3-gi` (`Atspi 2.0`) | Accessibility tree comes from untrusted apps -> all text scrubbed through `qwm_redact` | Returns X11 geometric/hit-test anchors + CDP anchors if available; marks `atspi=unavailable` |
| **Chromium CDP Anchor Adapter** | Invoked on `GET_ANCHORS` when `--cdp-port` is configured | Pure C17 / Python local TCP HTTP+WebSocket client to `127.0.0.1:<port>` (no heavy SDK) | Local Chromium instance in same sandbox -> text scrubbed through `qwm_redact` | Skipped cleanly; marks `cdp=unavailable` |
| **Snapshot / Branch Backend** | Invoked on `SNAPSHOT_SAVE` / `RESTORE` / `BRANCH` | `criu` (`>= 3.17`) + Linux namespaces (`unshare`, `overlayfs`) OR `qemu-system-x86_64` (`/dev/kvm`) | Requires `CAP_CHECKPOINT_RESTORE` / `CAP_SYS_ADMIN` (for CRIU) or `/dev/kvm` (for MicroVM) | Probed honestly; returns `QWM_ERR_UNSUPPORTED` with exact missing capability/tool |

---

## 3. Development, Verification, Testing & Benchmark Dependencies (Dev-Only)

None of these are shipped in the `qwmd` runtime image:

| Tool | Pinned Version (Container / Host) | Purpose |
|---|---|---|
| `gcc` | `12.2.0` (Debian 12 container) / `16.2.1` (Host Arch) | C17 compilation, `-fanalyzer`, `-fsanitize=address,undefined`, `gcov` |
| `clang` | `14.0.6` (Debian 12 container) | `-fsanitize=fuzzer,address,undefined` coverage-guided fuzzing (libFuzzer) |
| `cppcheck` | `2.10` (Debian 12 container) | Additional static analysis |
| `frama-c-base` | `25.0 (Manganese)` (Debian 12 container) | ACSL + WP deductive proofs & Eva abstract interpretation |
| `why3` + `z3` + `cvc4` + `cvc5` | `why3 1.5.1`, `z3 4.8.12`, `cvc4 1.8`, `cvc5 1.0.3` | SMT backends for Frama-C WP |
| `cbmc` | `6.11.0` (Debian 12 container) | Bounded model checking for FSMs, handle lifecycle, input ownership |
| `Xvfb`, `Xorg` (`dummy`), `openbox`, `xfce4` | Debian 12 (`xorg-server 21.1.7`, `openbox 3.6.1`, `xfce4 4.18`) & `qwm-x11-env:alpine` (`xvfb 21.1.14`, `openbox 3.6.1`, `xfce4-session 4.18.3`) | Headless X11 E2E tests and 3-way 6-dimension benchmarks |

---

## 4. Reproducible Build & Verification Commands

```bash
# 1. Build reproducible verification container (one-time)
docker build -f docker/Dockerfile.verify -t qwm-verify:bookworm .

# 2. Native build on Linux host with libxcb*-dev
make all

# 3. One-click full engineering verification (phase0, framac, cbmc, static, unit, fuzz, e2e)
./scripts/check.sh all

# 4. Granular checks
./scripts/check.sh phase0     # Phase 0 positive & negative counterexample gate
./scripts/check.sh framac     # Frama-C WP (deductive) + Eva (RTE)
./scripts/check.sh cbmc       # CBMC bounded model checking
./scripts/check.sh static     # GCC -fanalyzer + cppcheck
./scripts/check.sh unit       # Unit tests under ASan + UBSan
./scripts/check.sh fuzz       # libFuzzer corpus & bounded fuzz runs
./scripts/check.sh e2e        # Live headless X11 end-to-end 6-capability suite

# 5. Benchmarks (run ONLY after correctness gates pass)
./bench/run_all_benchmarks.sh
```

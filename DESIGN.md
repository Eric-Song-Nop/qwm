# qwm — Architectural Design & Formal Specification (Phase 0)

## 1. Overview & Design Principles

`qwm` (**Quick Window Manager / Agent Window Scheduler**) is an ultra-lightweight, single-threaded, event-driven C17 X11 window scheduler engineered for headless Agent sandboxes ("Zero-DE" architecture). It replaces heavy desktop environments (XFCE, GNOME, KDE, or traditional compositors) while hosting unmodified Chromium, native GTK/Qt GUI apps, and system dialogs.

### Core Design Invariants
1. **Ultra-lightweight & Minimal Dependencies**: C17 standard, `libc`, Linux kernel primitives (`epoll`, `timerfd`, `eventfd`, `memfd_create`, `AF_UNIX`/`SCM_RIGHTS`), and minimal `libxcb` extensions. No GLib, no GTK, no Qt, no C++, no Rust, no Electron, no threads in the core scheduler daemon (`qwmd`).
2. **Strict Core / Side-Effect Isolation**:
   - `src/core/` contains **pure C17 deterministic logic** with zero syscalls, zero X11 calls, and zero dynamic heap allocation on hot/verified paths. Every function is specified with ACSL contracts and mechanically verified using **Frama-C (WP + Eva)** and **CBMC**.
   - `src/sys/` wraps Linux OS primitives (`epoll`, `timerfd`, `AF_UNIX`, `memfd`, process spawning).
   - `src/x11/` wraps `libxcb` (ICCCM/EWMH minimal WM, XComposite, XDamage, MIT-SHM, XFixes, XI2/MPX, XTest, XSync).
   - `src/ext/` hosts optional, on-demand external adapters (WebRTC human takeover sidecar launcher, AT-SPI2/CDP semantic anchor fusion, CRIU/MicroVM snapshot-branching). Heavy components run out-of-process only when explicitly invoked and consume **0 bytes / 0 wakeups** when inactive.
3. **Demand-Driven Execution (Zero Idle Wakeups)**: When `active_observers == 0` and `pending_requests == 0`, `qwmd` disarms all timers and blocks indefinitely in `epoll_wait(..., -1)` on the X11 socket and IPC listening sockets. No periodic compositing, no polling loops, no background frame capture.
4. **Fail-Closed Security & Privacy Separation**: Human operators and AI agents never share raw pixel buffers or privileged sockets. Sensitive regions arrive exclusively over a trusted policy channel. Any stale coordinate, expired epoch, or mask overflow causes fail-closed behavior (frame rejection or full-window redaction).

---

## 2. Module Layout & Ownership Boundaries

```text
qwm/
├── include/qwm/
│   ├── qwm_types.h       # Shared ABI types, status codes, geometry, handle IDs
│   ├── qwm_proto.h       # Wire protocol headers, opcodes, bounded payload structs
│   └── qwm_client.h      # Minimal public C17 client library API
├── src/
│   ├── core/             # PURE C17 VERIFIED CORE (Frama-C WP + Eva + CBMC)
│   │   ├── qwm_proto.c   # Wire framing, header/length/bounds validation
│   │   ├── qwm_geom.c    # Overflow-safe stride/size/offset, clipping, tiling, Z hit-test
│   │   ├── qwm_redact.c  # Trusted mask registry, fail-closed coverage, pixel/text scrubbing
│   │   └── qwm_state.c   # Handle lifecycle, idle/observer, MPX input, settle & snapshot FSMs
│   ├── sys/              # Linux OS layer (epoll, timerfd, AF_UNIX+SCM_RIGHTS, memfd)
│   ├── x11/              # libxcb backend (Zero-DE WM, XComposite, SHM, Damage, Sync, XI2)
│   ├── ext/              # On-demand adapters (Takeover sidecar, AT-SPI2/CDP anchors, CRIU/VM)
│   ├── daemon/           # qwmd main event loop & request dispatcher
│   ├── client/           # libqwm.a minimal C client implementation
│   └── cli/              # qwm command-line tool
├── verify/               # Phase 0 & per-feature formal verification harnesses
│   ├── framac/           # Frama-C WP & Eva drivers + positive/negative witnesses
│   └── cbmc/             # CBMC harnesses + positive/negative counterexample witnesses
├── tests/                # Unit tests (ASan/UBSan), negative tests, E2E tests
├── fuzz/                 # libFuzzer harnesses, seeds, budgets, regression corpora
├── bench/                # 6-dimension benchmark harness & raw reproducible datasets
└── docker/               # Reproducible verification & benchmark Dockerfiles
```

---

## 3. Trust Boundaries & Security Architecture

### Trust Zones

```text
+-----------------------------------------------------------------------------+
|  TRUSTED CONTROL PLANE (Host / Sandbox Supervisor)                          |
|  - Trusted Policy Authority  ---> policy.sock (mode 0600, supervisor UID)   |
|  - Human Operator / WebRTC   ---> human.sock  (mode 0600, raw view allowed) |
+-----------------------------------------------------------------------------+
                                      |
                                      v
+-----------------------------------------------------------------------------+
|  qwm SCHEDULER DAEMON (qwmd, TCB inside X11 session)                        |
|  - Pure C17 verified core (bounds, masks, state transitions)                |
|  - XComposite manual redirect + MIT-SHM private capture                     |
|  - Separate memfd pools: RAW (human-only) vs REDACTED (agent-only, sealed)  |
+-----------------------------------------------------------------------------+
              |                                           |
              v (Agent IPC only)                          v (X11 socket, internal)
+-------------------------------+         +-----------------------------------+
|  UNTRUSTED AI AGENT           |         |  UNTRUSTED GUI APPLICATIONS       |
|  - Access ONLY to agent.sock  |         |  (Chromium, GTK/Qt, dialogs)      |
|  - NO direct X11 DISPLAY      |         |  - Isolated X11 client access     |
|  - Receives F_SEAL_WRITE RO   |         |  - Cannot spoof policy.sock       |
|    redacted memfd + scrubbed  |         +-----------------------------------+
|    semantic anchors           |
+-------------------------------+
```

### Channel Isolation Rules
1. **`agent.sock` (Untrusted Agent Channel)**:
   - Agent sandbox **MUST NOT** receive `DISPLAY` or X11 Unix socket access (preventing direct `XGetImage`, `XCompositeNameWindowPixmap`, `XQueryKeymap`, `XRecord`, or clipboard snooping bypassing redaction).
   - Every frame returned to `agent.sock` is copied from `qwmd`'s internal capture buffer into a **fresh or zeroed Agent memfd**, scrubbed by `qwm_redact_apply_mask()`, and sealed with `F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE` before passing the read-only fd via `SCM_RIGHTS`.
   - Every semantic anchor query (`QWM_OP_GET_ANCHORS`) scrubs node names/values/URLs matching sensitive regions or registered secret patterns before serialization.
   - Logging at `qwmd` never emits raw pixel contents, keystrokes on sensitive windows, or unredacted anchor text.
2. **`human.sock` (Privileged Human / Takeover Channel)**:
   - Restricted via filesystem permissions (`0600`) and `SO_PEERCRED` UID check.
   - Receives unredacted (raw) frames exclusively for human inspection or on-demand WebRTC takeover.
3. **`policy.sock` (Trusted Privacy & Lifecycle Control Channel)**:
   - Restricted via `0600` + `SO_PEERCRED`.
   - Only authority allowed to register/update/clear sensitive regions (`QWM_OP_POLICY_SET_MASK`), bump privacy epochs, or trigger snapshot/branch/takeover controls. Requests from `agent.sock` attempting policy mutations are unconditionally rejected with `QWM_ERR_EPERM`.

---

## 4. IPC & Shared-Memory Wire Protocol

### Transport
- `AF_UNIX` `SOCK_SEQPACKET` (fallback `SOCK_STREAM` with strict length framing) for message boundary preservation and atomic `SCM_RIGHTS` file descriptor passing.
- Fixed little-endian binary header (`qwm_msg_hdr_t`, 24 bytes):

| Offset | Size | Field | Invariant |
|---|---|---|---|
| 0 | 4 | `magic` | Must equal `0x51574D31` (`"QWM1"`) |
| 4 | 2 | `version` | Must equal `1` |
| 6 | 2 | `opcode` | Valid `qwm_opcode_t` allowed on the receiving channel |
| 8 | 4 | `flags` | Reserved bits MUST be `0` |
| 12 | 4 | `req_id` | Client-chosen request correlation ID |
| 16 | 4 | `payload_len` | `payload_len <= QWM_MAX_PAYLOAD_BYTES` (65536 bytes) |
| 20 | 4 | `fd_count` | `fd_count <= QWM_MAX_FDS` (2) |

### Opcodes
- `0x01` `PING` / `GET_STATS` (runtime metrics, wakeup counters, idle status, single-focus fallback counters)
- `0x02` `LIST_WINDOWS` (enumerate managed windows, Z-order, geometry, damage seq, focus capability)
- `0x03` `CAPTURE_WINDOW` (on-demand single-window capture, returns `qwm_frame_meta_t` + sealed `memfd`)
- `0x04` `CAPTURE_TILE` (on-demand multi-window tiled atlas capture + `memfd`)
- `0x05` `INPUT_INJECT` (pointer move/click/scroll or key press/release via XI2/MPX or explicit fallback)
- `0x06` `ACT_AND_WAIT_SETTLE` (atomic action + XDamage/XSync monotonic quiet-window wait)
- `0x07` `GET_ANCHORS` (Z-order + X11 hit-test + AT-SPI2/CDP semantic clickable anchors)
- `0x08` `CLICK_ANCHOR` (pre-injection re-verification of anchor geometry/Z-order/occlusion + click)
- `0x10` `POLICY_SET_MASK` (**policy.sock only**: register/update sensitive rectangles & policy epoch)
- `0x11` `POLICY_CLEAR_MASK` (**policy.sock only**: clear sensitive regions & bump epoch)
- `0x12` `POLICY_SET_SECRET_PATTERN` (**policy.sock only**: register synthetic/secret scrubbing pattern for text/logs)
- `0x20` `TAKEOVER_START` / `0x21` `TAKEOVER_STOP` (**human/policy only**: on-demand WebRTC stream sidecar)
- `0x30` `SNAPSHOT_SAVE` / `0x31` `SNAPSHOT_RESTORE` / `0x32` `SNAPSHOT_BRANCH` (**policy only**: hibernate/restore/speculative branch)

---

## 5. Frame Buffer Pipeline, Copy Accounting & Resource Ownership

Every pixel buffer copy and ownership transition is explicitly accounted for:

| Stage | Buffer Owner | Backing Store | Copies | Lifetime & Cleanup |
|---|---|---|---|---|
| 1. App Render | X11 Server | Off-screen `XComposite` `Pixmap` per redirected window | 0 (app renders directly into redirected pixmap) | Created on `MapNotify`/resize; freed on `UnmapNotify`/`DestroyNotify`/resize via `xcb_free_pixmap`. |
| 2. X11 Readback | `qwmd` | Reusable `MIT-SHM` segment (`shmget`/`shmat` + `xcb_shm_attach`) | **Copy #1**: X Server copies redirected `Pixmap` -> `MIT-SHM` segment on `xcb_shm_get_image` (demand-only!) | Allocated/grown on demand up to `max(w*h*4)`; reused across captures; detached & destroyed on shutdown or shrink. |
| 3a. Human Raw View | `qwmd` -> Human | `memfd_create("qwm-raw")` sealed (`F_SEAL_WRITE`) | **Copy #2 (Human)**: `memcpy` from MIT-SHM to Human `memfd` (only if Human requested) | `qwmd` closes its fd immediately after `sendmsg`; kernel frees pages when Human unmaps & closes fd. |
| 3b. Agent Redacted View | `qwmd` -> Agent | Separate `memfd_create("qwm-agent")`, masked in-place, then sealed (`F_SEAL_WRITE`) | **Copy #2 (Agent)**: `memcpy` MIT-SHM -> Agent `memfd` + in-place `qwm_redact_apply_mask` (zero raw pixels exposed) | Agent never sees MIT-SHM or Human `memfd`. Before any internal staging buffer reuse, `explicit_bzero` clears prior frame bytes. |
| 3c. Tiled Atlas View | `qwmd` -> Caller | `memfd_create("qwm-tile")` | **Copy #2 (Tile)**: per-window clip & blit into tile grid + mask application before sealing | Same sealed-fd lifetime; caller owns mapping and unmaps when done. |

### Buffer Reuse & Window Lifecycle Safety
- Each window slot carries a monotonic 64-bit `generation` (epoch) and explicit state (`FREE`, `MAPPED`, `UNMAPPED`, `DESTROYED`).
- When a window resizes, `qwmd` frees the old `XComposite` pixmap, invalidates cached geometry/anchors, marks pending sensitive masks for that window as `STALE` (triggering fail-closed redaction until refreshed by the trusted policy channel or explicit window-relative tracking confirms bounds), and allocates a fresh `NameWindowPixmap`.
- When a window is destroyed during an in-flight `act_and_wait_settle` or capture, `qwmd` detects `DestroyNotify` or X11 `BadWindow`/`BadDrawable` error, cleans up XDamage + Pixmap + XI2 focus binding, and returns `QWM_SETTLE_WINDOW_GONE` / `QWM_ERR_NOENT`.

---

## 6. Formal State Machines & Verified Invariants

### 6.1 Handle & Buffer Lifecycle FSM (`qwm_handle_state_t`)
```text
UNUSED --(alloc)--> ALLOCATED --(map)--> MAPPED --(retire)--> RETIRED --(free)--> UNUSED
                       |                                          ^
                       +---------------(abort/free)---------------+
```
**Invariants (CBMC & Frama-C)**:
- `state == UNUSED ==> refcount == 0 && ptr_valid == 0`
- `state == MAPPED ==> refcount >= 1 && byte_size > 0 && generation > 0`
- No handle transitions directly from `MAPPED` to `UNUSED` while `refcount > 0` (prevents use-after-free).
- `generation` strictly increases on every `alloc` (prevents ABA stale handle access).
- Agent channel can **never** map a handle with `buf_class == QWM_BUF_HUMAN_RAW`.

### 6.2 Observer & Zero-Idle-Wakeup FSM (`qwm_idle_state_t`)
```text
IDLE (observers==0, pending_settles==0, takeover==OFF)
  --> epoll timeout = -1, timerfd = DISARMED, composite_timer = OFF
  --(request arrives / settle armed / takeover started)-->
ACTIVE (observers>0 || pending_settles>0 || takeover==ON)
  --> timerfd armed ONLY if next_deadline_ns > 0
  --(all requests done && observers==0 && takeover==OFF)--> IDLE
```
**Invariant**: In `IDLE`, `qwmd` schedules **0 timers** and performs **0 pixmap reads / 0 compositing passes**. Even if a hosted X11 app continuously repaints, `qwmd` drains/coalesces XDamage events only if a window has an active observer or active settle wait; otherwise damage notifications are paused/unregistered or discarded without allocating or capturing frames.

### 6.3 Input Ownership & Multi-Pointer (XI2/MPX) FSM (`qwm_input_state_t`)
- Up to `QWM_MAX_SLOTS` (16) concurrent virtual agent input devices (XI2 master pointer + keyboard pairs).
- Each managed window tracks `owner_slot` (exclusive lease or shared), `focus_mode`:
  - `QWM_FOCUS_MPX`: dedicated XI2 master pointer/keyboard bound to window via `XISetClientPointer` / `XISetFocus` + `XSendEvent` / XI2 device routing.
  - `QWM_FOCUS_FALLBACK_SINGLE`: explicitly detected when an app/X-server rejects independent MPX focus (e.g., Xvfb without full multi-focus delivery or legacy grabs). `qwmd` serializes focus with a deterministic mutex-free queue, increments `stats.single_focus_fallbacks`, and tags the reply with `QWM_FLAG_FOCUS_DEGRADED` so metrics separate true MPX vs degraded serialization.
**Invariants (CBMC)**:
- No two active MPX leases claim the same XI2 device ID simultaneously.
- Input events targeted at window `W` with lease `L` are never delivered to window `W' != W` (`no cross-window keystroke/click leakage`).
- Destroying window `W` atomically releases its lease and returns the device slot to `IDLE`.

### 6.4 `act_and_wait_settle` FSM (`qwm_settle_state_t`)
Signature: `act_and_wait_settle(window_id, action, quiet_window_ms, timeout_ms)` using `CLOCK_MONOTONIC`, `XDamage`, and `XSync`.
```text
IDLE --(arm at t0, inject action + XSync barrier)--> ARMED
ARMED:
  - Window destroyed                 --> WINDOW_GONE
  - XDamage arrives at t1            --> QUIET_WAIT (first_change_ns = t1, last_change_ns = t1)
  - now >= t0 + timeout_ms           --> NO_CHANGE (distinct from TIMEOUT-after-change!)
QUIET_WAIT:
  - Window destroyed                 --> WINDOW_GONE
  - XDamage arrives at tk            --> QUIET_WAIT (last_change_ns = tk, damage_count++)
  - now - last_change_ns >= quiet_ms --> SETTLED (pixel quiet observed!)
  - now >= t0 + timeout_ms           --> TIMEOUT (continuous animation / never settled)
```
**Critical Semantic Distinction**:
- `QWM_SETTLE_OBSERVED_QUIET` means **no XDamage pixels changed for `quiet_window_ms` after at least one observed change**. It is explicitly documented and reported as *visual/pixel quiet*, NOT proof of application logical completion (e.g., background network requests or delayed timers > `quiet_window_ms`).
- `QWM_SETTLE_NO_CHANGE` (no damage ever observed before `timeout_ms`) is strictly distinguished from `QWM_SETTLE_TIMEOUT` (damage observed, e.g. continuous animation, never stayed quiet for `quiet_window_ms` before `timeout_ms`).
- Zero fixed `sleep()` calls: `timerfd` is programmed to `min(t0 + timeout_ms, last_change + quiet_window_ms)` and wakes immediately on XDamage events or deadline expiry.

### 6.5 Privacy Redaction & Fail-Closed FSM (`qwm_redact_policy_t`)
- Trusted policy channel supplies `(window_id, rect, policy_epoch, expires_at_ns, window_geom_epoch)`.
- Before exporting any frame to `agent.sock`:
  1. Verify `frame_policy_epoch == active_policy_epoch`.
  2. Verify every mask targeting `window_id` has `now_ns <= expires_at_ns` and `mask.window_geom_epoch == window.geom_epoch`.
  3. **Fail-Closed Rule**: If a window has sensitive mode enabled AND (any mask is expired, geometry epoch mismatched due to resize/move, or mask table overflowed), `qwmd` **either rejects the frame (`QWM_ERR_PRIVACY_STALE`) OR expands redaction to cover the entire window (`QWM_REDACT_FULL_WINDOW`)** depending on policy flag (default: `QWM_FAIL_REJECT` for explicit stale epoch, `QWM_FAIL_FULL_MASK` for overflow/geometry drift). Never leaks unmasked pixels!
  4. **Verified Pixel Coverage**: For every pixel `(x, y)` inside any clipped active sensitive rectangle, post-condition proves `pixel(x, y) == QWM_REDACT_FILL_COLOR` (0xFF000000 opaque black) with zero integer overflow and zero out-of-bounds writes.

### 6.6 Semantic Anchor Fusion & Pre-Injection Re-Verification
- Combines:
  1. X11 stacking Z-order (`xcb_query_tree`) + window geometry (`xcb_get_geometry` + `xcb_translate_coordinates`)
  2. Real X11 hit-test (`qwm_geom_hit_test` over ordered visible window rects)
  3. AT-SPI2 accessibility tree nodes (via D-Bus `org.a11y.Bus` / `at-spi2-core`) and/or Chromium CDP DOM/AX nodes (via local DevTools endpoint when Chromium exposes `--remote-debugging-port`)
- Each anchor carries `(anchor_id, window_id, geom_epoch, z_order_epoch, bbox, center_x, center_y, role, scrubbed_name, source)`.
- **Pre-Injection Re-Verification**: Before `CLICK_ANCHOR` injects a click at `(cx, cy)`:
  - Re-query Z-order and window geometry.
  - Check `hit_test(cx, cy) == anchor.window_id` (catches newly spawned popups/modals or occluding windows!).
  - Check `window.geom_epoch == anchor.geom_epoch` (catches moved/resized/stale anchors!).
  - If mismatched, abort injection and return `QWM_ERR_OCCLUDED` or `QWM_ERR_STALE_ANCHOR` with the occluding window ID.

### 6.7 Hibernate, Restore & Speculative Branching + External Rollback Boundary
- Backends (probed at runtime, no silent fake fallback):
  1. **CRIU (`criu dump` / `criu pre-dump` / `criu restore`)**:
     - Incremental snapshots use `criu pre-dump` + `--prev-images-dir` + `--track-mem` (kernel soft-dirty page tracking) for multi-MiB delta dumps.
     - Speculative branches clone the checkpoint into a fresh **isolated Linux namespace** (`unshare --mount --net --pid --ipc --uts` + overlayfs copy-on-write root/workdir + loopback-only network), preventing branched execution from mutating host files, shared sockets, or external network services.
  2. **QEMU/KVM MicroVM (`savevm`/`loadvm` + `qcow2` backing-file CoW overlays)**:
     - Available when running a MicroVM guest image with `/dev/kvm`.
- **Explicit External Side-Effect Rollback Boundary**:
  - **Rolled back / isolated**: process memory, CPU registers, open anonymous fds, in-sandbox X11 window state, CoW overlay filesystem writes inside the sandbox workdir.
  - **NOT rolled back (out of boundary)**: external network RPCs/HTTP POSTs already transmitted to remote servers, external database commits, hardware/clock wall time, or host files mounted read-write outside the CoW overlay. Therefore speculative branches run with external network egress disabled (`--net` isolated loopback) and filesystem writes redirected to an ephemeral overlayfs upperdir.

---

## 7. Failure Semantics Table

| Failure Condition | Detection Mechanism | Deterministic Response | State Guarantee |
|---|---|---|---|
| Malformed IPC header / oversized payload | `qwm_proto_decode_hdr` (Frama-C proved) | `QWM_ERR_PROTO`, close/reset framing | No OOB read, no allocation |
| Integer overflow in `w * h * bpp` | `qwm_geom_calc_frame_size` (Frama-C proved) | `QWM_ERR_OVERFLOW` | Zero buffer allocation |
| Agent calls `POLICY_*` opcode | Channel role check in dispatcher | `QWM_ERR_EPERM` | Policy untouched, audit counter++ |
| Sensitive mask expired / window resized | `qwm_redact_check_policy` (Frama-C + CBMC) | `QWM_ERR_PRIVACY_STALE` or full-window black mask | Zero unredacted pixel exposure |
| Window destroyed mid-capture / settle | X11 `DestroyNotify` / `BadDrawable` | `QWM_ERR_NOENT` / `QWM_SETTLE_WINDOW_GONE` | Pixmap/Damage/Lease freed |
| Continuous animation during settle | `now >= t0 + timeout_ms` in `QUIET_WAIT` | `QWM_SETTLE_TIMEOUT` (`damage_count > 0`) | Distinct from `NO_CHANGE` |
| No visual change during settle | `now >= t0 + timeout_ms` in `ARMED` | `QWM_SETTLE_NO_CHANGE` (`damage_count == 0`) | Distinct from `TIMEOUT` |
| Popup occludes anchor before click | `qwm_geom_hit_test` pre-injection check | `QWM_ERR_OCCLUDED` (+ occluder wid) | Click aborted, no misclick |
| Single-focus app rejects MPX | XI2 focus verify / fallback path | Explicit serialization + `QWM_FLAG_FOCUS_DEGRADED` | Counted separately in stats |
| CRIU/KVM unavailable (e.g., unprivileged container without CAP_CHECKPOINT_RESTORE) | Real runtime capability probe | `QWM_ERR_UNSUPPORTED` + exact missing kernel/cap detail | Never faked as pass |

---

## 8. Verification & Acceptance Matrix

We strictly distinguish **four levels of assurance** and never conflate them:

| Level | Tooling | Scope & Properties Verified | Pass Criteria |
|---|---|---|---|
| **L1: Unbounded Deductive Proof** | **Frama-C WP** (`Why3` + `Z3`/`CVC4`/`CVC5`) + **ACSL** | Pure C17 core (`src/core/`): IPC header/length bounds, stride/offset/size overflow freedom, rect clipping bounds, redaction mask full-pixel coverage & in-bounds writes, pure state invariants | 100% of generated proof obligations (POs) proved `Valid`, `POs > 0`, 0 timeouts, 0 unproven goals; negative witness MUST fail proof |
| **L2: Abstract Interpretation** | **Frama-C Eva** | Whole-core absence of runtime errors (RTE: signed/unsigned overflow, division by zero, OOB pointer dereference, uninitialized reads) | 0 Eva alarms on production core harnesses; negative witness MUST trigger alarm |
| **L3: Bounded Model Checking** | **CBMC** (6.11.0) | Handle lifecycle FSM (ABA/UAF), input ownership & no cross-window delivery, `act_and_wait_settle` transition completeness, redaction fail-closed transitions | 0 failed assertions across bounded unwinding depths + unwinding assertions enabled; negative witness MUST produce counterexample trace |
| **L4: Static Analysis, Sanitizers & Fuzzing** | `gcc -Wall -Wextra -Werror -fanalyzer`, `cppcheck`, `ASan+UBSan`, **Clang libFuzzer** | All C sources: unit tests (normal/boundary/fault), coverage-guided fuzzing over IPC bytes, geometry/pixel buffers, event sequences, resource recycling | 0 compiler/analyzer/cppcheck/sanitizer errors; saved seeds, budgets, regression corpora; negative crash witness verified |
| **L5: End-to-End & 6-Dim Benchmarks** | Live `Xvfb`/`Xorg` + `qwmd` + real GUI apps + Chromium + CRIU | All 6 product capabilities + 3-way benchmark (`Debian+Xorg+XFCE` vs `Xvfb+Openbox` vs `Headless X11+qwm`, plus `qwm-x11-env:alpine` comparison) | Machine-readable JSON/CSV raw data, versions, sample counts, reproduction commands; gaps explicitly reported |

### Explicit Verification Assumptions & Boundaries
- Frama-C WP/Eva proofs assume standard C17 LP64/ILP32 integer semantics (`stdint.h`), caller-supplied valid pointers meeting `\valid` preconditions (enforced at the `src/sys/` boundary before calling `src/core/`), and non-overlapping source/dest pixel buffers where `\separated` is required.
- CBMC checks are bounded to configured unwinding limits (e.g., `K=16..32` event steps, `MAX_WINDOWS=4..8` slots); bounds are recorded explicitly in every CBMC report.
- Kernel syscalls (`epoll`, `memfd_create`, `sendmsg`, X11 server behavior, CRIU kernel checkpointing) lie outside pure-C deductive proofs and are validated at **L4/L5** via ASan/UBSan and real Linux/X11 end-to-end tests.

# AGENTS.md — qwm Verification-First Engineering Rules

This repository (`qwm`) is an ultra-lightweight, single-threaded, event-driven C17 X11 window scheduler ("Zero-DE" architecture) for headless AI Agent sandboxes. Every agent working in this repository MUST follow the rules below.

---

## 1. Architecture & Dependency Constraints

- **Language & footprint**: Strict C17 (`-std=c17`), minimal controllable dependencies.
  - `qwmd` links only against `libc` and minimal `libxcb` extensions (`DEPS.md`). Do NOT pull in GTK, Qt, GLib, C++, Rust, Python, Electron, or heavy media libraries into `qwmd`.
  - `libqwm.a` and the `qwm` CLI depend on `libc` only (zero X11 libraries).
- **Strict core / side-effect isolation** (`DESIGN.md`):
  - `src/core/` (`qwm_proto.c`, `qwm_geom.c`, `qwm_redact.c`, `qwm_state.c`) is **pure C17 deterministic logic**: zero syscalls, zero X11 calls, zero dynamic heap allocation on verified paths.
  - System/X11/external side effects stay isolated in `src/sys/`, `src/x11/`, `src/ext/`, `src/daemon/`, `src/client/`, and `src/cli/`.
  - Optional heavy adapters (`scripts/qwm-takeover-webrtc.py`, `scripts/qwm-atspi-helper.py`, `scripts/qwm-cdp-helper.py`, `scripts/qwm-kvm-snapshot.py`) run out-of-process only on demand and consume zero idle resources.

---

## 2. Verification-First Workflow (Mandatory Sequence)

Before modifying or adding any code, write down and review all five items in order:

1. **Specification & failure semantics**: Interfaces, trust boundaries, error codes, and deterministic failure behavior (aligned with `DESIGN.md`).
2. **Explicit invariants**: Memory/overflow bounds, lifecycle state invariants (ABA/UAF), privacy fail-closed rules, zero-idle-wakeup invariant, input isolation, and settle transition rules.
3. **Implementation-independent correctness criteria**: Product-semantic oracles defined from the user/protocol specification, NOT copied from implementation internals.
4. **Negative controls / mutations that MUST be caught**: Deliberate bugs, boundary violations, or mutated inputs proving the verification/test harness actually detects failure (non-vacuous checks).
5. **Performance benchmark plan (gated on correctness)**: Benchmark design, baselines, and metrics are defined upfront, but **benchmarks MUST ONLY be executed after correctness verification passes**. Never trade away or bypass correctness to hit a benchmark target.

### Phase 0 Gate & Co-Evolution

- **Before the first product feature**, establish the Phase 0 positive + negative witness gate (`verify/phase0/`, see `verify/phase0/README.md`) proving every checker (Frama-C WP, Frama-C Eva, CBMC, GCC `-fanalyzer` + Cppcheck, ASan/UBSan, Clang libFuzzer) passes valid witnesses and rejects real bugs.
- **For every subsequent feature or change**, evolve implementation, formal verification, unit tests (ASan/UBSan), fuzzing, and E2E **together in the same change**—never "implement first and verify later."

### Synchronization Rules for Core & ABI Changes

Any modification to `src/core/*` or shared ABI headers (`include/qwm/*`) MUST synchronously update:

- **ACSL contracts** (`requires`, `ensures`, `assigns`, loop invariants/variants, lemmas) in `src/core/*.c`;
- **Frama-C WP & Eva entrypoints**: `verify/framac/run_framac.sh` and `verify/framac/eva_core_harness.c`;
- **CBMC bounded model checking harnesses**: `verify/cbmc/cbmc_*.c` and `verify/cbmc/run_cbmc.sh`;
- **Unit & negative/regression tests**: `tests/unit/test_core.c` (`tests/unit/run_unit.sh`);
- **Fuzz targets, seeds & crash regressions**: `fuzz/fuzz_*.c`, `fuzz/seeds/`, `fuzz/regressions/`, and `fuzz/run_fuzz.sh`.

### Independent Product-Semantics Checks (Why Non-Vacuous Oracles Matter)

Memory safety or a zero exit code does NOT prove product correctness. Validate product semantics independently of the implementation—for example:

- **Stale frame ("旧帧")**: After a window resizes or repaints, assert updated dimensions, incremented `geom_epoch`, and fresh pixel values—not merely that capture returned an fd or non-empty PPM (which a cached old frame or unzeroed staging buffer could satisfy).
- **Missed redaction row ("漏遮一行")**: Checking only a single interior pixel of a sensitive rectangle misses off-by-one boundary defects (e.g., failing to mask the last row or column). Assert every pixel across the entire clipped sensitive rectangle (including all borders/corners) equals the fill pixel, and test fail-closed full-mask/reject on `geom_epoch` drift, expired TTL, and mask overflow.
- **Settle outcome distinction**: Independently verify `OBSERVED_QUIET`, `NO_CHANGE`, `TIMEOUT`, and `WINDOW_GONE`; never conflate `NO_CHANGE` with `TIMEOUT`, and never treat visual pixel quiet as proof of application logical completion.
- **Input isolation & pre-injection re-verification**: Verify actual text/clicks delivered inside every concurrent window (zero cross-window leakage) and verify click abortion (`QWM_ERR_OCCLUDED` / `QWM_ERR_STALE_ANCHOR`) when a popup appears or the target window moves.
- **Stub vs real capability**: Never treat a signaling stub (e.g., `webrtc-sdp-stub-or-mjpeg` without real ICE/DTLS/SRTP negotiation) or an unsupported/blocked snapshot probe as a passing capability.

---

## 3. Hard Prohibitions

An agent MUST NEVER:

1. **Weaken formal contracts** (`requires`/`ensures`/`assigns`/lemmas) or delete proof obligations just to make Frama-C WP/Eva pass.
2. **Narrow input domains** in verification harnesses, unit tests, or fuzzers to hide failing edge cases.
3. **Lower CBMC `--unwind` bounds** or disable `--unwinding-assertions`, `--bounds-check`, `--pointer-check`, `--signed-overflow-check`, or `--unsigned-overflow-check`.
4. **Skip required checks**, swallow errors (e.g., `|| true`, trailing `echo` masking earlier failures in Makefile recipes), or exclude failing/blocked capabilities (such as `cap6_snapshot_branch`) from aggregate E2E verdicts.
5. **Pass off stubs, placeholders, partial completions, blocked probes, or isolated mock/fixture tests as real product acceptance**.
6. **Auto-escalate container privileges** (e.g., adding `--privileged` or extra Linux capabilities in `scripts/check.sh`) to work around environment restrictions; report real environment blockers honestly instead.
7. **Cite historical results** (`VERIFY.md`, prior commits, or pre-existing `bench/results/*`) as verification evidence for new changes. Every new change requires fresh execution evidence.

---

## 4. Real Verification Commands

Unified and granular verification entrypoint (`scripts/check.sh`, uses host tools per stage when available or unprivileged `qwm-verify:bookworm` Docker image):

```bash
./scripts/check.sh          # Same as `all`: runs all 7 required stages in order
./scripts/check.sh all      # phase0 -> framac -> cbmc -> static -> unit -> fuzz -> e2e
./scripts/check.sh phase0   # Phase 0 positive + negative witnesses (verify/phase0/run_phase0.sh)
./scripts/check.sh framac   # Frama-C WP deductive proofs + Eva RTE (verify/framac/run_framac.sh)
./scripts/check.sh cbmc     # CBMC bounded model checking (verify/cbmc/run_cbmc.sh)
./scripts/check.sh static   # make static-check (GCC -fanalyzer + cppcheck)
./scripts/check.sh unit     # make test-unit (tests/unit/run_unit.sh under ASan + UBSan)
./scripts/check.sh fuzz     # Clang libFuzzer (fuzz/run_fuzz.sh, ASan + UBSan + regressions)
./scripts/check.sh e2e      # Live Xvfb + qwmd 6-capability E2E (tests/e2e/run_e2e.sh)
```

Additional commands:

```bash
# Build native binaries (qwmd, libc-only libqwm.a, qwm CLI)
make all

# Gate / harness regression tests (isolated temp fixtures; NOT product acceptance evidence)
python3 tests/test_verification_gates.py

# Optional host QEMU/KVM snapshot selftest (separate from container E2E; requires /dev/kvm)
python3 scripts/qwm-kvm-snapshot.py selftest --work-dir /tmp/qwm-kvm-test

# 6-dimension benchmarks (ONLY run after correctness gates pass)
./bench/run_all_benchmarks.sh
```

Gate behavior requirements:
- `./scripts/check.sh` and `./scripts/check.sh all` MUST run all 7 stages (`phase0`, `framac`, `cbmc`, `static`, `unit`, `fuzz`, `e2e`) without skipping.
- Each granular stage requires only its own dependencies.
- Missing required entrypoints, missing `src/core/*.c`, missing tools, failing checks, timeouts (`QWM_STAGE_TIMEOUT`), or skipped stages MUST name the failing stage and exact reason/missing item and exit non-zero.
- `tests/e2e/run_e2e.py` MUST validate all 6 expected capabilities (`cap1_idle_and_takeover`, `cap2_capture_and_mpx`, `cap3_act_and_wait_settle`, `cap4_privacy_redaction`, `cap5_semantic_anchors`, `cap6_snapshot_branch`). Missing, placeholder/stub, partial, blocked, or unsupported capabilities MUST NOT yield overall `passed: true` / exit 0, while preserving per-capability results and reasons.

---

## 5. Assurance Taxonomy & Delivery Reporting

Every delivery report MUST strictly distinguish the five levels of assurance and **NEVER extrapolate local formal proofs to whole-system security or correctness**:

| Category | Meaning in `qwm` | What It Proves / Does NOT Prove |
|---|---|---|
| **Deductive proof (演绎证明)** | Frama-C WP (`src/core/*.c`) | Unbounded over C17 integer values *given ACSL preconditions and C17 memory model*; does NOT prove `src/sys/`, X11, kernel, or out-of-process adapters. |
| **Abstract interpretation (抽象解释)** | Frama-C Eva (`eva_core_harness.c`) | Sound RTE over-approximation within the analyzed harness entry domain; depends on harness inputs/modeling. |
| **Bounded checking (有界检查)** | CBMC (`verify/cbmc/*.c`) | Exhaustive ONLY up to the recorded unwind depths and model sizes (`MAX_HANDLES`, `MAX_SLOTS`, `K`, etc.). |
| **Empirical testing (实测)** | Static analysis (`-fanalyzer`, `cppcheck`), ASan/UBSan unit tests, libFuzzer (finite runs/corpus), live E2E, benchmarks | Observes behavior on exercised paths/inputs/environments; does NOT prove absence of bugs on unexercised paths. |
| **Assumptions (假设)** | Trust & environment boundaries (`DESIGN.md`, `DEPS.md`) | Trusted Linux kernel/OS, local X11 server, `src/sys/` pointer/fd enforcement, external rollback boundary (external network RPCs/DBs/wall-clock are NOT rolled back). |

### Mandatory Delivery Checklist

Every delivery MUST explicitly report:

1. **Exact commands run and their exit codes** (from the current revision, never copied from `VERIFY.md` or older commits);
2. **Observed evidence** (proof obligation counts, Eva alarm counts, CBMC assertion counts and bounds, unit/fuzz/E2E verdicts and artifact paths);
3. **Premises & environment conditions** (host vs container image, tool versions, bounds/flags, temporary fixture vs real target);
4. **Assurance boundaries** (which layer covers which files/properties, and what remains outside formal proof);
5. **Uncovered items, GAPs, and blockers** (explicitly labeled as `GAP`, `BLOCKED`, or `FAIL`—e.g., CRIU kernel incompatibility, WebRTC signaling stub, missing host tools).

**Completion Rule**: If any required check failed, timed out, was skipped, or lacks fresh observed evidence, **do NOT declare completion or overall PASS**. Report exact status and blockers honestly.

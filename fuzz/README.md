# qwm Fuzzing Suite (libFuzzer + ASan + UBSan)

Continuous coverage-guided fuzzing for the pure C17 verified core (`src/core/*.c`).
All targets compile with `clang -std=c17 -O1 -g -fsanitize=fuzzer,address,undefined` and enforce both memory/UB safety and functional/security invariants on every execution.

## Targets

| Target | Source | Core Modules Covered | Key Invariants Checked |
| :--- | :--- | :--- | :--- |
| `fuzz_proto` | `fuzz/fuzz_proto.c` | `src/core/qwm_proto.c` | Header decode/encode round-trip byte identity; `qwm_proto_validate_frame_len` exact bounds; role authorization across `NONE`, `AGENT`, `HUMAN`, `POLICY`, and invalid roles; `AGENT` **never** passes policy, takeover, or snapshot opcodes. |
| `fuzz_geom_redact` | `fuzz/fuzz_geom_redact.c` | `src/core/qwm_geom.c`, `src/core/qwm_redact.c` | Overflow-safe frame layout, pixel offsets, rect clipping (with pixel-level oracle), tile atlas layout/slots, hit-test oracle; bounded 64×64 pixel redaction verifying masked pixels == `QWM_REDACT_FILL_PIXEL`, unmasked pixels untouched, fail-closed `REJECT`/`FULL_MASK` behavior, `zero_buffer` clearing, and zero remaining secret substrings after `scrub_text`. |
| `fuzz_state` | `fuzz/fuzz_state.c` | `src/core/qwm_state.c` | Arbitrary multi-step operation sequences across `qwm_handle_table_t`, `qwm_idle_fsm_t`, `qwm_input_router_t`, and `qwm_settle_fsm_t`, asserting all state invariants (ABA/UAF protection, `AGENT` cannot map `HUMAN_RAW`, zero-idle-wakeup, unique device ownership, anti-cross-window input routing, monotonic settle transitions and terminal immutability) after every step. |

## Seed Corpora

Tracked minimal seed inputs live under `fuzz/seeds/` (valid, boundary, and malformed inputs):

- `fuzz/seeds/proto/` — valid agent/human/policy/reply headers, max payload/fd boundary, truncated/bad-magic/bad-version/overflow headers.
- `fuzz/seeds/geom_redact/` — small frame redaction, `QWM_MAX_DIM` boundary, >32 mask overflow, stale/expired reject policy, zero/all-ones malformed inputs.
- `fuzz/seeds/state/` — handle alloc/map/unmap/free/ABA, channel isolation, input router MPX/fallback/cross-window, settle quiet/timeout/window-gone/idle-sync sequences.

`fuzz/run_fuzz.sh` copies seeds into a temporary runtime corpus under `build/fuzz/corpus/<target>/` before running libFuzzer, so tracked seed directories remain clean.

## Running Fuzzers

Recommended unified command (uses host toolchain or `qwm-verify:bookworm` container automatically):

```bash
./scripts/check.sh fuzz
```

Default deterministic budget per target:
- `-runs=20000`
- `-max_total_time=10`
- `-seed=1`

Override budgets for longer local campaigns:

```bash
QWM_FUZZ_RUNS=200000 QWM_FUZZ_MAX_TIME=120 ./scripts/check.sh fuzz
```

Logs for each target are written to:
- `build/fuzz/fuzz_proto.log`
- `build/fuzz/fuzz_geom_redact.log`
- `build/fuzz/fuzz_state.log`

Any crash, invariant abort, ASan error, or UBSan error fails the run with a non-zero exit code and stores the crashing input in `build/fuzz/crashes/<target>/`.

## Regression Workflow

See [`fuzz/regressions/README.md`](regressions/README.md) for how to minimize, archive, and permanently replay crash reproducers.

# Fuzz Regression Reproducers

This directory stores minimized crash/bug reproducers discovered by libFuzzer so they are replayed on every run of `./scripts/check.sh fuzz`.

## Directory Layout

Place reproducers under a subdirectory matching the target's seed name:

- `fuzz/regressions/proto/` — reproducers for `fuzz_proto`
- `fuzz/regressions/geom_redact/` — reproducers for `fuzz_geom_redact`
- `fuzz/regressions/state/` — reproducers for `fuzz_state`

## Workflow When a Crash Is Found

1. **Inspect the artifact** saved in `build/fuzz/crashes/<target>/crash-*` and the corresponding log in `build/fuzz/<target>.log`.
2. **Minimize the reproducer**:
   ```bash
   build/fuzz/<target> -minimize_crash=1 -max_total_time=30 \
       build/fuzz/crashes/<target>/crash-<hash>
   ```
3. **Archive the minimized input** in `fuzz/regressions/<seed_sub>/issue-<short-name>.bin`.
4. **Fix the underlying bug** in `src/core/`, and add a matching unit test and formal proof obligation if applicable.
5. **Verify**: run `./scripts/check.sh fuzz` — `fuzz/run_fuzz.sh` automatically replays every file in `fuzz/regressions/<seed_sub>/` before starting the fuzzing budget.

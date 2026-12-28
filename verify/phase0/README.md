# Phase 0 Verification Gate

Before any product feature is written, Phase 0 establishes a working, non-vacuous verification harness and proves that **every checker catches real bugs**:

| Layer | Positive Witness (MUST PASS) | Negative Witness (MUST FAIL) | Script |
|---|---|---|---|
| **Frama-C WP (ACSL deductive proof)** | `framac_pos.c` (`p0_calc_frame_bytes`, >0 POs, 100% proved) | `framac_neg.c` (`uint32_t` overflow wraparound rejected by Z3) | `verify/phase0/run_phase0.sh` |
| **Frama-C Eva (abstract interpretation)** | `framac_pos.c` (0 alarms) | Covered by WP overflow rejection + core Eva harnesses | `verify/phase0/run_phase0.sh` |
| **CBMC (bounded model checking)** | `cbmc_pos.c` (handle lifecycle FSM, 0 violations) | `cbmc_neg.c` (UAF `MAPPED -> UNUSED` with `refcount > 0` yields trace) | `verify/phase0/run_phase0.sh` |
| **Static + Unit + ASan/UBSan** | `unit_san_pos.c` (`-fanalyzer`, `cppcheck`, ASan/UBSan) | `unit_san_neg.c` (1-byte heap OOB caught by ASan) | `verify/phase0/run_phase0.sh` |
| **Coverage-Guided Fuzzing (libFuzzer)** | `fuzz_pos.c` (2000 runs, 0 crashes) | `fuzz_neg.c` (`"QWM!"` triggers ASan crash + saved artifact) | `verify/phase0/run_phase0.sh` |

Run:
```bash
./scripts/check.sh phase0
```

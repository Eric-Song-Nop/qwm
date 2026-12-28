#!/usr/bin/env python3
"""
Isolated regression tests for qwm verification gates:
- scripts/check.sh (all / no-arg, granular stages, per-stage deps, Docker path,
  no --privileged escalation, missing entrypoints/core/tools, failures, timeouts)
- Makefile (static-check & test-unit error propagation and missing-input failure)
- tests/e2e/run_e2e.py (6-capability completeness, cap6 non-exclusion,
  placeholder/stub/partial/blocked/unsupported rejection with preserved detail)

NOTE: These tests run strictly in temporary isolated fixtures with stubbed
subcommands/tools. They verify gate enforcement logic only and MUST NOT be
cited as real product verification evidence.
"""
import importlib.util
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
CHECK_SH = os.path.join(REPO_ROOT, "scripts", "check.sh")
MAKEFILE = os.path.join(REPO_ROOT, "Makefile")
RUN_E2E_PY = os.path.join(REPO_ROOT, "tests", "e2e", "run_e2e.py")

ALL_STAGES = ("phase0", "framac", "cbmc", "static", "unit", "fuzz", "e2e")
EXPECTED_E2E_CAPS = (
    "cap1_idle_and_takeover",
    "cap2_capture_and_mpx",
    "cap3_act_and_wait_settle",
    "cap4_privacy_redaction",
    "cap5_semantic_anchors",
    "cap6_snapshot_branch",
)

STAGE_OWN_TOOLS = {
    "phase0": ("bash", "frama-c", "why3", "z3", "cvc4", "cbmc", "gcc", "clang", "cppcheck"),
    "framac": ("bash", "frama-c", "why3", "z3", "cvc4"),
    "cbmc": ("bash", "cbmc"),
    "static": ("make", "gcc", "cppcheck"),
    "unit": ("make", "bash", "gcc"),
    "fuzz": ("bash", "clang"),
    "e2e": ("bash", "make", "gcc", "pkg-config", "python3", "Xvfb", "xdotool"),
}

ALL_FAKE_TOOLS = (
    "frama-c",
    "why3",
    "z3",
    "cvc4",
    "cbmc",
    "gcc",
    "clang",
    "cppcheck",
    "pkg-config",
    "Xvfb",
    "xdotool",
)

# Real system utilities linked into minimal isolated PATHs so tests don't leak host docker/tools
BASE_SYS_UTILS = ("bash", "sh", "make", "mkdir", "dirname", "id", "sleep", "timeout", "python3")


def load_run_e2e_module():
    spec = importlib.util.spec_from_file_location("qwm_run_e2e", RUN_E2E_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def write_executable(path, content):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(content)
    st = os.stat(path)
    os.chmod(path, st.st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def link_sys_util(bin_dir, name):
    real = shutil.which(name)
    if not real:
        raise RuntimeError(f"Required test utility '{name}' not found on host")
    dst = os.path.join(bin_dir, name)
    if not os.path.exists(dst):
        os.symlink(real, dst)


def make_fixture(
    root_dir,
    stage_behaviors=None,
    gcc_behavior="exit 0",
    cppcheck_behavior="exit 0",
    include_tools=None,
    include_mock_docker=False,
):
    """
    Create an isolated qwm workspace copy containing real scripts/check.sh and
    Makefile, minimal src/core/stub.c, recording stage entrypoints, and a
    controlled PATH directory.
    """
    stage_behaviors = stage_behaviors or {}
    ws = os.path.join(root_dir, "ws")
    bin_dir = os.path.join(root_dir, "bin")
    call_log = os.path.join(root_dir, "calls.log")
    docker_log = os.path.join(root_dir, "docker.log")
    home_dir = os.path.join(root_dir, "home")
    os.makedirs(ws, exist_ok=True)
    os.makedirs(bin_dir, exist_ok=True)
    os.makedirs(home_dir, exist_ok=True)

    # Copy real gate files under test
    os.makedirs(os.path.join(ws, "scripts"), exist_ok=True)
    shutil.copy2(CHECK_SH, os.path.join(ws, "scripts", "check.sh"))
    os.chmod(os.path.join(ws, "scripts", "check.sh"), 0o755)
    shutil.copy2(MAKEFILE, os.path.join(ws, "Makefile"))

    # Minimal core source & required helper files
    os.makedirs(os.path.join(ws, "src", "core"), exist_ok=True)
    with open(os.path.join(ws, "src", "core", "qwm_proto.c"), "w", encoding="utf-8") as f:
        f.write("int qwm_dummy_core(void) { return 0; }\n")

    os.makedirs(os.path.join(ws, "verify", "framac"), exist_ok=True)
    with open(os.path.join(ws, "verify", "framac", "eva_core_harness.c"), "w", encoding="utf-8") as f:
        f.write("int main(void) { return 0; }\n")

    os.makedirs(os.path.join(ws, "tests", "e2e"), exist_ok=True)
    with open(os.path.join(ws, "tests", "e2e", "run_e2e.py"), "w", encoding="utf-8") as f:
        f.write("# stub marker for fixture\n")

    stage_scripts = {
        "phase0": os.path.join(ws, "verify", "phase0", "run_phase0.sh"),
        "framac": os.path.join(ws, "verify", "framac", "run_framac.sh"),
        "cbmc": os.path.join(ws, "verify", "cbmc", "run_cbmc.sh"),
        "unit": os.path.join(ws, "tests", "unit", "run_unit.sh"),
        "fuzz": os.path.join(ws, "fuzz", "run_fuzz.sh"),
        "e2e": os.path.join(ws, "tests", "e2e", "run_e2e.sh"),
    }
    for stage, script_path in stage_scripts.items():
        extra = stage_behaviors.get(stage, "exit 0")
        write_executable(
            script_path,
            f"#!/usr/bin/env bash\n"
            f"set -euo pipefail\n"
            f"echo '{stage}' >> '{call_log}'\n"
            f"{extra}\n",
        )

    # Populate controlled bin_dir
    for util in BASE_SYS_UTILS:
        if include_tools is None or util in include_tools or util in ("sh", "mkdir", "dirname", "id", "sleep", "timeout"):
            link_sys_util(bin_dir, util)

    tools_to_create = ALL_FAKE_TOOLS if include_tools is None else [t for t in ALL_FAKE_TOOLS if t in include_tools]
    for tool in tools_to_create:
        tool_path = os.path.join(bin_dir, tool)
        if tool == "gcc":
            write_executable(
                tool_path,
                f"#!/bin/sh\n"
                f"echo 'static:gcc' >> '{call_log}'\n"
                f"{gcc_behavior}\n",
            )
        elif tool == "cppcheck":
            write_executable(
                tool_path,
                f"#!/bin/sh\n"
                f"echo 'static:cppcheck' >> '{call_log}'\n"
                f"{cppcheck_behavior}\n",
            )
        elif tool == "why3":
            write_executable(
                tool_path,
                "#!/bin/sh\n"
                "if [ \"${1:-}\" = 'config' ] && [ \"${2:-}\" = 'detect' ]; then\n"
                "    : > \"${HOME}/.why3.conf\"\n"
                "fi\n"
                "exit 0\n",
            )
        else:
            write_executable(tool_path, "#!/bin/sh\nexit 0\n")

    if include_mock_docker:
        write_executable(
            os.path.join(bin_dir, "docker"),
            f"#!/bin/sh\n"
            f"printf '%s\\n' \"$*\" >> '{docker_log}'\n"
            f"echo 'docker' >> '{call_log}'\n"
            f"exit 0\n",
        )

    env = {
        "PATH": bin_dir,
        "HOME": home_dir,
        "LANG": "C",
    }
    return ws, env, call_log, docker_log


def read_lines(path):
    if not os.path.exists(path):
        return []
    with open(path, "r", encoding="utf-8") as f:
        return [line.strip() for line in f if line.strip()]


class TestCheckScriptGates(unittest.TestCase):
    def test_no_args_and_all_run_all_seven_stages_in_order(self):
        expected_calls = [
            "phase0",
            "framac",
            "cbmc",
            "static:gcc",
            "static:cppcheck",
            "unit",
            "fuzz",
            "e2e",
        ]
        for args in ([], ["all"]):
            with self.subTest(args=args), tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
                ws, env, call_log, _ = make_fixture(td)
                p = subprocess.run(
                    ["bash", "scripts/check.sh", *args],
                    cwd=ws,
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(p.returncode, 0, f"stderr={p.stderr}\nstdout={p.stdout}")
                self.assertEqual(read_lines(call_log), expected_calls)
                self.assertIn("all 7/7 stages passed", p.stdout)

    def test_granular_stages_only_require_own_dependencies(self):
        for stage in ALL_STAGES:
            with self.subTest(stage=stage), tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
                # Include ONLY this stage's own tools (and no docker, no other stage tools)
                own = set(STAGE_OWN_TOOLS[stage])
                ws, env, call_log, _ = make_fixture(td, include_tools=own, include_mock_docker=False)
                p = subprocess.run(
                    [shutil.which("bash"), "scripts/check.sh", stage],
                    cwd=ws,
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(p.returncode, 0, f"stage={stage} stderr={p.stderr}\nstdout={p.stdout}")
                expected = ["static:gcc", "static:cppcheck"] if stage == "static" else [stage]
                self.assertEqual(read_lines(call_log), expected)

    def test_unknown_empty_and_extra_args_fail_exit_2(self):
        for args in (["bogus"], [""], ["phase0", "unit"]):
            with self.subTest(args=args), tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
                ws, env, call_log, _ = make_fixture(td)
                p = subprocess.run(
                    ["bash", "scripts/check.sh", *args],
                    cwd=ws,
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(p.returncode, 2, f"args={args} stderr={p.stderr}")
                self.assertIn("Usage:", p.stderr)
                self.assertEqual(read_lines(call_log), [])

    def test_docker_fallback_never_adds_privileged_or_cap_add(self):
        for stage, missing_tool in (("cbmc", "cbmc"), ("e2e", "Xvfb")):
            with self.subTest(stage=stage), tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
                own = set(STAGE_OWN_TOOLS[stage]) - {missing_tool}
                ws, env, call_log, docker_log = make_fixture(td, include_tools=own, include_mock_docker=True)
                p = subprocess.run(
                    [shutil.which("bash"), "scripts/check.sh", stage],
                    cwd=ws,
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(p.returncode, 0, f"stage={stage} stderr={p.stderr}\nstdout={p.stdout}")
                self.assertEqual(read_lines(call_log), ["docker"])
                docker_invocations = read_lines(docker_log)
                self.assertEqual(len(docker_invocations), 1)
                argv_str = docker_invocations[0]
                self.assertIn("run --rm", argv_str)
                self.assertIn("qwm-verify:bookworm", argv_str)
                self.assertNotIn("--privileged", argv_str)
                self.assertNotIn("--cap-add", argv_str)

    def test_missing_host_tool_without_docker_reports_stage_and_tool(self):
        with tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
            own = set(STAGE_OWN_TOOLS["cbmc"]) - {"cbmc"}
            ws, env, call_log, _ = make_fixture(td, include_tools=own, include_mock_docker=False)
            p = subprocess.run(
                [shutil.which("bash"), "scripts/check.sh", "cbmc"],
                cwd=ws,
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("[check:cbmc]", p.stderr)
            self.assertIn("cbmc", p.stderr)
            self.assertIn("docker", p.stderr)
            self.assertEqual(read_lines(call_log), [])

    def test_missing_each_required_entrypoint_fails_all_without_skipping(self):
        cases = [
            ("verify/phase0/run_phase0.sh", "phase0", []),
            ("verify/framac/run_framac.sh", "framac", ["phase0"]),
            ("verify/framac/eva_core_harness.c", "framac", ["phase0"]),
            ("verify/cbmc/run_cbmc.sh", "cbmc", ["phase0", "framac"]),
            ("Makefile", "static", ["phase0", "framac", "cbmc"]),
            ("tests/unit/run_unit.sh", "unit", ["phase0", "framac", "cbmc", "static:gcc", "static:cppcheck"]),
            ("fuzz/run_fuzz.sh", "fuzz", ["phase0", "framac", "cbmc", "static:gcc", "static:cppcheck", "unit"]),
            ("tests/e2e/run_e2e.sh", "e2e", ["phase0", "framac", "cbmc", "static:gcc", "static:cppcheck", "unit", "fuzz"]),
            ("tests/e2e/run_e2e.py", "e2e", ["phase0", "framac", "cbmc", "static:gcc", "static:cppcheck", "unit", "fuzz"]),
        ]
        for rel_path, expected_stage, expected_prior_calls in cases:
            with self.subTest(missing=rel_path), tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
                ws, env, call_log, _ = make_fixture(td)
                os.remove(os.path.join(ws, rel_path))
                p = subprocess.run(
                    ["bash", "scripts/check.sh", "all"],
                    cwd=ws,
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(p.returncode, 0, f"missing {rel_path} must fail")
                self.assertIn(f"[check:{expected_stage}]", p.stderr)
                self.assertIn(rel_path, p.stderr)
                self.assertEqual(read_lines(call_log), expected_prior_calls)

    def test_missing_or_empty_core_sources_fails(self):
        for remove_dir in (True, False):
            with self.subTest(remove_dir=remove_dir), tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
                ws, env, call_log, _ = make_fixture(td)
                if remove_dir:
                    shutil.rmtree(os.path.join(ws, "src", "core"))
                else:
                    os.remove(os.path.join(ws, "src", "core", "qwm_proto.c"))

                # In `all`, phase0 runs, then framac fails immediately on missing src/core
                p = subprocess.run(
                    ["bash", "scripts/check.sh", "all"],
                    cwd=ws,
                    env=env,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(p.returncode, 0)
                self.assertIn("[check:framac]", p.stderr)
                self.assertIn("src/core", p.stderr)
                self.assertEqual(read_lines(call_log), ["phase0"])

                # Every core-dependent granular stage also fails with diagnostic
                for stage in ("framac", "cbmc", "static", "unit", "fuzz", "e2e"):
                    pg = subprocess.run(
                        ["bash", "scripts/check.sh", stage],
                        cwd=ws,
                        env=env,
                        capture_output=True,
                        text=True,
                    )
                    self.assertNotEqual(pg.returncode, 0, f"stage={stage} must fail without core sources")
                    self.assertIn(f"[check:{stage}]", pg.stderr)
                    self.assertIn("src/core", pg.stderr)

    def test_subcommand_failure_propagates_code_and_reports_stage(self):
        with tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
            ws, env, call_log, _ = make_fixture(td, stage_behaviors={"cbmc": "exit 7"})
            p = subprocess.run(
                ["bash", "scripts/check.sh", "all"],
                cwd=ws,
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(p.returncode, 7)
            self.assertIn("[check:cbmc] FAIL", p.stderr)
            self.assertIn("exit 7", p.stderr)
            self.assertIn("not_run=[static unit fuzz e2e]", p.stderr)
            self.assertEqual(read_lines(call_log), ["phase0", "framac", "cbmc"])

    def test_stage_timeout_fails_with_124_and_diagnostic(self):
        with tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
            ws, env, call_log, _ = make_fixture(td, stage_behaviors={"fuzz": "sleep 5"})
            env["QWM_STAGE_TIMEOUT"] = "1"
            t0 = time.monotonic()
            p = subprocess.run(
                ["bash", "scripts/check.sh", "fuzz"],
                cwd=ws,
                env=env,
                capture_output=True,
                text=True,
            )
            elapsed = time.monotonic() - t0
            self.assertEqual(p.returncode, 124)
            self.assertLess(elapsed, 4.5)
            self.assertIn("[check:fuzz] FAIL", p.stderr)
            self.assertIn("timed out", p.stderr)
            self.assertEqual(read_lines(call_log), ["fuzz"])

    def test_child_timeout_exit_code_124_diagnosed(self):
        with tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
            ws, env, call_log, _ = make_fixture(td, stage_behaviors={"cbmc": "exit 124"})
            p = subprocess.run(
                ["bash", "scripts/check.sh", "cbmc"],
                cwd=ws,
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(p.returncode, 124)
            self.assertIn("[check:cbmc] FAIL", p.stderr)
            self.assertIn("timed out", p.stderr)
            self.assertEqual(read_lines(call_log), ["cbmc"])

        # Also verify QWM_STAGE_TIMEOUT enforces 124 even through make-backed stage (`unit`)
        with tempfile.TemporaryDirectory(prefix="qwm-gate-") as td:
            ws, env, call_log, _ = make_fixture(td, stage_behaviors={"unit": "sleep 5"})
            env["QWM_STAGE_TIMEOUT"] = "1"
            p2 = subprocess.run(
                ["bash", "scripts/check.sh", "unit"],
                cwd=ws,
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(p2.returncode, 124)
            self.assertIn("[check:unit] FAIL", p2.stderr)
            self.assertIn("timed out", p2.stderr)
            self.assertEqual(read_lines(call_log), ["unit"])


class TestMakefileErrorPropagation(unittest.TestCase):
    def test_static_check_fails_when_gcc_analyzer_fails(self):
        with tempfile.TemporaryDirectory(prefix="qwm-make-") as td:
            ws, env, call_log, _ = make_fixture(
                td,
                gcc_behavior="echo 'simulated analyzer error' >&2; exit 1",
                cppcheck_behavior="exit 0",
            )
            p = subprocess.run(["make", "static-check"], cwd=ws, env=env, capture_output=True, text=True)
            self.assertNotEqual(p.returncode, 0)
            self.assertNotIn("PASS: static-check", p.stdout)
            # Must abort before running cppcheck
            self.assertEqual(read_lines(call_log), ["static:gcc"])

    def test_static_check_fails_when_cppcheck_fails(self):
        with tempfile.TemporaryDirectory(prefix="qwm-make-") as td:
            ws, env, call_log, _ = make_fixture(
                td,
                gcc_behavior="exit 0",
                cppcheck_behavior="echo 'simulated cppcheck error' >&2; exit 1",
            )
            p = subprocess.run(["make", "static-check"], cwd=ws, env=env, capture_output=True, text=True)
            self.assertNotEqual(p.returncode, 0)
            self.assertNotIn("PASS: static-check", p.stdout)
            self.assertEqual(read_lines(call_log), ["static:gcc", "static:cppcheck"])

    def test_static_check_fails_when_sources_missing(self):
        with tempfile.TemporaryDirectory(prefix="qwm-make-") as td:
            ws, env, call_log, _ = make_fixture(td)
            shutil.rmtree(os.path.join(ws, "src"))
            p = subprocess.run(["make", "static-check"], cwd=ws, env=env, capture_output=True, text=True)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn("src/core/*.c", p.stderr)
            self.assertNotIn("PASS:", p.stdout)
            self.assertEqual(read_lines(call_log), [])

    def test_unit_fails_when_runner_or_core_missing_or_failing(self):
        with tempfile.TemporaryDirectory(prefix="qwm-make-") as td:
            ws, env, call_log, _ = make_fixture(td)
            os.remove(os.path.join(ws, "tests", "unit", "run_unit.sh"))
            p1 = subprocess.run(["make", "test-unit"], cwd=ws, env=env, capture_output=True, text=True)
            self.assertNotEqual(p1.returncode, 0)
            self.assertIn("tests/unit/run_unit.sh", p1.stderr)

        with tempfile.TemporaryDirectory(prefix="qwm-make-") as td:
            ws, env, call_log, _ = make_fixture(td)
            shutil.rmtree(os.path.join(ws, "src", "core"))
            p2 = subprocess.run(["make", "test-unit"], cwd=ws, env=env, capture_output=True, text=True)
            self.assertNotEqual(p2.returncode, 0)
            self.assertIn("src/core/*.c", p2.stderr)
            self.assertEqual(read_lines(call_log), [])

        with tempfile.TemporaryDirectory(prefix="qwm-make-") as td:
            ws, env, call_log, _ = make_fixture(td, stage_behaviors={"unit": "exit 5"})
            p3 = subprocess.run(["make", "test-unit"], cwd=ws, env=env, capture_output=True, text=True)
            self.assertNotEqual(p3.returncode, 0)
            self.assertEqual(read_lines(call_log), ["unit"])


class TestE2EReportEvaluation(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.e2e = load_run_e2e_module()

    def _all_pass_report(self):
        return {
            "capabilities": {
                cap: {"verdict": "PASS", "detail": f"{cap} ok"}
                for cap in EXPECTED_E2E_CAPS
            }
        }

    def _run_cli_eval(self, report_obj):
        with tempfile.TemporaryDirectory(prefix="qwm-e2e-eval-") as td:
            path = os.path.join(td, "report.json")
            with open(path, "w", encoding="utf-8") as f:
                json.dump(report_obj, f)
            p = subprocess.run(
                [sys.executable, RUN_E2E_PY, "--evaluate-json", path],
                capture_output=True,
                text=True,
            )
            parsed = json.loads(p.stdout)
            return p.returncode, parsed, p.stderr

    def test_all_six_capabilities_pass(self):
        rc, out, stderr = self._run_cli_eval(self._all_pass_report())
        self.assertEqual(rc, 0, stderr)
        self.assertTrue(out["passed"])
        self.assertEqual(out["verdict"], "PASS")
        self.assertEqual(out["missing_capabilities"], [])
        self.assertEqual(out["non_passing_capabilities"], {})

    def test_missing_any_expected_capability_fails(self):
        for missing_cap in EXPECTED_E2E_CAPS:
            with self.subTest(missing=missing_cap):
                rep = self._all_pass_report()
                del rep["capabilities"][missing_cap]
                rc, out, stderr = self._run_cli_eval(rep)
                self.assertEqual(rc, 1)
                self.assertFalse(out["passed"])
                self.assertEqual(out["verdict"], "FAIL")
                self.assertEqual(out["missing_capabilities"], [missing_cap])
                self.assertIn(missing_cap, out["non_passing_capabilities"])
                self.assertEqual(out["non_passing_capabilities"][missing_cap]["verdict"], "MISSING")
                self.assertIn(missing_cap, stderr)

    def test_cap6_non_pass_states_never_excluded_and_preserve_details(self):
        non_pass_cases = [
            ("BLOCKED_ENV", {"blocked": True, "missing_requirement": "CAP_CHECKPOINT_RESTORE"}),
            ("CRIU_UNSUPPORTED_USE_KVM", {"unsupported": True, "detail": "CRIU 3.17 vDSO mismatch"}),
            ("PARTIAL_CRIU", {"partial": True, "reason": "restore failed"}),
            ("FAIL", {"reason": "branch isolation failed"}),
        ]
        for verdict, extra in non_pass_cases:
            with self.subTest(cap6_verdict=verdict):
                rep = self._all_pass_report()
                rep["capabilities"]["cap6_snapshot_branch"] = {"verdict": verdict, "probe": {"backend": 0}, **extra}
                rc, out, stderr = self._run_cli_eval(rep)
                self.assertEqual(rc, 1)
                self.assertFalse(out["passed"])
                self.assertEqual(out["verdict"], "FAIL")
                self.assertIn("cap6_snapshot_branch", out["non_passing_capabilities"])
                self.assertEqual(out["non_passing_capabilities"]["cap6_snapshot_branch"]["verdict"], verdict)
                # Preserve original per-capability results and reasons
                self.assertEqual(out["capabilities"]["cap6_snapshot_branch"]["probe"], {"backend": 0})
                self.assertTrue(out["non_passing_capabilities"]["cap6_snapshot_branch"]["reason"])
                self.assertIn("cap6_snapshot_branch", stderr)

    def test_placeholder_stub_partial_blocked_unsupported_cannot_pass(self):
        # 1. Non-PASS verdicts for cap1 (e.g., WebRTC stub)
        rep = self._all_pass_report()
        rep["capabilities"]["cap1_idle_and_takeover"] = {
            "verdict": "PARTIAL_STUB",
            "stub": True,
            "idle_and_lifecycle_passed": True,
            "reason": "WebRTC /webrtc/offer signaling stub",
        }
        rc, out, _ = self._run_cli_eval(rep)
        self.assertEqual(rc, 1)
        self.assertFalse(out["passed"])
        self.assertIn("cap1_idle_and_takeover", out["non_passing_capabilities"])
        self.assertTrue(out["capabilities"]["cap1_idle_and_takeover"]["idle_and_lifecycle_passed"])

        # 2. Contradictory PASS + gap flag must also fail
        for flag in ("placeholder", "stub", "partial", "blocked", "unsupported", "skipped"):
            with self.subTest(flag=flag):
                rep2 = self._all_pass_report()
                rep2["capabilities"]["cap1_idle_and_takeover"][flag] = True
                rc2, out2, _ = self._run_cli_eval(rep2)
                self.assertEqual(rc2, 1)
                self.assertFalse(out2["passed"])
                self.assertIn("cap1_idle_and_takeover", out2["non_passing_capabilities"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

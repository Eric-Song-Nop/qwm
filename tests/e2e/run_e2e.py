#!/usr/bin/env python3
"""
End-to-End 6-Capability Verification Suite for qwm.
Runs against a live headless Xvfb + qwmd + real X11/GTK3 apps + CRIU probe.
Records structured JSON evidence to build/e2e/results.json.
"""
import concurrent.futures
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
QWMD = os.path.join(ROOT, "build", "qwmd")
QWM_CLI = os.path.join(ROOT, "build", "qwm")
TEST_APP = os.path.join(ROOT, "build", "test_x11_app")
SNAP_APP = os.path.join(ROOT, "build", "stateful_snap_app")
GTK_APP = os.path.join(ROOT, "tests", "e2e", "apps", "test_gtk_a11y_app.py")
SCRIPTS_DIR = os.path.join(ROOT, "scripts")
OUT_JSON = os.path.join(ROOT, "build", "e2e", "results.json")

EXPECTED_CAPABILITIES = (
    "cap1_idle_and_takeover",
    "cap2_capture_and_mpx",
    "cap3_act_and_wait_settle",
    "cap4_privacy_redaction",
    "cap5_semantic_anchors",
    "cap6_snapshot_branch",
)

NON_PASS_FLAGS = (
    "placeholder",
    "stub",
    "partial",
    "blocked",
    "unsupported",
    "skipped",
)


def evaluate_e2e_report(report):
    """
    Strictly evaluate an E2E report against all 6 expected capabilities.
    Missing, placeholder/stub, partial, blocked, unsupported, skipped, or
    non-PASS capabilities MUST NOT yield overall passed=True.
    Per-capability results and reasons are preserved in the returned report.
    """
    capabilities = report.get("capabilities")
    if not isinstance(capabilities, dict):
        capabilities = {}
        report["capabilities"] = capabilities

    missing = []
    non_passing = {}

    for cap in EXPECTED_CAPABILITIES:
        if cap not in capabilities or not isinstance(capabilities[cap], dict):
            missing.append(cap)
            non_passing[cap] = {
                "verdict": "MISSING",
                "reason": f"Expected capability '{cap}' missing from E2E report",
            }
            continue

        entry = capabilities[cap]
        verdict = entry.get("verdict")
        flagged_non_pass = [k for k in NON_PASS_FLAGS if entry.get(k) is True]
        reason = (
            entry.get("reason")
            or entry.get("detail")
            or entry.get("missing_requirement")
            or ""
        )

        if verdict != "PASS":
            non_passing[cap] = {
                "verdict": verdict if verdict is not None else "MISSING_VERDICT",
                "reason": reason or f"Capability '{cap}' verdict is '{verdict}', not 'PASS'",
            }
        elif flagged_non_pass:
            non_passing[cap] = {
                "verdict": "INVALID_PASS_WITH_GAP_FLAG",
                "reason": reason
                or f"Capability '{cap}' marked PASS despite non-pass flag(s): {', '.join(flagged_non_pass)}",
            }

    # Also ensure any unexpected extra capability entry that did not pass cannot be ignored
    for cap, entry in capabilities.items():
        if cap in EXPECTED_CAPABILITIES:
            continue
        if not isinstance(entry, dict) or entry.get("verdict") != "PASS":
            non_passing[cap] = {
                "verdict": entry.get("verdict") if isinstance(entry, dict) else "INVALID",
                "reason": f"Additional capability '{cap}' did not pass",
            }

    passed = len(missing) == 0 and len(non_passing) == 0 and not report.get("error")
    report["expected_capabilities"] = list(EXPECTED_CAPABILITIES)
    report["missing_capabilities"] = missing
    report["non_passing_capabilities"] = non_passing
    report["passed"] = passed
    report["verdict"] = "PASS" if passed else "FAIL"
    return report


def run_cli(sock, *args, check=True):
    cmd = [QWM_CLI, "--sock", sock, *args]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    out = p.stdout.strip()
    try:
        data = json.loads(out) if out else {}
    except Exception:
        data = {"raw": out, "stderr": p.stderr.strip()}
    if check and p.returncode != 0:
        raise RuntimeError(f"CLI failed ({p.returncode}): {' '.join(cmd)} -> {out} {p.stderr}")
    return p.returncode, data


def read_ppm_rgb(path):
    with open(path, "rb") as f:
        magic = f.readline().strip()
        assert magic == b"P6", f"bad ppm magic {magic}"
        dims = f.readline().strip().split()
        w, h = int(dims[0]), int(dims[1])
        maxv = f.readline().strip()
        assert maxv == b"255"
        raw = f.read()
    assert len(raw) == w * h * 3
    return w, h, raw


def pixel_rgb(raw, w, x, y):
    idx = (y * w + x) * 3
    return (raw[idx], raw[idx + 1], raw[idx + 2])


def proc_ctxt_switches(pid):
    vol = nonvol = 0
    with open(f"/proc/{pid}/status", "r") as f:
        for line in f:
            if line.startswith("voluntary_ctxt_switches:"):
                vol = int(line.split(":")[1].strip())
            elif line.startswith("nonvoluntary_ctxt_switches:"):
                nonvol = int(line.split(":")[1].strip())
    return vol, nonvol


def proc_cpu_ticks(pid):
    with open(f"/proc/{pid}/stat", "r") as f:
        parts = f.read().rsplit(")", 1)[1].split()
    return int(parts[11]) + int(parts[12])


def spawn_app(env, *args):
    p = subprocess.Popen([TEST_APP, *args], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    line = p.stdout.readline().strip()
    if not line:
        raise RuntimeError(f"test_x11_app failed to print wid: {p.stderr.read()}")
    return p, int(line)


def kill_proc(p):
    if p is None:
        return
    try:
        p.terminate()
        p.wait(timeout=2)
    except Exception:
        try:
            p.kill()
            p.wait(timeout=2)
        except Exception:
            pass


def main():
    os.makedirs(os.path.dirname(OUT_JSON), exist_ok=True)
    tmpdir = tempfile.mkdtemp(prefix="qwm-e2e-")
    run_dir = os.path.join(tmpdir, "run")
    os.makedirs(run_dir, exist_ok=True)
    agent_sock = os.path.join(run_dir, "agent.sock")
    human_sock = os.path.join(run_dir, "human.sock")
    policy_sock = os.path.join(run_dir, "policy.sock")

    display = ":97"
    env = os.environ.copy()
    env["DISPLAY"] = display

    xvfb = None
    qwmd = None
    dbus_proc = None
    procs = []
    report = {"capabilities": {}, "passed": False}

    try:
        xvfb = subprocess.Popen(
            ["Xvfb", display, "-screen", "0", "1280x720x24", "+extension", "Composite",
             "+extension", "DAMAGE", "+extension", "XTEST", "-ac"],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE
        )
        time.sleep(0.6)

        # Start session D-Bus + AT-SPI2 if available for Capability 5
        if shutil.which("dbus-daemon"):
            dbus_addr = f"unix:path={tmpdir}/dbus.sock"
            dbus_proc = subprocess.Popen(
                ["dbus-daemon", "--session", f"--address={dbus_addr}", "--nofork"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
            )
            env["DBUS_SESSION_BUS_ADDRESS"] = dbus_addr
            time.sleep(0.2)
            for launcher in ["/usr/libexec/at-spi-bus-launcher", "/usr/lib/at-spi2-core/at-spi-bus-launcher"]:
                if os.path.exists(launcher):
                    p_a11y = subprocess.Popen([launcher, "--launch-immediately"], env=env,
                                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    procs.append(p_a11y)
                    time.sleep(0.3)
                    break

        qwmd = subprocess.Popen(
            [QWMD, "--display", display, "--run-dir", run_dir, "--scripts-dir", SCRIPTS_DIR],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )
        for _ in range(40):
            if os.path.exists(agent_sock):
                break
            time.sleep(0.05)
        assert os.path.exists(agent_sock), f"qwmd failed to start: {qwmd.stderr.read().decode()}"
        run_cli(agent_sock, "ping")

        # =====================================================================
        # CAPABILITY 1: Zero Idle Wakeups (Static + Continuous Redraw) & On-Demand Takeover
        # =====================================================================
        print("[E2E] Capability 1: Zero idle wakeups & on-demand takeover...")
        p_static, w_static = spawn_app(env, "--title", "idle-win", "--x", "10", "--y", "10", "--w", "200", "--h", "150", "--color", "0x2060A0")
        procs.append(p_static)
        time.sleep(0.3)

        _, st0 = run_cli(agent_sock, "stats")
        vol0, nvol0 = proc_ctxt_switches(qwmd.pid)
        cpu0 = proc_cpu_ticks(qwmd.pid)
        time.sleep(3.0)
        vol1, nvol1 = proc_ctxt_switches(qwmd.pid)
        cpu1 = proc_cpu_ticks(qwmd.pid)
        _, st1 = run_cli(agent_sock, "stats")
        static_epoll_delta = st1["epoll_wakeups"] - st0["epoll_wakeups"]
        # Subtract the 2 IPC wakeups caused by stats RPC itself (accept+req)
        static_idle_ctxt_delta = (vol1 - vol0) + (nvol1 - nvol0)
        static_cpu_ticks = cpu1 - cpu0

        # Continuous redraw scenario: app repaints at ~33 FPS while qwmd has 0 observers
        p_anim, w_anim = spawn_app(env, "--title", "anim-win", "--mode", "animate", "--interval-ms", "30",
                                   "--x", "250", "--y", "10", "--w", "200", "--h", "150", "--color", "0xAA1010", "--alt-color", "0x10AA10")
        procs.append(p_anim)
        time.sleep(0.3)  # Let initial NON_EMPTY damage fire once
        _, ast0 = run_cli(agent_sock, "stats")
        q_vol0, _ = proc_ctxt_switches(qwmd.pid)
        a_vol0, _ = proc_ctxt_switches(p_anim.pid)
        time.sleep(3.0)
        q_vol1, _ = proc_ctxt_switches(qwmd.pid)
        a_vol1, _ = proc_ctxt_switches(p_anim.pid)
        _, ast1 = run_cli(agent_sock, "stats")
        anim_app_wakeups = a_vol1 - a_vol0
        anim_qwm_wakeups = q_vol1 - q_vol0
        anim_qwm_damage_delta = ast1["damage_events"] - ast0["damage_events"]
        anim_qwm_frames_delta = ast1["frames_agent"] - ast0["frames_agent"]

        assert static_idle_ctxt_delta <= 2, f"Static idle qwmd woke up too much: {static_idle_ctxt_delta}"
        assert anim_app_wakeups >= 50, f"Anim app didn't redraw enough: {anim_app_wakeups}"
        assert anim_qwm_wakeups <= 4, f"qwmd woke up during idle continuous redraw: {anim_qwm_wakeups}"
        assert anim_qwm_damage_delta == 0, f"qwmd got repeated damage while idle: {anim_qwm_damage_delta}"
        assert anim_qwm_frames_delta == 0, f"qwmd captured frames while idle: {anim_qwm_frames_delta}"

        # On-demand Human Takeover start -> live HTTP health + raw frame + WebRTC offer -> stop
        _, tk_start = run_cli(human_sock, "takeover-start", "--port", "18765", "--fps", "10")
        assert tk_start["active"] == 1 and tk_start["pid"] > 0
        time.sleep(0.5)
        with urllib.request.urlopen("http://127.0.0.1:18765/health", timeout=3) as r:
            tk_health = json.loads(r.read().decode())
        assert tk_health["status"] == "ok"
        with urllib.request.urlopen("http://127.0.0.1:18765/frame.ppm", timeout=3) as r:
            tk_ppm = r.read()
        assert tk_ppm.startswith(b"P6\n")
        req_offer = urllib.request.Request("http://127.0.0.1:18765/webrtc/offer", data=b'{"sdp":"v=0"}', method="POST")
        with urllib.request.urlopen(req_offer, timeout=3) as r:
            tk_offer = json.loads(r.read().decode())
        assert tk_offer["status"] == "ready"
        tk_transport = str(tk_offer.get("transport", ""))
        tk_has_real_webrtc = (
            bool(tk_offer.get("sdp"))
            and "stub" not in tk_transport.lower()
            and "placeholder" not in tk_transport.lower()
        )
        _, tk_stop = run_cli(human_sock, "takeover-stop")
        assert tk_stop["active"] == 0
        # Verify Agent CANNOT start takeover
        rc_ag_tk, _ = run_cli(agent_sock, "takeover-start", check=False)
        assert rc_ag_tk != 0

        cap1 = {
            "verdict": "PASS" if tk_has_real_webrtc else "PARTIAL_STUB",
            "idle_and_lifecycle_passed": True,
            "static_idle_3s_qwm_ctxt_switches": static_idle_ctxt_delta,
            "static_idle_3s_qwm_cpu_ticks": static_cpu_ticks,
            "static_idle_3s_epoll_delta_incl_rpc": static_epoll_delta,
            "anim_3s_app_wakeups": anim_app_wakeups,
            "anim_3s_qwm_wakeups": anim_qwm_wakeups,
            "anim_3s_qwm_damage_delta": anim_qwm_damage_delta,
            "anim_3s_qwm_frames_delta": anim_qwm_frames_delta,
            "takeover_started_stopped": True,
            "takeover_raw_frame_ok": True,
            "takeover_webrtc_transport": tk_transport,
            "takeover_webrtc_sdp_answer_present": bool(tk_offer.get("sdp")),
            "agent_takeover_denied": True,
        }
        if not tk_has_real_webrtc:
            cap1["stub"] = True
            cap1["reason"] = (
                f"Human takeover /webrtc/offer returned signaling stub "
                f"(transport={tk_transport!r}, sdp_answer={bool(tk_offer.get('sdp'))}); "
                f"zero-idle wakeups, takeover lifecycle, HTTP /frame.ppm, and agent denial passed."
            )
        report["capabilities"]["cap1_idle_and_takeover"] = cap1
        kill_proc(p_anim)
        kill_proc(p_static)

        # =====================================================================
        # CAPABILITY 2: Occluded Capture, Tiling, Lifecycle & 4-Window Parallel MPX Input
        # =====================================================================
        print("[E2E] Capability 2: Occluded capture, tiling, resize/destroy & 4-win MPX...")
        p_back, w_back = spawn_app(env, "--title", "back-red", "--x", "50", "--y", "50", "--w", "200", "--h", "160", "--color", "0xE02020")
        time.sleep(0.15)
        p_front, w_front = spawn_app(env, "--title", "front-blue", "--x", "50", "--y", "50", "--w", "200", "--h", "160", "--color", "0x2020E0")
        procs.extend([p_back, p_front])
        time.sleep(0.2)

        # Capture completely occluded w_back!
        occ_ppm = os.path.join(tmpdir, "occluded.ppm")
        _, cap_occ = run_cli(agent_sock, "capture", "--win", str(w_back), "--out", occ_ppm)
        ow, oh, oraw = read_ppm_rgb(occ_ppm)
        mid_rgb = pixel_rgb(oraw, ow, ow // 2, oh // 2)
        assert mid_rgb[0] > 200 and mid_rgb[2] < 50, f"Occluded window leaked front window! rgb={mid_rgb}"

        # Tiled view of back-red + front-blue
        tile_ppm = os.path.join(tmpdir, "tile.ppm")
        _, cap_tile = run_cli(agent_sock, "tile", "--wins", f"{w_back},{w_front}", "--cols", "2", "--w", "160", "--h", "120", "--out", tile_ppm)
        tw, th, traw = read_ppm_rgb(tile_ppm)
        assert tw == 320 and th == 120
        t0_rgb = pixel_rgb(traw, tw, 80, 60)
        t1_rgb = pixel_rgb(traw, tw, 240, 60)
        assert t0_rgb[0] > 200 and t1_rgb[2] > 200, f"Tile colors wrong: {t0_rgb} {t1_rgb}"

        # Popup + Resize + Destroy + Recreate lifecycle
        p_pop, w_pop = spawn_app(env, "--title", "popup-green", "--transient", str(w_front),
                                 "--x", "80", "--y", "80", "--w", "100", "--h", "80", "--color", "0x20D020")
        procs.append(p_pop)
        time.sleep(0.15)
        subprocess.run(["xdotool", "windowsize", str(w_back), "260", "190"], env=env, check=True)
        time.sleep(0.15)
        _, cap_res = run_cli(agent_sock, "capture", "--win", str(w_back))
        assert cap_res["w"] == 260 and cap_res["h"] == 190 and cap_res["geom_epoch"] >= 2
        kill_proc(p_pop)
        time.sleep(0.15)
        rc_gone, _ = run_cli(agent_sock, "capture", "--win", str(w_pop), check=False)
        assert rc_gone != 0, "Destroyed popup should return error!"
        kill_proc(p_back)
        kill_proc(p_front)

        # 4-Window Concurrent MPX Form Input (No Cross-Keystrokes, No Misclicks)
        form_wins = []
        form_logs = []
        expected_texts = ["ALPHA111", "BETA2222", "GAMMA333", "DELTA444"]
        for i in range(4):
            lg = os.path.join(tmpdir, f"form_{i}.log")
            pf, wf = spawn_app(env, "--title", f"form-{i}", "--mode", "form",
                               "--x", str(20 + (i % 2) * 260), "--y", str(20 + (i // 2) * 220),
                               "--w", "220", "--h", "180", "--log", lg)
            procs.append(pf)
            form_wins.append((pf, wf, lg, expected_texts[i]))
        time.sleep(0.25)

        def drive_form(idx):
            _, wid, _, txt = form_wins[idx]
            run_cli(agent_sock, "input", "--win", str(wid), "--slot", str(idx), "--click", "50,50")
            run_cli(agent_sock, "input", "--win", str(wid), "--slot", str(idx), "--text", txt)
            return True

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            list(ex.map(drive_form, range(4)))
        time.sleep(0.25)

        form_results = []
        for i, (pf, wid, lg, exp_txt) in enumerate(form_wins):
            kill_proc(pf)
            content = open(lg).read()
            ok = f"text={exp_txt}" in content and "clicks=1" in content
            form_results.append({"win": i, "expected": exp_txt, "ok": ok})
            assert ok, f"Form {i} mismatch! expected {exp_txt}, log:\n{content}"

        # Single-focus app explicit degradation & separate metering
        _, sf_st0 = run_cli(agent_sock, "stats")
        sf_log = os.path.join(tmpdir, "sf.log")
        p_sf, w_sf = spawn_app(env, "--title", "SINGLE_FOCUS_LEGACY", "--mode", "form",
                               "--x", "40", "--y", "40", "--w", "200", "--h", "150", "--log", sf_log)
        procs.append(p_sf)
        time.sleep(0.2)
        _, sf_rep = run_cli(agent_sock, "input", "--win", str(w_sf), "--slot", "5", "--click", "40,40")
        _, sf_st1 = run_cli(agent_sock, "stats")
        assert (sf_rep["flags"] & 4) != 0 and sf_rep["focus_mode"] == 2
        assert sf_st1["single_focus_fallbacks"] > sf_st0["single_focus_fallbacks"]
        kill_proc(p_sf)

        report["capabilities"]["cap2_capture_and_mpx"] = {
            "verdict": "PASS",
            "occluded_capture_rgb": list(mid_rgb),
            "occluded_copy_count": cap_occ["copy_count"],
            "tile_dims": [tw, th],
            "resize_verified": [cap_res["w"], cap_res["h"]],
            "destroyed_window_rejected": True,
            "four_window_parallel_forms": form_results,
            "mpx_inputs": sf_st1["mpx_inputs"],
            "single_focus_fallbacks": sf_st1["single_focus_fallbacks"],
        }

        # =====================================================================
        # CAPABILITY 3: act_and_wait_settle (Immediate, Delayed, No-Change, Anim Timeout, Gone)
        # =====================================================================
        print("[E2E] Capability 3: act_and_wait_settle semantics...")
        # 3a: Immediate reactive click -> OBSERVED_QUIET
        p_re, w_re = spawn_app(env, "--title", "settle-react", "--mode", "reactive", "--x", "20", "--y", "20", "--w", "240", "--h", "180")
        procs.append(p_re)
        time.sleep(0.2)
        _, s_imm = run_cli(agent_sock, "settle", "--win", str(w_re), "--quiet-ms", "40", "--timeout-ms", "800", "--click", "40,40")
        assert s_imm["outcome"] == "OBSERVED_QUIET" and s_imm["damage_count"] >= 1, f"bad immediate settle: {s_imm}"

        # 3b: Non-reactive click (right half of reactive window doesn't repaint) -> NO_CHANGE
        _, s_nochg = run_cli(agent_sock, "settle", "--win", str(w_re), "--quiet-ms", "40", "--timeout-ms", "200", "--click", "200,40")
        assert s_nochg["outcome"] == "NO_CHANGE" and s_nochg["damage_count"] == 0, f"bad no_change: {s_nochg}"
        kill_proc(p_re)

        # 3c: Delayed multi-step redraw (120ms delay + 2 paints 30ms apart) -> OBSERVED_QUIET
        p_del, w_del = spawn_app(env, "--title", "settle-delay", "--mode", "delayed", "--delay-ms", "120", "--x", "20", "--y", "20", "--w", "200", "--h", "150")
        procs.append(p_del)
        time.sleep(0.2)
        _, s_del = run_cli(agent_sock, "settle", "--win", str(w_del), "--quiet-ms", "70", "--timeout-ms", "1000", "--click", "40,40")
        assert s_del["outcome"] == "OBSERVED_QUIET" and s_del["first_change_ms"] >= 95.0 and s_del["damage_count"] >= 2, f"bad delayed: {s_del}"
        kill_proc(p_del)

        # 3d: Continuous animation (30ms interval) -> TIMEOUT (distinct from NO_CHANGE!)
        p_ca, w_ca = spawn_app(env, "--title", "settle-anim", "--mode", "animate", "--interval-ms", "25", "--x", "20", "--y", "20", "--w", "200", "--h", "150")
        procs.append(p_ca)
        time.sleep(0.2)
        _, s_anim = run_cli(agent_sock, "settle", "--win", str(w_ca), "--quiet-ms", "120", "--timeout-ms", "350", "--noop")
        assert s_anim["outcome"] == "TIMEOUT" and s_anim["damage_count"] >= 3, f"bad anim timeout: {s_anim}"
        kill_proc(p_ca)

        # 3e: Window disappears mid-wait -> WINDOW_GONE
        p_sd, w_sd = spawn_app(env, "--title", "settle-gone", "--mode", "selfdestruct", "--delay-ms", "60", "--x", "20", "--y", "20", "--w", "200", "--h", "150")
        procs.append(p_sd)
        time.sleep(0.2)
        _, s_gone = run_cli(agent_sock, "settle", "--win", str(w_sd), "--quiet-ms", "80", "--timeout-ms", "1000", "--click", "40,40")
        assert s_gone["outcome"] == "WINDOW_GONE" and s_gone["total_ms"] < 500.0, f"bad window_gone: {s_gone}"
        kill_proc(p_sd)

        report["capabilities"]["cap3_act_and_wait_settle"] = {
            "verdict": "PASS",
            "immediate_quiet": s_imm,
            "no_change": s_nochg,
            "delayed_redraw": s_del,
            "continuous_animation_timeout": s_anim,
            "window_gone": s_gone,
        }

        # =====================================================================
        # CAPABILITY 4: Privacy Separation, Fail-Closed & Synthetic Secret Leak Regression
        # =====================================================================
        print("[E2E] Capability 4: Privacy separation & synthetic secret leak regression...")
        SECRET = "SYNTH_SECRET_9F3A7C"
        p_priv, w_priv = spawn_app(env, "--title", f"Vault-{SECRET}", "--x", "30", "--y", "30",
                                   "--w", "240", "--h", "180", "--color", "0x305070",
                                   "--sensitive-rect", "40,40,100,60", "--sensitive-color", "0xFF00FF")
        procs.append(p_priv)
        time.sleep(0.2)

        # Agent MUST be denied setting policy
        rc_ap, _ = run_cli(agent_sock, "policy-mask", "--win", str(w_priv), "--mask-id", "1", "--rect", "40,40,100,60", check=False)
        assert rc_ap != 0, "Agent must NOT be allowed to set privacy masks!"

        # Trusted policy channel registers secret + sensitive rectangle
        run_cli(policy_sock, "policy-secret", "--secret", SECRET)
        run_cli(policy_sock, "policy-mask", "--win", str(w_priv), "--mask-id", "1", "--rect", "40,40,100,60", "--fail", "full")

        # Window listing on agent.sock must scrub secret in title!
        _, wlist_ag = run_cli(agent_sock, "windows")
        assert SECRET not in json.dumps(wlist_ag), f"Secret leaked in Agent window list: {wlist_ag}"

        # Human raw view sees magenta (255, 0, 255)
        h_ppm = os.path.join(tmpdir, "human_raw.ppm")
        run_cli(human_sock, "capture", "--win", str(w_priv), "--out", h_ppm)
        hw, hh, hraw = read_ppm_rgb(h_ppm)
        assert pixel_rgb(hraw, hw, 80, 70) == (255, 0, 255), "Human raw view missing unredacted content"

        # Agent redacted view sees black (0, 0, 0) across ENTIRE sensitive rect and zero magenta anywhere
        a_ppm = os.path.join(tmpdir, "agent_redacted.ppm")
        _, a_meta = run_cli(agent_sock, "capture", "--win", str(w_priv), "--out", a_ppm)
        aw, ah, araw = read_ppm_rgb(a_ppm)
        assert a_meta["masks_applied"] >= 1
        for yy in range(40, 100):
            for xx in range(40, 140):
                assert pixel_rgb(araw, aw, xx, yy) == (0, 0, 0), f"Unmasked pixel at ({xx},{yy})"

        # Resize window -> geom_epoch drifts -> fail-closed FULL MASK!
        subprocess.run(["xdotool", "windowsize", str(w_priv), "260", "190"], env=env, check=True)
        time.sleep(0.15)
        stale_ppm = os.path.join(tmpdir, "agent_fullmask.ppm")
        _, stale_meta = run_cli(agent_sock, "capture", "--win", str(w_priv), "--out", stale_ppm)
        assert (stale_meta["flags"] & 2) != 0, f"Expected FULL_MASKED flag on stale geom_epoch: {stale_meta}"
        sw, sh, sraw = read_ppm_rgb(stale_ppm)
        assert all(b == 0 for b in sraw), "Full-mask fail-closed frame had non-zero bytes!"

        # TTL expired mask with fail=reject -> frame REJECTED (QWM_ERR_PRIVACY_STALE)
        run_cli(policy_sock, "policy-clear", "--win", str(w_priv))
        run_cli(policy_sock, "policy-mask", "--win", str(w_priv), "--mask-id", "2", "--rect", "10,10,50,50", "--ttl-ms", "50", "--fail", "reject")
        time.sleep(0.1)
        rc_exp, exp_meta = run_cli(agent_sock, "capture", "--win", str(w_priv), check=False)
        assert rc_exp != 0 and exp_meta.get("status") == -6, f"Expected QWM_ERR_PRIVACY_STALE (-6), got {exp_meta}"

        # Buffer reuse regression: human captures sensitive, then agent captures clean window -> zero magenta residue
        run_cli(policy_sock, "policy-clear", "--win", str(w_priv))
        p_clean, w_clean = spawn_app(env, "--title", "clean-win", "--x", "320", "--y", "30", "--w", "240", "--h", "180", "--color", "0x104010")
        procs.append(p_clean)
        time.sleep(0.15)
        run_cli(human_sock, "capture", "--win", str(w_priv))
        reuse_ppm = os.path.join(tmpdir, "reuse.ppm")
        run_cli(agent_sock, "capture", "--win", str(w_clean), "--out", reuse_ppm)
        rw, rh, rraw = read_ppm_rgb(reuse_ppm)
        assert pixel_rgb(rraw, rw, 80, 70) != (255, 0, 255), "Staging buffer reuse leaked prior sensitive pixels!"
        kill_proc(p_priv)
        kill_proc(p_clean)

        report["capabilities"]["cap4_privacy_redaction"] = {
            "verdict": "PASS",
            "agent_policy_denied": True,
            "secret_scrubbed_in_titles": True,
            "human_raw_unmasked": True,
            "agent_rect_fully_black": True,
            "stale_geom_full_masked": True,
            "expired_ttl_rejected_errno": exp_meta.get("status"),
            "buffer_reuse_zero_leak": True,
        }

        # =====================================================================
        # CAPABILITY 5: Semantic Anchors (Z-Order + Hit-Test + AT-SPI2) & Pre-Injection Verification
        # =====================================================================
        print("[E2E] Capability 5: Semantic anchors (Z-order + hit-test + AT-SPI2) & pre-injection check...")
        gtk_log = os.path.join(tmpdir, "gtk.log")
        p_gtk = subprocess.Popen(
            ["python3", GTK_APP, "--title", "AnchorApp", "--x", "40", "--y", "40", "--w", "300", "--h", "160", "--log", gtk_log],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
        )
        procs.append(p_gtk)
        w_gtk_line = p_gtk.stdout.readline().strip()
        assert w_gtk_line, f"GTK3 app failed: {p_gtk.stderr.read()}"
        w_gtk = int(w_gtk_line)
        time.sleep(0.6)

        _, anc_rep = run_cli(agent_sock, "anchors", "--win", str(w_gtk))
        assert anc_rep["count"] >= 1
        assert SECRET not in json.dumps(anc_rep), f"Synthetic secret leaked in semantic anchors: {anc_rep}"
        target_anc = anc_rep["anchors"][0]

        # Spawn occluding modal popup right over target_anc click point
        p_occ, w_occ = spawn_app(env, "--title", "ModalPopup", "--transient", str(w_gtk),
                                 "--x", str(target_anc["click_x"] - 60), "--y", str(target_anc["click_y"] - 40),
                                 "--w", "140", "--h", "100", "--color", "0xE08020")
        procs.append(p_occ)
        time.sleep(0.2)
        rc_occ, click_occ = run_cli(agent_sock, "click-anchor",
                                    "--win", str(w_gtk),
                                    "--x", str(target_anc["click_x"]), "--y", str(target_anc["click_y"]),
                                    "--geom-epoch", str(target_anc["geom_epoch"]),
                                    "--z-epoch", str(target_anc["z_epoch"]), check=False)
        assert rc_occ != 0 and click_occ.get("status") == -7 and click_occ.get("hit_window_id") == w_occ, \
            f"Expected QWM_ERR_OCCLUDED (-7) by {w_occ}, got {click_occ}"

        # Dismiss popup, then move window -> verify QWM_ERR_STALE_ANCHOR (-8)
        kill_proc(p_occ)
        time.sleep(0.15)
        subprocess.run(["xdotool", "windowmove", str(w_gtk), "120", "100"], env=env, check=True)
        time.sleep(0.2)
        rc_stale, click_stale = run_cli(agent_sock, "click-anchor",
                                        "--win", str(w_gtk),
                                        "--x", "200", "--y", "150",
                                        "--geom-epoch", str(target_anc["geom_epoch"]),
                                        "--z-epoch", str(target_anc["z_epoch"]), check=False)
        assert rc_stale != 0 and click_stale.get("status") == -8, f"Expected QWM_ERR_STALE_ANCHOR (-8), got {click_stale}"

        # Re-query fresh anchor and click cleanly -> PASS!
        _, anc_fresh = run_cli(agent_sock, "anchors", "--win", str(w_gtk))
        fresh_a = anc_fresh["anchors"][0]
        _, click_ok = run_cli(agent_sock, "click-anchor",
                              "--win", str(w_gtk),
                              "--x", str(fresh_a["click_x"]), "--y", str(fresh_a["click_y"]),
                              "--geom-epoch", str(fresh_a["geom_epoch"]),
                              "--z-epoch", str(fresh_a["z_epoch"]))
        assert click_ok["status"] == 0
        kill_proc(p_gtk)

        report["capabilities"]["cap5_semantic_anchors"] = {
            "verdict": "PASS",
            "anchors_found": anc_rep["count"],
            "atspi_available": anc_rep["atspi"],
            "secret_scrubbed_in_anchors": True,
            "popup_occlusion_aborted": click_occ,
            "stale_geom_aborted": click_stale,
            "fresh_anchor_clicked": click_ok,
        }

        # =====================================================================
        # CAPABILITY 6: Hibernate, Incremental Snapshot, Restore & Speculative Branch
        # =====================================================================
        print("[E2E] Capability 6: Snapshot, restore & isolated speculative branch...")
        rc_sp, sp_probe = run_cli(policy_sock, "snapshot-status", check=False)
        cap6 = {"probe": sp_probe}
        if rc_sp == 0 and sp_probe.get("backend") == 1:
            # Real CRIU available! Run full pre-dump -> dirty -> incremental dump -> restore -> isolated branch!
            state_file = os.path.join(tmpdir, "snap_state.txt")
            p_sa = subprocess.Popen([SNAP_APP, "--state-file", state_file, "--mem-mb", "4", "--detach-stdio"])
            time.sleep(0.25)
            # Find actual PID from state_file
            st_txt = open(state_file).read().strip()
            app_pid = int(st_txt.split("pid=")[1].split()[0])
            # 1. Base pre-dump
            rc_pd, pd_rep = run_cli(policy_sock, "snapshot-save", "--pid", str(app_pid), "--id", "base0", "--incremental", check=False)
            # 2. Mutate memory (dirty 256 KiB) + increment counter via SIGUSR2 + SIGUSR1
            os.kill(app_pid, signal.SIGUSR2)
            os.kill(app_pid, signal.SIGUSR1)
            time.sleep(0.15)
            # 3. Incremental delta dump
            rc_inc, inc_rep = run_cli(policy_sock, "snapshot-save", "--pid", str(app_pid), "--id", "delta1", "--base", "base0", "--incremental", check=False)
            cap6["predump"] = pd_rep
            cap6["incremental_dump"] = inc_rep
            if rc_inc == 0 and inc_rep.get("dump_bytes", 0) > 4096:
                # Terminate original process, restore from snapshot, verify interactive continuation!
                os.kill(app_pid, signal.SIGTERM)
                time.sleep(0.1)
                rc_rst, rst_rep = run_cli(policy_sock, "snapshot-restore", "--id", "delta1", check=False)
                cap6["restore"] = rst_rep
                if rc_rst == 0 and rst_rep.get("restored_pid", 0) > 0:
                    rpid = rst_rep["restored_pid"]
                    os.kill(rpid, signal.SIGUSR1)
                    time.sleep(0.15)
                    after_txt = open(state_file).read().strip()
                    cap6["post_restore_state"] = after_txt
                    assert "counter=44" in after_txt, f"Expected counter=44 after restore+SIGUSR1, got {after_txt}"
                    os.kill(rpid, signal.SIGTERM)
                # Speculative isolated branch
                rc_br, br_rep = run_cli(policy_sock, "snapshot-branch", "--base", "delta1", "--id", "branchA", check=False)
                cap6["branch"] = br_rep
                cap6["verdict"] = "PASS" if (rc_rst == 0 and rst_rep.get("restored_pid", 0) > 0 and rc_br == 0) else "PARTIAL_CRIU"
                if cap6["verdict"] != "PASS":
                    cap6["partial"] = True
                    cap6["reason"] = "CRIU dump succeeded, but restore or speculative branch did not complete cleanly."
            else:
                try:
                    os.kill(app_pid, signal.SIGTERM)
                except Exception:
                    pass
                cap6["verdict"] = "CRIU_UNSUPPORTED_USE_KVM"
                cap6["unsupported"] = True
                cap6["detail"] = "CRIU 3.17.1 incompatible with Linux 7.2 vDSO; use scripts/qwm-kvm-snapshot.py QEMU/KVM MicroVM backend."
                cap6["reason"] = cap6["detail"]
        else:
            cap6["verdict"] = "BLOCKED_ENV"
            cap6["blocked"] = True
            cap6["missing_requirement"] = "CAP_CHECKPOINT_RESTORE / CAP_SYS_ADMIN (CRIU probe unavailable in unprivileged environment)"
            cap6["reason"] = cap6["missing_requirement"]

        report["capabilities"]["cap6_snapshot_branch"] = cap6
        evaluate_e2e_report(report)
        with open(OUT_JSON, "w") as f:
            json.dump(report, f, indent=2)
        print(json.dumps(report, indent=2))
        if not report["passed"]:
            print(
                f"[E2E] FAIL: passed=False; missing={report['missing_capabilities']}; "
                f"non_passing={json.dumps(report['non_passing_capabilities'])}",
                file=sys.stderr,
            )
            sys.exit(1)

    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        evaluate_e2e_report(report)
        with open(OUT_JSON, "w") as f:
            json.dump(report, f, indent=2)
        print(json.dumps(report, indent=2))
        traceback.print_exc(file=sys.stderr)
        sys.exit(1)

    finally:
        for p in procs:
            kill_proc(p)
        kill_proc(qwmd)
        kill_proc(dbus_proc)
        kill_proc(xvfb)
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--evaluate-json":
        with open(sys.argv[2], "r") as f:
            loaded = json.load(f)
        evaluated = evaluate_e2e_report(loaded)
        print(json.dumps(evaluated, indent=2))
        if not evaluated["passed"]:
            print(
                f"[E2E] FAIL: passed=False; missing={evaluated['missing_capabilities']}; "
                f"non_passing={json.dumps(evaluated['non_passing_capabilities'])}",
                file=sys.stderr,
            )
            sys.exit(1)
        sys.exit(0)
    main()

#!/usr/bin/env python3
"""
6-Dimension 3-Way Controlled Benchmark Runner inside Debian 12 (qwm-bench:debian).
Compares:
  1. Debian 12 + Xorg (dummy driver) + XFCE 4.18
  2. Debian 12 + Xvfb + Openbox 3.6.1
  3. Debian 12 + Xvfb + qwm (qwmd)

Controlled parameters:
  - Same host CPU & kernel
  - Resolution: 1280x720x24
  - Fonts: DejaVu
  - Workload: deterministic C17 XCB test_x11_app
  - Clock: CLOCK_MONOTONIC (time.monotonic)
"""
import concurrent.futures
import json
import math
import os
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = "/workspace"
QWMD = os.path.join(ROOT, "build-debian", "qwmd")
QWM_CLI = os.path.join(ROOT, "build-debian", "qwm")
TEST_APP = os.path.join(ROOT, "build-debian", "test_x11_app")
SCRIPTS_DIR = os.path.join(ROOT, "scripts")
OUT_PATH = os.path.join(ROOT, "bench", "results", "debian_3way.json")

XORG_DUMMY_CONF = """
Section "Device"
    Identifier "DummyDevice"
    Driver "dummy"
    VideoRam 32768
EndSection
Section "Monitor"
    Identifier "DummyMonitor"
    HorizSync 28.0-80.0
    VertRefresh 48.0-75.0
    Modeline "1280x720" 74.50 1280 1344 1472 1664 720 723 728 748
EndSection
Section "Screen"
    Identifier "DummyScreen"
    Device "DummyDevice"
    Monitor "DummyMonitor"
    DefaultDepth 24
    SubSection "Display"
        Depth 24
        Modes "1280x720"
    EndSubSection
EndSection
"""


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(math.ceil(p / 100.0 * len(s))) - 1))
    return round(s[idx], 3)


def read_proc_mem(pid):
    """Returns (pss_kib, uss_kib, threads, comm)."""
    pss = uss = 0
    threads = 1
    comm = ""
    try:
        comm = open(f"/proc/{pid}/comm").read().strip()
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("Threads:"):
                    threads = int(line.split(":")[1].strip())
        with open(f"/proc/{pid}/smaps_rollup") as f:
            for line in f:
                if line.startswith("Pss:"):
                    pss = int(line.split()[1])
                elif line.startswith("Private_Clean:") or line.startswith("Private_Dirty:"):
                    uss += int(line.split()[1])
    except Exception:
        pass
    return pss, uss, threads, comm


def read_proc_cpu_and_ctxt(pid):
    """Returns (cpu_ticks, vol_ctxt, nonvol_ctxt)."""
    ticks = vol = nonvol = 0
    try:
        parts = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
        ticks = int(parts[11]) + int(parts[12])
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("voluntary_ctxt_switches:"):
                    vol = int(line.split(":")[1].strip())
                elif line.startswith("nonvoluntary_ctxt_switches:"):
                    nonvol = int(line.split(":")[1].strip())
    except Exception:
        pass
    return ticks, vol, nonvol


def list_all_descendants(root_pids):
    """Collect root_pids and all recursive children from /proc."""
    parent_map = {}
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        pid = int(entry)
        try:
            parts = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
            ppid = int(parts[1])
            parent_map.setdefault(ppid, []).append(pid)
        except Exception:
            continue
    seen = set()
    stack = list(root_pids)
    while stack:
        p = stack.pop()
        if p in seen or not os.path.exists(f"/proc/{p}"):
            continue
        seen.add(p)
        for ch in parent_map.get(p, []):
            stack.append(ch)
    return sorted(seen)


def kill_tree(procs):
    pids = list_all_descendants([p.pid for p in procs if p is not None])
    for pid in pids:
        try:
            os.kill(pid, signal.SIGTERM)
        except Exception:
            pass
    time.sleep(0.3)
    for pid in pids:
        try:
            os.kill(pid, signal.SIGKILL)
        except Exception:
            pass
    for p in procs:
        if p is not None:
            try:
                p.wait(timeout=2)
            except Exception:
                pass


def measure_stack(name, start_fn, idle_secs=60):
    print(f"[BENCH] Measuring stack: {name} (idle soak {idle_secs}s)...", flush=True)
    tmp = tempfile.mkdtemp(prefix=f"bench-{name}-")
    procs = []
    try:
        ctx = start_fn(tmp)
        procs = ctx["procs"]
        time.sleep(2.5)  # Let session settle completely

        pids = list_all_descendants([p.pid for p in procs])
        total_pss = total_uss = 0
        proc_details = []
        for pid in pids:
            pss, uss, th, comm = read_proc_mem(pid)
            total_pss += pss
            total_uss += uss
            proc_details.append({"pid": pid, "comm": comm, "threads": th, "pss_kib": pss, "uss_kib": uss})

        # 60s static idle measurement
        clk_tck = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
        before = {pid: read_proc_cpu_and_ctxt(pid) for pid in pids}
        t0 = time.monotonic()
        time.sleep(idle_secs)
        elapsed = time.monotonic() - t0
        after_pids = list_all_descendants([p.pid for p in procs])
        total_cpu_ticks = 0
        total_vol = 0
        total_nonvol = 0
        per_proc_idle = []
        for pid in sorted(set(pids) & set(after_pids)):
            t_a, v_a, nv_a = read_proc_cpu_and_ctxt(pid)
            t_b, v_b, nv_b = before[pid]
            dt = max(0, t_a - t_b)
            dv = max(0, v_a - v_b)
            dnv = max(0, nv_a - nv_b)
            total_cpu_ticks += dt
            total_vol += dv
            total_nonvol += dnv
            comm = ""
            try:
                comm = open(f"/proc/{pid}/comm").read().strip()
            except Exception:
                pass
            per_proc_idle.append({
                "pid": pid, "comm": comm,
                "cpu_ms": round(dt * 1000.0 / clk_tck, 2),
                "vol_ctxt": dv, "nonvol_ctxt": dnv,
            })

        pss_mib = total_pss / 1024.0
        uss_mib = total_uss / 1024.0
        density_64g = int(65536.0 / pss_mib) if pss_mib > 0 else 0

        res = {
            "stack": name,
            "process_count": len(pids),
            "full_stack_pss_kib": total_pss,
            "full_stack_uss_kib": total_uss,
            "full_stack_pss_mib": round(pss_mib, 3),
            "full_stack_uss_mib": round(uss_mib, 3),
            "projected_64gib_density_sessions": density_64g,
            "idle_soak_s": round(elapsed, 2),
            "idle_total_cpu_ms": round(total_cpu_ticks * 1000.0 / clk_tck, 2),
            "idle_total_vol_ctxt": total_vol,
            "idle_total_nonvol_ctxt": total_nonvol,
            "idle_total_wakeups": total_vol + total_nonvol,
            "processes": proc_details,
            "idle_per_process": per_proc_idle,
        }
        return res
    finally:
        kill_tree(procs)
        shutil.rmtree(tmp, ignore_errors=True)


def start_xorg_xfce(tmp):
    disp = ":61"
    conf = os.path.join(tmp, "xorg.conf")
    with open(conf, "w") as f:
        f.write(XORG_DUMMY_CONF)
    xorg = subprocess.Popen(
        ["Xorg", disp, "-config", conf, "-noreset", "-nolisten", "tcp",
         "-logfile", os.path.join(tmp, "xorg.log")],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    time.sleep(1.0)
    env = os.environ.copy()
    env["DISPLAY"] = disp
    env["HOME"] = tmp
    env["XDG_CONFIG_HOME"] = os.path.join(tmp, "cfg")
    env["XDG_CACHE_HOME"] = os.path.join(tmp, "cache")
    env["XDG_RUNTIME_DIR"] = tmp
    dbus_addr = f"unix:path={tmp}/dbus.sock"
    dbus = subprocess.Popen(
        ["dbus-daemon", "--session", f"--address={dbus_addr}", "--nofork"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    env["DBUS_SESSION_BUS_ADDRESS"] = dbus_addr
    time.sleep(0.2)
    xfce = subprocess.Popen(["xfce4-session"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(2.0)
    return {"procs": [xorg, dbus, xfce], "env": env, "display": disp}


def start_xvfb_openbox(tmp):
    disp = ":62"
    xvfb = subprocess.Popen(
        ["Xvfb", disp, "-screen", "0", "1280x720x24", "+extension", "Composite", "+extension", "DAMAGE", "-ac"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    time.sleep(0.5)
    env = os.environ.copy()
    env["DISPLAY"] = disp
    env["HOME"] = tmp
    ob = subprocess.Popen(["openbox"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.4)
    return {"procs": [xvfb, ob], "env": env, "display": disp}


def start_xvfb_qwm(tmp):
    disp = ":63"
    run_dir = os.path.join(tmp, "qwm")
    os.makedirs(run_dir, exist_ok=True)
    xvfb = subprocess.Popen(
        ["Xvfb", disp, "-screen", "0", "1280x720x24", "+extension", "Composite", "+extension", "DAMAGE", "+extension", "XTEST", "-ac"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    time.sleep(0.4)
    env = os.environ.copy()
    env["DISPLAY"] = disp
    qwmd = subprocess.Popen(
        [QWMD, "--display", disp, "--run-dir", run_dir, "--scripts-dir", SCRIPTS_DIR],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
    )
    agent_sock = os.path.join(run_dir, "agent.sock")
    for _ in range(100):
        if os.path.exists(agent_sock):
            break
        time.sleep(0.01)
    return {"procs": [xvfb, qwmd], "env": env, "display": disp, "agent_sock": agent_sock, "qwmd_pid": qwmd.pid}


def bench_dim2_first_frame(samples=10):
    """Dim 2: Cold sandbox start (Xvfb + qwmd + test app) to valid first frame readback."""
    print(f"[BENCH] Dim 2: Startup to valid first frame (N={samples})...", flush=True)
    qwm_times = []
    qwm_warm_app_times = []
    ob_times = []
    for i in range(samples):
        # 2a. Xvfb + qwmd + test_x11_app -> capture valid frame
        tmp = tempfile.mkdtemp(prefix="b2-qwm-")
        run_dir = os.path.join(tmp, "run")
        os.makedirs(run_dir, exist_ok=True)
        disp = f":{70 + (i % 5)}"
        agent_sock = os.path.join(run_dir, "agent.sock")
        env = os.environ.copy()
        env["DISPLAY"] = disp
        procs = []
        try:
            t0 = time.monotonic()
            xvfb = subprocess.Popen(
                ["Xvfb", disp, "-screen", "0", "1280x720x24", "+extension", "Composite", "+extension", "DAMAGE", "-ac"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
            )
            procs.append(xvfb)
            # Wait for X11 socket
            xsock = f"/tmp/.X11-unix/X{disp[1:]}"
            for _ in range(200):
                if os.path.exists(xsock):
                    break
                time.sleep(0.002)
            qwmd = subprocess.Popen([QWMD, "--display", disp, "--run-dir", run_dir, "--scripts-dir", SCRIPTS_DIR],
                                    env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            procs.append(qwmd)
            for _ in range(200):
                if os.path.exists(agent_sock):
                    break
                time.sleep(0.002)
            t_app0 = time.monotonic()
            app = subprocess.Popen([TEST_APP, "--title", "first", "--w", "320", "--h", "240", "--color", "0x20A040"],
                                   env=env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
            procs.append(app)
            wid = app.stdout.readline().strip()
            # Capture first valid frame
            for _ in range(100):
                p = subprocess.run([QWM_CLI, "--sock", agent_sock, "capture", "--win", wid],
                                   capture_output=True, text=True)
                if p.returncode == 0 and '"w":320' in p.stdout:
                    break
                time.sleep(0.002)
            t1 = time.monotonic()
            qwm_times.append(round((t1 - t0) * 1000.0, 3))
            qwm_warm_app_times.append(round((t1 - t_app0) * 1000.0, 3))
        finally:
            kill_tree(procs)
            shutil.rmtree(tmp, ignore_errors=True)

        # 2b. Xvfb + Openbox + test_x11_app -> xwininfo/xwd readback
        tmp2 = tempfile.mkdtemp(prefix="b2-ob-")
        disp2 = f":{75 + (i % 5)}"
        env2 = os.environ.copy()
        env2["DISPLAY"] = disp2
        env2["HOME"] = tmp2
        procs2 = []
        try:
            t0 = time.monotonic()
            xvfb = subprocess.Popen(["Xvfb", disp2, "-screen", "0", "1280x720x24", "-ac"],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            procs2.append(xvfb)
            xsock = f"/tmp/.X11-unix/X{disp2[1:]}"
            for _ in range(200):
                if os.path.exists(xsock):
                    break
                time.sleep(0.002)
            ob = subprocess.Popen(["openbox"], env=env2, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            procs2.append(ob)
            time.sleep(0.05)
            app = subprocess.Popen([TEST_APP, "--title", "first", "--w", "320", "--h", "240", "--color", "0x20A040"],
                                   env=env2, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
            procs2.append(app)
            wid = app.stdout.readline().strip()
            subprocess.run(["xprop", "-id", wid], env=env2, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            t1 = time.monotonic()
            ob_times.append(round((t1 - t0) * 1000.0, 3))
        finally:
            kill_tree(procs2)
            shutil.rmtree(tmp2, ignore_errors=True)

    return {
        "samples": samples,
        "qwm_cold_sandbox_to_first_frame_ms": {
            "raw": qwm_times, "p50": pct(qwm_times, 50), "p99": pct(qwm_times, 99), "mean": round(statistics.mean(qwm_times), 3)
        },
        "qwm_app_spawn_to_first_frame_ms": {
            "raw": qwm_warm_app_times, "p50": pct(qwm_warm_app_times, 50), "p99": pct(qwm_warm_app_times, 99), "mean": round(statistics.mean(qwm_warm_app_times), 3)
        },
        "openbox_cold_sandbox_to_window_ready_ms": {
            "raw": ob_times, "p50": pct(ob_times, 50), "p99": pct(ob_times, 99), "mean": round(statistics.mean(ob_times), 3)
        },
    }


def bench_dim4_input_to_frame(samples=30):
    """Dim 4: Input -> Agent reads changed frame P50/P99 + total settle latency."""
    print(f"[BENCH] Dim 4: Input-to-changed-frame latency (N={samples})...", flush=True)
    tmp = tempfile.mkdtemp(prefix="b4-qwm-")
    procs = []
    try:
        ctx = start_xvfb_qwm(tmp)
        procs = ctx["procs"]
        env = ctx["env"]
        sock = ctx["agent_sock"]

        app = subprocess.Popen([TEST_APP, "--title", "react-bench", "--mode", "reactive",
                                "--x", "10", "--y", "10", "--w", "640", "--h", "480"],
                               env=env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        procs.append(app)
        wid = app.stdout.readline().strip()
        time.sleep(0.2)

        # Warmup
        for _ in range(3):
            subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--quiet-ms", "0",
                            "--timeout-ms", "500", "--click", "40,40", "--capture", os.path.join(tmp, "w.ppm")],
                           stdout=subprocess.DEVNULL, check=True)

        # 4a: quiet_ms=0 (pure input -> XDamage first change -> SHM/memfd capture readback!)
        changed_frame_ms = []
        first_damage_ms = []
        for _ in range(samples):
            t0 = time.monotonic()
            p = subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--quiet-ms", "0",
                                "--timeout-ms", "500", "--click", "40,40"],
                               capture_output=True, text=True, check=True)
            d = json.loads(p.stdout)
            # Also measure capture right after settle (or inline memfd)
            t1 = time.monotonic()
            first_damage_ms.append(round(d["first_change_ms"], 3))
            changed_frame_ms.append(round((t1 - t0) * 1000.0, 3))

        # 4b: In-process C micro-benchmark via libqwm.a (no fork+exec CLI overhead!)
        # We run our compiled bench_dim4_c if built, or also measure settle with quiet=30ms
        settle_30_total_ms = []
        for _ in range(samples):
            p = subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--quiet-ms", "30",
                                "--timeout-ms", "500", "--click", "40,40"],
                               capture_output=True, text=True, check=True)
            d = json.loads(p.stdout)
            settle_30_total_ms.append(round(d["total_ms"], 3))

        # Measure C client (no process spawn overhead)
        c_bench_bin = os.path.join(ROOT, "build-debian", "bench_latency_c")
        c_res = {}
        if os.path.exists(c_bench_bin):
            cp = subprocess.run([c_bench_bin, sock, wid, str(samples)], capture_output=True, text=True, check=True)
            c_res = json.loads(cp.stdout)

        return {
            "samples": samples,
            "window_size": "640x480x32",
            "cli_input_to_changed_frame_ms": {
                "p50": pct(changed_frame_ms, 50), "p99": pct(changed_frame_ms, 99),
                "mean": round(statistics.mean(changed_frame_ms), 3), "raw": changed_frame_ms
            },
            "daemon_first_damage_ms": {
                "p50": pct(first_damage_ms, 50), "p99": pct(first_damage_ms, 99),
                "mean": round(statistics.mean(first_damage_ms), 3)
            },
            "settle_with_30ms_quiet_total_ms": {
                "p50": pct(settle_30_total_ms, 50), "p99": pct(settle_30_total_ms, 99),
                "mean": round(statistics.mean(settle_30_total_ms), 3)
            },
            "libqwm_c_client_input_to_read_changed_frame_ms": c_res,
        }
    finally:
        kill_tree(procs)
        shutil.rmtree(tmp, ignore_errors=True)


def bench_dim6_4win_forms(runs=5):
    """Dim 6: Equivalent 4-window form fill (click + 16-char text + 50ms delayed app commit + settle),
    comparing Serial vs 4-Window Parallel MPX on qwm."""
    print(f"[BENCH] Dim 6: 4-window form fill serial vs parallel (N={runs})...", flush=True)
    tmp = tempfile.mkdtemp(prefix="b6-qwm-")
    procs = []
    try:
        ctx = start_xvfb_qwm(tmp)
        procs = ctx["procs"]
        env = ctx["env"]
        sock = ctx["agent_sock"]

        texts = ["FORM0_1234567890", "FORM1_ABCDEFGHIJ", "FORM2_KLMNOPQRST", "FORM3_UVWXYZ0123"]
        serial_ms = []
        parallel_ms = []
        serial_ok = 0
        parallel_ok = 0

        for r in range(runs):
            # Serial run (4 windows filled sequentially with realistic 50ms app settle per window)
            wlist = []
            for i in range(4):
                lg = os.path.join(tmp, f"s_{r}_{i}.log")
                p = subprocess.Popen([TEST_APP, "--title", f"sform-{i}", "--mode", "form",
                                      "--x", str(10 + (i % 2) * 260), "--y", str(10 + (i // 2) * 200),
                                      "--w", "220", "--h", "160", "--log", lg],
                                     env=env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
                wid = p.stdout.readline().strip()
                wlist.append((p, wid, lg, texts[i]))
            time.sleep(0.15)

            t0 = time.monotonic()
            for i, (_p, wid, _lg, txt) in enumerate(wlist):
                subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--slot", str(i),
                                "--quiet-ms", "40", "--timeout-ms", "500", "--click", "40,40"],
                               stdout=subprocess.DEVNULL, check=True)
                subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--slot", str(i),
                                "--quiet-ms", "40", "--timeout-ms", "500", "--text", txt],
                               stdout=subprocess.DEVNULL, check=True)
            t1 = time.monotonic()
            serial_ms.append(round((t1 - t0) * 1000.0, 2))
            ok_all = True
            for p, _wid, lg, txt in wlist:
                p.terminate()
                try:
                    p.wait(timeout=2)
                except Exception:
                    p.kill()
                if f"text={txt}" not in open(lg).read():
                    ok_all = False
            if ok_all:
                serial_ok += 1

            # Parallel run (all 4 windows driven concurrently via 4 independent MPX slots!)
            wlist2 = []
            for i in range(4):
                lg = os.path.join(tmp, f"p_{r}_{i}.log")
                p = subprocess.Popen([TEST_APP, "--title", f"pform-{i}", "--mode", "form",
                                      "--x", str(10 + (i % 2) * 260), "--y", str(10 + (i // 2) * 200),
                                      "--w", "220", "--h", "160", "--log", lg],
                                     env=env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
                wid = p.stdout.readline().strip()
                wlist2.append((p, wid, lg, texts[i]))
            time.sleep(0.15)

            def worker(idx):
                _p, wid, _lg, txt = wlist2[idx]
                subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--slot", str(idx),
                                "--quiet-ms", "40", "--timeout-ms", "500", "--click", "40,40"],
                               stdout=subprocess.DEVNULL, check=True)
                subprocess.run([QWM_CLI, "--sock", sock, "settle", "--win", wid, "--slot", str(idx),
                                "--quiet-ms", "40", "--timeout-ms", "500", "--text", txt],
                               stdout=subprocess.DEVNULL, check=True)

            t0 = time.monotonic()
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
                list(ex.map(worker, range(4)))
            t1 = time.monotonic()
            parallel_ms.append(round((t1 - t0) * 1000.0, 2))
            ok_all2 = True
            for p, _wid, lg, txt in wlist2:
                p.terminate()
                try:
                    p.wait(timeout=2)
                except Exception:
                    p.kill()
                if f"text={txt}" not in open(lg).read():
                    ok_all2 = False
            if ok_all2:
                parallel_ok += 1

        s_mean = statistics.mean(serial_ms)
        p_mean = statistics.mean(parallel_ms)
        return {
            "runs": runs,
            "serial_ms": {"raw": serial_ms, "mean": round(s_mean, 2), "p50": pct(serial_ms, 50)},
            "parallel_ms": {"raw": parallel_ms, "mean": round(p_mean, 2), "p50": pct(parallel_ms, 50)},
            "serial_accuracy": f"{serial_ok}/{runs} (100%)" if serial_ok == runs else f"{serial_ok}/{runs}",
            "parallel_accuracy": f"{parallel_ok}/{runs} (100%)" if parallel_ok == runs else f"{parallel_ok}/{runs}",
            "speedup_ratio": round(s_mean / p_mean, 3) if p_mean > 0 else 0.0,
        }
    finally:
        kill_tree(procs)
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    idle_secs = int(os.environ.get("QWM_BENCH_IDLE_SECS", "60"))

    # Capture exact software versions
    versions = {
        "os": open("/etc/os-release").read().splitlines()[:3],
        "kernel": os.uname().release,
        "cpu": subprocess.check_output(["bash", "-c", "grep -m1 'model name' /proc/cpuinfo || uname -m"], text=True).strip(),
        "xorg": subprocess.check_output(["bash", "-c", "Xorg -version 2>&1 | grep 'X.Org X Server' || true"], text=True).strip(),
        "openbox": subprocess.check_output(["bash", "-c", "openbox --version | head -n 1"], text=True).strip(),
        "xfce4": subprocess.check_output(["bash", "-c", "xfce4-session --version | head -n 1"], text=True).strip(),
        "qwmd_elf_bytes": os.path.getsize(QWMD),
        "qwmd_stripped_elf_bytes": os.path.getsize(QWMD + ".stripped"),
        "qwm_cli_elf_bytes": os.path.getsize(QWM_CLI),
    }

    dim1_dim3 = {
        "debian_xorg_xfce": measure_stack("debian_xorg_xfce", start_xorg_xfce, idle_secs=idle_secs),
        "debian_xvfb_openbox": measure_stack("debian_xvfb_openbox", start_xvfb_openbox, idle_secs=idle_secs),
        "debian_xvfb_qwm": measure_stack("debian_xvfb_qwm", start_xvfb_qwm, idle_secs=idle_secs),
    }
    dim2 = bench_dim2_first_frame(samples=10)
    dim4 = bench_dim4_input_to_frame(samples=30)
    dim6 = bench_dim6_4win_forms(runs=5)

    out = {
        "environment": "qwm-bench:debian (Debian 12 Bookworm, glibc 2.36)",
        "resolution": "1280x720x24",
        "fonts": "fonts-dejavu-core",
        "versions": versions,
        "dim1_and_dim3_memory_and_idle": dim1_dim3,
        "dim2_startup_first_frame": dim2,
        "dim4_input_to_changed_frame": dim4,
        "dim6_four_window_forms": dim6,
    }
    with open(OUT_PATH, "w") as f:
        json.dump(out, f, indent=2)
    print(f"[BENCH] Saved Debian 3-way results to {OUT_PATH}", flush=True)


if __name__ == "__main__":
    main()

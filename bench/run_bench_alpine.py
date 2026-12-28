#!/usr/bin/env python3
"""
Alpine (qwm-x11-env:alpine, musl libc) comparative memory & idle benchmark
so we explicitly compare existing qwm-x11-env:alpine against Debian 12 baselines.
"""
import json
import os
import shutil
import signal
import subprocess
import tempfile
import time

OUT_PATH = "/workspace/bench/results/alpine_env_compare.json"


def read_proc_mem(pid):
    pss = uss = 0
    th = 1
    comm = ""
    try:
        comm = open(f"/proc/{pid}/comm").read().strip()
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("Threads:"):
                th = int(line.split(":")[1].strip())
        for line in open(f"/proc/{pid}/smaps_rollup"):
            if line.startswith("Pss:"):
                pss = int(line.split()[1])
            elif line.startswith("Private_Clean:") or line.startswith("Private_Dirty:"):
                uss += int(line.split()[1])
    except Exception:
        pass
    return pss, uss, th, comm


def descendants(roots):
    pm = {}
    for e in os.listdir("/proc"):
        if not e.isdigit():
            continue
        p = int(e)
        try:
            pp = int(open(f"/proc/{p}/stat").read().rsplit(")", 1)[1].split()[1])
            pm.setdefault(pp, []).append(p)
        except Exception:
            pass
    seen = set()
    st = list(roots)
    while st:
        p = st.pop()
        if p in seen or not os.path.exists(f"/proc/{p}"):
            continue
        seen.add(p)
        st.extend(pm.get(p, []))
    return sorted(seen)


def measure(name, cmds, disp):
    tmp = tempfile.mkdtemp(prefix=f"alp-{name}-")
    env = os.environ.copy()
    env["DISPLAY"] = disp
    env["HOME"] = tmp
    procs = []
    try:
        for c in cmds:
            procs.append(subprocess.Popen(c, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            time.sleep(0.5)
        time.sleep(2.0)
        pids = descendants([p.pid for p in procs])
        tot_pss = tot_uss = 0
        details = []
        for pid in pids:
            pss, uss, th, comm = read_proc_mem(pid)
            tot_pss += pss
            tot_uss += uss
            details.append({"pid": pid, "comm": comm, "threads": th, "pss_kib": pss, "uss_kib": uss})
        return {
            "stack": name,
            "process_count": len(pids),
            "full_stack_pss_mib": round(tot_pss / 1024.0, 3),
            "full_stack_uss_mib": round(tot_uss / 1024.0, 3),
            "projected_64gib_density_sessions": int(65536.0 / (tot_pss / 1024.0)) if tot_pss > 0 else 0,
            "processes": details,
        }
    finally:
        for pid in descendants([p.pid for p in procs]):
            try:
                os.kill(pid, signal.SIGKILL)
            except Exception:
                pass
        for p in procs:
            try:
                p.wait(timeout=2)
            except Exception:
                pass
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    res = {
        "environment": "qwm-x11-env:alpine (Alpine 3.20.10, musl libc)",
        "resolution": "1280x720x24",
        "note": "Existing prebuilt image uses Alpine 3.20 + musl + Xvfb 21.1.14 (no Xorg dummy driver or full xfce4-panel); compared against Debian 12 + glibc 2.36 + Xorg/XFCE4.18.",
        "stacks": {
            "alpine_xvfb_openbox": measure(
                "alpine_xvfb_openbox",
                [
                    ["Xvfb", ":81", "-screen", "0", "1280x720x24", "+extension", "Composite", "-ac"],
                    ["openbox"],
                ],
                ":81",
            ),
            "alpine_xvfb_only_base": measure(
                "alpine_xvfb_only_base",
                [
                    ["Xvfb", ":82", "-screen", "0", "1280x720x24", "+extension", "Composite", "+extension", "DAMAGE", "-ac"],
                ],
                ":82",
            ),
            "alpine_xvfb_xfwm4": measure(
                "alpine_xvfb_xfwm4",
                [
                    ["Xvfb", ":83", "-screen", "0", "1280x720x24", "+extension", "Composite", "-ac"],
                    ["dbus-daemon", "--session", "--address=unix:path=/tmp/alp-dbus.sock", "--nofork"],
                    ["xfwm4"],
                ],
                ":83",
            ),
        },
    }
    with open(OUT_PATH, "w") as f:
        json.dump(res, f, indent=2)
    print(f"[BENCH] Saved Alpine comparison to {OUT_PATH}")


if __name__ == "__main__":
    main()

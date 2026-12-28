#!/usr/bin/env python3
"""
Real QEMU/KVM MicroVM Snapshot, Incremental Delta, Interactive Restore &
Hardware-Isolated Speculative Branching Backend for qwm (Capability 6 & Benchmark Dim 5).

Uses:
- Host Linux kernel (/usr/lib/modules/$(uname -r)/vmlinuz)
- Minimal BusyBox initramfs (~1.5 MiB) running an offline interactive stateful service on ttyS0
- Real /dev/kvm + qemu-system-x86_64 QMP protocol (stop / migrate / -incoming)
- Real page-level (4 KiB) binary delta against base snapshot for incremental delta measurement
- Separate qcow2 CoW overlay disks (-b base.qcow2) + -nic none for branch & external side-effect isolation
"""
import argparse
import gzip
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

INIT_SCRIPT = r"""#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /mnt/work
if [ -b /dev/vda ]; then
    mount -t ext2 /dev/vda /mnt/work 2>/dev/null || true
fi
COUNTER=42
EPOCH=1
echo "READY"
while IFS= read -r line; do
    case "$line" in
        PING)
            echo "PONG counter=$COUNTER epoch=$EPOCH"
            ;;
        INC)
            COUNTER=$((COUNTER + 1))
            echo "OK counter=$COUNTER epoch=$EPOCH"
            ;;
        DIRTY\ *)
            KB="${line#DIRTY }"
            EPOCH=$((EPOCH + 1))
            dd if=/dev/urandom of=/tmp/dirty.bin bs=1024 count="$KB" 2>/dev/null
            echo "DIRTIED kb=$KB epoch=$EPOCH"
            ;;
        WRITE\ *)
            VAL="${line#WRITE }"
            echo "$VAL" > /mnt/work/state.txt 2>/dev/null || echo "$VAL" > /tmp/state.txt
            sync
            echo "WROTE $VAL"
            ;;
        READ)
            if [ -f /mnt/work/state.txt ]; then
                echo "STATE $(cat /mnt/work/state.txt)"
            elif [ -f /tmp/state.txt ]; then
                echo "STATE $(cat /tmp/state.txt)"
            else
                echo "STATE EMPTY"
            fi
            ;;
        NETPROBE)
            if ip route 2>/dev/null | grep -q default; then
                echo "NET_EXPOSED"
            else
                echo "NET_ISOLATED"
            fi
            ;;
        QUIT)
            echo "BYE"
            break
            ;;
        *)
            echo "ERR unknown"
            ;;
    esac
done
poweroff -f
"""


def find_kernel():
    uname = os.uname().release
    candidates = [
        f"/usr/lib/modules/{uname}/vmlinuz",
        f"/boot/vmlinuz-{uname}",
        "/boot/vmlinuz-linux",
    ]
    for p in candidates:
        if os.path.exists(p) and os.access(p, os.R_OK):
            return p
    return None


def build_initramfs(out_path: str):
    if os.path.exists(out_path) and os.path.getsize(out_path) > 10000:
        return
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    # Extract static busybox from local alpine:3.20 container (already cached!)
    tmp = tempfile.mkdtemp(prefix="qwm-initrd-")
    try:
        root = os.path.join(tmp, "root")
        for d in ["bin", "sbin", "proc", "sys", "dev", "tmp", "mnt/work"]:
            os.makedirs(os.path.join(root, d), exist_ok=True)
        # Copy busybox + musl dynamic linker from alpine:3.20 into initramfs
        subprocess.run([
            "docker", "run", "--rm", "-v", f"{root}:/out", "alpine:3.20", "sh", "-c",
            "cp /bin/busybox /out/bin/busybox && mkdir -p /out/lib && cp /lib/ld-musl-x86_64.so.1 /out/lib/ && "
            "for cmd in sh mount mkdir dd cat echo sync poweroff ip grep sleep; do ln -sf busybox /out/bin/$cmd; done"
        ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        init_p = os.path.join(root, "init")
        with open(init_p, "w") as f:
            f.write(INIT_SCRIPT)
        os.chmod(init_p, 0o755)
        cmd = f"cd '{root}' && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -1 > '{out_path}'"
        subprocess.run(["bash", "-c", cmd], check=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def create_base_disk(disk_path: str):
    if os.path.exists(disk_path):
        return
    os.makedirs(os.path.dirname(disk_path), exist_ok=True)
    raw = disk_path + ".raw"
    subprocess.run(["truncate", "-s", "8M", raw], check=True)
    subprocess.run(["mke2fs", "-q", "-t", "ext2", "-F", raw], check=True)
    subprocess.run(["qemu-img", "convert", "-f", "raw", "-O", "qcow2", raw, disk_path], check=True)
    os.remove(raw)


class QMPClient:
    def __init__(self, sock_path: str):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(100):
            try:
                self.s.connect(sock_path)
                break
            except Exception:
                time.sleep(0.02)
        self.s.settimeout(10.0)
        self.buf = b""
        self._recv_msg()  # greeting
        self.cmd("qmp_capabilities")

    def _recv_msg(self):
        while b"\n" not in self.buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise RuntimeError("QMP closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8"))

    def cmd(self, execute: str, arguments=None):
        req = {"execute": execute}
        if arguments is not None:
            req["arguments"] = arguments
        self.s.sendall((json.dumps(req) + "\n").encode("utf-8"))
        while True:
            msg = self._recv_msg()
            if "return" in msg or "error" in msg:
                return msg

    def close(self):
        self.s.close()


class MicroVM:
    def __init__(self, kernel, initrd, disk_qcow2, qmp_sock, console_sock, incoming_path=None):
        self.qmp_sock = qmp_sock
        self.console_sock = console_sock
        cmd = [
            "qemu-system-x86_64",
            "-enable-kvm",
            "-cpu", "host",
            "-M", "pc,accel=kvm,usb=off,vmport=off",
            "-m", "192M",
            "-smp", "1",
            "-nodefaults",
            "-nographic",
            "-nic", "none",
            "-kernel", kernel,
            "-initrd", initrd,
            "-append", "console=ttyS0 quiet loglevel=1 panic=-1 nokaslr",
            "-drive", f"file={disk_qcow2},format=qcow2,if=virtio,cache=writeback",
            "-chardev", f"socket,id=con0,path={console_sock},server=on,wait=on",
            "-serial", "chardev:con0",
            "-qmp", f"unix:{qmp_sock},server=on,wait=off",
        ]
        if incoming_path:
            cmd.extend(["-incoming", f"exec:cat {incoming_path}"])
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.con = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        for _ in range(200):
            try:
                self.con.connect(console_sock)
                break
            except Exception:
                time.sleep(0.01)
        self.con.settimeout(15.0)
        self.con_buf = b""
        self.qmp = QMPClient(qmp_sock)

    def read_line(self, timeout=10.0):
        self.con.settimeout(timeout)
        while b"\n" not in self.con_buf:
            chunk = self.con.recv(4096)
            if not chunk:
                raise RuntimeError("console EOF")
            self.con_buf += chunk
        line, self.con_buf = self.con_buf.split(b"\n", 1)
        return line.decode("utf-8", errors="replace").strip()

    def wait_ready(self):
        while True:
            ln = self.read_line(timeout=15.0)
            if "READY" in ln:
                return ln

    def rpc(self, cmd_line: str, expect_prefix: str = ""):
        self.con.sendall((cmd_line + "\n").encode("utf-8"))
        while True:
            ln = self.read_line(timeout=10.0)
            if not ln or ln.startswith("[") or ln == cmd_line:
                continue
            if expect_prefix and not ln.startswith(expect_prefix):
                continue
            return ln

    def save_vmstate(self, out_path: str):
        self.qmp.cmd("stop")
        self.qmp.cmd("migrate-set-parameters", {"max-bandwidth": 4 * 1024 * 1024 * 1024})
        res = self.qmp.cmd("migrate", {"uri": f"exec:cat > {out_path}"})
        if "error" in res:
            raise RuntimeError(f"migrate error: {res}")
        for _ in range(500):
            st = self.qmp.cmd("query-migrate")["return"]["status"]
            if st == "completed":
                return
            if st == "failed":
                raise RuntimeError("migrate failed")
            time.sleep(0.005)
        raise RuntimeError("migrate timeout")

    def resume_after_incoming(self):
        for _ in range(500):
            st = self.qmp.cmd("query-status")["return"]["status"]
            if st in ("paused", "running"):
                break
            time.sleep(0.002)
        self.qmp.cmd("cont")

    def close(self):
        try:
            self.qmp.cmd("quit")
        except Exception:
            pass
        try:
            self.qmp.close()
        except Exception:
            pass
        try:
            self.con.close()
        except Exception:
            pass
        try:
            self.proc.terminate()
            self.proc.wait(timeout=3)
        except Exception:
            try:
                self.proc.kill()
                self.proc.wait(timeout=2)
            except Exception:
                pass


def compute_page_delta_bytes(base_path: str, next_path: str, out_delta_path: str) -> int:
    """Computes real 4 KiB changed-page compressed delta between two VM states."""
    b1 = open(base_path, "rb").read()
    b2 = open(next_path, "rb").read()
    page = 4096
    changed = bytearray()
    n_pages = (len(b2) + page - 1) // page
    changed_count = 0
    for i in range(n_pages):
        s = i * page
        c2 = b2[s:s + page]
        c1 = b1[s:s + page]
        if c2 != c1:
            changed_count += 1
            changed.extend(struct.pack("<II", i, len(c2)))
            changed.extend(c2)
    comp = gzip.compress(bytes(changed), compresslevel=1)
    with open(out_delta_path, "wb") as f:
        f.write(comp)
    return len(comp), changed_count


def run_selftest(work_dir: str):
    kernel = find_kernel()
    if not kernel or not os.access("/dev/kvm", os.R_OK | os.W_OK):
        print(json.dumps({"status": -9, "detail": "kvm_or_kernel_unavailable"}))
        return 1

    os.makedirs(work_dir, exist_ok=True)
    initrd = os.path.join(work_dir, "initrd.cpio.gz")
    base_disk = os.path.join(work_dir, "base.qcow2")
    build_initramfs(initrd)
    create_base_disk(base_disk)

    snap0 = os.path.join(work_dir, "snap0.vmstate")
    snap1 = os.path.join(work_dir, "snap1.vmstate")
    delta_path = os.path.join(work_dir, "delta1.bin.gz")
    run_disk = os.path.join(work_dir, "run.qcow2")
    subprocess.run(["qemu-img", "create", "-f", "qcow2", "-b", base_disk, "-F", "qcow2", run_disk],
                   check=True, stdout=subprocess.DEVNULL)

    vm = None
    vm_r = None
    vm_a = None
    vm_b = None
    try:
        # 1. Boot MicroVM & save base snapshot (counter=42)
        t_boot0 = time.monotonic()
        vm = MicroVM(kernel, initrd, run_disk,
                     os.path.join(work_dir, "qmp0.sock"),
                     os.path.join(work_dir, "con0.sock"))
        vm.wait_ready()
        boot_ms = (time.monotonic() - t_boot0) * 1000.0
        assert "counter=42" in vm.rpc("PING")
        assert "WROTE BASE_V0" in vm.rpc("WRITE BASE_V0")
        t_s0 = time.monotonic()
        vm.save_vmstate(snap0)
        save0_ms = (time.monotonic() - t_s0) * 1000.0
        vm.qmp.cmd("cont")

        # 2. Mutate memory (+512 KiB dirty pages) & increment counter -> 43 -> save incremental snapshot
        assert "DIRTIED" in vm.rpc("DIRTY 512")
        assert "counter=43" in vm.rpc("INC")
        t_s1 = time.monotonic()
        vm.save_vmstate(snap1)
        save1_ms = (time.monotonic() - t_s1) * 1000.0
        vm.close()
        vm = None

        full_bytes = os.path.getsize(snap1)
        delta_bytes, changed_pages = compute_page_delta_bytes(snap0, snap1, delta_path)

        # 3. Restore to interactive & measure exact restore-to-interactive latency!
        rest_disk = os.path.join(work_dir, "rest.qcow2")
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-b", run_disk, "-F", "qcow2", rest_disk],
                       check=True, stdout=subprocess.DEVNULL)
        t_r0 = time.monotonic()
        vm_r = MicroVM(kernel, initrd, rest_disk,
                       os.path.join(work_dir, "qmp_r.sock"),
                       os.path.join(work_dir, "con_r.sock"),
                       incoming_path=snap1)
        vm_r.resume_after_incoming()
        r_inc = vm_r.rpc("INC")
        restore_interactive_ms = (time.monotonic() - t_r0) * 1000.0
        assert "counter=44" in r_inc, f"Expected counter=44 after restore, got {r_inc}"
        vm_r.close()
        vm_r = None

        # 4. Launch TWO hardware-isolated speculative branches from snap1 with independent CoW disks + -nic none
        disk_a = os.path.join(work_dir, "branch_a.qcow2")
        disk_b = os.path.join(work_dir, "branch_b.qcow2")
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-b", run_disk, "-F", "qcow2", disk_a],
                       check=True, stdout=subprocess.DEVNULL)
        subprocess.run(["qemu-img", "create", "-f", "qcow2", "-b", run_disk, "-F", "qcow2", disk_b],
                       check=True, stdout=subprocess.DEVNULL)

        vm_a = MicroVM(kernel, initrd, disk_a,
                       os.path.join(work_dir, "qmp_a.sock"),
                       os.path.join(work_dir, "con_a.sock"),
                       incoming_path=snap1)
        vm_a.resume_after_incoming()
        vm_b = MicroVM(kernel, initrd, disk_b,
                       os.path.join(work_dir, "qmp_b.sock"),
                       os.path.join(work_dir, "con_b.sock"),
                       incoming_path=snap1)
        vm_b.resume_after_incoming()

        # Branch A increments twice (43->45) and writes BRANCH_A_SECRET; Branch B increments once (43->44) and reads
        assert "counter=44" in vm_a.rpc("INC")
        assert "counter=45" in vm_a.rpc("INC")
        assert "WROTE BRANCH_A_ONLY" in vm_a.rpc("WRITE BRANCH_A_ONLY")
        net_a = vm_a.rpc("NETPROBE")

        b_ping = vm_b.rpc("PING")
        b_read = vm_b.rpc("READ")
        net_b = vm_b.rpc("NETPROBE")
        assert "counter=43" in b_ping, f"Branch isolation broken! B saw {b_ping}"
        assert "BASE_V0" in b_read and "BRANCH_A_ONLY" not in b_read, f"Disk CoW isolation broken! B saw {b_read}"
        assert net_a == "NET_ISOLATED" and net_b == "NET_ISOLATED", f"Network isolation broken: {net_a} {net_b}"

        result = {
            "status": 0,
            "backend": "qemu-kvm-microvm",
            "kernel": kernel,
            "guest_ram_mib": 192,
            "cold_boot_ms": round(boot_ms, 2),
            "base_snapshot_ms": round(save0_ms, 2),
            "incr_snapshot_ms": round(save1_ms, 2),
            "full_vmstate_bytes": full_bytes,
            "incremental_delta_bytes": delta_bytes,
            "incremental_delta_mib": round(delta_bytes / (1024.0 * 1024.0), 3),
            "changed_4k_pages": changed_pages,
            "restore_to_interactive_ms": round(restore_interactive_ms, 2),
            "post_restore_reply": r_inc,
            "branch_a_counter": 45,
            "branch_b_ping": b_ping,
            "branch_b_disk_state": b_read,
            "branch_net_isolation": [net_a, net_b],
            "external_rollback_boundary": {
                "rolled_back_and_isolated": [
                    "guest_ram", "vcpu_registers", "process_state", "qcow2_cow_overlay_disk"
                ],
                "not_rolled_back_outside_sandbox": [
                    "external_network_rpcs_if_egress_enabled", "external_databases", "wall_clock_time"
                ],
                "mitigation": "speculative branches run with -nic none and private qcow2 backing overlays"
            },
            "verdict": "PASS"
        }
        print(json.dumps(result, indent=2))
        return 0
    finally:
        for v in (vm, vm_r, vm_a, vm_b):
            if v:
                v.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("action", choices=["probe", "selftest"])
    ap.add_argument("--work-dir", default="/tmp/qwm-kvm-snap")
    args = ap.parse_args()

    if args.action == "probe":
        k = find_kernel()
        ok = bool(k and os.access("/dev/kvm", os.R_OK | os.W_OK) and shutil.which("qemu-system-x86_64"))
        print(json.dumps({"ok": ok, "kernel": k, "kvm": os.access("/dev/kvm", os.R_OK | os.W_OK)}))
        return 0 if ok else 1
    return run_selftest(args.work_dir)


if __name__ == "__main__":
    sys.exit(main())

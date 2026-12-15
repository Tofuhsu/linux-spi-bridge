"""Starts the whole chain: Linux in QEMU, the relay, and the bridge.

    Linux driver -> PL011 -> linux.sock -> relay -> bridge.sock -> cortex-m-emu

With LSB_PORT=/dev/cu.usbmodem... the relay opens the real board instead of
starting the emulator.
"""
import os
import re
import signal
import subprocess
import tempfile
import time
from pathlib import Path

import link

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"
EMU = ROOT / "emu/build/cortex-m-emu"
IMAGE = ROOT / "firmware/build/bridge.bin"
BAD = re.compile(r"BUG:|WARNING:|KASAN|Oops|possible circular|possible recursive|"
                 r"INFO: task|inconsistent lock|suspicious RCU|unreferenced object|UBSAN|"
                 r"refcount_t|Unable to handle|sleeping function")


class Lab:
    def __init__(self, kernel="normal", faults=None, sensor=()):
        self.tmp = tempfile.TemporaryDirectory(prefix="lsb", dir="/tmp")
        self.dir = self.tmp.name
        self.port = os.environ.get("LSB_PORT")
        self.relay = link.Relay(self.dir, faults, self.port)
        self.emulator = None
        self.plug(*sensor)
        self.qemu = self._boot(kernel)

    # The bridge side.
    def plug(self, *options):
        """Start a bridge that has just powered up."""
        if self.port:
            return
        self.unplug()
        self.emulator = subprocess.Popen(
            [EMU, "-n", "0", "--uart-unix", f"{self.dir}/bridge.sock", *map(str, options), IMAGE],
            stdout=subprocess.DEVNULL)
        end = time.time() + 5
        while self.relay.peer["bridge"] is None and time.time() < end:
            time.sleep(0.01)

    def unplug(self):
        if self.emulator:
            self.emulator.kill()
            self.emulator.wait()
            self.emulator = None
            while self.relay.peer["bridge"] is not None:
                time.sleep(0.01)

    def toggle_sensor(self):
        self.emulator.send_signal(signal.SIGUSR1)
        time.sleep(0.05)

    # The Linux side.
    def _boot(self, kernel):
        machine = ["-M", "virt,gic-version=3", "-accel", "hvf", "-cpu", "host", "-smp", "2", "-m", "512"]
        ends = ["-display", "none", "-monitor", "none", "-serial", "stdio",
                "-chardev", f"socket,id=mcu,path={self.dir}/linux.sock,reconnect-ms=200",
                "-serial", "chardev:mcu"]
        base, overlay, full = (f"{self.dir}/{n}" for n in ("virt.dtb", "lsb.dtbo", "lsb.dtb"))
        dump = [*machine]
        dump[1] += f",dumpdtb={base}"
        quiet = dict(check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["qemu-system-aarch64", *dump, "-display", "none", "-serial", "null",
                        "-serial", "null"], **quiet)
        subprocess.run(["dtc", "-@", "-I", "dts", "-O", "dtb", "-o", overlay,
                        ROOT / "drivers/lsb-overlay.dts"], **quiet)
        subprocess.run(["fdtoverlay", "-i", base, "-o", full, overlay], check=True)
        started = time.monotonic()
        self.process = subprocess.Popen(
            ["qemu-system-aarch64", *machine, *ends, "-dtb", full,
             "-kernel", OUT / kernel / "Image", "-initrd", OUT / "rootfs.cpio.gz",
             "-append", "console=ttyAMA0 panic=-1 loglevel=4", "-no-reboot",
             "-fsdev", f"local,id=host,path={OUT / kernel},security_model=none,readonly=on",
             "-device", "virtio-9p-device,fsdev=host,mount_tag=host"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        os.set_blocking(self.process.stdout.fileno(), False)
        self.console = ""
        self._until("login: ", 60)
        self.boot_seconds = time.monotonic() - started
        self._type("root")
        self._until("# ", 10)
        self._type("stty -echo; PS1=; dmesg -n 1")
        self.run("true")
        return self.process

    def _type(self, text):
        self.process.stdin.write(text.encode() + b"\n")
        self.process.stdin.flush()

    def _until(self, pattern, timeout):
        end = time.monotonic() + timeout
        while True:
            found = re.search(pattern, self.console)
            if found:
                before, self.console = self.console[:found.start()], self.console[found.end():]
                return before, found
            data = self.process.stdout.read()
            if data:
                self.console += data.decode(errors="replace").replace("\r", "")
                continue
            if data == b"" or self.process.poll() is not None:
                raise RuntimeError("QEMU ended:\n" + self.console[-3000:])
            if time.monotonic() > end:
                raise TimeoutError(f"no {pattern!r} within {timeout} s:\n" + self.console[-3000:])
            time.sleep(0.002)

    def run(self, command, timeout=30, check=True):
        """Run a shell command in the guest. Returns its output."""
        self._type(f"{command}\necho \"@$((1))@$?@\"")
        out, found = self._until(r"@1@(\d+)@\n", timeout)
        self.status = int(found.group(1))
        if check and self.status:
            raise RuntimeError(f"{command!r} returned {self.status}:\n{out}")
        return out.strip()

    def load(self, *names):
        for name in names:
            self.run(f"insmod /host/{name}.ko")

    def read(self, name):
        """One IIO attribute, or None if the read failed."""
        # dd, because busybox cat quietly reads a second time after an error.
        out = self.run(f"dd if=/sys/bus/iio/devices/iio:device0/{name} bs=64 count=1 2>/dev/null", check=False)
        return None if self.status else float(out)

    def leaks(self):
        """kmemleak reports a block once it is unreferenced and 5 s old."""
        self.run("sleep 6; echo scan > /sys/kernel/debug/kmemleak; echo scan > /sys/kernel/debug/kmemleak", 120)
        return self.run("cat /sys/kernel/debug/kmemleak")

    def kernel_complaints(self):
        return [l for l in self.run("dmesg").splitlines() if BAD.search(l)]

    def stats(self):
        out = self.run("cat /sys/kernel/debug/lsb_spi/stats")
        return {k: int(v) for k, v in (l.rsplit(" ", 1) for l in out.splitlines())}

    def close(self):
        self.process.kill()
        self.process.wait()
        self.process.stdin.close()
        self.process.stdout.close()
        self.unplug()
        self.relay.close()
        self.tmp.cleanup()

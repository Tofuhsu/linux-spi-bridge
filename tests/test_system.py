"""The whole chain: drivers in Linux, the relay, the bridge and the sensor.

    python3 -m unittest -v test_system          (from tests/)
    LSB_KERNEL=debug python3 -m unittest ...    (KASAN, lockdep, kmemleak)

Numbers that go into the README are printed on lines that start with RESULT.
"""
import ctypes
import os
import statistics
import subprocess
import time
import unittest
from pathlib import Path

import link
from lab import ROOT, Lab

KERNEL = os.environ.get("LSB_KERNEL", "normal")
FRAMES = int(os.environ.get("LSB_FRAMES", "10000"))
CYCLES = int(os.environ.get("LSB_CYCLES", "100"))
INPUTS = ("in_temp_input", "in_pressure_input", "in_humidityrelative_input")
LAST = "/sys/kernel/debug/lsb_bme280/last_sample"


def result(text):
    print(f"\nRESULT [{KERNEL}] {text}", flush=True)


class SystemTest(unittest.TestCase):
    def lab(self, **options):
        lab = Lab(KERNEL, **options)
        self.addCleanup(lab.close)
        self.addCleanup(self.check_log, lab)
        return lab

    def check_log(self, lab):
        self.assertEqual(lab.kernel_complaints(), [])


class Values(SystemTest):
    def test_matches_the_firmware_code(self):
        """Same registers, the driver's result and the STM32 logger's C code."""
        lib = ROOT / "build/comp.so"
        subprocess.run(["cc", "-std=c11", "-O1", "-fwrapv", "-shared", "-fPIC", "-DLIBRARY",
                        f"-I{ROOT}/tests/shim", f"-I{ROOT}/drivers", f"-I{ROOT}/tests",
                        ROOT / "tests/comp.c", ROOT / "tests/firmware_comp.c", "-o", lib,
                        "-Wno-unused-function"], check=True)
        firmware = ctypes.CDLL(str(lib)).firmware_result
        lab = self.lab()
        lab.load("lsb_spi", "lsb_bme280")
        points = 0
        for i in range(40):
            t, p, h = -3500 + 290 * i, 32000 + 1900 * i, i * 100 // 39
            lab.plug("--temperature-centi", t, "--pressure-pa", p, "--humidity-percent", h)
            shown = [lab.read(n) for n in INPUTS]
            trim, sample = lab.run(f"cat {LAST}").splitlines()
            low, high = (bytes.fromhex(x) for x in trim.split())
            adc_t, adc_p, adc_h, *driver = map(int, sample.split())
            out = (ctypes.c_int32 * 3)()
            ok = firmware(low, high, (ctypes.c_uint32 * 3)(adc_t, adc_p, adc_h), out)
            self.assertEqual((ok, list(out)), (1, driver), f"point {i}")
            self.assertEqual(shown, [driver[0] * 10, driver[1] / 1000, driver[2] * 1000 // 1024])
            self.assertLessEqual(abs(driver[0] - t), 1)
            self.assertLessEqual(abs(driver[1] - p), 5)
            points += 1
        result(f"driver equals the firmware's code at {points} of {points} sensor settings")

    def test_against_the_in_tree_driver(self):
        lab = self.lab()
        settings = [(-3000 + 1000 * i, 35000 + 7000 * i, 5 + 9 * i) for i in range(11)]
        seen = {}
        for name, modules, gone in (
                ("own", ["lsb_spi", "lsb_bme280"], ["lsb_bme280"]),
                ("in-tree", ["kfifo_buf", "industrialio-triggered-buffer", "bmp280", "bmp280-spi"], [])):
            lab.plug()
            lab.load(*modules)
            before = lab.stats()["host requests"]
            seen[name] = []
            for t, p, h in settings:
                lab.plug("--temperature-centi", t, "--pressure-pa", p, "--humidity-percent", h)
                if name == "in-tree":  # it configures the sensor only at probe
                    lab.run("cd /sys/bus/spi/drivers/bmp280; echo spi0.0 >unbind; echo spi0.0 >bind")
                    before_read = lab.stats()["host requests"]
                values = [lab.read(n) for n in INPUTS]
                self.assertNotIn(None, values, f"{name} {t}")
                seen[name].append(values)
            if name == "own":
                per_read = (lab.stats()["host requests"] - before - 1) / (3 * len(settings))
            else:
                per_read = (lab.stats()["host requests"] - before_read - 1) / 3
            result(f"{name} driver: {per_read:.2f} bridge requests per value read")
            for m in gone:
                lab.run(f"rmmod {m}")
        for i, (what, unit) in enumerate((("temperature", "milli degC"), ("pressure", "kPa"),
                                          ("humidity", "milli %RH"))):
            gaps = [abs(a[i] - b[i]) for a, b in zip(seen["own"], seen["in-tree"])]
            result(f"{what}: largest difference to the in-tree driver {max(gaps):.4g} {unit} "
                   f"over {len(gaps)} settings")
            self.assertLessEqual(max(gaps), (10, 0.005, 10)[i])

    def test_oversampling_setting(self):
        lab = self.lab()
        lab.load("lsb_spi", "lsb_bme280")
        d = "/sys/bus/iio/devices/iio:device0"
        self.assertEqual(lab.run(f"cat {d}/in_temp_oversampling_ratio_available"), "1 2 4 8 16")
        for ratio in (2, 4, 8, 16, 1):
            for c in ("temp", "pressure", "humidityrelative"):
                lab.run(f"echo {ratio} > {d}/in_{c}_oversampling_ratio")
            self.assertEqual(lab.read("in_temp_input"), 25000)
        for bad in (0, 3, 32, -1):
            lab.run(f"echo {bad} > {d}/in_temp_oversampling_ratio 2>/dev/null", check=False)
            self.assertNotEqual(lab.status, 0)
        self.assertEqual(lab.read("in_temp_oversampling_ratio"), 1)


class Faults(SystemTest):
    def test_no_sensor(self):
        lab = self.lab(sensor=["--bme280-absent"])
        lab.load("lsb_spi", "lsb_bme280")
        self.assertIn("no BME280: chip id 0xff", lab.run("dmesg"))
        self.assertEqual(lab.run("ls /sys/bus/iio/devices"), "")
        lab.toggle_sensor()
        lab.run("echo spi0.0 > /sys/bus/spi/drivers/lsb_bme280/bind")
        self.assertEqual(lab.read("in_temp_input"), 25000)

    def test_sensor_pulled_out_while_in_use(self):
        lab = self.lab()
        lab.load("lsb_spi", "lsb_bme280")
        for _ in range(5):
            self.assertEqual(lab.read("in_temp_input"), 25000)
            lab.toggle_sensor()
            self.assertIsNone(lab.read("in_temp_input"))
            lab.toggle_sensor()
        self.assertEqual(lab.read("in_temp_input"), 25000)

    def test_no_bridge(self):
        lab = self.lab()
        lab.unplug()
        lab.load("lsb_spi")
        self.assertIn("no answer from the bridge", lab.run("dmesg"))
        lab.plug()
        lab.run("echo serial0-0 > /sys/bus/serial/drivers/lsb_spi/bind")
        lab.load("lsb_bme280")
        self.assertEqual(lab.read("in_temp_input"), 25000)

    def test_bridge_unplugged_during_reads(self):
        """Reads in flight when the bridge loses power end with an error in time."""
        lab = self.lab()
        lab.load("lsb_spi", "lsb_bme280")
        f = f"/sys/bus/iio/devices/iio:device0/{INPUTS[0]}"
        slowest, rounds = 0.0, 20
        for i in range(rounds):
            # The guest reads until the first error and times that read.
            lab._type(f"while a=$(cut -d' ' -f1 /proc/uptime); dd if={f} of=/tmp/v bs=64 count=1 2>/dev/null; do :; done; "
                      "echo \"#$a $(cut -d' ' -f1 /proc/uptime)#\"")
            time.sleep(0.05 + 0.013 * i)
            lab.unplug()
            _, m = lab._until(r"#([\d.]+) ([\d.]+)#\n", 10)
            slowest = max(slowest, float(m.group(2)) - float(m.group(1)))
            self.assertIsNone(lab.read(INPUTS[0]))  # still gone: an error again
            lab.plug()
            self.assertEqual(lab.read(INPUTS[0]), 25000, f"round {i}")
        result(f"bridge unplugged {rounds} times during reads: slowest error after {slowest:.2f} s, "
               "next read after replugging correct every time")
        self.assertLess(slowest, 0.8)

    def test_damaged_frames(self):
        """Every reading that Linux reports must be the right one."""
        faults = link.Faults(seed=20261214, flip=0.25, drop=0.005, cut=0.02, repeat=0.02)
        lab = self.lab()
        lab.load("lsb_spi", "lsb_bme280")
        trim = lab.run(f"head -1 {LAST}")
        with lab.relay.lock:
            lab.relay.faults = faults
        d = "/sys/bus/iio/devices/iio:device0"
        right = dict(zip(INPUTS, ("25000", "101.325000", "50000")))
        good = errors = 0
        started = time.monotonic()
        while faults.count["flip"] < FRAMES:
            out = lab.run("i=0; while [ $i -lt 50 ]; do i=$((i+1)); "
                          f"for f in {' '.join(INPUTS)}; do "
                          f"v=$(dd if={d}/$f bs=64 count=1 2>/dev/null) || v=error; echo $f $v; done; done", 300)
            for line in out.splitlines():
                name, value = line.split()
                if value == "error":
                    errors += 1
                else:
                    self.assertEqual(value, right[name])
                    good += 1
        with lab.relay.lock:
            lab.relay.faults = link.Faults()
        self.assertEqual(lab.run(f"head -1 {LAST}"), trim)
        self.assertEqual(lab.read(INPUTS[0]), 25000)
        s, n = lab.stats(), faults.count
        result(f"{n['frames']} frames, {n['flip']} with flipped bits, {n['drop']} lost, {n['cut']} cut short, "
               f"{n['repeat']} doubled, {n['undetected']} passed the CRC; {good} readings correct, "
               f"{errors} reported as errors, 0 wrong; {s['host retries']} retries, "
               f"{s['bridge repeats']} repeats answered without a second transfer; "
               f"{time.monotonic() - started:.0f} s")
        self.assertEqual(n["undetected"], 0)
        self.assertGreater(good, 0)


class Lifetime(SystemTest):
    @unittest.skipUnless(KERNEL == "debug", "needs the debug kernel")
    def test_the_checks_see_a_real_bug(self):
        """Three deliberate bugs, one for each checker the other tests rely on."""
        for bug, report in ((1, "KASAN: slab-use-after-free"), (2, "possible circular locking")):
            lab = Lab(KERNEL)
            self.addCleanup(lab.close)
            lab.run(f"insmod /host/lsb_selfcheck.ko bug={bug}")
            self.assertIn(report, "\n".join(lab.kernel_complaints()))
        lab = Lab(KERNEL)
        self.addCleanup(lab.close)
        self.assertEqual(lab.leaks(), "")
        lab.run("insmod /host/lsb_selfcheck.ko bug=3")
        self.assertIn("unreferenced object", lab.leaks())

    def test_load_and_unload(self):
        """Both modules in and out, half of the time while a reader is running."""
        lab = self.lab()
        for i in range(CYCLES):
            lab.load("lsb_spi", "lsb_bme280")
            if i % 2:
                lab.run("(while cat /sys/bus/iio/devices/iio:device0/in_temp_input; do :; done) "
                        ">/dev/null 2>&1 & sleep 0.0$((RANDOM % 5 + 1))")
            else:
                self.assertEqual(lab.read("in_temp_input"), 25000)
            # Every other pair in the order that pulls the bus from under the sensor.
            order = ("lsb_spi", "lsb_bme280") if i % 4 > 1 else ("lsb_bme280", "lsb_spi")
            for m in order:
                lab.run(f"rmmod {m}")
            lab.run("wait")
        if KERNEL == "debug":
            self.assertEqual(lab.leaks(), "")
        self.assertEqual(lab.run("ls /sys/kernel/debug | grep lsb", check=False), "")
        result(f"{CYCLES} load and unload cycles, {CYCLES // 2} of them during reads: "
               f"{len(lab.kernel_complaints())} kernel warnings")

    def test_read_time(self):
        lab = self.lab()
        lab.load("lsb_spi", "lsb_bme280")
        lab.relay.log = log = []
        n = 200
        for _ in range(n):
            lab.read(INPUTS[0])
        lab.relay.log = None
        wire = sum(len(b) + 2 for _, _, b in log) / n
        starts = [t for t, side, b in log if side == "linux"][::2]
        ends = [t for t, side, b in log if side == "bridge"][1::2]
        spans = [1000 * (e - s) for s, e in zip(starts, ends)]
        result(f"one reading: {wire:.0f} bytes on the UART, {wire * 10 / 115.2:.1f} ms of line time at "
               f"115200 baud; median {statistics.median(spans):.1f} ms first to last frame in this setup"
               + ("" if os.environ.get("LSB_PORT") else " (emulated UARTs, no baud timing)"))


if __name__ == "__main__":
    unittest.main()

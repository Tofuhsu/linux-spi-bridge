"""Measurements on the NUCLEO-F446RE. Follow docs/bench_checklist.md first.

    LSB_PORT=/dev/cu.usbmodemXXXX python3 test_board.py

LSB_SKIP_MANUAL=1 leaves out the steps that need a person at the bench.
Without LSB_PORT it runs against the emulator, which checks this script.
"""
import ctypes
import os
import statistics
import subprocess
import sys
import time

import link
from lab import ROOT, Lab
from test_system import INPUTS, LAST

BOARD = os.environ.get("LSB_PORT")
SKIP_MANUAL = "LSB_SKIP_MANUAL" in os.environ
IIO = "/sys/bus/iio/devices/iio:device0"
CHANNELS = ("temp", "pressure", "humidityrelative")
UNITS = ("milli degC", "Pa", "milli %RH")


def say(text):
    print(("RESULT [board] " if BOARD else "RESULT [emulator] ") + text, flush=True)


def ask(text, instead):
    """A step for the person at the bench; the emulator does `instead`."""
    if BOARD:
        input(f"\n>>> {text} Then press Return. ")
    else:
        instead()


def firmware_code():
    lib = ROOT / "build/comp.so"
    subprocess.run(["cc", "-std=c11", "-O1", "-fwrapv", "-shared", "-fPIC", "-DLIBRARY",
                    f"-I{ROOT}/tests/shim", f"-I{ROOT}/drivers", f"-I{ROOT}/tests",
                    ROOT / "tests/comp.c", ROOT / "tests/firmware_comp.c", "-o", lib], check=True)
    return ctypes.CDLL(str(lib)).firmware_result


def check(lab, firmware):
    """Compare the driver's last sample with the STM32 code on the same registers."""
    trim, sample = lab.run(f"cat {LAST}").splitlines()
    low, high = (bytes.fromhex(x) for x in trim.split())
    adc_t, adc_p, adc_h, *driver = map(int, sample.split())
    out = (ctypes.c_int32 * 3)()
    ok = firmware(low, high, (ctypes.c_uint32 * 3)(adc_t, adc_p, adc_h), out)
    return ok == 1 and list(out) == driver


def sample(lab):
    v = [lab.read(n) for n in INPUTS]
    return None if None in v else (v[0], v[1] * 1000, v[2])


def switch(lab, old, new):
    lab.run(f"echo spi0.0 > /sys/bus/spi/drivers/{old}/unbind; echo spi0.0 > /sys/bus/spi/drivers/{new}/bind")


def missing_sensor(lab, expect):
    lab.run("rmmod lsb_bme280")
    ask("USB out, pull the sensor's SDO wire (PB4), USB in, wait two seconds.", lab.toggle_sensor)
    lab.load("lsb_bme280")
    expect("no BME280: chip id" in lab.run("dmesg | tail -3"), "missing sensor is reported at load: "
           + lab.run("dmesg | grep 'chip id' | tail -1"))
    ask("USB out, put the wire back, USB in, wait two seconds.", lab.toggle_sensor)
    lab.run("echo spi0.0 > /sys/bus/spi/drivers/lsb_bme280/bind")
    expect(sample(lab) is not None, f"sensor back: {sample(lab)}")


def main():
    lab = Lab()
    firmware = firmware_code()
    failed = []

    def expect(good, what):
        say(("pass: " if good else "FAIL: ") + what)
        if not good:
            failed.append(what)

    try:
        lab.load("lsb_spi", "lsb_bme280")
        expect(sample(lab) is not None, f"first reading {sample(lab)}")

        equal = sum(lab.read(INPUTS[0]) is not None and check(lab, firmware) for _ in range(100))
        expect(equal == 100, f"driver equals the firmware's code in {equal} of 100 samples")

        lab.relay.log = log = []
        for _ in range(200):
            lab.read(INPUTS[0])
        lab.relay.log = None
        starts = [t for t, side, _ in log if side == "linux"][::2]
        ends = [t for t, side, _ in log if side == "bridge"][1::2]
        spans = sorted(1000 * (e - s) for s, e in zip(starts, ends))
        say(f"one reading, first request to last reply at the relay: median {statistics.median(spans):.1f} ms, "
            f"95 % under {spans[int(0.95 * len(spans))]:.1f} ms, {len(spans)} readings, oversampling x1")

        # Own and in-tree driver in turns (A B B A ...), so a slow drift of the
        # room cancels. Same oversampling on both.
        lab.load("kfifo_buf", "industrialio-triggered-buffer", "bmp280", "bmp280-spi")
        switch(lab, "lsb_bme280", "bmp280")
        ratio = {c: lab.run(f"cat {IIO}/in_{c}_oversampling_ratio") for c in CHANNELS}
        switch(lab, "bmp280", "lsb_bme280")
        seen, now = {"lsb_bme280": [], "bmp280": []}, "lsb_bme280"
        for turn in ("lsb_bme280", "bmp280", "bmp280", "lsb_bme280") * 5:
            if turn != now:
                switch(lab, now, turn)
                now = turn
            for c in CHANNELS if turn == "lsb_bme280" else ():
                lab.run(f"echo {ratio[c]} > {IIO}/in_{c}_oversampling_ratio")
            seen[turn] += [sample(lab) for _ in range(10)]
        if now != "lsb_bme280":
            switch(lab, now, "lsb_bme280")
        for i, unit in enumerate(UNITS):
            own, tree = ([s[i] for s in seen[k]] for k in ("lsb_bme280", "bmp280"))
            say(f"in_{CHANNELS[i]}: own mean {statistics.mean(own):.2f} sd {statistics.stdev(own):.2f}, in-tree mean "
                f"{statistics.mean(tree):.2f} sd {statistics.stdev(tree):.2f} {unit}, {len(own)} readings each, "
                f"oversampling x{ratio[CHANNELS[i]]}")

        # Damaged frames on the real link. There is no known right value, so
        # every sample is recomputed and compared with the readings before it.
        base = sample(lab)
        with lab.relay.lock:
            lab.relay.faults = faults = link.Faults(seed=7, flip=0.25, cut=0.02, repeat=0.02)
        good = errors = wrong = 0
        while faults.count["flip"] < int(os.environ.get("LSB_FRAMES", "2000")):
            now_value = lab.read(INPUTS[0])
            if now_value is None:
                errors += 1
            elif abs(now_value - base[0]) > 3000 or not check(lab, firmware):
                wrong += 1
            else:
                good += 1
        with lab.relay.lock:
            lab.relay.faults = link.Faults()
        # On the emulator about 95 % of the readings survive this much damage.
        expect(wrong == 0 and good > 4 * errors, f"{faults.count['flip']} frames with flipped bits: {good} readings good, "
                           f"{errors} errors, {wrong} wrong")

        for i in range(0 if SKIP_MANUAL else 3):
            lab._type(f"while a=$(cut -d' ' -f1 /proc/uptime); dd if={IIO}/{INPUTS[0]} of=/tmp/v bs=64 count=1 "
                      "2>/dev/null; do :; done; echo \"#$a $(cut -d' ' -f1 /proc/uptime)#\"")
            ask("Pull the USB cable out while it reads.", lab.unplug)
            _, m = lab._until(r"#([\d.]+) ([\d.]+)#\n", 60)
            took = float(m.group(2)) - float(m.group(1))
            ask("Plug the USB cable back in and wait two seconds.", lab.plug)
            time.sleep(1)
            expect(took < 0.8 and sample(lab) is not None,
                   f"unplug {i + 1}: error after {took:.2f} s, reads again: {sample(lab)}")

        if not SKIP_MANUAL:
            missing_sensor(lab, expect)

        say("counters: " + ", ".join(f"{k} {v}" for k, v in lab.stats().items()))
        expect(not lab.kernel_complaints(), f"kernel warnings: {lab.kernel_complaints()}")
    finally:
        lab.close()
    print("FAILED: " + "; ".join(failed) if failed else "all passed")
    return bool(failed)


if __name__ == "__main__":
    sys.exit(main())

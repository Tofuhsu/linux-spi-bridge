"""The compiled bridge firmware on cortex-m-emu, driven over its UART."""
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import link

ROOT = Path(__file__).resolve().parents[1]
EMU = ROOT / "emu/build/cortex-m-emu"
IMAGE = ROOT / "firmware/build/bridge.bin"


class Bridge:
    def __init__(self, *options):
        self.dir = tempfile.TemporaryDirectory(prefix="lsb")
        path = f"{self.dir.name}/s"
        with socket.socket(socket.AF_UNIX) as server:
            server.bind(path)
            server.listen(1)
            self.process = subprocess.Popen(
                [EMU, "-n", "0", "--stats", "--uart-unix", path, *options, IMAGE],
                stdout=subprocess.PIPE, text=True)
            server.settimeout(5)
            self.conn, _ = server.accept()
        self.conn.settimeout(1)
        self.pending = b""

    def recv(self, timeout=1.0):
        """Next reply as a tuple, None for silence."""
        self.conn.settimeout(timeout)
        while True:
            block, mark, rest = self.pending.partition(b"\0")
            if mark:
                self.pending = rest
                if block:
                    return link.parse(block) or "damaged"
                continue
            try:
                self.pending += self.conn.recv(4096)
            except TimeoutError:
                return None

    def ask(self, kind, seq, arg=0, data=b""):
        self.conn.sendall(link.frame(kind, seq, arg, data))
        return self.recv()

    def stats(self, seq=200):
        return struct.unpack("<6I", self.ask(link.STATS, seq)[3])

    def close(self):
        self.conn.close()
        out, _ = self.process.communicate(timeout=10)
        self.dir.cleanup()
        return out


class BridgeTest(unittest.TestCase):
    def bridge(self, *options):
        b = Bridge(*options)
        self.addCleanup(b.close)
        return b

    def test_hello(self):
        self.assertEqual(self.bridge().ask(link.HELLO, 7), (0x81, 7, 0, bytes([1, 64, 0xE8, 3])))

    def test_chip_id_in_both_spi_modes(self):
        b = self.bridge()
        for seq, mode in enumerate((0, 3)):
            self.assertEqual(b.ask(link.XFER, seq, mode, b"\xd0\xff"), (0x82, seq, 0, b"\xff\x60"))

    def test_longest_transfer(self):
        b = self.bridge()
        reply = b.ask(link.XFER, 1, 0, b"\x88" + b"\xff" * 63)
        self.assertEqual((len(reply[3]), reply[2]), (64, 0))
        self.assertEqual(struct.unpack("<H", reply[3][1:3])[0], 24000)  # dig_T1 of the model

    def test_repeated_request_runs_once(self):
        b = self.bridge()
        first = b.ask(link.XFER, 9, 0, b"\xd0\xff")
        self.assertEqual(b.ask(link.XFER, 9, 0, b"\xd0\xff"), first)
        self.assertEqual(b.stats()[2:4], (1, 1))  # one transfer, one repeat
        b.ask(link.HELLO, 10)
        b.ask(link.XFER, 9, 0, b"\xd0\xff")
        self.assertEqual(b.stats()[2:4], (2, 1))  # HELLO cleared the kept reply

    def test_sequence_number_that_comes_round_again(self):
        b = self.bridge()
        self.assertEqual(b.ask(link.XFER, 5, 0, b"\xd0\xff")[3], b"\xff\x60")
        for i in range(255):
            b.stats((6 + i) % 256)
        self.assertEqual(b.ask(link.XFER, 5, 0, b"\x88\xff\xff")[3], b"\xff\xc0\x5d")

    def test_bad_requests(self):
        b = self.bridge()
        self.assertEqual(b.ask(link.XFER, 1, 4, b"\xd0\xff"), (0x82, 1, 1, b""))
        self.assertEqual(b.ask(link.XFER, 2, 0, b""), (0x82, 2, 1, b""))
        self.assertEqual(b.ask(0x44, 3), (0xC4, 3, 1, b""))
        self.assertEqual(b.stats()[2], 0)

    def test_every_single_bit_error_is_refused(self):
        b = self.bridge()
        good = link.frame(link.XFER, 5, 0, b"\xd0\xff")
        for bit in range(8, 8 * (len(good) - 1)):
            bad = bytearray(good)
            bad[bit // 8] ^= 1 << (bit % 8)
            b.conn.sendall(bad)
            self.assertEqual(b.recv()[0], link.NAK, f"bit {bit}")
            while b.recv(0.01):  # a flip to zero splits the frame: two NAKs
                pass
        self.assertEqual(b.stats()[2], 0)
        self.assertEqual(b.ask(link.XFER, 5, 0, b"\xd0\xff")[3], b"\xff\x60")

    def test_frame_longer_than_the_buffer(self):
        b = self.bridge()
        b.conn.sendall(b"\0" + b"\x55" * 1000 + b"\0")
        self.assertEqual(b.recv()[0], link.NAK)
        self.assertEqual(b.ask(link.HELLO, 1)[0], 0x81)

    def test_sensor_removed_and_replaced(self):
        b = self.bridge("--bme280-absent")
        self.assertEqual(b.ask(link.XFER, 1, 0, b"\xd0\xff")[3], b"\xff\xff")
        b.process.send_signal(signal.SIGUSR1)
        time.sleep(0.1)
        self.assertEqual(b.ask(link.XFER, 2, 0, b"\xd0\xff")[3], b"\xff\x60")

    def test_no_peripheral_misuse(self):
        b = Bridge()
        for seq in range(50):
            b.ask(link.XFER, seq, seq % 2 * 3, b"\xf7" + b"\xff" * 8)
        out = b.close()
        self.assertIn("UART link closed", out)
        self.assertNotIn("note:", out)


if __name__ == "__main__":
    unittest.main()

"""Second implementation of the frame format, and a relay that damages frames.

The relay sits between QEMU and the bridge (the emulator or the real board).
Both ends connect to it, so either can go away and come back.
"""
import os
import random
import select
import socket
import struct
import termios
import threading
import time
import tty
import zlib
from pathlib import Path

HELLO, XFER, STATS, REPLY, NAK = 1, 2, 3, 0x80, 0x7F
MAX_DATA = 64


def cobs_encode(data):
    out = bytearray()
    for block in (data + b"\0").split(b"\0")[:-1]:
        while len(block) >= 254:
            out += b"\xff" + block[:254]
            block = block[254:]
        out += bytes([len(block) + 1]) + block
    return bytes(out)


def cobs_decode(data):
    out, i = bytearray(), 0
    while i < len(data):
        code = data[i]
        if code == 0 or i + code > len(data):
            raise ValueError("malformed COBS block")
        out += data[i + 1:i + code]
        i += code
        if code < 255 and i < len(data):
            out.append(0)
    return bytes(out)


def frame(kind, seq, arg=0, data=b""):
    raw = bytes([kind, seq, arg, len(data)]) + data
    return b"\0" + cobs_encode(raw + struct.pack("<I", zlib.crc32(raw))) + b"\0"


def parse(block):
    """(type, seq, arg, data) of one COBS block, or None if it is damaged."""
    try:
        raw = cobs_decode(block)
    except ValueError:
        return None
    if len(raw) < 8 or len(raw) != 8 + raw[3]:
        return None
    if struct.unpack("<I", raw[-4:])[0] != zlib.crc32(raw[:-4]):
        return None
    return raw[0], raw[1], raw[2], raw[4:-4]


class Faults:
    """What the relay does to each frame. Rates are per frame, 0 to 1."""

    def __init__(self, seed=1, flip=0.0, drop=0.0, cut=0.0, repeat=0.0):
        self.rng = random.Random(seed)
        self.flip, self.drop, self.cut, self.repeat = flip, drop, cut, repeat
        self.count = dict(frames=0, flip=0, drop=0, cut=0, repeat=0, undetected=0)

    def apply(self, block):
        """block has no zero bytes. Returns the bytes to send for it."""
        r, n = self.rng, self.count
        n["frames"] += 1
        roll = r.random()
        if roll < self.flip:
            n["flip"] += 1
            bad = bytearray(b"\0" + block + b"\0")
            # One to eight flipped bits anywhere, the zero markers included.
            for bit in r.sample(range(8 * len(bad)), r.randint(1, 8)):
                bad[bit // 8] ^= 1 << (bit % 8)
            # Every piece the receiver can see, checked against the original.
            for piece in bytes(bad).split(b"\0"):
                if piece and parse(piece) and piece != block:
                    n["undetected"] += 1
            return bytes(bad)
        roll -= self.flip
        if roll < self.drop:
            n["drop"] += 1
            return b""
        roll -= self.drop
        if roll < self.cut:
            n["cut"] += 1
            return b"\0" + block[:r.randrange(len(block))]
        roll -= self.cut
        if roll < self.repeat:
            n["repeat"] += 1
            return b"\0" + block + b"\0" + b"\0" + block + b"\0"
        return b"\0" + block + b"\0"


class Relay:
    """Passes frames between <dir>/linux.sock and <dir>/bridge.sock.

    With `port`, the bridge side is a serial device instead (the real board).
    """

    def __init__(self, folder, faults=None, port=None):
        self.faults = faults or Faults()
        self.lock = threading.Lock()
        self.linked = True
        self.stop = threading.Event()
        self.peer = {"linux": None, "bridge": None}
        self.log = None  # set to a list to record (time, side, block)
        self.port = port
        self.threads = []
        for side in self.peer:
            if side == "bridge" and port:
                work = threading.Thread(target=self._serial, daemon=True)
            else:
                path = Path(folder) / f"{side}.sock"
                path.unlink(missing_ok=True)
                server = socket.socket(socket.AF_UNIX)
                server.bind(str(path))
                server.listen(1)
                server.settimeout(0.2)
                work = threading.Thread(target=self._serve, args=(side, server), daemon=True)
            work.start()
            self.threads.append(work)

    def close(self):
        self.stop.set()
        for t in self.threads:
            t.join(2)

    def _serve(self, side, server):
        with server:
            while not self.stop.is_set():
                try:
                    conn, _ = server.accept()
                except TimeoutError:
                    continue
                conn.settimeout(0.2)
                with conn:
                    self.peer[side] = conn.sendall
                    self._pump(side, lambda: conn.recv(4096))
                    self.peer[side] = None

    def _serial(self):
        while not self.stop.is_set():
            try:
                fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            except OSError:
                time.sleep(0.2)  # unplugged: try again until it is back
                continue
            try:
                tty.setraw(fd)
                mode = termios.tcgetattr(fd)
                mode[2] |= termios.CLOCAL | termios.CREAD
                mode[4] = mode[5] = termios.B115200
                termios.tcsetattr(fd, termios.TCSANOW, mode)

                def read():
                    if not select.select([fd], [], [], 0.05)[0]:
                        raise TimeoutError
                    return os.read(fd, 4096)

                def write(data):
                    # The board's ST-LINK (V2J33M25, macOS host) stops passing
                    # bytes after a write of 16, 32, 48 ... bytes until it is
                    # plugged in again. The bridge ignores an extra zero.
                    os.write(fd, data if len(data) % 16 else data + b"\0")

                self.peer["bridge"] = write
                self._pump("bridge", read)
            except (OSError, termios.error):
                pass
            finally:
                self.peer["bridge"] = None
                os.close(fd)

    def _pump(self, side, read):
        other = "bridge" if side == "linux" else "linux"
        pending = b""
        while not self.stop.is_set():
            try:
                data = read()
            except TimeoutError:
                continue
            except OSError:
                return
            if not data:
                return
            *blocks, pending = (pending + data).split(b"\0")
            for block in filter(None, blocks):
                if self.log is not None:
                    self.log.append((time.monotonic(), side, block))
                with self.lock:
                    out = self.faults.apply(block) if self.linked else b""
                    send = self.peer[other]
                if out and send:
                    try:
                        send(out)
                    except OSError:
                        pass

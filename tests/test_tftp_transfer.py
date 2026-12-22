"""The packets pi5_tftp_server.py sends, checked by a client on the loopback interface."""

import contextlib
import importlib.util
import io
import socket
import struct
import tempfile
import threading
import unittest
from pathlib import Path

SERVER = Path(__file__).resolve().parents[1] / "malum-bmc" / "host" / "pi5_tftp_server.py"
RRQ_OPTIONS = {"blksize": "1024", "tsize": "0", "timeout": "1", "windowsize": "4"}


def _load():
    spec = importlib.util.spec_from_file_location("tftp_under_test", SERVER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestTftpTransfer(unittest.TestCase):
    def setUp(self):
        self.tftp = _load()
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(self.client.close)
        self.client.bind(("127.0.0.1", 0))
        self.client.settimeout(5)
        self.log = io.StringIO()

    def start(self, size, opts, name="kernel.img"):
        self.data = bytes(i * 7 % 251 for i in range(size))
        (self.root / "kernel.img").write_bytes(self.data)

        def serve():
            self.tftp.handle_rrq(self.root, self.client.getsockname(), name, opts)

        redirect = contextlib.redirect_stdout(self.log)
        redirect.__enter__()
        self.addCleanup(redirect.__exit__, None, None, None)
        self.server = threading.Thread(target=serve, daemon=True)
        self.server.start()

    def recv(self):
        pkt, self.server_addr = self.client.recvfrom(70000)
        op, num = struct.unpack("!HH", pkt[:4])
        return op, num, pkt

    def ack(self, block):
        self.client.sendto(struct.pack("!HH", self.tftp.OP_ACK, block), self.server_addr)

    def blocks(self, count):
        got = []
        for _ in range(count):
            op, num, pkt = self.recv()
            self.assertEqual(op, self.tftp.OP_DATA)
            got.append((num, pkt[4:]))
        return got

    def finish(self, text):
        self.server.join(5)
        self.assertFalse(self.server.is_alive())
        self.assertIn(text, self.log.getvalue())

    def test_options_and_windows(self):
        # An exact multiple of the block size ends with an empty block.
        self.start(6 * 1024, RRQ_OPTIONS)
        op, _, pkt = self.recv()
        self.assertEqual(op, self.tftp.OP_OACK)
        self.assertEqual(pkt[2:], b"blksize\x001024\x00tsize\x006144\x00timeout\x001\x00windowsize\x004\x00")
        self.ack(0)
        got = self.blocks(4)
        self.ack(4)
        got += self.blocks(3)
        self.ack(7)
        self.assertEqual([num for num, _ in got], [1, 2, 3, 4, 5, 6, 7])
        self.assertEqual(b"".join(chunk for _, chunk in got), self.data)
        self.finish("DONE 'kernel.img' (6,144 B")

    def test_lost_block_is_sent_again(self):
        self.start(5 * 1024, RRQ_OPTIONS)
        self.recv()
        self.ack(0)
        self.blocks(4)
        self.ack(2)  # block 3 was lost
        self.assertEqual([num for num, _ in self.blocks(2)], [3, 4])
        self.ack(4)
        self.assertEqual([num for num, _ in self.blocks(2)], [5, 6])
        self.ack(6)
        self.finish("DONE")

    def test_without_options(self):
        self.start(600, {})
        self.assertEqual(self.blocks(1), [(1, self.data[:512])])
        self.ack(1)
        self.assertEqual(self.blocks(1), [(2, self.data[512:])])
        self.ack(2)
        self.finish("blksize=512, win=1")

    def test_block_numbers_wrap(self):
        self.start(65537 * 512, {"windowsize": "16"})
        self.recv()
        self.ack(0)
        nums, first, total = [], 0, 65538
        while first < total:
            count = min(16, total - first)
            nums += [num for num, _ in self.blocks(count)]
            first += count
            self.ack(first & 0xFFFF)
        self.assertEqual(nums[65533:], [65534, 65535, 0, 1, 2])
        self.finish("DONE")

    def test_client_error_stops_the_transfer(self):
        self.start(5 * 1024, RRQ_OPTIONS)
        self.recv()
        self.ack(0)
        self.blocks(4)
        self.client.sendto(struct.pack("!HH", self.tftp.OP_ERROR, 0) + b"stop\x00", self.server_addr)
        self.finish("aborted 'kernel.img'")

    def test_silent_client(self):
        self.start(100, RRQ_OPTIONS)
        for _ in range(6):
            self.assertEqual(self.recv()[0], self.tftp.OP_OACK)
        self.server.join(3)
        self.finish("OACK timeout")

    def test_missing_file(self):
        self.start(1, {}, name="other.img")
        op, code, _ = self.recv()
        self.assertEqual((op, code), (self.tftp.OP_ERROR, 1))
        self.finish("NOT FOUND")


if __name__ == "__main__":
    unittest.main()

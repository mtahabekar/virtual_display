import importlib.util
from pathlib import Path
from unittest.mock import Mock
import unittest

spec = importlib.util.spec_from_file_location("receiver", Path(__file__).resolve().parents[1] / "tools/receiver.py")
receiver = importlib.util.module_from_spec(spec)
spec.loader.exec_module(receiver)


class ReceiverTests(unittest.TestCase):
    def header(self, size=4, flags=1, stream=1):
        return receiver.HEADER.pack(b"QSTV", 1, 1, stream, 1, 2560, 1440, 60, 1, 123456, size, flags)

    def test_header(self):
        self.assertEqual(len(self.header()), 32)
        self.assertEqual(receiver.parse_header(self.header()), (1, 123456, 4, True))

    def test_invalid_length_flags_and_stream(self):
        for header in (self.header(0), self.header(receiver.MAX_PAYLOAD + 1), self.header(flags=2),
                       self.header(stream=max(receiver.STREAM_IDS) + 1), b"BAD!" + self.header()[4:]):
            with self.assertRaises(ValueError): receiver.parse_header(header)

    def test_fragmented_tcp(self):
        sock = Mock()
        # Deterministic one-byte reads, regardless of TCP coalescing.
        sock.recv.side_effect = [bytes([byte]) for byte in self.header() + b"test"] + [b"x", b""]
        header = receiver.read_exact(sock, 32)
        self.assertEqual(receiver.parse_header(header)[2], 4)
        self.assertEqual(receiver.read_exact(sock, 4), b"test")
        with self.assertRaisesRegex(EOFError, "inside a frame"):
            receiver.read_exact(sock, 2)

    def test_annexb_parameter_sets(self):
        self.assertEqual(receiver.annexb_types(b"\0\0\0\1\x67ab\0\0\1\x68cd\0\0\1\x65ef"), {7, 8, 5})

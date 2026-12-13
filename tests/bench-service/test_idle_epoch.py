import argparse
import http.client
import ipaddress
from pathlib import Path
import socket
import sys
import unittest

sys.path.insert(0, str(Path(__file__).with_name("w5")))
from idle import check_scale, hold, probe, source  # noqa: E402


class IdleEpoch(unittest.TestCase):
    def connection(self):
        conn = http.client.HTTPConnection("127.0.0.1", 1)
        conn.sock, peer = socket.socketpair()
        self.addCleanup(conn.close)
        self.addCleanup(peer.close)
        return conn, peer

    def test_closed_and_unsolicited_channels_not_credited(self):
        first, _ = self.connection()
        second, closed = self.connection()
        third, surprising = self.connection()
        closed.close()
        surprising.sendall(b"unsolicited")
        faults, seconds, _ = hold({0: first, 1: second, 2: third}, 10)
        self.assertEqual(faults, {1: "closed_or_unsolicited", 2: "closed_or_unsolicited"})
        self.assertGreaterEqual(seconds, .01)
        self.assertIsNotNone(first.sock)
        self.assertEqual(probe(second, "n=1"), ("lost_socket", None))

    def test_resource_gate_and_address_scope(self):
        with self.assertRaises(ValueError):
            check_scale(argparse.Namespace(count=33, qualify=False), {"levels": [33]})
        self.assertEqual(source("127.0.0.4"), "127.0.0.4")
        with self.assertRaises(argparse.ArgumentTypeError):
            source("192.0.2.1")
        with self.assertRaises(ipaddress.AddressValueError):
            source("localhost")

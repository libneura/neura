"""Offline checks of the W1 wire contract and accounting."""

import unittest

from w1 import SECOND, summarize, validate


class Contract(unittest.TestCase):
    valid = b'{"method":"GET","query":"n=4","client":"127.0.0.1","id":"abcd000000000001-00000001"}'

    def test_response(self):
        self.assertEqual(validate(200, "application/json", self.valid, "n=4"),
                         ("ok", "abcd000000000001-00000001"))
        for body in (self.valid.replace(b"n=4", b"n=5"), self.valid.replace(b"GET", b"PUT"),
                     self.valid.replace(b"abcd", b""), b'{"query":"other",' + self.valid[1:],
                     self.valid[:-1], b"[]", b"\xff", self.valid + b" " * 1024):
            self.assertEqual(validate(200, "application/json", body, "n=4"), ("incorrect", None))
        self.assertEqual(validate(200, "text/plain", self.valid, "n=4"), ("incorrect", None))
        for code in (429, 503):
            self.assertEqual(validate(code, "application/json", self.valid, "n=4"), ("rejected", None))
        self.assertEqual(validate(500, "application/json", self.valid, "n=4"), ("http_error", None))

    @staticmethod
    def row(n, outcome, delay, identity=None):
        due = n * SECOND
        return dict(n=n, due_ns=due, start_ns=due + delay // 2, end_ns=due + delay,
                    outcome=outcome, identity=identity)

    def test_arrival_clock_and_drain(self):
        samples = [
            self.row(0, "ok", 42, "one"),
            self.row(1, "ok", 100, "one"),
            self.row(2, "rejected", 200),
            self.row(3, "ok", SECOND, "two"),
            self.row(4, "transport_error", 40),
            self.row(5, "backlog_expired", 2 * SECOND),
            self.row(6, "timeout", 3 * SECOND),
        ]
        result = summarize(samples, 7, 1, 1000)
        self.assertEqual(result["outcomes"], dict(ok=1, incorrect=1, rejected=1, late=1,
                                                   transport_error=1, backlog_expired=1, timeout=1))
        self.assertEqual(result["deadline_misses"], 3)
        self.assertEqual(result["failure_fraction"], 6 / 7)
        self.assertEqual(result["all_outcomes_latency_ns"]["p99"], 3 * SECOND)
        self.assertEqual(result["max_backlog_ns"], 3 * SECOND // 2)
        self.assertAlmostEqual(result["diagnostic_goodput_per_second"], 1 / 9)
        self.assertFalse(result["competitive"])

    def test_missing_duplicate_and_invalid_samples(self):
        row = self.row(0, "ok", 10, "one")
        for samples in ([row], [row, row], [row, self.row(1, "ok", -5, "two")]):
            with self.assertRaises(ValueError):
                summarize(samples, 2, 1, 1000)


if __name__ == "__main__":
    unittest.main()

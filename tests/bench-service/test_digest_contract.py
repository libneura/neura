import json
import unittest

from digest_contract import digest_case, validate_digest
from w1 import unique_fields


class DigestContract(unittest.TestCase):
    def test_stable_golden_and_shapes(self):
        payload, result = digest_case(0)
        self.assertEqual(payload.splitlines()[:2], [b"0", b"999999999"])
        self.assertEqual(len(payload.splitlines()), 64)
        self.assertEqual(result, dict(count=64, sha256=(
            "f263c5f876740093d937e8735dd5c250f3ff4ff8835386cd8dd84229ca894346")))
        self.assertEqual(len(digest_case(63)[0].splitlines()), 127)
        self.assertNotEqual(digest_case(64), (payload, result))

    def test_reject_mutations(self):
        _, expected = digest_case(0)
        known = json.dumps(expected).encode()
        def evaluate(body, status=200):
            return validate_digest(0, status, "application/json", body, unique_fields, expected)
        self.assertEqual(evaluate(known), ("ok", "w4-slot-0"))
        for body in (
            known.replace(b"64,", b"64.0,"),
            known.replace(b"f263", b"e263"),
            b'{"count":64,' + known[1:],
            b'{"count":64}',
            b"null",
        ):
            self.assertEqual(evaluate(body), ("incorrect", None))
        self.assertEqual(evaluate(known, 400), ("http_error", None))

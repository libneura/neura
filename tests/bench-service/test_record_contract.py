import json
import unittest

from record_contract import record_key, record_request, validate_record
from w1 import unique_fields


class RecordContract(unittest.TestCase):
    def test_permutation(self):
        self.assertEqual(len({record_key(i) for i in range(65536)}), 65536)
        self.assertEqual(record_request(0), "/record?7919")
        self.assertEqual(record_key(65536), 7936)

    def test_oracle(self):
        body = b'{"id":7919,"points":34623,"balance":-270349}'
        def check(payload):
            return validate_record(0, 200, "application/json", payload, unique_fields)
        self.assertEqual(check(body), ("ok", "w2-slot-0"))
        bad = (
            body.replace(b"7919", b"7920"), body.replace(b"34623", b"0"),
            body.replace(b"-270349", b"-270349.0"), b'{"id":7919,' + body[1:],
            body[:-1], b"null", b'{"id":true}', b"\xff"
        )
        for payload in bad:
            self.assertEqual(check(payload), ("incorrect", None), json.dumps(list(payload)))

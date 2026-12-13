import unittest
from fanout_contract import fanout_request, validate_fanout
from w1 import unique_fields


class FanoutContract(unittest.TestCase):
    def test_full_ordered_response(self):
        self.assertEqual(fanout_request(1_000_041), "/ok?41")
        correct = b'{"key":41,"values":[123,124,125]}'
        def validate(status, payload):
            return validate_fanout(41, status, "application/json", payload, unique_fields)
        self.assertEqual(validate(200, correct), ("ok", "w3-slot-41"))
        for body in (b'{"key":41,"values":[123,124]}', b'{"key":41,"values":[125,124,123]}',
                     correct.replace(b"123", b"123.0"), b'{"key":41,' + correct[1:],
                     correct.replace(b"41", b"42"), b'{"error":"deadline"}'):
            self.assertEqual(validate(200, body), ("incorrect", None))
        self.assertEqual(validate(504, correct), ("http_error", None))

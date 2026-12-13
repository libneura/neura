from io import StringIO
from pathlib import Path
import sys
import unittest

from w1 import unique_fields
from write_contract import validate_write, write_request
sys.path.insert(0, str(Path(__file__).with_name("w7")))
from audit import reconcile  # noqa: E402


class WriteContract(unittest.TestCase):
    def test_api_response_identity_and_types(self):
        self.assertEqual(write_request(0), "/write?0")
        with self.assertRaises(ValueError):
            write_request(-1)
        payload = b'{"id":0,"units":1,"committed":true}'
        def validate(status, body):
            return validate_write(0, status, "application/json", body, unique_fields)
        self.assertEqual(validate(201, payload), ("ok", "w7-slot-0"))
        self.assertEqual(validate(200, payload), ("http_error", None))
        for bad in (payload.replace(b"true", b"1"), payload.replace(b'"id":0', b'"id":false'),
                    payload.replace(b'"units":1', b'"units":1.0'), b'{"id":0,' + payload[1:]):
            self.assertEqual(validate(201, bad), ("incorrect", None))

    def test_commit_audit_detects_partial_or_unexpected_rows(self):
        def audit(actual):
            return reconcile(StringIO("id,outcome\n10,confirmed\n11,absent\n12,uncertain\n"),
                             StringIO("id,receipt_units,audit_units\n" + actual))
        good = audit("10,11,11\n12,13,13\n")
        self.assertEqual(good["uncertain_committed"], 1)
        self.assertEqual(audit("10,11,11\n")["uncertain_absent"], 1)
        for wrong in ("", "10,11,\n", "10,10,11\n", "10,11,11\n11,12,12\n",
                      "10,11,11\n13,14,14\n", "10,11,11\n10,11,11\n"):
            with self.assertRaises(ValueError, msg=wrong):
                audit(wrong)

import hashlib
import hmac
import unittest

from auth_contract import CHALLENGE, auth_case, validate_auth
from w1 import unique_fields


class AuthContract(unittest.TestCase):
    def test_three_real_decision_classes(self):
        keys = {name: bytes([n] * 32) for n, name in enumerate(("alpha", "beta", "auditor"), 1)}
        cases = [auth_case(keys, slot) for slot in range(20)]
        self.assertEqual([sum(c[2] == outcome for c in cases)
                          for outcome in ("allowed", "unauthenticated", "forbidden")], [16, 2, 2])
        for slot, (_, header, decision) in enumerate(cases):
            principal, digest = header[3:].split(".")
            signed = f"w8-v1\nGET\n/private\n{slot}\n{principal}".encode("ascii")
            matches = hmac.compare_digest(digest, hmac.new(keys[principal], signed, hashlib.sha256).hexdigest())
            self.assertEqual(matches, decision != "unauthenticated")
        self.assertEqual(cases[11][1].split(".")[0], "W8 auditor")

    def test_no_private_content_on_denial(self):
        forbidden = b'{"error":"forbidden"}'
        unrelated = b'{"id":42,"tenant":"alpha","restricted":43}'
        def check(status, body, expected, challenge=None):
            return validate_auth(42, status, "application/json", body, challenge, expected, unique_fields)
        self.assertEqual(check(200, unrelated, "allowed"), ("ok", "w8-slot-42"))
        self.assertEqual(check(403, forbidden, "forbidden"), ("ok", "w8-slot-42"))
        self.assertEqual(check(403, forbidden[:-1] + b',"restricted":43}', "forbidden"), ("incorrect", None))
        self.assertEqual(check(200, unrelated, "forbidden"), ("incorrect", None))
        message = b'{"error":"unauthenticated"}'
        self.assertEqual(check(401, message, "unauthenticated"), ("incorrect", None))
        self.assertEqual(check(401, message, "unauthenticated", CHALLENGE), ("ok", "w8-slot-42"))

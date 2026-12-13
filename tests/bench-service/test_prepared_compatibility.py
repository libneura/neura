import importlib.util
from pathlib import Path
import unittest

SCRIPT = Path(__file__).with_name("prepared") / "check.py"
spec = importlib.util.spec_from_file_location("w1_prepared_checker", SCRIPT)
compat = importlib.util.module_from_spec(spec)
spec.loader.exec_module(compat)


class Compatibility(unittest.TestCase):
    def test_same_fixture_and_exact_wire_required(self):
        legacy = dict(state="ready", files_unchanged=True, image_sha256="image1",
                      observations=[{"contract": "ok"}] * 3)
        prepared = dict(legacy)
        self.assertTrue(compat.verdict(legacy, prepared, None)["strict_w1_match"])
        self.assertFalse(compat.verdict(legacy, prepared, None)["competitive_eligible"])
        prepared["observations"] = [{"contract": "ok"}] * 2 + [{"contract": "incorrect"}]
        self.assertFalse(compat.verdict(legacy, prepared, None)["strict_w1_match"])
        prepared = dict(legacy, image_sha256="image2")
        self.assertFalse(compat.verdict(legacy, prepared, None)["strict_w1_match"])

    def test_no_w3_wire_claim_from_started_process(self):
        report = compat.verdict({"state": "ready"}, {"state": "startup_timeout"}, {"state": "ready"})
        self.assertIn("startup only", report["w3_support"])

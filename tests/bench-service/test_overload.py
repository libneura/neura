import copy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).with_name("w6")))
from overload import OUTCOMES, PROFILE, evaluate, freeze, read  # noqa: E402
import test_matrix  # noqa: E402


class Overload(unittest.TestCase):
    def fixture(self):
        w1, evidence = test_matrix.Matrix().fixture()
        p = read(PROFILE)
        p["phases_seconds"] = {phase: 10 for phase in p["phases_seconds"]}
        plan = freeze(p, w1, evidence)
        samples = []
        time = 0
        for slot in plan["engines"]["neura"]["slots"]:
            n = slot["rate"] * slot["seconds"]
            sample = copy.deepcopy(evidence[0])
            sample.update(slot, elapsed_with_drain_seconds=slot["seconds"], server_restarts=0,
                          latency_sample_count=n, p99_ms=1, rejection_p99_ms=2)
            counts = dict.fromkeys(OUTCOMES, 0)
            if slot["phase"] == "overload":
                counts.update(ok=n // 2, rejected=n - n // 2)
            else:
                counts["ok"] = n
            sample["outcomes"] = counts
            if slot["phase"] == "recovery":
                sample["one_second_arrival_bins"] = [
                    dict(second=i, outcomes=dict.fromkeys(OUTCOMES, 0) | {"ok": slot["rate"]},
                         p99_ms=1, latency_sample_count=slot["rate"]) for i in range(slot["seconds"])
                ]
            sample["before"]["monotonic_ns"] = time
            time += slot["seconds"] * 10**9
            sample["after"]["monotonic_ns"] = time
            samples.append(sample)
        return plan, samples

    def test_rejection_and_goodput_are_not_collapsed(self):
        plan, samples = self.fixture()
        report = evaluate(plan, "neura", samples)
        self.assertTrue(report["qualifies"])
        overloaded = report["results"][1]
        self.assertEqual(overloaded["goodput"], 20)
        self.assertEqual(overloaded["outcomes"]["rejected"], 200)
        samples[1]["outcomes"].update(rejected=196, timeout=4)
        self.assertFalse(evaluate(plan, "neura", samples)["qualifies"])

    def test_recovery_requires_healthy_tail_not_one_good_interval(self):
        plan, samples = self.fixture()
        recovery = samples[2]
        recovery["one_second_arrival_bins"][0]["p99_ms"] = 8
        self.assertEqual(evaluate(plan, "neura", samples)["results"][2]["first_healthy_run_at_second"], 1)
        recovery["one_second_arrival_bins"][-1]["p99_ms"] = 8
        self.assertFalse(evaluate(plan, "neura", samples)["qualifies"])

    def test_evidence_mismatch_fails(self):
        plan, samples = self.fixture()
        samples[1]["before"]["monotonic_ns"] += 1_000_000_000
        with self.assertRaises(ValueError):
            evaluate(plan, "neura", samples)
        plan, samples = self.fixture()
        samples[2]["one_second_arrival_bins"][0]["outcomes"]["ok"] -= 1
        with self.assertRaises(ValueError):
            evaluate(plan, "neura", samples)
        plan, samples = self.fixture()
        samples[1]["before"]["service"]["memory_bytes"] *= 2
        self.assertFalse(evaluate(plan, "neura", samples)["qualifies"])

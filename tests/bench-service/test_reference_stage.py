import unittest

from reference_stage import REQUESTS, lookup_oracle, trace_stage


class ReferenceStages(unittest.TestCase):
    def test_oracle_is_for_full_fixed_work(self):
        self.assertEqual(lookup_oracle(), b"989318540\n")

    def test_incomplete_trace_rejected_instead_of_measuring_subsample(self):
        events = [
            dict(event="spawn", task=0, child=1, at="table-owner", wall_ns=0),
            dict(event="finish", task=1, wall_ns=123),
        ]
        for task in range(2, REQUESTS + 2):
            events.extend([dict(event="spawn", task=0, child=task, at="lookup", wall_ns=0),
                           dict(event="finish", task=task, wall_ns=task)])
        for kind in ("send", "receive"):
            events.extend(dict(event=kind, task=1) for _ in range(3 * REQUESTS))
        report = trace_stage(events)
        self.assertEqual(report["request_tasks"], REQUESTS)
        self.assertEqual(report["request_spawn_to_finish_p99_ms"], .001981)
        with self.assertRaisesRegex(ValueError, "complete scoped workload"):
            trace_stage(events[:-1])
        with self.assertRaisesRegex(ValueError, "duplicate finish"):
            trace_stage([*events, events[1]])

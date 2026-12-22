#!/usr/bin/env python3
"""Rules of score.py that must hold without running a benchmark."""
import contextlib
import io
import json
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

import score


class FakeLoad:
    """A service and generator that answer at once; `engines` is what the trial saw."""
    engines = {("poll", "a")}

    def __init__(self, *_):
        self.ready_s, self.command, self.outside_max = 0, [], 0
        self.confirmed = self.uncertain = 0
        self.engines = set(type(self).engines)
        self.service = types.SimpleNamespace(pid=1, process=types.SimpleNamespace(poll=lambda: None),
                                             stop=lambda: None)

    def stop(self):
        pass


class TrialAlwaysWritesItsRow(unittest.TestCase):
    def row(self, engines=(("poll", "a"),), control=None):
        load = type("Load", (FakeLoad,), dict(engines=set(engines)))
        control = control or (lambda *_: dict(passed=True, rate=1))
        with tempfile.TemporaryDirectory() as out, \
                mock.patch.multiple(score, Load=load, control_check=control, warm=lambda *_: ([1], True),
                                    measure=lambda *_: dict(closed={}, ladder=[], sustained=None),
                                    identity=lambda *_: {}, cpu_model=lambda: "c"), \
                mock.patch.object(score.signal, "signal"), mock.patch.object(score.os, "getpriority", lambda *_: 0), \
                contextlib.redirect_stdout(io.StringIO()):
            score.trial(types.SimpleNamespace(
                out=out, workload="w1", engine="java", kind="run", rep=1, candidates="G1", survey=False,
                host="h", pg_host="h", control_rate=100, capacity=None, neura="n"))
            lines = (Path(out) / "results.jsonl").read_text().splitlines()
        self.assertEqual(len(lines), 1)
        return json.loads(lines[0])

    def test_engine_changed_within_the_trial(self):
        row = self.row(engines=(("poll", "a"), ("net", "b")))
        self.assertIn("changed engine", row["invalid"])

    def test_other_errors_after_the_measurement(self):
        for problem, field in ((score.Invalid("late"), "invalid"), (ValueError("not JSON"), "error"),
                               (KeyError("p99_ms"), "error")):
            with self.subTest(problem=problem):
                def control(*_, problem=problem):
                    raise problem
                self.assertIn(field, self.row(control=control))


class Explanations(unittest.TestCase):
    def claimed(self, explained):
        ratios = {workload: [2.0, 2.0, 2.0] for workload in score.WORKLOADS}
        with mock.patch.object(score, "starved", lambda *_: ["w1/java"]):
            return score.claim([], ratios, "neura-inproc", explained)[0]

    def test_only_a_text_explains(self):
        self.assertTrue(self.claimed({"w1/java": "the pool is exhausted"}))
        for empty in ({}, {"w1/java": ""}, {"w1/java": " \n\t"}, {"w1/java": None}, {"w1/java": True}):
            with self.subTest(explained=empty):
                self.assertFalse(self.claimed(empty))


if __name__ == "__main__":
    unittest.main()

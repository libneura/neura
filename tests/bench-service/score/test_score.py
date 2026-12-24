#!/usr/bin/env python3
"""Rules of score.py that must hold without running a benchmark."""
import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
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
    nice = -10

    def row(self, engines=(("poll", "a"),), control=None):
        load = type("Load", (FakeLoad,), dict(engines=set(engines)))
        control = control or (lambda *_: dict(passed=True, rate=1))
        with tempfile.TemporaryDirectory() as out, \
                mock.patch.multiple(score, Load=load, control_check=control, warm=lambda *_: ([1], True),
                                    measure=lambda *_: dict(closed=dict(ok_per_second=1, p99_ms=1, failure_fraction=0), ladder=[], sustained=None),
                                    identity=lambda *_: {}, cpu_model=lambda: "c"), \
                mock.patch.object(score.signal, "signal"), mock.patch.object(score.os, "getpriority", lambda *_: self.nice), \
                contextlib.redirect_stdout(io.StringIO()):
            score.trial(types.SimpleNamespace(
                out=out, workload="w1", engine="java", kind="run", rep=1, candidates="G1", survey=False,
                host="h", pg_host="h", control_rate=100, capacity=None, neura="n", java_home="j"))
            lines = (Path(out) / "results.jsonl").read_text().splitlines()
        self.assertEqual(len(lines), 1)
        return json.loads(lines[0])

    def test_priority_not_applied(self):
        self.assertNotIn("invalid", self.row())
        self.nice = 0
        self.assertIn("not at nice -10", self.row()["invalid"])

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


class Measurability(unittest.TestCase):
    def rows(self, passed):
        identity = dict(cpu="c", plan=score.PLAN_HASH, generator="g", java="j", neura="n")
        found = []
        for workload in score.WORKLOADS:
            for rep in (1, 2, 3):
                for engine, rate in (("java", 1000.0), ("neura-inproc", 2000.0)):
                    row = dict(plan=score.PLAN_HASH, workload=workload, engine=engine, kind="run", rep=rep,
                               hold=f"{workload}{rep}", cpu="c", host="h", candidate="x", identity=identity)
                    window = dict(ok=10, sent=10, ok_per_second=rate, offered=rate, p99_ms=1, failure_fraction=0,
                                  statuses={}, incorrect=0, timeouts=0, errors=0, dispatch_p99_ms=0.1,
                                  service_cpu_ms_per_request=0.1, outside_cpus=0)
                    if workload == "w5":
                        row["levels"] = [dict(level=score.PLAN["w5_level"], failures=0, pss_before_kib=1,
                                              pss_idle_kib=int(1000000 / rate))]
                    elif workload == "w6":
                        row["overload"] = dict(window, phases=[window] * 3)
                    else:
                        row.update(closed=window, ladder=[], sustained=dict(window, windows=[window], passed=True))
                    if workload != "w5":
                        ok = passed or workload != "w1"
                        row["control"] = dict(passed=ok, rate=5000.0, p99_limit_ms=0.5, window=dict(p99_ms=3.0))
                        if not ok:
                            row["invalid"] = "the generator against a trivial server is late"
                    if workload == "w7":
                        row["audit"] = dict(ok=True)
                    found.append(row)
        return found

    def report(self, rows):
        with tempfile.TemporaryDirectory() as out:
            (Path(out) / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            text = io.StringIO()
            with contextlib.redirect_stdout(text):
                score.report(types.SimpleNamespace(out=out, survey=False, java_home="j"))
        return text.getvalue()

    def test_every_control_passed(self):
        text = self.report(self.rows(True))
        self.assertIn("neura-inproc: North Star score 2.000", text)
        self.assertIn("W1 information, outside the score", text)
        self.assertNotIn("NOT MEASURABLE", text)

    def test_no_passing_control(self):
        rows = self.rows(False)
        self.assertTrue(score.unmeasurable(rows, "w6", "neura-inproc"))  # follows W1
        text = self.report(rows)
        self.assertIn("INCOMPLETE, NOT QUALIFIED, nothing is claimed", text)
        self.assertIn("w1 (weight 0.15), w6 (weight 0.05); together 0.20", text)
        self.assertIn("WITHOUT w1, w6: over", text)
        self.assertIn("renormalised from 0.80, NOT the target of design section 14: 2.000", text)
        self.assertNotIn("CLAIMED", text)
        self.assertNotIn("Java service or setup is at fault", text)
        self.assertIn("W1 information, outside the score: java", text)

    def test_sizing_lost_to_the_generator(self):
        rows = [r for r in self.rows(True) if r["workload"] != "w4"]
        rows.append(dict(rows[0], workload="w4", kind="unsized", rep=0, reason="java [G1]: late"))
        self.assertIn("w4 (weight 0.10)", self.report(rows))

    def test_missing_control_claims_nothing(self):
        for without in (lambda r: True, lambda r: r["workload"] == "w3"):
            rows = self.rows(True)
            for row in rows:
                if without(row):
                    row.pop("control", None)
            text = self.report(rows)
            self.assertIn("NOT QUALIFIED", text)
            self.assertNotIn("CLAIMED", text)

    def test_a_complete_hold_before_a_valid_partial_one(self):
        rows = self.rows(False)
        rows.append(dict(rows[0], hold="other", control=dict(passed=True, rate=1)))
        rows[-1].pop("invalid", None)
        self.assertTrue(score.unmeasurable(rows, "w1", "neura-inproc"))

    def test_one_shot_control_does_not_block_in_process(self):
        rows = self.rows(True)
        first = next(r for r in rows if r["workload"] == "w1")
        for engine in ("java", "neura-oneshot"):
            rows.append(dict(first, engine=engine, hold="one-shot", invalid="late",
                             control=dict(passed=False, rate=1)))
        self.assertTrue(score.unmeasurable(rows, "w1", "neura-oneshot"))
        self.assertFalse(score.unmeasurable(rows, "w1", "neura-inproc"))
        self.assertIn("neura-inproc: North Star score 2.000", self.report(rows))

    def test_lost_sizing_counts_for_its_engine(self):
        unsized = dict(self.rows(True)[0], workload="w2", kind="unsized", rep=0, engine="neura-oneshot", reason="late")
        rows = self.rows(True) + [unsized]
        self.assertTrue(score.unmeasurable(rows, "w2", "neura-oneshot"))
        self.assertFalse(score.unmeasurable(rows, "w2", "neura-inproc"))
        self.assertIn("neura-inproc: North Star score 2.000", self.report(rows))
        unsized["engine"] = "java"
        self.assertTrue(score.unmeasurable(rows, "w2", "neura-inproc"))

    def test_snapshot_in_the_window(self):
        self.assertTrue(score.precise("w1", dict(dispatch_p99_ms=0.1)))
        self.assertFalse(score.precise("w1", dict(dispatch_p99_ms=0.1, snapshot_in_window=True)))


class JavaCandidates(unittest.TestCase):
    def test_flags(self):
        flags = score.java_flags("Parallel-2g-p3-blocking")
        for flag in ("-Xms2g", "-Xmx2g", "-XX:+UseParallelGC", "-Djdk.virtualThreadScheduler.parallelism=3",
                     "-Dfanout.client=blocking", f"-Dhttp.maxConnections={score.PLAN['connections']}"):
            self.assertIn(flag, flags)
        self.assertFalse([f for f in score.java_flags("G1-512m") if "parallelism" in f or "fanout" in f])
        with self.assertRaises(ValueError):
            score.java_flags("G1-2g-x3")

    def test_every_candidate_of_the_plan_is_understood(self):
        for workload in score.WORKLOADS:
            found = score.candidates_for(workload, "java")
            self.assertEqual(len(found), len(set(found)))
            for candidate in found if workload != "w5" else ():
                score.java_flags(candidate)
            self.assertEqual(any("blocking" in c for c in found), workload in ("w3", "w10"))

    def test_the_jdk_is_the_plans(self):
        for release, fine in ((score.PLAN["java"]["release"], True), (17, False)):
            with tempfile.TemporaryDirectory() as home:
                java = Path(home) / "bin/java"
                java.parent.mkdir()
                java.write_text(f"#!/bin/sh\necho 'openjdk version \"{release}.0.1\"' >&2\n")
                java.chmod(0o755)
                if fine:
                    self.assertIn(str(release), score.java_release(dict(jdk=Path(home))))
                else:
                    with self.assertRaises(SystemExit):
                        score.java_release(dict(jdk=Path(home)))


class MappedLibrary(unittest.TestCase):
    """mapped_files on a process that runs a copy of `sleep` with a library file mapped."""

    def check(self, mapped_beside):
        with tempfile.TemporaryDirectory() as one, tempfile.TemporaryDirectory() as other:
            host = Path(one) / "neura-server-host"
            shutil.copy(sys.executable, host)
            for home in (one, other):
                (Path(home) / "lib/neura").mkdir(parents=True)
                (Path(home) / "lib/neura/libneura-core-1.so").write_bytes(home.encode() * 500)
            library = Path(one if mapped_beside else other) / "lib/neura/libneura-core-1.so"
            code = ("import mmap,sys; f=open(sys.argv[1],'rb'); m=mmap.mmap(f.fileno(),0,prot=mmap.PROT_READ); "
                    "print(flush=True); sys.stdin.read()")
            with subprocess.Popen([host, "-c", code, library], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  env=dict(os.environ, PYTHONHOME=sys.base_prefix)) as process:
                process.stdout.readline()
                try:
                    return score.mapped_files(process.pid, host), dict(path=str(library.resolve()),
                                                                        sha=score.file_digest(library))
                finally:
                    process.stdin.close()

    def test_the_library_beside_the_host(self):
        found, library = self.check(True)
        self.assertEqual(found["core"], library)

    def test_the_library_of_another_tree_is_refused(self):
        with self.assertRaisesRegex(SystemExit, "not the library beside it"):
            self.check(False)


class ControlOfStreams(unittest.TestCase):
    def control(self, workload, first_byte):
        part = dict(p99_ms=2700, first_byte_p99_ms=first_byte)
        window = dict(p99_ms=2700 if workload == "w9" else 0.1, failure_fraction=0, ok_per_second=10, offered=10,
                      dispatch_p99_ms=0.1, fast=part, paced=part)
        commands = []
        service = types.SimpleNamespace(address=lambda _: "a", pid=1, stop=lambda: None)
        with tempfile.TemporaryDirectory() as out, \
                mock.patch.object(score, "Service", lambda *_: service), \
                mock.patch.object(score, "generator_run", lambda c, _: commands.append(c) or window):
            result = score.control_check(dict(out=out, loadgen="g"), workload, 10, "net")
        return result, commands[0]

    def test_w9_is_checked_with_streams(self):
        result, command = self.control("w9", 10)
        self.assertTrue(result["passed"])
        self.assertEqual(command[command.index("-workload") + 1], "w9")
        self.assertEqual(command[command.index("-conns") + 1], score.PLAN["w9_connections"])
        self.assertFalse(self.control("w9", 38)[0]["passed"])  # a quarter of 150 ms is 37.5

    def test_w6_is_checked_with_its_connections(self):
        command = self.control("w6", 0)[1]
        self.assertEqual(command[command.index("-workload") + 1], "w1")
        self.assertEqual(command[command.index("-conns") + 1], score.PLAN["w6_connections"])


class Generator(unittest.TestCase):
    def test_steal_above_the_limit_spoils_a_window(self):
        limit = score.PLAN["max_steal_fraction"] * 5 * os.cpu_count() * 1000
        for steal, fine in ((0, True), (limit * 0.99, True), (limit * 1.01, False)):
            self.assertEqual(score.precise("w1", dict(dispatch_p99_ms=0.1, seconds=5, steal_ms=steal)), fine)

    def test_the_plan_names_an_engine_for_every_load(self):
        engines = score.PLAN["generator"]["engine"]
        self.assertEqual(set(engines), set(score.WORKLOADS) - {"w5", "w6"})  # these two send W1's requests
        self.assertLessEqual(set(engines.values()), {"poll", "wait", "net"})
        self.assertIn(score.PLAN["generator"]["assign"], ("free", "fixed"))


class SlowOpening(unittest.TestCase):
    quick = dict(failures=0, open_s=1.0)
    bad = (dict(failures=0, open_s=22.0), dict(failures=3, open_s=1.0), dict(error="timed out"))

    def test_a_slow_or_failing_control_refuses(self):
        for bad in self.bad:
            with self.subTest(control=bad):
                self.assertEqual(score.slow_opening(dict(open_s=22.0), [bad, bad])[0], "invalid")

    def test_a_slow_service_between_good_controls_fails(self):
        self.assertIsNone(score.slow_opening(dict(open_s=6.0), [self.quick, self.quick]))
        self.assertEqual(score.slow_opening(dict(open_s=22.0), [self.quick, self.quick])[0], "failed")
        level = dict(level=score.PLAN["w5_level"], failures=0, pss_before_kib=1, pss_idle_kib=100)
        rows = [dict(workload="w5", engine="neura-inproc", kind="run", rep=1, hold="h", levels=[level],
                     failed="opening took 22 s")]
        self.assertIsNone(score.w5_total(rows[0]))
        self.assertEqual(score.gate_failures("w5", rows, "neura-inproc"), ["opening took 22 s (rep 1)"])

    def test_both_controls_must_pass(self):
        for bad in self.bad:
            for controls in ([bad, self.quick], [self.quick, bad]):
                with self.subTest(controls=controls):
                    self.assertEqual(score.slow_opening(dict(open_s=2.0), controls)[0], "invalid")


if __name__ == "__main__":
    unittest.main()

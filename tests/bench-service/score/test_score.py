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
        self.wrong, self.wrong_seen = 0, []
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
                    window = dict(ok=10**5, sent=10**5, late=0, rejected=0, ok_per_second=rate, offered=rate, p99_ms=1, failure_fraction=0,
                                  statuses={}, incorrect=0, timeouts=0, errors=0, expired=0, overflow=0, dispatch_p99_ms=0.1,
                                  service_cpu_ms_per_request=0.1, outside_cpus=0)
                    if workload == "w5":
                        row["levels"] = [dict(level=score.PLAN["w5_level"], failures=0, pss_before_kib=1,
                                              pss_idle_kib=int(1000000 / rate))]
                    elif workload == "w6":
                        row.update(capacity=1000.0, memory=[(i, 1000) for i in range(20)], overload=dict(window, phases=[window] * 41))
                    else:
                        if workload == "w9":
                            window.update(fast=dict(p99_ms=1, first_byte_p99_ms=1), paced=dict(p99_ms=1, first_byte_p99_ms=1))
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
        self.assertIn(f"{score.titled('neura-inproc')} against Tomcat 11: North Star score 1.9", text)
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
        self.assertIn(f"{score.titled('neura-inproc')} against Tomcat 11: North Star score 1.9", self.report(rows))

    def test_lost_sizing_counts_for_its_engine(self):
        unsized = dict(self.rows(True)[0], workload="w2", kind="unsized", rep=0, engine="neura-oneshot", reason="late")
        rows = self.rows(True) + [unsized]
        self.assertTrue(score.unmeasurable(rows, "w2", "neura-oneshot"))
        self.assertFalse(score.unmeasurable(rows, "w2", "neura-inproc"))
        self.assertIn(f"{score.titled('neura-inproc')} against Tomcat 11: North Star score 1.9", self.report(rows))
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
            for engine in set(score.JAVA_SERVERS) - {"java"}:
                self.assertLessEqual(set(score.candidates_for(workload, engine)), set(found))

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


class PlanParts(unittest.TestCase):
    def changed(self, path, value):
        """Which (workload, engine) a change of the plan voids."""
        sides = [(w, e) for w in score.WORKLOADS for e in ("java", "neura-inproc")]
        before = {one: score.plan_part(*one) for one in sides}
        plan = json.loads(json.dumps(score.FILED_PLAN))
        node = plan
        for key in path[:-1]:
            node = node[key]
        self.assertIn(path[-1], node)
        node[path[-1]] = value
        with mock.patch.object(score, "FILED_PLAN", plan):
            return {one for one in sides if score.plan_part(*one) != before[one]}

    def test_a_change_voids_what_it_concerns(self):
        both = lambda *names: {(w, e) for w in names for e in ("java", "neura-inproc")}
        self.assertEqual(self.changed(["w6_connections"], 1), both("w6"))
        self.assertEqual(self.changed(["workload_scores", "w6"], "x"), both("w6"))
        self.assertEqual(self.changed(["p99_ms", "w4"], 1), both("w4"))
        self.assertEqual(self.changed(["p99_ms", "w1"], 1), both("w1", "w6"))  # W6 runs at W1's rate
        self.assertEqual(self.changed(["sizing", "neura_inproc_workers"], 1), {(w, "neura-inproc") for w in score.WORKLOADS})
        self.assertEqual(self.changed(["measure_seconds"], 1), both(*score.WORKLOADS))
        self.assertEqual(self.changed(["cost_minutes"], 1), set())

    def row(self, workload, engine="java", kind="run", **other):
        have = dict(cpu="c", kernel="k", microcode="m", machine="one", generator="g", java="j", neura="n",
                    plan=score.plan_part(workload, engine), runner=score.runner_part(workload), database="d",
                    python="3", survey=False, system={})
        return dict(workload=workload, engine=engine, kind=kind, identity=dict(have, **other))

    def test_one_workload_one_machine(self):
        score.check_identity([self.row("w1"), self.row("w4", machine="two")])
        for rows in ([self.row("w4"), self.row("w4", "neura-inproc", machine="two")],
                     [self.row("w1"), self.row("w6", machine="two")],
                     [self.row("w1"), self.row("w4", machine="two", kernel="other")]):
            with self.assertRaisesRegex(SystemExit, "refused"):
                score.check_identity(rows)

    def test_merge_keeps_what_still_holds(self):
        now = dict(self.row("w1")["identity"], java={f"{w} {e}": "j" for w in score.WORKLOADS for e in ("java", "neura")})
        self.assertEqual(score.misfits(self.row("w2", database="old"), now), ["database"])
        self.assertEqual(score.misfits(self.row("w4", database="old"), now), [])  # it has no database
        self.assertEqual(score.misfits(self.row("w6", runner=score.runner_part("w1")), now), ["runner"])
        self.assertEqual(score.misfits(self.row("w4", kind="sizing", survey=True), now), ["survey"])
        rows = [self.row("w4", kind="sizing", neura="old", machine="two"),  # Java's sizing does not need Neura
                self.row("w4", neura="old", machine="two"), self.row("w2", plan="old", machine="two")]
        with tempfile.TemporaryDirectory() as source, tempfile.TemporaryDirectory() as out, \
                mock.patch.object(score, "identity", lambda *_: {k: v for k, v in now.items() if k != "plan"}), \
                contextlib.redirect_stdout(io.StringIO()) as text:
            (Path(source) / "results.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))
            args = types.SimpleNamespace(out=out, source=[source], java_home="j")
            score.merge(args)
            score.merge(args)  # nothing twice
            self.assertEqual(score.results(dict(out=Path(out))), rows[:1])
        self.assertIn("1 row(s) copied; 1 left, other neura; 1 left, other plan", text.getvalue())


class JavaPart(unittest.TestCase):
    def test_a_program_change_voids_its_own_rows(self):
        name = lambda *names: b"".join(b"\1" + len(n).to_bytes(2, "big") + n.encode() for n in names)
        with tempfile.TemporaryDirectory() as d, mock.patch.object(score, "java_release", lambda _: "25"):
            java, tomcat = Path(d), Path(d) / "classes"
            servers = java / "servers/classes"
            servers.mkdir(parents=True)
            tomcat.mkdir()
            for main in set(score.SERVLETS.values()) - {"TomcatInfo"}:
                (tomcat / f"{main}.class").write_bytes(name(main, "TomcatInfo"))
            (tomcat / "TomcatInfo.class").write_bytes(name("TomcatInfo", "Info"))
            (tomcat / "Info.class").write_bytes(b"i")
            parts = [f"Service$W{n}" for n in (1, 2, 3, 4, 7, 8, 9, 10)]
            (servers / "Service.class").write_bytes(name(*parts))
            for part in parts:
                uses = [f"Service$W{n}" for n in (1, 3, 4, 8, 9)] if part == "Service$W10" else []
                (servers / f"{part}.class").write_bytes(name(part, "Service", *uses))
            for main in ("JettyServer", "HelidonServer"):
                (servers / f"{main}.class").write_bytes(name(main, "Service"))
            sides = [(w, e) for w in score.WORKLOADS for e in (*score.JAVA_SERVERS, "neura-inproc")]
            hashes = lambda: {one: score.java_part(dict(java=java), *one) for one in sides}

            def voided(file):
                before = hashes()
                file.write_bytes(file.read_bytes() + b"x")
                after = hashes()
                return {one for one in sides if before[one] != after[one]}
            servers_of = lambda *names: {(w, e) for w in names for e in ("java-jetty", "java-helidon", "neura-inproc")}
            self.assertEqual(voided(tomcat / "TomcatWrite.class"), {("w7", "java"), ("w7", "neura-inproc")})
            self.assertEqual(voided(tomcat / "TomcatIdle.class"), {("w5", "java"), ("w5", "neura-inproc")})
            self.assertEqual(voided(servers / "Service$W7.class"), servers_of("w7"))
            self.assertEqual(voided(servers / "Service$W4.class"), servers_of("w4", "w10"))
            self.assertEqual(voided(servers / "Service$W1.class"), servers_of("w1", "w5", "w6", "w10"))
            self.assertEqual(voided(servers / "JettyServer.class"),
                             {(w, e) for w in score.WORKLOADS for e in ("java-jetty", "neura-inproc")})
            self.assertEqual(voided(tomcat / "Info.class"), set(sides))


class ReleaseBuild(unittest.TestCase):
    def test_only_the_shipped_build(self):
        good = "GCC: (Ubuntu 13.3.0-6ubuntu2) 13.3.0\nGCC: (Ubuntu 14.2.0-4ubuntu2) 14.2.0\n Shared library: [libc.so.6]"
        self.assertEqual(score.not_a_release(["/x/host"], lambda _: good), [])
        for text, why in ((good + "\n.symtab", "not stripped"), (good + " Shared library: [libstdc++.so.6]", "C++ runtime"),
                          (good.replace(") 14.", ") 15."), "GCC 14")):
            self.assertIn(why, score.not_a_release(["/x/host"], lambda _, text=text: text)[0])


class Environment(unittest.TestCase):
    def test_nothing_unseen_reaches_a_server(self):
        with mock.patch.dict(os.environ, {"GOGC": "off", "MALLOC_ARENA_MAX": "1", "LD_PRELOAD": "x", "_JAVA_OPTIONS": "y", "KEEP": "z"}):
            env = score.clean_env()
        self.assertEqual({k for k in ("GOGC", "MALLOC_ARENA_MAX", "LD_PRELOAD", "_JAVA_OPTIONS", "KEEP") if k in env}, {"KEEP"})

    def test_a_cluster_of_other_seeds_is_refused(self):
        with tempfile.TemporaryDirectory() as out:
            database = score.Postgres(dict(pg=Path(out, "pg"), passwords=None))
            database.dir.mkdir()
            for name in ("PG_VERSION", "postgresql.conf"):
                Path(out, "pg", name).write_text("16")
            with self.assertRaisesRegex(RuntimeError, "other seeds"):
                database.create()
            Path(out, "pg.made").write_text(database.origin())
            database.create()
            Path(out, "pg/postgresql.conf").write_text("fsync = off")
            with self.assertRaisesRegex(RuntimeError, "other seeds"):
                database.create()

    def test_a_run_of_another_candidate_is_refused(self):
        step = dict(ok_per_second=5, offered=5)
        rows = [dict(workload="w4", engine="java", kind="sizing", rep=0, candidate="a", hold="s", sustained=step, closed=step),
                dict(workload="w4", engine="java", kind="run", rep=1, candidate="b", hold="r", sustained=step, closed=step)]
        self.assertIn("ran as b, but sizing chooses a", score.invalid_reasons("w4", rows, ("java",))[0])


class Overload(unittest.TestCase):
    def phases(self, sick, before=()):
        good = dict(failure_fraction=0, p99_ms=1, sent=100, ok=100, errors=0, timeouts=0, expired=0, overflow=0, ok_per_second=100)
        bins = lambda bad: [dict(good, p99_ms=50) if i in bad else good for i in range(20)]
        return bins(before) + [good] + bins(sick)

    def test_recovery_is_the_rule_of_w6(self):
        for before, sick, fine in (((), (), True), ((), range(5), True), ((), range(6), True), ((), range(7), False),
                                   ((), (0, 12), True), ((), (12, 19), False), ((3,), (12, 19), True),
                                   ((3,), (6, 12, 19), False)):
            self.assertEqual(score.recovered(self.phases(sick, before)), fine, (before, sick))
        lost = self.phases(())
        lost[21] = dict(lost[21], ok=70)  # 1.5% of the phase, all of it in its first second
        self.assertFalse(score.recovered(lost))

    def gate(self, **flood):
        phases = self.phases(())
        phases[20] = dict(dict(failure_fraction=0.9, p99_ms=100, sent=2000, ok=1000, errors=0, incorrect=0,
                              timeouts=0, expired=0, overflow=0, late=600, rejected=400, ok_per_second=50), **flood)
        return dict(overload=dict(phases=phases), capacity=100, memory=[(i, 1000) for i in range(-20, 40)])

    def test_the_gate(self):
        self.assertEqual(score.value("w6", self.gate(), "sustained"), 1.0)  # refusing and being late is allowed
        big = dict(self.gate(), memory=[(i, 4000 if i == 3 else 1000) for i in range(-20, 40)])
        grows = dict(self.gate(), memory=[(i, 1000 + 20 * i) for i in range(-20, 40)])
        fine = dict(self.gate(), memory=[(i, 1000 + min(i, 8) + (4000 if i < 0 else 0)) for i in range(-20, 40)])
        self.assertEqual(score.overload_failures(fine), [])
        self.assertEqual(score.overload_failures(self.gate(sent=4000, expired=2000)), [])  # unsent slots prove nothing
        sick = self.gate()
        sick["overload"]["phases"][-2:] = [dict(p, p99_ms=50) for p in sick["overload"]["phases"][-2:]]
        for row, why in ((self.gate(errors=20), "no answer"), (self.gate(timeouts=20), "no answer"),
                         (self.gate(sent=4000, expired=3000, errors=20), "2.0%"), (self.gate(late=580), "only 79 correct"),
                         (self.gate(incorrect=1), "neither correct"), (big, "MiB of memory"), (grows, "still grew"),
                         (dict(self.gate(), memory=[]), "not sampled"), (sick, "not healthy again")):
            self.assertIn(why, "; ".join(score.overload_failures(row)))
            self.assertEqual(score.value("w6", row, "sustained"), 0.0)

    def test_an_engine_that_was_not_overloaded_is_not_judged(self):
        for flood, judged in ((dict(sent=40_000, expired=18_000), True),  # 1,100/s on the wire
                              (dict(sent=40_000, expired=22_000), True),  # 900/s, but slots found no connection
                              (dict(sent=40_000, rejected=1), True), (dict(sent=39_000, expired=20_000), False),
                              (dict(sent=19_000), False), (dict(sent=0), False)):
            flood, quiet = dict(dict(expired=0, overflow=0, rejected=0), **flood), self.phases(())[0]
            load = types.SimpleNamespace(service=types.SimpleNamespace(pid=os.getpid()),
                                         generate=lambda *_, flood=flood: dict(phases=[quiet] * 20 + [flood] + [quiet] * 20))
            for load.engine, mark in (("neura-inproc", "invalid"), ("java", "not_overloaded")):
                with mock.patch.object(score, "valid_window", lambda _, make, __: make()):
                    found = score.overload(load, 500, 1000)
                self.assertEqual({"invalid", "not_overloaded"} & set(found), set() if judged else {mark})

    def test_the_generator_must_offer_the_flood_and_something_must_give(self):
        with mock.patch.dict(score.PLAN, w6_overload_factor=1):  # at a factor of 2 the first rule implies the second
            quiet = dict(sent=20_000, expired=0, overflow=0, rejected=0)
            self.assertIn("no slot expired", score.not_overloaded(quiet, 1000))
            self.assertIsNone(score.not_overloaded(dict(quiet, rejected=1), 1000))

    def test_an_unhealthy_start_voids_the_trial(self):
        load = types.SimpleNamespace(service=types.SimpleNamespace(pid=os.getpid()), engine="neura-inproc")
        for before, void in (((1, 2), False), ((1, 2, 3), True)):
            phases = self.phases((), before)
            phases[20] = dict(sent=40_000, expired=18_000, overflow=0, rejected=0)
            load.generate = lambda *_, phases=phases: dict(phases=phases)
            with mock.patch.object(score, "valid_window", lambda _, make, __: make()):
                self.assertEqual("invalid" in score.overload(load, 500, 1000), void)

    def test_an_invalid_java_trial_is_a_note(self):
        with tempfile.TemporaryDirectory() as out:
            rows = [dict(workload=w, engine=e, kind="run", rep=1, hold="h", invalid="late")
                    for w in ("w1", "w6") for e in ("java", "neura-inproc")]
            Path(out, "results.jsonl").write_text("".join(json.dumps(x) + "\n" for x in rows))
            found = score.results(dict(out=Path(out)))
        self.assertEqual(["invalid" in x for x in found], [True, True, False, True])
        self.assertEqual(score.overload_failures(found[2]), ["late"])
        self.assertEqual(score.invalid_holds([x for x in found if x["engine"] == "java"], "w6", 1), set())

    def test_a_flood_without_answers_is_no_pass(self):
        for flood in (dict(sent=6_000_000, ok=0, late=0, timeouts=6_000_000),
                      dict(sent=60_000, ok=0, late=0, timeouts=60_000), dict(sent=0, ok=0, late=0)):
            self.assertTrue(score.overload_failures(self.gate(**flood)))

    def test_runner_part(self):
        text = (score.SOURCE / "score.py").read_text()
        before = {w: score.runner_part(w) for w in ("w4", "w6")}
        for old, new, changed in (("def spread(values, digits=0):", "def spread(values, digits=1):", set()),
                                  ("peak:.1f}", "peak:.2f}", {"w6"}), ("above = pid", "above = root", {"w6"}),
                                  ('"-XX:ActiveProcessorCount=2"', '"-XX:ActiveProcessorCount=3"', {"w4", "w6"}),
                                  ("CAPACITY_TIMEOUT_MS = 10000", "CAPACITY_TIMEOUT_MS = 1", {"w4", "w6"}),
                                  ("def sound(window):", "def sound(window, x=1):", {"w4", "w6"}),
                                  ('IMAGES["w5"] = IMAGES["w6"] = IMAGES["w1"]', 'IMAGES["w5"] = IMAGES["w1"]', {"w4", "w6"}),
                                  ("\nSEEDS = [", "\nstatistics.median = max\nSEEDS = [", {"w4", "w6"}),
                                  ("    if args.survey:\n        args.reps = 1", "    PLAN.clear()\n    if args.survey:\n        args.reps = 1", {"w4", "w6"}),
                                  ("# Printing a row", "# Printing one row", set())):
            self.assertEqual(text.count(old), 1, old)
            with tempfile.TemporaryDirectory() as path, mock.patch.object(score, "SOURCE", Path(path)):
                Path(path, "score.py").write_text(text.replace(old, new))
                self.assertEqual({w for w in before if score.runner_part(w) != before[w]}, changed, old)

    def test_memory_of_a_process_tree(self):
        with subprocess.Popen(["sh", "-c", "sleep 5 & echo; wait"], stdout=subprocess.PIPE) as process:
            process.stdout.readline()
            self.assertTrue(0 < score.tree_pss(process.pid) < 50)
            subprocess.run(["pkill", "-P", str(process.pid)])

    def test_only_neura_can_fail_it(self):
        rows = [dict(self.gate(errors=50), workload="w6", engine=e, kind="run", rep=1, hold="h", candidate="x")
                for e in ("java", "neura-inproc")]
        self.assertEqual(score.gate_failures("w6", rows, "java"), [])
        self.assertIn("no effect on the score", score.java_overload(rows)[0])
        self.assertTrue(score.gate_failures("w6", rows, "neura-inproc"))
        # Java crashed: still a pair, and still parity.
        rows = [dict(rows[1], **self.gate()), dict(workload="w6", engine="java", kind="run", rep=1, hold="h",
                                                  error="the service exited during the trial (status 1)")]
        pairs = score.pairs_of(rows, "w6", "neura-inproc")
        self.assertEqual(score.pair_ratios("w6", pairs, "neura-inproc")[0], [1.0])
        rows[1]["error"] = "the generator failed"  # says nothing about either
        pairs = score.pairs_of(rows, "w6", "neura-inproc")
        self.assertEqual(score.pair_ratios("w6", pairs, "neura-inproc")[0], [])

    def commands(self, workload, engine, candidate):
        s = dict(images=Path("i"), jdk=Path("j"), java=Path("c"), keys="k")
        with tempfile.TemporaryDirectory() as work:
            command = score.command_for(types.SimpleNamespace(host="h", pg_host="h"), s, workload, engine, candidate,
                                        Path(work), None, None)[0]
        return [str(c) for c in command]

    def test_no_engine_has_fewer_connections_than_the_load(self):
        for workload in ("w1", "w5", "w6", "w9"):
            wanted = score.PLAN["w5_level"] if workload == "w5" else score.connections(workload)
            command = self.commands(workload, "neura-inproc", "8")
            self.assertGreater(int(command[command.index("--max-connections") + 1]), wanted)
        java = self.commands("w6", "java", "G1-2g-p3")
        self.assertGreater(int(java[java.index("TomcatInfo") + 2]), score.connections("w6"))

    def test_queue_candidates(self):
        neura = self.commands("w6", "neura-inproc", "loops2-dq")
        self.assertEqual(neura[neura.index("--max-queue") + 1], "64")
        self.assertEqual(neura[neura.index("--in-process-executors") + 1], "2")
        java = self.commands("w9", "java", "G1-2g-p3-dq")
        self.assertEqual(java[java.index("TomcatStream") + 3], "100")
        rows = [dict(workload=w, engine="java", kind="sizing", rep=0, candidate=c, sustained=dict(ok_per_second=r), closed=dict(ok_per_second=20))
                for w in ("w1", "w9") for c, r in (("a", 5), ("b", 9), ("b-dq", 10))]
        self.assertEqual(score.queue_trials(rows, "w9", "java"), [("b-dq", [])])
        self.assertEqual(score.queue_trials(rows, "w6", "java"), [(c, ["--capacity", 9, "--peak", 20]) for c in ("b", "b-dq")])
        self.assertEqual(score.queue_trials(rows, "w1", "java"), [])
        self.assertEqual(score.choose(rows, "w9", "java")["candidate"], "b-dq")


class Ladder(unittest.TestCase):
    def climb(self, verdict):
        """measure() on a service with a peak of 1000/s; verdict(rate, how often it was tried)."""
        tried = []

        def step(_, __, rate):
            tried.append(rate)
            return dict(offered=rate, passed=verdict(rate, tried.count(rate)))
        closed = dict(ok_per_second=1000.0)
        with mock.patch.object(score, "run_step", step), mock.patch.object(score, "valid_window", lambda *_: closed):
            return score.measure(types.SimpleNamespace(generate=None), "w1", wait=lambda *_: None)["sustained"], tried

    def test_the_lowest_failing_rate_fails_twice(self):
        best, tried = self.climb(lambda rate, _: rate <= 700)
        self.assertLessEqual(best["offered"], 700)
        self.assertGreater(best["offered"], 700 / 1.06)
        lowest = min(rate for rate in tried if rate > 700)
        self.assertEqual(tried.count(lowest), 2)

    def test_one_disturbed_step_does_not_end_the_search(self):
        steady = self.climb(lambda rate, _: rate <= 900)[0]["offered"]
        for bad in (850.0, 950.0):
            best = self.climb(lambda rate, n: rate <= 900 and not (rate == bad and n == 1))[0]
            self.assertGreater(best["offered"], 900 / 1.06, steady)

    def test_a_service_that_never_passes(self):
        best, tried = self.climb(lambda *_: False)
        self.assertIsNone(best)
        self.assertEqual(tried.count(min(tried)), 2)

    def looks(self, verdict):
        """measure() with a clock that only the load moves: [(what, rate, begin, end)]."""
        clock, seen = [0.0], []

        def spend(what, rate, seconds):
            seen.append((what, rate, clock[0], clock[0] + seconds))
            clock[0] += seconds

        def step(_, __, rate):
            spend("look", rate, 15)
            return dict(offered=rate, passed=verdict(rate, sum(what == "look" and r == rate for what, r, *_ in seen)))
        load = types.SimpleNamespace(generate=lambda rate: spend("between", rate, 6))
        with mock.patch.object(score, "run_step", step), mock.patch.object(score.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(score, "valid_window", lambda *_: dict(ok_per_second=1000.0)):
            return score.measure(load, "w1"), seen

    def test_the_second_look_comes_last_and_a_minute_later(self):
        for verdict in (lambda rate, _: rate <= 700, lambda *_: False, lambda rate, n: rate <= 700 or rate <= 900 and n == 2):
            record, seen = self.looks(verdict)
            looks = [one for one in seen if one[0] == "look"]
            again = [i for i, one in enumerate(looks) if one[1] in [other[1] for other in looks[:i]]]
            self.assertTrue(again)
            for i in again:
                first = next(one for one in looks if one[1] == looks[i][1])
                self.assertGreaterEqual(looks[i][2] - first[3], 60)
                # Nothing was left to try: no rate between the highest that passed and this one.
                passed = [one[1] for n, one in enumerate(looks[:i]) if verdict(one[1], sum(o[1] == one[1] for o in looks[:n + 1]))]
                if below := [rate for rate in passed if rate < looks[i][1]]:
                    self.assertLessEqual(looks[i][1], max(below) * (1 + score.PLAN["ladder_resolution"]) + 0.01)
            self.assertEqual(len(record["between"]), sum(one[0] == "between" for one in seen))

    def test_the_load_until_then_is_one_that_passed(self):
        _, seen = self.looks(lambda rate, _: rate <= 700)
        rates = {rate for what, rate, *_ in seen if what == "between"}
        self.assertEqual(rates, {max(rate for what, rate, *_ in seen if what == "look" and rate <= 700)})


class JavaServers(unittest.TestCase):
    servers = dict(score.JAVA_SERVERS, **{"java-x": ("X 1", {"w1": "X", "w4": "X"})})

    def test_two_aggregates(self):
        rows = []
        for row in Measurability().rows(True):
            row["identity"] = dict(row["identity"], plan="p", machine="m")
            rows.append(row)
            if row["engine"] == "java" and row["workload"] in ("w1", "w4"):
                for engine, rate in (("java", 1000.0), ("java-x", 1600.0 if row["workload"] == "w4" else 500.0)):
                    rows.append(dict(row, engine=engine, kind="sizing", rep=0, hold=engine,
                                     sustained=dict(row["sustained"], ok_per_second=rate)))
                if row["workload"] == "w4":
                    window = dict(row["closed"], ok_per_second=1600.0, offered=1600.0)
                    rows.append(dict(row, engine="java-x", closed=window, sustained=dict(window, windows=[window], passed=True)))
        with mock.patch.object(score, "JAVA_SERVERS", self.servers):
            self.assertEqual(score.fastest_java(rows, "w4"), "java-x")
            self.assertEqual(score.fastest_java(rows, "w1"), "java")
            self.assertEqual(score.candidates_for("w2", "java-x"), [])
            text = Measurability().report(rows)
            first, second = text.split("# Against the fastest Java server")
            row = lambda part: next(line for line in part.splitlines() if line.startswith("| w4 | neura-inproc"))
            self.assertIn("2.000 (2.000-2.000)", row(first))
            self.assertIn("1.250 (1.250-1.250)", row(second))
            self.assertIn("w4 X 1", second)
            top = text.split("# Against Tomcat 11")[0]
            for reference in (score.TOMCAT, score.FASTEST):
                self.assertIn(f"| {score.titled('neura-inproc')} | {reference} | ", top)
            self.assertNotIn("THE SCORE", text)
            # A server that the generator could not size may be the fastest.
            rows.append(dict(rows[0], workload="w4", engine="java-x", kind="unsized", rep=0, reason="late"))
            first, second = Measurability().report(rows).split("# Against the fastest Java server")
            self.assertNotIn("w4 NOT MEASURABLE", first)
            self.assertIn("w4 NOT MEASURABLE", second)

    def test_a_candidate_that_only_errs_is_left_out(self):
        rows = [dict(workload="w6", engine="java", kind="sizing", candidate="a", error="x")] * score.PLAN["hold_retries"]
        self.assertFalse(score.sized_enough(rows, "w6", "java", "a"))
        self.assertTrue(score.sized_enough(rows + rows[:1], "w6", "java", "a"))


class WrongAnswers(unittest.TestCase):
    def test_one_in_any_trial_fails_the_gate(self):
        self.assertEqual(score.wrong_answers(dict(incorrect=5, statuses={"502": 3, "504": 1, "500": 1})), 1)
        for kind in ("sizing", "run", "capacity"):
            rows = [dict(workload="w4", engine="java", kind=kind, rep=1, hold="h", candidate="x", wrong_answers=1,
                         sustained=dict(windows=[]))]
            self.assertIn("1 wrong answer(s)", score.gate_failures("w4", rows, "java")[0])

    def test_every_generator_run_is_counted(self):
        load = object.__new__(score.Load)
        load.s, load.workload, load.address = dict(loadgen="g", keys="k"), "w6", "a"
        load.database = load.origins = None
        load.service, load.engines = types.SimpleNamespace(pid=1), set()
        load.next_key = load.confirmed = load.uncertain = load.wrong = load.outside_max = 0
        load.wrong_seen = []
        part = lambda n: dict(offered=1, incorrect=n)
        with mock.patch.object(score, "generator_run", lambda *_: dict(part(2), outside_cpus=0, repeated_ids=4, phases=[part(2), part(0), part(1)])):
            load.generate()
        self.assertEqual((load.wrong, len(load.wrong_seen)), (7, 3))


class Bias(unittest.TestCase):
    def rows(self, engine, scatter):
        step = lambda rate, p99: dict(offered=rate, windows=[dict(p99_ms=p99 * f) for f in scatter])
        ladder = [step(1200.0, 20.0), step(1000.0, 9.0)]
        return [dict(workload="w4", engine=engine, kind="run", rep=1, closed=dict(ok_per_second=1300.0),
                     ladder=ladder, sustained=ladder[1])]

    def test_sides_that_scatter_differently_raise_the_allowance(self):
        steady, wild = (1, 1, 1), (0.3, 1, 4)
        rows = self.rows("java", wild) + self.rows("neura-inproc", steady)
        allowance, found = score.bias_allowance(rows, ["w4"], "neura-inproc")
        self.assertNotEqual(found["w4"], 0)
        self.assertGreater(allowance, score.PLAN["bias_allowance_floor"])
        self.assertEqual(score.bias_allowance(rows, ["w4"], "neura-inproc")[0], allowance)  # the same every time
        rows = self.rows("java", steady) + self.rows("neura-inproc", steady)
        self.assertEqual(score.bias_allowance(rows, ["w4"], "neura-inproc")[0], score.PLAN["bias_allowance_floor"])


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

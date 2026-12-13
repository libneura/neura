#!/usr/bin/env python3
"""Join exact-commit Linux evidence; never produce a performance headline."""

import argparse
import importlib.util
import json
from pathlib import Path
import re
import sys

from matrix import budget, digest, reduce, write

ROOT = Path(__file__).resolve().parent
ARTIFACTS = ("neura", "compiler", "nvm", "sdk", "host", "java", "jdk")
WORKLOADS = tuple(f"w{n}" for n in range(1, 11))
RECEIPTS = ("build", "deterministic", "reference", "prepared-lifecycle", *WORKLOADS)
MATRIX = {"w1", "w2", "w3", "w4", "w7", "w8", "w9"}
ENGINES = ("neura", "java")
SUITES = ("reference-conformance", "cross-tier-differential", "schedule-exploration",
          "asan", "ubsan", "tsan", "lsan", "legacy-replay", "parallel-replay")
MAX_JSON = 128 * 1024 * 1024


class EvidenceError(ValueError):
    pass


def check(condition, message):
    if not condition:
        raise EvidenceError(message)


def json_file(path):
    check(path.stat().st_size <= MAX_JSON, "normalized JSON exceeds bound")
    with path.open(encoding="utf-8") as handle:
        obj = json.load(handle)
    check(isinstance(obj, (dict, list)), "expected structured JSON evidence")
    return obj


def module(name, file):
    spec = importlib.util.spec_from_file_location(name, file)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


def required_files(kind):
    if kind == "build":
        return ("report", "build-log", "sdk-log", "nvm-log", "host-log")
    if kind == "deterministic":
        return ("report", *SUITES)
    if kind == "reference":
        return ("report", *WORKLOADS)
    if kind == "prepared-lifecycle":
        return ("report", "image")
    if kind in MATRIX:
        return ("manifest", "samples")
    if kind == "w5":
        return ("bindings", *(f"{engine}-{trial}" for engine in ENGINES for trial in range(1, 4)))
    if kind == "w6":
        return ("plan", *(f"{engine}-{item}" for engine in ENGINES
                           for item in ("started", "completed", "arrivals", "controls")))
    return tuple(f"{engine}-{item}" for engine in ENGINES
                 for item in ("plan", "run", "started", "completed", "arrivals", "gauges", "lifecycle"))


class Bundle:
    def __init__(self, root, expected_commit):
        self.root = root.resolve()
        self.commit = expected_commit
        self.artifacts = {}
        self.files = {}
        self.issues = {}
        self.checked = {}
        self.observed = {}

    def fail(self, name, reason):
        self.issues.setdefault(name, []).append(str(reason))

    def member(self, desc):
        check(isinstance(desc, dict), "missing artifact descriptor")
        supplied = Path(desc["path"])
        expected = desc["sha256"]
        check(isinstance(expected, str) and re.fullmatch("[a-f0-9]{64}", expected), "invalid SHA-256")
        check(not supplied.is_absolute() and ".." not in supplied.parts, "unsafe bundle-relative path")
        path = (self.root / supplied).resolve(strict=True)
        check(path.is_relative_to(self.root) and path.is_file(), "not a file inside the evidence bundle")
        prior = path.stat()
        check(type(desc["bytes"]) is int and prior.st_size == desc["bytes"] and prior.st_size > 0,
              "file length mismatch or empty evidence")
        actual = digest(path)
        after = path.stat()
        token = self.identity(after)
        check(self.identity(prior) == token and actual == expected,
              "file changed during inspection or digest mismatch")
        check(self.observed.get(path, token) == token, "file changed between references")
        self.observed[path] = token
        return path

    @staticmethod
    def identity(stat):
        return (stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns)

    def frozen(self):
        for path, token in self.observed.items():
            try:
                check(self.identity(path.stat()) == token, "attachment metadata changed after verification")
            except (OSError, ValueError) as error:
                self.fail("bundle_integrity", f"{path.relative_to(self.root)}: {error}")

    def versions(self, artifacts):
        check(set(self.artifacts) == set(ARTIFACTS), "top-level executable/SDK identities incomplete")
        check(isinstance(artifacts, dict), "artifact identities missing")
        for name, expected in self.artifacts.items():
            check(artifacts.get(name) == expected, f"{name} artifact does not match the release bundle")

    def index(self, body):
        if not isinstance(body, dict):
            self.fail("index", "expected a JSON object")
            body = {}
        if body.get("schema") != "nvm-linux-release-evidence-v1":
            self.fail("index", "incorrect or missing schema")
        if body.get("commit") != self.commit:
            self.fail("index", "commit does not match the expected full Git revision")
        if body.get("platform") != "linux":
            self.fail("index", "Linux platform evidence required")
        artifacts = body.get("artifacts")
        if not isinstance(artifacts, dict):
            artifacts = {}
        for name in ARTIFACTS:
            try:
                entry = artifacts.get(name)
                self.member(entry)
                self.artifacts[name] = entry["sha256"]
            except (OSError, ValueError, TypeError, KeyError) as error:
                self.fail(f"artifacts.{name}", error)
        receipts = body.get("receipts")
        if not isinstance(receipts, dict):
            receipts = {}
        for kind in RECEIPTS:
            label = f"receipts.{kind}"
            try:
                card = json_file(self.member(receipts.get(kind)))
                check(isinstance(card, dict), "receipt envelope is not an object")
            except (OSError, ValueError, TypeError, KeyError) as error:
                self.fail(label, error)
                card = {}
            if card.get("commit") != self.commit or card.get("kind") != kind:
                self.fail(label, "receipt commit or kind mismatch")
            try:
                self.versions(card.get("artifacts"))
            except EvidenceError as error:
                self.fail(label, error)
            material = card.get("files")
            if not isinstance(material, dict):
                material = {}
            self.files[kind] = {}
            for name in required_files(kind):
                try:
                    self.files[kind][name] = self.member(material.get(name))
                except (OSError, ValueError, TypeError, KeyError) as error:
                    self.fail(f"{label}.{name}", error)
            if label not in self.issues and len(self.files[kind]) == len(required_files(kind)):
                try:
                    self.verify(kind)
                    self.checked[kind] = "evidence links and supported gates checked"
                except (OSError, ValueError, TypeError, KeyError, AttributeError, IndexError) as error:
                    self.fail(label, error)

    def verify(self, kind):
        files = self.files[kind]
        if kind in ("build", "deterministic", "reference"):
            report = json_file(files["report"])
            check(report["commit"] == self.commit, "inner report did not name the exact revision")
            self.versions(report["artifacts"])
            if kind == "build":
                check(report["platform"] == "linux" and report["clean_source"] is True
                      and report["build_exit"] == 0 and report.get("toolchain"), "unverified clean Linux build")
                smoke = report["entry_smokes"]
                check(all(smoke.get(name) == 0 for name in ("nvm", "sdk", "host")),
                      "Linux NVM, SDK runner and host entry checks did not all pass")
            elif kind == "deterministic":
                for name in SUITES:
                    suite = report["suites"][name]
                    check(type(suite["passed"]) is int and suite["passed"] > 0
                          and suite["failed"] == suite["skipped"] == 0 and suite["exit"] == 0,
                          f"{name}: failed, skipped or unmeasured coverage")
                replay = report["parallel_replay"]
                check(report["trace_versions"] == [1, 2, 3, 4] and replay["unique_recordings"] >= 1000
                      and replay["one_worker_matches"] == replay["original_worker_matches"] == replay["unique_recordings"]
                      and replay["divergences"] == replay["real_external_effects"] == 0,
                      "legacy/parallel replay coverage or safety gates not met")
            else:
                for workload in WORKLOADS:
                    record = report["workloads"][workload]
                    check(record["mode"] == "reference" and type(record["checks"]) is int
                          and record["checks"] > 0 and record["failed"] == record["skipped"] == 0,
                          f"{workload}: reference route correctness is unverified")
        elif kind == "prepared-lifecycle":
            validator = module("release_prepared_lifecycle", ROOT / "prepared/lifecycle_contract.py")
            report = json_file(files["report"])
            check(report["target_commit"] == self.commit and report["host_sha256"] == self.artifacts["host"]
                  and report["image_sha256"] == digest(files["image"]),
                  "prepared lifecycle host/image or exact commit does not match")
            check(validator.acceptable(report), "bounded prepared App lifecycle checks not established")
        elif kind in MATRIX:
            manifest = json_file(files["manifest"])
            self.versions(manifest["artifacts"])
            check(manifest["settings"]["neura_revision"] == self.commit, "matrix Neura revision mismatch")
            check(manifest["profile"].get("workload", "w1") == kind, "wrong workload manifest")
            planned = json_file(ROOT / ("w1-profile.json" if kind == "w1" else f"{kind}/profile.json"))
            check(manifest["profile"] == planned, "matrix workload does not use the exact frozen profile")
            slots = []
            for r in range(planned["repetitions"]):
                for index, rate in enumerate(planned["rates"]):
                    order = ENGINES if (r + index) % 2 == 0 else tuple(reversed(ENGINES))
                    slots.extend(dict(id=f"{engine}-{rate}-{r + 1}", engine=engine, rate=rate,
                                      repetition=r + 1) for engine in order)
            check(manifest["slots"] == slots, "matrix omitted, added or reordered frozen trials")
            receipt = reduce(manifest, json_file(files["samples"]))
            check(receipt.get(f"{kind}_ratio") is not None, "matrix lacks eligible bracketed controlled points")
        elif kind == "w5":
            self.verify_idle(files)
        elif kind == "w6":
            self.verify_overload(files)
        else:
            self.verify_soak(files)

    def verify_idle(self, files):
        bindings = json_file(files["bindings"])
        check(bindings["commit"] == self.commit, "W5 observation binding has different commit")
        self.versions(bindings["artifacts"])
        global_budget = None
        seen = set()
        for engine in ENGINES:
            for trial in range(1, 4):
                name = f"{engine}-{trial}"
                result = json_file(files[name])
                observed = digest(files[name])
                check(bindings["observations"][name] == observed and observed not in seen,
                      "W5 run duplicated or not held by binding receipt")
                seen.add(observed)
                check(result["profile"] == "W5-http1-quiescent-epoch-v1" and result["qualifying_epoch"] is True
                      and result["count"] == result["live_all_phases"] == 100_000
                      and all(result["phases"][phase] == {"ok": 100_000}
                              for phase in ("open", "hold", "close_probe")), "W5 lost sockets or lacks a qualified epoch")
                check(len(result["slots"]) == 100_000 and all(
                    row["slot"] == index and all(row[phase] == "ok" for phase in ("open", "hold", "close_probe"))
                    for index, row in enumerate(result["slots"])), "W5 raw socket observations incomplete")
                check(result["hold_seconds"] >= 1 and result["probe_timeout_ms"] == 1000,
                      "W5 idle/probe timing differs from the frozen profile")
                resources = result["resources"]
                readings = (resources["before"], resources["held"], resources["after"])
                for reading in readings:
                    key = (reading["boot_id"], reading["topology"], budget(reading))
                    if global_budget is None:
                        global_budget = key
                    check(key == global_budget, "W5 CPU/memory controls were not equivalent")
                    for label in ("service", "generator"):
                        counts = reading[label]
                        check(counts["fds"]["eligible"] is True and counts["memory_peak"] <= counts["memory_bytes"],
                              "W5 descriptor or memory evidence invalid")
                check(all(resources["held"][label]["fds"]["sockets"] >= 100_000
                          for label in ("service", "generator")), "W5 physical socket accounting incomplete")

    def verify_overload(self, files):
        paths = self.files["w1"]
        plan = json_file(files["plan"])
        self.versions(plan["artifacts"])
        check("w1" in self.checked and plan["w1_manifest_sha256"] == digest(paths["manifest"])
              and plan["w1_samples_sha256"] == digest(paths["samples"]), "W6 is not linked to the verified W1 evidence")
        driver = module("release_w6_normalize", ROOT / "w6/run.py")
        reducer = module("release_w6_reduce", ROOT / "w6/overload.py")
        actual = reducer.freeze(json_file(reducer.PROFILE), json_file(paths["manifest"]), json_file(paths["samples"]))
        check(all(plan[key] == value for key, value in actual.items()), "W6 plan differs from recomputed W1 capacity")
        for engine in ENGINES:
            directory = files[f"{engine}-started"].parent
            for stem, extension in (("started", "json"), ("completed", "json"), ("arrivals", "ndjson")):
                check(files[f"{engine}-{stem}"] == directory / f"{stem}.{extension}", "W6 journal names not canonical")
            check(json_file(files[f"{engine}-started"])["plan_sha256"] == digest(files["plan"]),
                  "W6 journal pins a different plan")
            samples = driver.normalize(plan, engine, directory, json_file(files[f"{engine}-controls"]))
            check(reducer.evaluate(plan, engine, samples)["qualifies"], "W6 overload/recovery gates not satisfied")

    def verify_soak(self, files):
        soak = module("release_w10_audit", ROOT / "w10/soak.py")
        outcomes = {}
        for engine in ENGINES:
            plan = json_file(files[f"{engine}-plan"])
            self.versions(plan["artifacts"])
            check(plan["settings"]["neura_revision"] == self.commit, "W10 Neura revision mismatch")
            check(plan["profile"] == json_file(soak.PROFILE) and plan["profile_sha256"] == digest(soak.PROFILE),
                  "W10 requires the exact 24-hour profile")
            raw = [soak.read_ndjson(files[f"{engine}-{kind}"]) for kind in ("gauges", "lifecycle")]
            report = soak.audit_journal(plan, json_file(files[f"{engine}-run"]), digest(files[f"{engine}-plan"]),
                                        soak.read_receipt(files[f"{engine}-started"]),
                                        soak.read_receipt(files[f"{engine}-completed"]),
                                        files[f"{engine}-arrivals"], *raw)
            check(report["qualifies"], "W10 evidence does not qualify")
            outcomes[engine] = plan, report
        soak.paired(*outcomes["neura"], *outcomes["java"])

    def report(self):
        return dict(schema="nvm-linux-evidence-link-audit-v1", commit=self.commit,
                    artifacts=self.artifacts, checked=self.checked, missing_or_ineligible=self.issues,
                    evidence_links_complete=not self.issues and set(self.checked) == set(RECEIPTS),
                    production_qualified=False, headline="withheld",
                    note="Integrity and supported normalized gates are not independent proof of execution or release readiness.")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--index", type=Path, required=True)
    p.add_argument("--expected-commit", required=True)
    p.add_argument("--output", type=Path, required=True)
    args = p.parse_args()
    if not re.fullmatch("[0-9a-f]{40}", args.expected_commit):
        p.error("provide the full expected lowercase hexadecimal commit")
    bundle = Bundle(args.index.parent, args.expected_commit)
    source_hash = None
    try:
        source_hash = digest(args.index)
        data = json_file(args.index)
    except (OSError, ValueError, TypeError) as error:
        bundle.fail("index", error)
        data = {}
    bundle.index(data)
    bundle.frozen()
    try:
        if source_hash is not None and source_hash != digest(args.index):
            bundle.fail("index", "index changed during inspection")
    except OSError as error:
        bundle.fail("index", error)
    try:
        write(args.output, bundle.report() | {"index_sha256": source_hash})
    except (OSError, TypeError, ValueError) as error:
        print(f"unable to save release evidence audit: {error}", file=sys.stderr)
        return 2
    return int(not bundle.report()["evidence_links_complete"])


if __name__ == "__main__":
    raise SystemExit(main())

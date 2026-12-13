import copy
import importlib.util
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from matrix import digest, read, write

SOURCE = Path(__file__).with_name("w2") / "preflight.py"
spec = importlib.util.spec_from_file_location("dependency_preflight", SOURCE)
preflight = importlib.util.module_from_spec(spec)
spec.loader.exec_module(preflight)


class DependencyPreflight(unittest.TestCase):
    def test_exact_postgres_role_and_dataset(self):
        fields = dict(version=180007, user="w2_reader", db="w2", read_only="on", statement_timeout="1s",
                      select=True, write=False, fsync="on", logged=True, rows=65536, wrong_rows=0)
        self.assertTrue(preflight.exact_w2_row(fields))
        for key, changed in (("write", True), ("rows", 65535), ("wrong_rows", 1), ("read_only", "off")):
            self.assertFalse(preflight.exact_w2_row(fields | {key: changed}))

    def test_unaccounted_cgroups_never_trigger_live_checks(self):
        with tempfile.TemporaryDirectory() as home:
            directory = Path(home)
            p = directory / "test-input"
            p.write_bytes(b"fixture")
            commit = "a" * 40
            profile = read(preflight.W3 / "profile.json")
            names = ("neura", "java", "generator", "image", "downstream")
            manifest = directory / "plan.json"
            write(manifest, dict(profile=profile, settings={"neura_revision": commit},
                                 artifacts={name: digest(p) for name in names}))
            args = SimpleNamespace(manifest=manifest, engine="neura", workload="w3", commit=commit,
                                   artifact=[f"{name}={p}" for name in names], port=2000,
                                   dependency_port=[1001, 1002, 1003], dependency_pid=3,
                                   service_pid=1, generator_pid=2, service_cgroup="/missing",
                                   generator_cgroup="/missing", dependency_cgroup="/missing")
            with patch.object(preflight, "resource_capture", side_effect=ValueError("no cgroup")):
                with patch.object(preflight, "require_loopback_listener", side_effect=AssertionError(
                        "live dependency was contacted without a qualifying domain")):
                    result = preflight.controlled(args)
            self.assertFalse(result["eligible_for_preflight"])
            self.assertIn("artifact_identities", result)
            self.assertTrue(any("no cgroup" in blocker for blocker in result["blockers"]))
            self.assertTrue(any("wire: withheld" in blocker for blocker in result["blockers"]))

    def test_pairing_fails_on_generator_budget_change(self):
        unit = dict(cpus=[0], quota_us=100000, period_us=100000, memory_bytes=1 << 30, swap_bytes=0)
        a = dict(engine="neura", eligible_for_preflight=True, artifact_identities={}, workload="w2",
                 commit="fixture", manifest_sha256="fixture", resource_domains={
                     **{name: dict(unit) for name in ("service", "generator", "downstream")},
                     "boot_id": "fixture", "topology": {},
                 })
        b = copy.deepcopy(a)
        b["engine"] = "java"
        self.assertTrue(preflight.paired(a, b)["paired_preflight_passed"])
        b["resource_domains"]["generator"]["memory_bytes"] *= 2
        self.assertFalse(preflight.paired(a, b)["paired_preflight_passed"])

import json
from pathlib import Path
import tempfile
import unittest

from matrix import digest
from release_evidence import ARTIFACTS, ROOT, Bundle, required_files

COMMIT = "1" * 40


def file(directory, name, value):
    path = directory / name
    path.write_text(json.dumps(value) if not isinstance(value, str) else value, encoding="utf-8")
    return dict(path=name, sha256=digest(path), bytes=path.stat().st_size)


class ReleaseEvidence(unittest.TestCase):
    def fixture(self, directory):
        artifacts = {name: file(directory, name, f"fixture for {name}") for name in ARTIFACTS}
        return dict(schema="nvm-linux-release-evidence-v1", commit=COMMIT, platform="linux",
                    artifacts=artifacts, receipts={})

    def versions(self, index):
        return {name: item["sha256"] for name, item in index["artifacts"].items()}

    def test_missing_artifact_and_workload_inputs_are_all_reported(self):
        with tempfile.TemporaryDirectory() as home:
            result = Bundle(Path(home), COMMIT)
            result.index({})
            report = result.report()
            for expected in ("artifacts.nvm", "artifacts.sdk", "receipts.deterministic.parallel-replay",
                             "receipts.w2.samples", "receipts.w7.manifest", "receipts.w10.java-lifecycle",
                             "receipts.w10.neura-started", "receipts.w10.java-completed"):
                self.assertIn(expected, report["missing_or_ineligible"])
            self.assertFalse(report["production_qualified"])
            self.assertEqual(report["headline"], "withheld")

    def test_clean_build_linkage_and_tampered_bytes(self):
        with tempfile.TemporaryDirectory() as home:
            directory = Path(home)
            index = self.fixture(directory)
            identities = self.versions(index)
            report_files = {name: file(directory, name, "fixture log")
                            for name in required_files("build") if name != "report"}
            report_files["report"] = file(directory, "build-report.json", dict(
                commit=COMMIT, artifacts=identities, platform="linux", toolchain="test",
                clean_source=True, build_exit=0, entry_smokes=dict(nvm=0, sdk=0, host=0)))
            index["receipts"]["build"] = file(directory, "build-receipt.json", dict(
                commit=COMMIT, kind="build", artifacts=identities, files=report_files))
            first = Bundle(directory, COMMIT)
            first.index(index)
            self.assertIn("build", first.checked)
            self.assertFalse(first.report()["evidence_links_complete"])
            (directory / "nvm").write_text("same-ish length but different content")
            second = Bundle(directory, COMMIT)
            second.index(index)
            self.assertNotIn("build", second.checked)
            self.assertIn("artifacts.nvm", second.issues)

    def test_commitless_lifecycle_diagnostic_is_not_release_evidence(self):
        with tempfile.TemporaryDirectory() as home:
            directory = Path(home)
            index = self.fixture(directory)
            identities = self.versions(index)
            image = file(directory, "fixture.nvr", "offline fixture")
            report = file(directory, "lifecycle.json", {
                "target_commit": None, "host_sha256": identities["host"], "image_sha256": image["sha256"],
                "observed_lifecycle_checks_pass": True,
            })
            index["receipts"]["prepared-lifecycle"] = file(directory, "lifecycle-receipt.json", {
                "kind": "prepared-lifecycle", "commit": COMMIT, "artifacts": identities,
                "files": dict(report=report, image=image),
            })
            bundle = Bundle(directory, COMMIT)
            bundle.index(index)
            self.assertNotIn("prepared-lifecycle", bundle.checked)
            self.assertIn("exact commit", bundle.issues["receipts.prepared-lifecycle"][0])

    def test_scope_and_revision_are_not_inferred(self):
        with tempfile.TemporaryDirectory() as home:
            directory = Path(home)
            index = self.fixture(directory)
            index["artifacts"]["nvm"]["path"] = "../nvm"
            bundle = Bundle(directory, "2" * 40)
            bundle.index(index)
            self.assertIn("index", bundle.issues)
            self.assertIn("relative", bundle.issues["artifacts.nvm"][0])

    def test_frozen_matrix_requires_every_trial_even_if_ratio_supplied(self):
        with tempfile.TemporaryDirectory() as home:
            directory = Path(home)
            index = self.fixture(directory)
            identities = self.versions(index)
            profile = json.loads((ROOT / "w1-profile.json").read_text())
            manifest = dict(profile=profile, artifacts=identities, settings={"neura_revision": COMMIT}, slots=[])
            attachments = dict(manifest=file(directory, "manifest.json", manifest),
                               samples=file(directory, "samples.json", {"w1_ratio": 1.50}))
            index["receipts"]["w1"] = file(directory, "w1.json", dict(
                commit=COMMIT, kind="w1", artifacts=identities, files=attachments))
            bundle = Bundle(directory, COMMIT)
            bundle.index(index)
            self.assertIn("frozen trials", bundle.issues["receipts.w1"][0])
            self.assertNotIn("w1", bundle.checked)

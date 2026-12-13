import copy
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).with_name("w10")))
from mixed_contract import HOUR_SLOTS, case  # noqa: E402
from soak import DOMAINS, NS, PROFILE, audit, audit_arrivals, audit_journal, paired, read, read_process_budget  # noqa: E402
from stream_contract import BLOCK_BYTES  # noqa: E402


class Soak(unittest.TestCase):
    def fixture(self):
        profile = read(PROFILE)
        profile.update(duration_seconds=40, gauge_every_seconds=1, tail_reference_seconds=10, report_window_seconds=20)
        targets = dict(cpus=[0], quota_us=100000, period_us=100000, memory_bytes=1024000, swap_bytes=0, pids_max=128)
        settings = dict(hardware="test", pacing="test", queue="test", cold_probe="test", shutdown="test",
                        isolation="request-isolated")
        plan = dict(engine="neura", profile=profile, profile_sha256="profile", artifacts={}, settings=settings,
                    domains={name: {"pid": index + 10} for index, name in enumerate(DOMAINS)},
                    baseline=dict(boot_id="fixture", roots={}, inodes={}, topology={},
                                  **{name: dict(**targets, pids_events_max=0, memory_events=dict(oom=0, oom_kill=0))
                                     for name in DOMAINS}))
        origin = 150 * NS
        timing = dict(engine="neura", profile_sha256="profile", artifacts={}, boot_id="fixture",
                      cold_launch_ns=NS, ready_ns=2 * NS, first_correct_ns=3 * NS,
                      measurement_start_ns=origin, measurement_end_ns=origin + 40 * NS,
                      drain_end_ns=origin + 40 * NS, ready_and_first_oracles_passed=True,
                      generator_calibrated_rps=20)
        events = []
        for i in range(400):
            choice = case(i)
            due = origin + i * NS // 10
            events.append(dict(slot=i, case=choice.kind, due_ns=due, dispatch_ns=due,
                               terminal_ns=due + (80_000_000 if choice.status == 504 else 1_000_000),
                               status=choice.status, oracle_passed=True, outcome="correct", response_id=str(i),
                               verified_payload_bytes=32 * BLOCK_BYTES if choice.kind.startswith("stream") else 0))
        gauges = [dict(due_second=i, monotonic_ns=origin + i * NS, ready=True, boot_id="fixture", inodes={}, roots={},
                       queue_depth=0, queue_source="test", domains={name: dict(settings=targets, fds=5, processes=1, memory_bytes=1000,
                                                       memory_peak=2000, cpu_usec=i, cpu_throttled_usec=0, oom=0,
                                                       oom_kill=0, kernel_tasks=8, pids_events_max=0) for name in DOMAINS}) for i in range(41)]
        life = [dict(event=event, domain=name, monotonic_ns=moment, pid=plan["domains"][name]["pid"], exit_status=0)
                for event, moment in (("start", NS), ("stop", origin + 41 * NS))
                for name in DOMAINS]
        return plan, timing, events, gauges, life

    def test_schedule_and_hourly_faults(self):
        self.assertEqual(case(16).status, 502)
        self.assertEqual(case(HOUR_SLOTS + 16).status, 504)
        self.assertEqual(case(19).kind, "stream_slow")
        self.assertEqual(case(39).kind, "stream_fast")
        self.assertEqual(case(17).kind, "fanout")
        self.assertEqual(case(7).kind, "auth_unauthenticated")
        self.assertEqual(case(8).kind, "auth_forbidden")

    def test_complete_short_evidence_is_not_qualification(self):
        args = self.fixture()
        result = audit(*args)
        self.assertEqual(result["failures"], [])
        self.assertFalse(result["qualifies"])
        self.assertEqual(result["verified_faults"], 1)
        self.assertEqual(result["resources"]["service"]["cpu_usec"], 40)
        with self.assertRaises(ValueError):
            audit(*args[:2], args[2][:-1], *args[3:])

    def test_duplicate_info_and_partial_stream_cannot_disappear(self):
        plan, timing, arrivals, _, _ = self.fixture()
        arrivals[1]["response_id"] = arrivals[0]["response_id"]
        arrivals[19]["verified_payload_bytes"] -= 1
        classes, _, _, failures = audit_arrivals(plan["profile"], timing["measurement_start_ns"], arrivals)
        self.assertEqual(classes["stream_slow"]["outcomes"]["incorrect"], 1)
        self.assertEqual(classes["info"]["outcomes"]["incorrect"], 1)
        self.assertTrue(failures)

    def test_restart_and_resource_growth_are_reported(self):
        plan, timing, arrivals, gauges, lifecycle = self.fixture()
        for row in gauges[-10:]:
            row["domains"]["service"]["fds"] += 17
        lifecycle.append(dict(event="restart", domain="service", monotonic_ns=timing["drain_end_ns"] + 2 * NS, pid=10))
        report = audit(plan, timing, arrivals, gauges, lifecycle)
        self.assertTrue(any("retention" in message for message in report["failures"]))
        self.assertTrue(any("restart" in message for message in report["failures"]))

    def test_pids_controls_and_accounting_fail_closed(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            for key, value in (("pids.max", "32"), ("pids.current", "12"), ("pids.events", "max 2")):
                (path / key).write_text(value)
            self.assertEqual(read_process_budget(path), dict(pids_max=32, kernel_tasks=12, pids_events_max=2))
            for invalid in ("max", "0", "-1", "11"):
                (path / "pids.max").write_text(invalid)
                with self.assertRaises(ValueError):
                    read_process_budget(path)
            (path / "pids.max").write_text("32")
            (path / "pids.events").unlink()
            with self.assertRaises(OSError):
                read_process_budget(path)

    def test_pids_budget_change_hit_and_live_task_count_are_reported(self):
        plan, run, arrivals, gauges, lifecycle = self.fixture()
        gauges[1]["domains"]["generator"]["settings"] = dict(gauges[1]["domains"]["generator"]["settings"],
                                                             pids_max=256)
        gauges[1]["domains"]["downstream"]["kernel_tasks"] = 129
        gauges[-1]["domains"]["service"]["pids_events_max"] = 1
        result = audit(plan, run, arrivals, gauges, lifecycle)
        self.assertTrue(any("generator controls changed" in item for item in result["failures"]))
        self.assertTrue(any("downstream task limit failed" in item for item in result["failures"]))
        self.assertTrue(any("service PID limit hit" in item for item in result["failures"]))
        self.assertFalse(result["qualifies"])

    def test_durable_driver_binding_is_checked_on_short_offline_fixture(self):
        plan, run, arrivals, gauges, lifecycle = self.fixture()
        origin = run["measurement_start_ns"]
        common = dict(mode="sustained", epoch="1" * 32, plan_sha256="exact")
        started = dict(common, measurement_start_ns=origin, scheduled=400, rate=10, port=18081)
        raw = "".join(json.dumps(entry, separators=(",", ":")) + "\n" for entry in arrivals).encode()
        completed = dict(common, rows=400, raw_sha256=hashlib.sha256(raw).hexdigest(), raw_bytes=len(raw),
                         outcomes={"correct": 400}, max_live_sockets=1, wire_read_bytes=1,
                         max_wire_write_bytes_reserved=1, measurement_start_ns=origin,
                         measurement_end_ns=run["measurement_end_ns"], drain_end_ns=run["drain_end_ns"])
        with tempfile.TemporaryDirectory() as staging:
            filename = Path(staging) / "arrivals.ndjson"
            filename.write_bytes(raw)
            args = plan, run, "exact", started, completed, filename, gauges, lifecycle
            report = audit_journal(*args)
            self.assertFalse(report["qualifies"])
            self.assertEqual(report["driver"]["raw_sha256"], completed["raw_sha256"])
            for marker, change in ((started, {"mode": "smoke"}), (started, {"plan_sha256": "other"}),
                                   (completed, {"epoch": "2" * 32}), (completed, {"max_live_sockets": 65}),
                                   (completed, {"outcomes": {"correct": True}}),
                                   (completed, {"raw_bytes": len(raw) + 1})):
                with self.subTest(change=change):
                    old = dict(marker)
                    marker.update(change)
                    try:
                        with self.assertRaises(ValueError):
                            audit_journal(*args)
                    finally:
                        marker.clear()
                        marker.update(old)
            filename.write_bytes(raw.replace(b'"response_id":"0"', b'"response_id":"z"', 1))
            with self.assertRaisesRegex(ValueError, "durable driver completion"):
                audit_journal(*args)

    def test_pair_exclusion_rules(self):
        neura, *_ = self.fixture()
        java = copy.deepcopy(neura)
        java["engine"] = "java"
        for index, role in enumerate(DOMAINS):
            neura["baseline"]["roots"][role] = 1 + index
            java["baseline"]["roots"][role] = 1 + index
            java["domains"][role]["pid"] += 100
        # Control-plane-only fixtures; neither represents a measured pass.
        n = dict(engine="neura", qualifies=True, driver={"epoch":"a"},
                 cold=dict(first_domain_start_ns=100, last_domain_event_ns=200))
        j = dict(engine="java", qualifies=True, driver={"epoch":"b"},
                 cold=dict(first_domain_start_ns=201, last_domain_event_ns=300))
        java["baseline"]["downstream"]["pids_max"] += 1
        with self.assertRaisesRegex(ValueError, "budgets differ"):
            paired(neura, n, java, j)
        java["baseline"]["downstream"]["pids_max"] -= 1
        j["cold"]["first_domain_start_ns"] = 200
        with self.assertRaisesRegex(ValueError, "lifetimes overlap"):
            paired(neura, n, java, j)
        j["cold"]["first_domain_start_ns"] = 201
        j["driver"]["epoch"] = "a"
        with self.assertRaisesRegex(ValueError, "epochs must be independent"):
            paired(neura, n, java, j)
        j["driver"]["epoch"] = "b"
        java["domains"]["downstream"]["pid"] = neura["domains"]["downstream"]["pid"]
        with self.assertRaisesRegex(ValueError, "reused a live process"):
            paired(neura, n, java, j)

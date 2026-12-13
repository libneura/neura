import copy
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).with_name("w10")))
from mixed_contract import HOUR_SLOTS, case  # noqa: E402
from soak import DOMAINS, NS, PROFILE, audit, audit_arrivals, paired, read  # noqa: E402
from stream_contract import BLOCK_BYTES  # noqa: E402


class Soak(unittest.TestCase):
    def fixture(self):
        profile = read(PROFILE)
        profile.update(duration_seconds=40, gauge_every_seconds=1, tail_reference_seconds=10, report_window_seconds=20)
        targets = dict(cpus=[0], quota_us=100000, period_us=100000, memory_bytes=1024000, swap_bytes=0)
        settings = dict(hardware="test", pacing="test", queue="test", cold_probe="test", shutdown="test",
                        isolation="request-isolated")
        plan = dict(engine="neura", profile=profile, profile_sha256="profile", artifacts={}, settings=settings,
                    domains={name: {"pid": index + 10} for index, name in enumerate(DOMAINS)},
                    baseline=dict(boot_id="fixture", roots={}, inodes={}, topology={},
                                  **{name: dict(**targets, memory_events=dict(oom=0, oom_kill=0))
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
                                                       oom_kill=0) for name in DOMAINS}) for i in range(41)]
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

    def test_pair_refuses_nonmatching_budgets(self):
        neura, *_ = self.fixture()
        java = copy.deepcopy(neura)
        java["engine"] = "java"
        n, j = (dict(engine=key, qualifies=True) for key in ("neura", "java"))
        self.assertIn("engine_reports", paired(neura, n, java, j))
        java["baseline"]["downstream"]["memory_bytes"] += 1024
        with self.assertRaises(ValueError):
            paired(neura, n, java, j)

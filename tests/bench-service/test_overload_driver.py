from pathlib import Path
import hashlib
import json
import tempfile
import sys
import unittest

sys.path.insert(0, str(Path(__file__).with_name("w6")))
from run import frozen_phases, normalize, offers  # noqa: E402
from overload import PROFILE, read
from matrix import digest  # noqa: E402


class OverloadSchedule(unittest.TestCase):
    def test_continuous_phase_arrivals_and_exact_boundary(self):
        origin = 10_000
        phases = [("stable", 2, 1_000_000_000, 2), ("overload", 4, 1_000_000_000, 4),
                  ("recovery", 2, 1_000_000_000, 2)]
        offers_by_time = list(offers(phases, origin))
        self.assertEqual([row[0] for row in offers_by_time], list(range(8)))
        self.assertEqual(offers_by_time[2], (2, "overload", 0, origin + 1_000_000_000))
        self.assertEqual(offers_by_time[6], (6, "recovery", 0, origin + 2_000_000_000))

    def test_plan_gates_phase_and_hard_rate(self):
        def fixture(capacity, low, high):
            phases = [dict(phase=name, engine="neura", rate=rate, seconds=60)
                      for name, rate in zip(("stable", "overload", "recovery"), (low, high, low))]
            return dict(profile=read(PROFILE), engines={"neura": {"w1_capacity": capacity, "slots": phases}})
        low = fixture(20, 16, 40)
        self.assertEqual([row[1] for row in frozen_phases(low, "neura")], [16, 40, 16])
        low["engines"]["neura"]["slots"][1]["rate"] = 39
        with self.assertRaises(ValueError):
            frozen_phases(low, "neura")
        with self.assertRaises(ValueError):
            frozen_phases(fixture(20_000, 16_000, 40_000), "neura")

    def test_complete_phase_boundaries_and_recovery_bins(self):
        profile = read(PROFILE)
        slots = [dict(id=f"neura-{name}", phase=name, engine="neura", repetition=1, rate=rate, seconds=60)
                 for name, rate in zip(("stable", "overload", "recovery"), (1, 4, 1))]
        driver = digest(Path(__file__).parent / "w6" / "run.py")
        plan = dict(profile=profile, engines={"neura": {"w1_capacity": 2, "slots": slots}},
                    artifacts={}, w6_driver_sha256=driver)
        phases = frozen_phases(plan, "neura")
        origin = 500_000_000_000
        generation = [dict(phase=name, monotonic_ns=origin + index * 60_000_000_000, pid=7, generation=8)
                      for index, name in enumerate(("stable", "overload", "recovery", "drain"))]
        controls = dict(service_generation=8, phases={
            row["phase"]: dict(before={"monotonic_ns": row["monotonic_ns"]},
                               after={"monotonic_ns": row["monotonic_ns"] + 60_000_000_000})
            for row in generation[:-1]})
        records = []
        for slot, phase, index, due in offers(phases, origin):
            rejects = phase == "overload" and index % 2 == 0
            records.append(dict(slot=slot, phase=phase, phase_slot=index, due_ns=due, dispatch_ns=due,
                                terminal_ns=due + 100_000, status=503 if rejects else 200,
                                outcome="rejected" if rejects else "ok", response_id=None if rejects else str(slot)))
        raw = "".join(json.dumps(record) + "\n" for record in records).encode()
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            (directory / "started.json").write_text(json.dumps(dict(mode="run", engine="neura", origin=origin,
                end=origin + 180_000_000_000, scheduled=len(records), phases=phases)))
            (directory / "completed.json").write_text(json.dumps(dict(mode="run", rows=len(records),
                driver_sha256=driver, raw_sha256=hashlib.sha256(raw).hexdigest(), generations=generation)))
            (directory / "arrivals.ndjson").write_bytes(raw)
            normalized = normalize(plan, "neura", directory, controls)
            self.assertEqual(normalized[1]["outcomes"]["rejected"], 120)
            self.assertEqual(len(normalized[2]["one_second_arrival_bins"]), 60)
            controls["service_generation"] = 99
            with self.assertRaises(ValueError):
                normalize(plan, "neura", directory, controls)

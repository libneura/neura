import copy
import unittest

from matrix import parse_cpus, reduce


class Matrix(unittest.TestCase):
    def fixture(self):
        slots = [dict(id=f"{e}-{r}", engine=e, rate=r, repetition=1)
                 for r in (10, 20, 30) for e in ("neura", "java")]
        profile = dict(rates=[10, 20, 30], measurement_seconds=900, warmup_seconds=120,
                       p99_ms=2, max_failure_fraction_exclusive=.001, max_generator_dispatch_p99_ms=.2,
                       min_headroom_ratio=1.5)
        counters = dict(cpus=[0], quota_us=100000, period_us=100000, memory_bytes=1048576,
                        swap_bytes=0, cpu=dict(usage_usec=0, nr_throttled=0, throttled_usec=0),
                        memory_peak=524288, memory_events=dict(oom=0, oom_kill=0))
        generator = dict(counters, cpus=[1])
        before = dict(service=counters, generator=generator, topology={"0": [0], "1": [1]},
                      boot_id="id", monotonic_ns=100, service_path="service", generator_path="gen",
                      service_inode=42, generator_inode=43)
        after = dict(before, monotonic_ns=900 * 10**9 + 100)
        data = [dict(**slot, artifacts={}, before=copy.deepcopy(before), after=copy.deepcopy(after),
                     actual_warmup_seconds=120, generator_dispatch_p99_ms=.1,
                     generator_calibrated_rate=100, queue_growth=False,
                     outcomes=dict(ok=slot["rate"] * 900, late=0, incorrect=0, rejected=0,
                                   timeout=0, failed=0, incomplete=0),
                     latency_sample_count=slot["rate"] * 900, p99_ms=1, elapsed_with_drain_seconds=900)
                for slot in slots]
        manifest = dict(slots=slots, profile=profile, artifacts={})
        data[3]["p99_ms"] = data[4]["p99_ms"] = data[5]["p99_ms"] = 3
        return manifest, data

    def test_eligibility_and_ratio(self):
        manifest, data = self.fixture()
        self.assertEqual(reduce(manifest, data)["w1_ratio"], 2)
        data[0]["generator_calibrated_rate"] = 12
        self.assertIsNone(reduce(manifest, data)["w1_ratio"])
        data[0]["generator_calibrated_rate"] = 100
        data[0]["after"]["service"]["cpus"] = [2]
        self.assertIsNone(reduce(manifest, data)["w1_ratio"])

    def test_unbracketed_and_nonmonotone(self):
        manifest, data = self.fixture()
        data[5]["p99_ms"] = 1
        self.assertIsNone(reduce(manifest, data)["w1_ratio"])
        data[3]["p99_ms"] = 1
        self.assertIsNone(reduce(manifest, data)["w1_ratio"])

    def test_w2_requires_equivalent_database(self):
        manifest, data = self.fixture()
        manifest["profile"].update(workload="w2", max_pool_connections=8)
        manifest["settings"] = {"postgres": "fixture"}
        self.assertIsNone(reduce(manifest, data)["w2_ratio"])
        for sample in data:
            sample["database"] = dict(eligible=True, settings="fixture", cpu_seconds=1.0,
                                      peak_memory_bytes=1_000_000, max_client_connections=8)
        self.assertEqual(reduce(manifest, data)["w2_ratio"], 2)
        data[0]["database"]["max_client_connections"] = 9
        self.assertIsNone(reduce(manifest, data)["w2_ratio"])

    def test_w3_requires_bounded_downstreams(self):
        manifest, data = self.fixture()
        manifest["profile"].update(workload="w3", max_active_per_origin=16, max_queued_per_origin=32)
        manifest["settings"] = {"downstream": "fixture"}
        self.assertIsNone(reduce(manifest, data)["w3_ratio"])
        for sample in data:
            sample["downstream"] = dict(eligible=True, settings="fixture", cpu_seconds=1.0,
                                       peak_memory_bytes=1_000_000, max_active_per_origin=16,
                                       max_queued_per_origin=32)
        self.assertEqual(reduce(manifest, data)["w3_ratio"], 2)
        data[0]["downstream"]["max_active_per_origin"] = 17
        self.assertIsNone(reduce(manifest, data)["w3_ratio"])

    def test_w4_predeclared_cpu_and_memory(self):
        manifest, data = self.fixture()
        manifest["profile"].update(workload="w4", service_physical_cores=1, generator_physical_cores=1,
                                   service_cpu_quota_cores=1, service_memory_bytes=1_048_576)
        self.assertEqual(reduce(manifest, data)["w4_ratio"], 2)
        manifest["profile"]["service_memory_bytes"] *= 2
        self.assertIsNone(reduce(manifest, data)["w4_ratio"])

    def test_w7_requires_durable_reconciliation(self):
        manifest, data = self.fixture()
        manifest["profile"].update(workload="w7", max_pool_connections=8)
        manifest["settings"] = {"postgres": "fixture durable read committed"}
        for sample in data:
            sample["database"] = dict(eligible=True, settings="fixture durable read committed",
                                      cpu_seconds=0.1, peak_memory_bytes=1048576, max_client_connections=8,
                                      fsync=True, full_page_writes=True, logged_tables=True,
                                      synchronous_commit=True, isolation="read committed")
        self.assertIsNone(reduce(manifest, data)["w7_ratio"])
        for sample in data:
            count = sample["outcomes"]["ok"]
            sample["commit_audit"] = dict(eligible=True, confirmed=count, absent=0, verified_arrivals=count,
                                          uncertain=0, uncertain_committed=0, uncertain_absent=0)
        self.assertEqual(reduce(manifest, data)["w7_ratio"], 2)
        data[0]["commit_audit"]["confirmed"] -= 1
        self.assertIsNone(reduce(manifest, data)["w7_ratio"])

    def test_w8_wrong_allow_or_denial_cannot_be_hidden(self):
        manifest, data = self.fixture()
        mix = {"allowed": 8, "unauthenticated": 1, "forbidden": 1}
        manifest["profile"].update(workload="w8", expected_decisions_per_ten=mix)
        self.assertIsNone(reduce(manifest, data)["w8_ratio"])
        for sample in data:
            count = sample["outcomes"]["ok"]
            sample["auth_decisions"] = {
                cls: dict(offered=count // 10 * weight, correct=count // 10 * weight, incorrect=0, p99_ms=1)
                for cls, weight in mix.items()
            }
        self.assertEqual(reduce(manifest, data)["w8_ratio"], 2)
        sample = data[0]
        sample["outcomes"]["ok"] -= 1
        sample["outcomes"]["incorrect"] += 1
        sample["auth_decisions"]["forbidden"]["correct"] -= 1
        sample["auth_decisions"]["forbidden"]["incorrect"] += 1
        self.assertIsNone(reduce(manifest, data)["w8_ratio"])

    def test_w9_stream_requires_both_reader_classes_and_exact_bytes(self):
        manifest, data = self.fixture()
        manifest["profile"].update(workload="w9", service_memory_bytes=1048576,
                                   stream_blocks=2048, stream_block_bytes=4096, slow_read_between_pauses_bytes=65536,
                                   slow_read_pause_ms=20, slow_receive_buffer_bytes=16384, stream_classes={
                                       cls: dict(first_byte_p99_ms=150, completion_p99_ms=5000)
                                       for cls in ("fast", "slow")
                                   })
        manifest["settings"] = {"stream": "fixture controlled pacing"}
        self.assertIsNone(reduce(manifest, data)["w9_ratio"])
        for sample in data:
            count = sample["outcomes"]["ok"] // 2
            sample["stream"] = dict(settings="fixture controlled pacing", cleanup_bounded=True, chunked_http1=True,
                                    client_deadline_enforced=True, reader_pacing_verified=True,
                                    slow_read_between_pauses_bytes=65536, slow_read_pause_ms=20,
                                    slow_receive_buffer_bytes=16384, classes={
                cls: dict(offered=count, completed_on_time=count, verified_payload_bytes=count * 2048 * 4096,
                          first_byte_p99_ms=1, completion_p99_ms=2)
                for cls in ("fast", "slow")
            })
        self.assertEqual(reduce(manifest, data)["w9_ratio"], 2)
        data[0]["stream"]["classes"]["slow"]["verified_payload_bytes"] -= 1
        self.assertIsNone(reduce(manifest, data)["w9_ratio"])

    def test_invalid_input(self):
        manifest, data = self.fixture()
        with self.assertRaises(ValueError):
            reduce(manifest, data[:-1])
        data[0]["outcomes"]["incomplete"] = 1
        with self.assertRaises(ValueError):
            reduce(manifest, data)

    def test_strict_error_boundary_and_bad_cpuset(self):
        manifest, data = self.fixture()
        data[0]["outcomes"].update(ok=8991, incorrect=9)
        self.assertIn("failure threshold exceeded", reduce(manifest, data)["results"][0]["failures"])
        self.assertEqual(parse_cpus("1,3-4"), {1, 3, 4})
        for invalid in ("", "4-2", "a", "5-6-7"):
            with self.assertRaises(ValueError):
                parse_cpus(invalid)


if __name__ == "__main__":
    unittest.main()

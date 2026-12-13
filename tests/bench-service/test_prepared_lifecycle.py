import copy
from pathlib import Path
import unittest

from release_evidence import module

contract = module("test_lifecycle_contract", Path(__file__).with_name("prepared") / "lifecycle_contract.py")


class PreparedLifecycle(unittest.TestCase):
    def observed(self):
        return dict(profile=contract.PROFILE, mode="experimental-prepared-app", destination="owned-ipv4-loopback",
                    startup_state="ready", ready_ns=10, first_valid_response_ns=20, shutdown_signal_ns=50,
                    host_exit_observed_ns=80, host_generation=600, host_exit_status=0,
                    request_counts=dict(issued=3, valid=3, explicit_overload_responses=0, failed_other=0),
                    probes=[dict(ordinal=i, wire_contract="ok", http_status=200, completed_ns=20 + i) for i in range(3)],
                    pre_shutdown_workers_observed=2, pre_shutdown_rotations_visible=1,
                    workers=[dict(pid=11, started_ticks=1, first_observed_ns=12, last_observed_ns=30,
                                  reaped_observed_ns=40, executable_identity="protected_unreadable"),
                             dict(pid=12, started_ticks=2, first_observed_ns=40, last_observed_ns=49,
                                  reaped_observed_ns=90, executable_identity="protected_unreadable")],
                    all_observed_workers_reaped=True, idle_connection_closed=True,
                    listener_withdrawn_after_signal=True, isolated_session_empty_after_exit=True,
                    unchanged_artifacts=True, production_qualified=False,
                    telemetry_not_supported=list(contract.UNSUPPORTED))

    def test_gate_does_not_equate_missing_evidence_to_shutdown(self):
        actual = self.observed()
        self.assertTrue(contract.acceptable(actual))
        changed = copy.deepcopy(actual)
        changed["workers"][0].pop("reaped_observed_ns")
        self.assertFalse(contract.acceptable(changed))
        changed = copy.deepcopy(actual)
        changed["isolated_session_empty_after_exit"] = False
        self.assertFalse(contract.acceptable(changed))
        changed = copy.deepcopy(actual)
        changed["request_counts"]["valid"] = 4
        self.assertFalse(contract.acceptable(changed))

    def test_no_production_telemetry_claim_from_external_observation(self):
        report = self.observed()
        report["production_qualified"] = True
        self.assertFalse(contract.acceptable(report))
        report["production_qualified"] = False
        report["telemetry_not_supported"] = []
        self.assertFalse(contract.acceptable(report))

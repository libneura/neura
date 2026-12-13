"""Pure conservative gate for bounded prepared App observations."""

PROFILE = "prepared-app-loopback-lifecycle-v1"
MAX_PROBES = 12
UNSUPPORTED = ("admin readiness endpoint", "internal active/queued request gauges", "live draining state endpoint", "in-flight drain semantics",
               "task dumps", "OpenTelemetry export", "production/native portable telemetry",
               "application state recovery", "long-lived-service qualification")


def key(row):
    return (row["pid"], row["started_ticks"])


def acceptable(report):
    count = report.get("request_counts", {})
    expected = report.get("probes", [])
    observed = report.get("workers", [])
    if len(expected) != count.get("issued") or not 1 <= len(expected) <= MAX_PROBES:
        return False
    ordering = ("ready_ns", "first_valid_response_ns", "shutdown_signal_ns", "host_exit_observed_ns")
    if not all(type(report.get(item)) is int for item in ordering):
        return False
    complete_times = [row.get("completed_ns") for row in expected]
    valid_times = [row.get("completed_ns") for row in expected if row.get("wire_contract") == "ok"]
    if (not all(type(moment) is int for moment in complete_times) or not valid_times
            or min(valid_times) != report["first_valid_response_ns"]
            or complete_times != sorted(complete_times)
            or not all(report["ready_ns"] <= moment <= report["shutdown_signal_ns"] for moment in complete_times)):
        return False
    return (
        report.get("profile") == PROFILE
        and report.get("mode") == "experimental-prepared-app"
        and report.get("destination") == "owned-ipv4-loopback"
        and report.get("startup_state") == "ready"
        and [report[item] for item in ordering] == sorted(report[item] for item in ordering)
        and 0 < report["ready_ns"] <= 5_000_000_000
        and report["host_exit_observed_ns"] - report["shutdown_signal_ns"] <= 5_000_000_000
        and type(report.get("host_generation")) is int
        and count.get("valid", 0) >= 3
        and count.get("failed_other") == 0
        and count.get("valid") == sum(row["wire_contract"] == "ok" and row["http_status"] == 200 for row in expected)
        and count.get("explicit_overload_responses") == sum(row["http_status"] == 503 for row in expected)
        and count.get("valid") + count.get("explicit_overload_responses", -1) == len(expected)
        and [row["ordinal"] for row in expected] == list(range(len(expected)))
        and report.get("pre_shutdown_workers_observed", 0) >= 2
        and report.get("pre_shutdown_rotations_visible", 0) >= 1
        and len({key(worker) for worker in observed}) == len(observed) >= 2
        and all("reaped_observed_ns" in worker and worker.get("executable_identity") in ("matches_host", "protected_unreadable")
                and worker["first_observed_ns"] <= worker["last_observed_ns"] <= worker["reaped_observed_ns"]
                for worker in observed)
        and sum(worker["reaped_observed_ns"] <= report["shutdown_signal_ns"] for worker in observed) >= 1
        and report.get("all_observed_workers_reaped") is True
        and report.get("idle_connection_closed") is True
        and report.get("listener_withdrawn_after_signal") is True
        and report.get("isolated_session_empty_after_exit") is True
        and report.get("host_exit_status") == 0
        and report.get("unchanged_artifacts") is True
        and report.get("production_qualified") is False
        and "OpenTelemetry export" in report.get("telemetry_not_supported", [])
    )

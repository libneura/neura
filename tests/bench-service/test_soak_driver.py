import asyncio
import json
import os
from pathlib import Path
import socket
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).with_name("w10")))
from drive import RunLimit, Spool, Traffic, exchange, inspect, require_loopback_listener, send_epoch  # noqa: E402


class SoakDriver(unittest.IsolatedAsyncioTestCase):
    async def test_overdue_does_not_attempt_and_closed_socket_is_accounted(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as closed:
            closed.bind(("127.0.0.1", 0))
            port = closed.getsockname()[1]
            traffic = Traffic()
            old = await exchange(port, {}, traffic, 0, time.monotonic_ns() - 2_000_000_000, 1000)
            self.assertEqual((old["outcome"], old["dispatch_ns"], traffic.sent), ("incomplete", None, 0))
            refused = await exchange(port, {}, traffic, 1, time.monotonic_ns(), 1000)
            self.assertEqual(refused["outcome"], "failed")
            self.assertIsNotNone(refused["dispatch_ns"])
            self.assertEqual(traffic.active, 0)

    async def test_owned_ipv4_listener_is_not_inferred_from_a_bound_port(self):
        if not Path("/proc/self/net/tcp").exists():
            self.skipTest("Linux TCP ownership table not exposed")
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as endpoint:
            endpoint.bind(("127.0.0.1", 0))
            port = endpoint.getsockname()[1]
            with self.assertRaises(ValueError):
                require_loopback_listener(os.getpid(), port)
            endpoint.listen()
            require_loopback_listener(os.getpid(), port)

    async def test_bound_socket_admission_and_prompt_cancel(self):
        accepted, released = asyncio.Event(), asyncio.Event()

        async def stalled(reader, writer):
            try:
                await reader.readuntil(b"\r\n\r\n")
                accepted.set()
                await reader.read()
            finally:
                writer.close()
                await writer.wait_closed()
                released.set()

        server = await asyncio.start_server(stalled, "127.0.0.1", 0)
        async with server:
            port = server.sockets[0].getsockname()[1]
            traffic = Traffic()
            trial = asyncio.create_task(exchange(port, {}, traffic, 0, time.monotonic_ns(), 1000))
            await asyncio.wait_for(accepted.wait(), 1)
            trial.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await asyncio.wait_for(trial, .5)
            await asyncio.wait_for(released.wait(), .5)
            self.assertEqual(traffic.active, 0)

            class Collector:
                rows = []

                async def append(self, row):
                    self.rows.append(row)
            spool = Collector()
            result = await send_epoch(port, {}, spool, time.monotonic_ns() + 20_000_000,
                                      3, 100, 100, 1)
            self.assertEqual(result["max_live_sockets"], 1)
            self.assertEqual([row["slot"] for row in spool.rows], list(range(3)))
            self.assertEqual([row["outcome"] for row in spool.rows], ["timeout", "incomplete", "incomplete"])

    async def test_bounded_journal_and_read_only_partial_inspection(self):
        with tempfile.TemporaryDirectory() as place:
            directory = Path(place)
            filename = directory / "arrivals.ndjson"
            spool = Spool(filename, limit=100)
            await spool.begin()
            await spool.append({"slot": 0, "outcome": "failed", "data": "x" * 30})
            with self.assertRaises(RunLimit):
                await spool.append({"slot": 1, "outcome": "failed", "data": "x" * 30})
                await spool.finish()
            self.assertLessEqual(filename.stat().st_size, 100)
            (directory / "started.json").write_text(json.dumps({"scheduled": 2, "mode": "smoke"}))
            before = filename.read_bytes()
            report = inspect(directory)
            self.assertFalse(report["journal_complete"])
            self.assertEqual(report["observed_prefix"], 1)
            self.assertEqual(report["missing_suffix"], 1)
            self.assertEqual(filename.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""A recorded browser host request locates the actual server and SQL trace."""
import json
import re
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace

from sql_host_test import Host
from sql_islands import request, run


def check(neura, host, source, node):
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        app = source / "examples/server/checked-parts"
        image = work / "checked.nvr"
        run(neura, "build", "--app-target=server", "-I", app, app / "server/main.nra", "-o", image)
        traces = work / "traces"
        traces.mkdir()
        server = Host(SimpleNamespace(host=host, work=work), image, "--record-dir", traces,
                      "--sql-pool", "main=sqlite::memory:", "--config", "sql.main.max_connections=1",
                      "--config", "sql.main.migrate=on_start", "--config", "auth.staff.token=test-secret-token-01",
                      "--config", f"sql.main.migrations={app / 'server/migrations'}")
        try:
            output = run(node, source / "tests/apps/web/endpoint-trace.mjs", f"http://127.0.0.1:{server.port}")
            trace_id = output.strip().splitlines()[0]
            assert re.fullmatch("[a-z0-9-]+", trace_id), output
            data, _ = request(server, "/api/parts/", headers={"Neura-Version": "1"})
            assert json.loads(data)[0]["quantity"] == 12
        finally:
            server.stop()
        # The database ceased to exist with the host. Replay cannot issue the UPDATE again.
        trace = traces / (trace_id + ".trace")
        assert trace.exists(), list(traces.glob("*.trace"))
        assert b"test-secret" not in trace.read_bytes()
        run(neura, "run", "--replay", trace, image)


if __name__ == "__main__":
    check(*(Path(arg).resolve() for arg in sys.argv[1:]))

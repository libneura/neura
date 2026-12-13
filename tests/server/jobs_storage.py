#!/usr/bin/env python3
"""Cross-process SQL queue and streamed uploads, including producer and consumer rollback."""

from concurrent.futures import ThreadPoolExecutor
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace

from sql_host_test import Host
from sql_islands import request, run


def jobs_and_storage(neura, args, source, options):
    example = source / "examples/server/jobs-storage"
    database = args.work / "jobs.sqlite"
    server = args.work / "upload.nvr"
    worker = args.work / "worker.nvr"
    pool = f"main=sqlite:{database}"
    if options:
        run(neura, "build", *options, example / "server/main.nra", "-o", server)
    else:
        project, bundle = args.work / "project", args.work / "server"
        shutil.copytree(example, project, ignore=shutil.ignore_patterns("build", "dist", ".neura"))
        run(neura, "build", "--project", project, "--target", "server", "--update-lock", "--out", bundle)
        server = next(bundle.glob("*.nvr"))
    run(neura, "build", *options, example / "worker.nra", "-o", worker)
    drain = [neura, "run", "--sql-pool", pool, worker]
    host = Host(args, server, "--sql-pool", pool, "--config", "sql.main.migrate=on_start",
                "--config", f"sql.main.migrations={example / 'migrations'}", "--worker-requests=8")
    db = sqlite3.connect(database)
    try:
        data = (bytes(range(256)) * 391)[:100000]
        # The job is enqueued before the first chunk. A late upload error
        # must take the entire operation back, even after many chunks.
        request(host, "/file?rejected", "PUT", body=data + b"!", status=413)
        request(host, "/file?rejected", status=404)
        # Abort after several chunks. The host must release the writer
        # and roll back metadata, chunks and the job together.
        with socket.create_connection(("127.0.0.1", host.port), timeout=10) as client:
            client.sendall(b"PUT /file?aborted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100000\r\n\r\n"
                           + data[:65536])
        request(host, "/file?aborted", status=404)
        for table in ("neura_jobs", "neura_uploads", "neura_upload_chunks"):
            assert db.execute(f"SELECT count(*) FROM {table}").fetchone() == (0,)
        assert run(*drain).strip() == "processed 0"
        assert request(host, "/file?binary", "PUT", body=data, status=201)[0] == b"100000"
        assert request(host, "/file?empty", "PUT", body=b"", status=201)[0] == b"0"
        request(host, "/file?binary", "PUT", body=b"overwrite", status=409)
        chunks, largest = db.execute("SELECT count(*), max(length(data)) FROM neura_upload_chunks").fetchone()
        assert chunks > 1 and 0 < largest <= 16384
        content, headers = request(host, "/file?binary")
        assert content == data and headers["Content-Type"] == "application/octet-stream"
        assert request(host, "/file?empty")[0] == b""
        # Simulate a consumer failure. The job's removal must roll back
        # with the failed receipt, so that a later worker can retry it.
        with db:
            db.execute("INSERT INTO upload_receipts VALUES ('binary', 9)")
        failed = subprocess.run(drain, capture_output=True, text=True, timeout=60)
        assert failed.returncode != 0 and "process next job" in failed.stderr, failed
        assert db.execute("SELECT count(*) FROM neura_jobs").fetchone() == (2,)
        with db:
            db.execute("DELETE FROM upload_receipts")
        assert run(*drain).strip() == "processed 2"
        assert run(*drain).strip() == "processed 0"
        assert db.execute("SELECT * FROM upload_receipts ORDER BY job_id").fetchall() == [
            ("binary", len(data)), ("empty", 0)]
        for index in range(6):
            request(host, f"/file?concurrent{index}", "PUT", body=b"abc", status=201)
        with ThreadPoolExecutor(max_workers=2) as executor:
            counts = list(executor.map(lambda _: int(run(*drain).split()[1]), range(2)))
        assert sum(counts) == 6, counts
        assert db.execute("SELECT count(*) FROM upload_receipts").fetchone() == (8,)
        assert db.execute("SELECT count(*) FROM neura_jobs").fetchone() == (0,)
    finally:
        db.close()
        host.stop()


if __name__ == "__main__":
    neura, host, source = (Path(arg).resolve() for arg in sys.argv[1:])
    for options in ([], ["--no-optimize"]):
        with tempfile.TemporaryDirectory(prefix="neura-jobs-") as directory:
            jobs_and_storage(neura, SimpleNamespace(host=host, work=Path(directory)), source, options)

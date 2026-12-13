#!/usr/bin/env python3
"""Cross-process SQL queue and streamed uploads: producer and consumer rollback, retries and dead letters, and
uploads that do not hold the SQLite write lock while the client sends."""

from concurrent.futures import ThreadPoolExecutor
import http.client
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace

from sql_host_test import Host
from sql_islands import request, run


def eventually(check, seconds=10):
    deadline = time.monotonic() + seconds
    while not check():
        assert time.monotonic() < deadline, "condition not reached"
        time.sleep(0.05)


TRAPPING_WORKER = """import Std.App.Jobs as jobs;
import Std.Core.Failure as failure;
import Std.Core.Int32 as int32s;
import Std.Core.Error as errors;
import * from Std.Core.Result;
import * from Std.Core.Unit;
import Std.Data.Sql as sql;
import Std.Io.Console as console;
import Std.Program as program;

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        match (drain(args)) {
            Result.Ok(count) => {
                console.println("processed {}", count);
                return program.ExitCode.Ok;
            },
            Result.Err(problem) => {
                console.eprintln("process next job: {}", errors.message(problem));
                return program.ExitCode.Failure;
            },
        }
    };

    let drain = func(args: string[]) -> Result<int32> {
        last max_attempts = int32s.parse(args[0])?;
        last pool = sql.pool("main")?;
        let count = 0;
        while (true) {
            match (jobs.run_next(pool, handle, max_attempts, 0)?) {
                jobs.Outcome.Empty => {
                    return Result<int32>.Ok(count);
                },
                jobs.Outcome.Done => {
                    count++;
                },
                jobs.Outcome.Retrying(message) => {
                    console.eprintln("job failed, will retry: {}", message);
                },
                jobs.Outcome.Failed(message) => {
                    console.eprintln("job failed its last attempt: {}", message);
                },
            }
        }
        return Result<int32>.Ok(count);
    };

    let handle = func(tx: sql.Transaction, job: jobs.Job) -> Result<Unit> {
        if (job.kind == "trap") {
            failure.trap("the handler trapped");
        }
        if (job.kind == "long") {
            return Result<Unit>.Err(errors.custom("jobs.long", job.payload));
        }
        last _ = tx.execute("INSERT INTO upload_receipts(job_id, uploaded_bytes) VALUES ($1, 0)", job.id)?;
        return Result<Unit>.Ok(Unit.Value);
    };
);
"""


def trapping_handler(neura, args, options, pool, db):
    """A handler that traps kills its worker before run_next can record anything, so the claim records the
    attempt first: the job is retried at most max_attempts times, then moves to the dead letters without
    running, and the jobs behind it run. A returned error message is stored cut to Jobs.MaxErrorBytes."""
    source, image = args.work / "trapping.nra", args.work / "trapping.nvr"
    source.write_text(TRAPPING_WORKER, encoding="utf-8")
    run(neura, "build", *options, source, "-o", image)
    long_error = "é" * 3000
    with db:
        db.execute("INSERT INTO neura_jobs(id, kind, payload) VALUES ('trap-1', 'trap', ''), "
                   "('trap-2', 'ok', ''), ('trap-3', 'long', ?)", (long_error,))
    command = [neura, "run", "--sql-pool", pool, image, "--", "3"]
    for attempt in (1, 2, 3):
        died = subprocess.run(command, capture_output=True, text=True, timeout=60)
        assert died.returncode != 0 and "the handler trapped" in died.stderr, died
        assert db.execute("SELECT attempts FROM neura_jobs WHERE id = 'trap-1'").fetchone() == (attempt,)
        assert db.execute("SELECT count(*) FROM upload_receipts WHERE job_id = 'trap-2'").fetchone() == (0,)
    done = subprocess.run(command, capture_output=True, text=True, timeout=60)
    assert done.returncode == 0 and done.stdout.strip() == "processed 1", done
    assert "did not finish its last attempt" in done.stderr, done
    assert db.execute("SELECT count(*) FROM neura_jobs WHERE id = 'trap-1'").fetchone() == (0,)
    assert db.execute("SELECT attempts FROM neura_failed_jobs WHERE id = 'trap-1'").fetchone() == (3,)
    assert db.execute("SELECT count(*) FROM upload_receipts WHERE job_id = 'trap-2'").fetchone() == (1,)
    # trap-3 failed its three attempts in that drain; its stored message is cut at a UTF-8 boundary.
    stored = db.execute("SELECT attempts, last_error FROM neura_failed_jobs WHERE id = 'trap-3'").fetchone()
    assert stored[0] == 3 and stored[1] == "é" * 1024, (stored[0], len(stored[1]))
    with db:
        db.execute("DELETE FROM neura_failed_jobs WHERE id LIKE 'trap-%'")
        db.execute("DELETE FROM upload_receipts WHERE job_id LIKE 'trap-%'")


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

    def drain_with(*arguments):
        # Failed attempts are reported on standard error and do not stop the worker.
        done = subprocess.run([*drain, "--", *arguments], capture_output=True, text=True, timeout=60)
        assert done.returncode == 0, done
        return done.stdout.strip(), done.stderr
    host = Host(args, server, "--sql-pool", pool, "--config", "sql.main.migrate=on_start",
                "--config", f"sql.main.migrations={example / 'migrations'}", "--worker-requests=8")
    db = sqlite3.connect(database)
    try:
        data = (bytes(range(256)) * 391)[:100000]
        # The job is enqueued when the upload is published. A late upload
        # error must delete the staged upload, even after many chunks.
        request(host, "/file?rejected", "PUT", body=data + b"!", status=413)
        request(host, "/file?rejected", status=404)
        for table in ("neura_jobs", "neura_uploads", "neura_upload_chunks"):
            assert db.execute(f"SELECT count(*) FROM {table}").fetchone() == (0,)
        # Abort after several chunks. The host stops the worker, so the
        # upload stays staged: invisible, no job, and the key stays free.
        # The worker's reclaim step removes it.
        with socket.create_connection(("127.0.0.1", host.port), timeout=10) as client:
            client.sendall(b"PUT /file?aborted HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100000\r\n\r\n"
                           + data[:65536])
        eventually(lambda: "the request body could not be read" in host.stderr())
        request(host, "/file?aborted", status=404)
        assert db.execute("SELECT count(*) FROM neura_jobs").fetchone() == (0,)
        assert db.execute("SELECT count(*) FROM neura_uploads WHERE NOT staged").fetchone() == (0,)
        assert drain_with()[0] == "processed 0"
        assert drain_with("5", "30", "0")[0] in ("processed 0", "processed 0\nreclaimed 1")
        for table in ("neura_jobs", "neura_uploads", "neura_upload_chunks"):
            assert db.execute(f"SELECT count(*) FROM {table}").fetchone() == (0,)
        assert request(host, "/file?binary", "PUT", body=data, status=201)[0] == b"100000"
        assert request(host, "/file?empty", "PUT", body=b"", status=201)[0] == b"0"
        request(host, "/file?binary", "PUT", body=b"overwrite", status=409)
        chunks, largest = db.execute("SELECT count(*), max(length(data)) FROM neura_upload_chunks").fetchone()
        assert chunks > 1 and 0 < largest <= 16384
        content, headers = request(host, "/file?binary")
        assert content == data and headers["Content-Type"] == "application/octet-stream"
        assert request(host, "/file?empty")[0] == b""
        # A poison job: the receipt for "binary" already exists, so its
        # handler fails. The failure rolls back with the handler and is
        # recorded separately; the job waits for its backoff and the later
        # job still runs.
        with db:
            db.execute("INSERT INTO upload_receipts VALUES ('binary', 9)")
        before = int(time.time())
        output, errors = drain_with()
        assert output == "processed 1" and "will retry" in errors, (output, errors)
        attempts, last_error, run_after = db.execute(
            "SELECT attempts, last_error, run_after FROM neura_jobs WHERE id = 'binary'").fetchone()
        assert attempts == 1 and "UNIQUE" in last_error and run_after >= before + 30, (attempts, last_error, run_after)
        # Not due yet: the worker skips it instead of claiming it again.
        assert drain_with() == ("processed 0", "")
        assert db.execute("SELECT attempts FROM neura_jobs").fetchall() == [(1,)]
        # Once the backoff has passed (moved back here instead of waiting),
        # three attempts and no further backoff: the second and third
        # attempts fail in one drain and the job moves to the dead letters.
        with db:
            db.execute("UPDATE neura_jobs SET run_after = run_after - 30")
        output, errors = drain_with("3", "0")
        assert output == "processed 0" and "its last attempt" in errors, (output, errors)
        assert db.execute("SELECT count(*) FROM neura_jobs").fetchone() == (0,)
        failed = db.execute("SELECT id, kind, payload, attempts, last_error FROM neura_failed_jobs").fetchall()
        assert len(failed) == 1 and failed[0][:4] == ("binary", "receipt", "binary", 3) and "UNIQUE" in failed[0][4]
        assert drain_with() == ("processed 0", "")
        assert db.execute("SELECT * FROM upload_receipts ORDER BY job_id").fetchall() == [
            ("binary", 9), ("empty", 0)]
        trapping_handler(neura, args, options, pool, db)
        # Reclaim during an upload: the next chunk insert fails (the chunks'
        # foreign key) and the upload fails cleanly, leaving nothing staged.
        with socket.create_connection(("127.0.0.1", host.port), timeout=20) as slow:
            slow.sendall(b"PUT /file?reclaimed HTTP/1.1\r\nHost: localhost\r\nContent-Length: 50000\r\n\r\n"
                         + data[:40000])
            eventually(lambda: db.execute("SELECT count(*) FROM neura_upload_chunks WHERE upload_id LIKE "
                                          "'staged/%/reclaimed'").fetchone()[0] >= 2)
            assert drain_with("5", "30", "0")[0] == "processed 0\nreclaimed 1"
            slow.sendall(data[40000:50000])
            response = http.client.HTTPResponse(slow)
            response.begin()
            assert response.status == 500, response.status
        eventually(lambda: "uploads.reclaimed" in host.stderr() or "was reclaimed" in host.stderr())
        request(host, "/file?reclaimed", status=404)
        # Chunks whose staged row is gone (a schema without the foreign key,
        # and a worker stopped after its row was reclaimed) are reclaimed too;
        # a published upload's chunks are not.
        with db:
            db.execute("INSERT INTO neura_upload_chunks VALUES ('staged/1.2/orphan', 0, x'00'), "
                       "('staged/1.2/orphan', 1, x'01')")
        assert drain_with("5", "30", "0")[0] == "processed 0"
        assert db.execute("SELECT count(*) FROM neura_upload_chunks WHERE upload_id LIKE 'staged/%'").fetchone() == (0,)
        assert db.execute("SELECT count(*) FROM neura_uploads WHERE staged").fetchone() == (0,)
        assert request(host, "/file?binary")[0] == data
        for index in range(6):
            request(host, f"/file?concurrent{index}", "PUT", body=b"abc", status=201)
        with ThreadPoolExecutor(max_workers=2) as executor:
            counts = list(executor.map(lambda _: int(run(*drain).split()[1]), range(2)))
        assert sum(counts) == 6, counts
        assert db.execute("SELECT count(*) FROM upload_receipts").fetchone() == (8,)
        assert db.execute("SELECT count(*) FROM neura_jobs").fetchone() == (0,)
        # A slow client: while its body is half sent, its staged chunks are
        # committed, the upload is invisible and other writers proceed.
        with socket.create_connection(("127.0.0.1", host.port), timeout=20) as slow:
            slow.sendall(b"PUT /file?slow HTTP/1.1\r\nHost: localhost\r\nContent-Length: 50000\r\n\r\n"
                         + data[:40000])
            eventually(lambda: db.execute("SELECT count(*) FROM neura_upload_chunks JOIN neura_uploads "
                                          "ON id = upload_id WHERE staged AND id LIKE 'staged/%/slow'")
                       .fetchone()[0] >= 2)
            request(host, "/file?slow", status=404)
            started = time.monotonic()
            assert request(host, "/file?second", "PUT", body=b"xyz", status=201)[0] == b"3"
            assert time.monotonic() - started < 5
            slow.sendall(data[40000:50000])
            response = http.client.HTTPResponse(slow)
            response.begin()
            assert response.status == 201 and response.read() == b"50000"
        assert request(host, "/file?slow")[0] == data[:50000]
        assert db.execute("SELECT count(*) FROM neura_uploads WHERE staged").fetchone() == (0,)
    finally:
        db.close()
        host.stop()


if __name__ == "__main__":
    neura, host, source = (Path(arg).resolve() for arg in sys.argv[1:])
    for options in ([], ["--no-optimize"]):
        with tempfile.TemporaryDirectory(prefix="neura-jobs-") as directory:
            jobs_and_storage(neura, SimpleNamespace(host=host, work=Path(directory)), source, options)

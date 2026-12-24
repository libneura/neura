#!/usr/bin/env python3
"""W2 and W7 while PostgreSQL stands still: every engine has to fail in the same way.

    test_stall.py --out OUT --host HOST [--engines java,neura-inproc]

Stops the database for a moment under load and prints what the clients got. A 503 (too many
requests wait for a connection) and an answer that comes too late both count as a failed slot,
so an engine may give either. A 500 counts as a wrong answer and voids the workload: over the
64 connections that the score uses, no engine may give one before the pool's patience of 1 s is
over, and every engine has to give it after. Not a measurement."""
import argparse
import os
import shutil
import signal
import sys
import tempfile
import threading
import time
from pathlib import Path

import score

# (stop in s, client's deadline in ms, connections): shorter than the pool's patience with
# clients that give up and come back, the same with more clients than places, and longer.
PATIENCE = 1  # acquire_timeout, and connectionTimeout of the Java services
CASES = ((0.15, 100, 64), (0.5, 100, 64), (0.5, 5000, 64), (0.5, 5000, 200), (1.6, 5000, 64))


def stop_database(database, after, seconds):
    time.sleep(after)
    parents = {pid: entry[0] for pid, entry in score.cpu_sample()[1].items()}
    mine = [pid for pid, parent in parents.items() if database.pid in (pid, parent)]
    for signal_number, pause in ((signal.SIGSTOP, seconds), (signal.SIGCONT, 0)):
        for pid in mine:
            try:
                os.kill(pid, signal_number)
            except ProcessLookupError:
                pass
        time.sleep(pause)


def kinds(result):
    """What a client can tell apart."""
    found = dict(result["statuses"] or {})
    found["no answer in time"] = result["timeouts"]
    found["broken connection"] = result["errors"]
    return {k: n for k, n in found.items() if n}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--java-home", default=os.environ.get("JAVA_HOME", ""))
    parser.add_argument("--engines", default="java,java-jetty,java-helidon,neura-inproc,neura-oneshot")
    parser.add_argument("--neura-workers", default="256", help="more than the pool has places, so that it can be exhausted")
    parser.add_argument("--workloads", default="w2,w7")
    args = parser.parse_args()
    args.pg_host = args.host
    s = score.settings(args)
    bad = 0
    for workload in args.workloads.split(","):
        seen = {}
        for engine in args.engines.split(","):
            database = score.Postgres(s)
            database.create()
            work = Path(tempfile.mkdtemp(prefix="stall-", dir=s["out"]))
            with database:
                if workload == "w7":
                    database.psql("w7", "TRUNCATE bench_w7.audit, bench_w7.receipts;")
                load = score.Load(args, s, workload, engine, "G1-512m-p3" if score.is_java(engine) else args.neura_workers,
                                  database, None, work)
                try:
                    load.generate(duration=5)  # warm, so that only the stop makes anything late
                    for case in CASES:
                        seconds, deadline, conns = case
                        score.PLAN["deadline_ms"][workload], score.PLAN["connections"] = deadline, conns
                        stopper = threading.Thread(target=stop_database, args=(database, 2, seconds))
                        stopper.start()
                        result = load.generate(warmup=1, duration=4)
                        stopper.join()
                        seen.setdefault(case, {})[engine] = kinds(result)
                    if workload == "w7":
                        audit = database.audit_writes(load.confirmed, load.uncertain)
                        bad += not audit["ok"]
                        print(f"w7 {engine}: rows against confirmed writes: {audit}")
                finally:
                    load.stop()
            shutil.rmtree(work, ignore_errors=True)
        for (seconds, deadline, conns), engines in seen.items():
            print(f"{workload}: database stopped for {seconds} s, clients wait {deadline} ms, {conns} connections")
            for engine, found in engines.items():
                wrong = set(found) - {"200", "201", "503", "no answer in time"}
                fails = conns == 64 and wrong != ({"500"} if seconds > PATIENCE else set())
                bad += fails
                print(f"  {engine:14} {found}{'  FAIL' if fails else ''}")
    print(f"{bad} failures")
    sys.exit(bool(bad))


if __name__ == "__main__":
    main()

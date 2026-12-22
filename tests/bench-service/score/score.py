#!/usr/bin/env python3
"""Neura against a Java virtual-thread service on W1-W10, as plan.json declares.

    score.py prepare                    build generator, Java classes, images
    score.py run [--workloads w1,w4]    every missing trial, each under --lock
    score.py report                     ratios, weighted geomean, what is missing

`run` takes each trial (one service instance) under the lock command, so other
work on the machine waits. Results accumulate in OUT/results.jsonl; a trial
already recorded is not repeated. Nothing here changes the plan.
"""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import resource
import secrets
import shlex
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time

SOURCE = Path(__file__).resolve().parent
BENCH = SOURCE.parent
ROOT = BENCH.parent.parent
PLAN = json.loads((SOURCE / "plan.json").read_text())
PLAN_HASH = hashlib.sha256((SOURCE / "plan.json").read_bytes()).hexdigest()[:16]
if os.environ.get("SCORE_SMOKE"):  # wiring check only: tiny windows, its own plan hash
    PLAN.update(prewarm_seconds=1, warmup_seconds=0.5, measure_seconds=1, windows_per_step=2, ladder_fractions_of_own_closed_loop=[0.2],
                w9_grid_streams_per_s=[2], w5_levels=[1000], connections=16, w9_connections=16)
    PLAN_HASH = "smoke"
SURVEY = "survey, 1 repetition, not a score"
CAPACITY_TIMEOUT_MS = 10000
# A survey only shortens candidate sizing; the measured trials follow the plan.
SURVEY_SIZING = dict(prewarm_seconds=8, warmup_seconds=1, measure_seconds=3, windows_per_step=1,
                     ladder_fractions_of_own_closed_loop=[0.75, 0.45, 0.25, 0.12, 0.05])
WORKLOADS = [f"w{i}" for i in range(1, 11)]
IMAGES = {"w1": ROOT / "tests/server/fixtures/test-server.nra", "w2": BENCH / "w2/record.nra",
          "w3": BENCH / "w3/fanout.nra", "w4": BENCH / "w4/digest.nra", "w7": BENCH / "w7/write.nra",
          "w8": BENCH / "w8/private.nra", "w9": BENCH / "w9/stream.nra", "w10": BENCH / "w10/mixed.nra"}
IMAGES["w5"] = IMAGES["w6"] = IMAGES["w1"]
SERVLETS = {"w1": "TomcatInfo", "w2": "TomcatRecord", "w3": "TomcatFanout", "w4": "TomcatDigest",
            "w5": "TomcatIdle", "w6": "TomcatInfo", "w7": "TomcatWrite", "w8": "TomcatPrivate",
            "w9": "TomcatStream", "w10": "TomcatMixed"}


def settings(args):
    """Paths of everything outside the source tree."""
    out = Path(args.out).resolve()
    return dict(out=out, java=out / "java", images=out / "images", loadgen=out / "scoreload",
                keys=out / "w8.keys", passwords=out / "db.passwords", pg=out / "pg")


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if k not in ("JAVA_TOOL_OPTIONS", "_JAVA_OPTIONS", "JDK_JAVA_OPTIONS")}
    env.update(extra or {})
    return env


def run(command, **kwargs):
    kwargs.setdefault("env", clean_env())
    return subprocess.run([str(c) for c in command], check=True, **kwargs)


# ------------------------------------------------------------------ prepare

def prepare(args):
    s = settings(args)
    s["out"].mkdir(parents=True, exist_ok=True)
    run(["go", "build", "-o", s["loadgen"], "."], cwd=SOURCE / "loadgen")
    s["java"].mkdir(exist_ok=True)
    if args.jars:
        for jar in Path(args.jars).glob("*.jar"):
            shutil.copy(jar, s["java"])
    run(["sh", BENCH / "w2/build.sh", "fetch", s["java"]])
    run(["sh", BENCH / "w2/build.sh", "build", s["java"]])
    classpath = f"{s['java']}/classes:{s['java']}/*"
    run(["javac", "--release", "21", "-cp", classpath, "-d", s["java"] / "classes",
         *[BENCH / p for p in ("Info.java", "TomcatInfo.java", "w3/TomcatFanout.java", "w4/TomcatDigest.java",
                               "w5/TomcatIdle.java", "w7/TomcatWrite.java", "w8/TomcatPrivate.java",
                               "w9/TomcatStream.java", "w10/TomcatMixed.java", "w2/TomcatRecord.java")]])
    s["images"].mkdir(exist_ok=True)
    built = {}
    for name, source in IMAGES.items():
        target = s["images"] / f"{source.stem}.nvr"
        if source not in built:
            result = subprocess.run([args.neura, "build", str(source), "-I", str(BENCH), "-o", str(target)],
                                    capture_output=True, text=True)
            built[source] = result.returncode == 0
            if result.returncode:
                print(f"{name}: image failed to build:\n{result.stderr}", file=sys.stderr)
    if not s["keys"].exists():
        run([sys.executable, BENCH / "w8/probe.py", "create-keys", "--output", s["keys"]])
    print("prepared", s["out"])


# ------------------------------------------------------------------ database

PG_BIN = Path("/usr/lib/postgresql/16/bin")


class Postgres:
    """A throwaway cluster with default (durable) settings, pinned to the dependency CPUs."""

    def __init__(self, s):
        self.dir = s["pg"]
        self.passwords = s["passwords"]
        self.port = 55432

    def as_postgres(self, command, **kwargs):
        prefix = ["runuser", "-u", "postgres", "--"] if os.geteuid() == 0 else []
        return run([*prefix, *command], **kwargs)

    def psql(self, database, sql, capture=False):
        return self.as_postgres([PG_BIN / "psql", "-X", "-q", "-A", "-t", "-v", "ON_ERROR_STOP=1", "-h",
                                 self.dir, "-p", self.port, "-d", database], input=sql, text=True,
                                capture_output=capture, cwd="/")

    def create(self):
        if (self.dir / "PG_VERSION").exists():
            return
        self.dir.mkdir(parents=True, exist_ok=True)
        if os.geteuid() == 0:
            shutil.chown(self.dir, "postgres", "postgres")
        self.as_postgres([PG_BIN / "initdb", "-D", self.dir, "--auth-local=trust", "--auth-host=scram-sha-256",
                          "--no-instructions"], cwd="/", stdout=subprocess.DEVNULL)
        passwords = {"NEURA_W2_PASSWORD": secrets.token_hex(16), "NEURA_W7_PASSWORD": secrets.token_hex(16)}
        self.passwords.write_text(json.dumps(passwords))
        self.passwords.chmod(0o600)
        with self:
            for database, role, key in (("w2", "w2_reader", "NEURA_W2_PASSWORD"),
                                        ("w7", "w7_writer", "NEURA_W7_PASSWORD")):
                self.psql("postgres", f"CREATE ROLE {role} LOGIN PASSWORD '{passwords[key]}';\n"
                                      f"CREATE DATABASE {database};\n")
                self.psql(database, (BENCH / database / "seed.sql").read_text())

    def __enter__(self):
        self.as_postgres(["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"], PG_BIN / "pg_ctl", "-D",
                          self.dir, "-w", "-l", self.dir / "server.log", "-o",
                          f"-p {self.port} -c listen_addresses=127.0.0.1 -k {self.dir}", "start"],
                         cwd="/", stdout=subprocess.DEVNULL)
        self.pid = int((self.dir / "postmaster.pid").read_text().split()[0])
        return self

    def __exit__(self, *exc):
        self.as_postgres([PG_BIN / "pg_ctl", "-D", self.dir, "-m", "fast", "-w", "stop"], cwd="/",
                         stdout=subprocess.DEVNULL)

    def audit_writes(self, confirmed, uncertain):
        row = self.psql("w7", "SELECT count(*), count(*) FILTER (WHERE r.id IS NULL OR a.id IS NULL OR "
                              "r.units <> 1 + r.id % 997 OR a.units <> r.units) "
                              "FROM bench_w7.receipts r FULL JOIN bench_w7.audit a ON a.id = r.id;",
                        capture=True).stdout.strip().split("|")
        rows, wrong = int(row[0]), int(row[1])
        return dict(rows=rows, wrong=wrong, confirmed=confirmed, uncertain=uncertain,
                    ok=wrong == 0 and confirmed <= rows <= confirmed + uncertain)


# ------------------------------------------------------------------ service

class Service:
    def __init__(self, command, env, work, cpus):
        self.log = open(work / "service.log", "w+b")
        self.process = subprocess.Popen(["taskset", "-c", cpus, *map(str, command)], env=env, stdout=self.log,
                                        stderr=subprocess.STDOUT, start_new_session=True)
        self.pid = self.process.pid

    def address(self, neura):
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            self.log.seek(0)
            text = self.log.read().decode(errors="replace")
            found = text.split("listening on http://127.0.0.1:", 1)
            if len(found) == 2 and "\n" in found[1] and (not neura or "ready" in text):
                return "127.0.0.1:" + found[1].split()[0].strip()
            if self.process.poll() is not None:
                break
            time.sleep(0.02)
        self.log.seek(0)
        raise RuntimeError("service did not start: " + self.log.read().decode(errors="replace")[-2000:])

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(30)
            except subprocess.TimeoutExpired:
                os.killpg(self.pid, signal.SIGKILL)
                self.process.wait()
        try:  # workers of this process group only
            os.killpg(self.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.log.close()


class Origins:
    def __init__(self, s):
        self.process = subprocess.Popen(["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"],
                                         str(s["loadgen"]), "-mode", "origins"], stdout=subprocess.PIPE, text=True)
        self.ports = self.process.stdout.readline().split()

    def stop(self):
        self.process.kill()
        self.process.wait()


def command_for(args, s, workload, engine, candidate, work, database, origins):
    """The service command line and environment."""
    env = clean_env()
    if database:
        env.update(json.loads(s["passwords"].read_text()))
    ports = origins.ports if origins else []
    if engine == "java":
        collector = "Parallel" if candidate.startswith("Parallel") else "G1"
        heap = ["-Xms32m", "-Xmx1g"] if workload == "w5" else ["-Xms512m", "-Xmx512m", "-XX:+AlwaysPreTouch"]
        tail = [0, 200000 if workload == "w5" else PLAN["sizing"]["java_tomcat"]["max_connections"],
                PLAN["sizing"]["java_tomcat"]["accept_count"], work / "instance"]
        (work / "instance").mkdir()
        if workload == "w8":
            tail.append(s["keys"])
        elif workload == "w10":
            tail += [s["keys"], *ports]
        elif workload == "w3":
            tail += ports
        elif workload in ("w2", "w7"):
            tail.append(database.port)
        return ["java", *heap, f"-XX:+Use{collector}GC", "-XX:ActiveProcessorCount=2",
                "-Djava.net.preferIPv4Stack=true", "-cp", f"{s['java']}/classes:{s['java']}/*",
                SERVLETS[workload], *tail], env
    host = args.pg_host if workload in ("w2", "w7") else args.host
    workers = int(candidate)
    command = [host, "--listen", "127.0.0.1:0", "--max-workers", workers, "--max-client-workers", workers,
               "--max-queue", PLAN["sizing"]["neura_max_queue"]]
    if engine == "neura-inproc":
        command.append("--isolation=in-process")
    if workload in ("w3", "w10"):
        command.append("--allow-http-client=" + ",".join(f"http://127.0.0.1:{p}" for p in ports))
        for index, port in enumerate(ports):
            command += ["--config", f"w3.port{index}={port}"]
    if workload in ("w8", "w10"):
        command += ["--config-file", s["keys"]]
    if workload in ("w9", "w10"):
        command += ["--max-response-bytes", 8388608, "--request-timeout", 20]
    if workload in ("w2", "w7"):
        user = "w2_reader" if workload == "w2" else "w7_writer"
        pool = PLAN["sizing"]["database_pool"]
        command += ["--request-timeout", 2, "--config",
                    f"sql.{workload}.url=postgresql://{user}@127.0.0.1:{database.port}/{workload}"
                    "?sslmode=disable&connect_timeout=1",
                    "--config", f"sql.{workload}.password_env=NEURA_{workload.upper()}_PASSWORD",
                    "--config", f"sql.{workload}.max_connections={pool['max_connections']}",
                    "--config", f"sql.{workload}.max_waiting={pool['max_waiting']}",
                    "--config", f"sql.{workload}.acquire_timeout=1"]
    if workload == "w5":
        command += ["--max-connections", 200000]
    command.append(s["images"] / f"{IMAGES[workload].stem}.nvr")
    return command, env


class Load:
    """One service instance and the generator invocations against it."""

    def __init__(self, args, s, workload, engine, candidate, database, origins, work):
        command, env = command_for(args, s, workload, engine, candidate, work, database, origins)
        self.s, self.workload, self.database, self.origins = s, workload, database, origins
        self.command = [str(c) for c in command]
        self.windows = 0
        self.confirmed = self.uncertain = 0
        started = time.monotonic()
        self.service = Service(command, env, work, PLAN["cpus"]["service"])
        try:
            self.address = self.service.address(engine != "java")
        except RuntimeError:
            self.service.stop()
            raise
        self.ready_s = round(time.monotonic() - started, 3)

    def generate(self, *extra, warmup=None, duration=None, rate=0, workload=None):
        workload = workload or {"w5": "w1", "w6": "w1"}.get(self.workload, self.workload)
        deadline = PLAN["deadline_ms"]["w1" if self.workload in ("w5", "w6") else self.workload]
        conns = PLAN["w9_connections"] if workload == "w9" else PLAN["connections"]
        command = ["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"], self.s["loadgen"],
                   "-addr", self.address, "-workload", workload, "-conns", conns, "-timeout", f"{deadline}ms",
                   "-warmup", PLAN["warmup_seconds"] if warmup is None else warmup,
                   "-duration", PLAN["measure_seconds"] if duration is None else duration, "-rate", rate,
                   "-service-pid", self.service.pid, "-id-base", self.windows * 4_000_000, *extra]
        if workload in ("w8", "w10"):
            command += ["-keys", self.s["keys"]]
        if self.database:
            command += ["-dep-pid", self.database.pid]
        if self.origins:
            command += ["-dep-pid", self.origins.process.pid]
        self.windows += 1
        result = json.loads(run(command, capture_output=True, text=True, timeout=120).stdout)
        self.confirmed += result.get("confirmed_all", 0)
        self.uncertain += result.get("uncertain_all", 0)
        return result

    def stop(self):
        self.service.stop()


def sound(window):
    """The limits every window of a step has to meet."""
    return (window["failure_fraction"] < PLAN["max_failure_fraction_exclusive"]
            and window["ok_per_second"] >= PLAN["min_achieved_over_offered"] * window["offered"])


def latency_gates(workload, window):
    """(value, limit) of each latency target in one window."""
    if workload == "w9":
        gates = []
        for name, completion in (("fast", 1200), ("paced", 5000)):
            part = window.get(name)
            if part:
                gates += [(part["p99_ms"], completion), (part["first_byte_p99_ms"], 150)]
        return gates
    return [(window["p99_ms"], PLAN["p99_ms"][workload])]


def passes(workload, windows):
    """plan.json step_rule."""
    if not all(sound(w) for w in windows):
        return False
    columns = zip(*[latency_gates(workload, w) for w in windows])
    return all(statistics.median(v for v, _ in column) <= column[0][1] for column in columns)


def run_step(load, workload, rate):
    count = PLAN["windows_per_step"]
    windows = []
    for _ in range(count):
        windows.append(load.generate(rate=rate))
        over = sum(any(v > limit for v, limit in latency_gates(workload, w)) for w in windows)
        if not sound(windows[-1]) or (workload != "w9" and over > count // 2):
            break
    median = lambda key: statistics.median(w[key] for w in windows if w.get(key) is not None)
    return dict(offered=rate, ok_per_second=median("ok_per_second"), p99_ms=median("p99_ms"),
                failure_fraction=max(w["failure_fraction"] for w in windows),
                dispatch_p99_ms=median("dispatch_p99_ms"),
                passed=len(windows) == count and passes(workload, windows), windows=windows)


def measure(load, workload):
    closed = load.generate()
    record = dict(closed=closed, ladder=[], sustained=None)
    peak = closed["ok_per_second"]
    if workload == "w9":
        rates = PLAN["w9_grid_streams_per_s"]
    else:
        rates = [round(peak * f, 1) for f in PLAN["ladder_fractions_of_own_closed_loop"] if peak * f >= 1]
    for rate in rates:
        step = run_step(load, workload, rate)
        record["ladder"].append(step)
        if step["passed"]:
            record["sustained"] = step
        if step["passed"] != (workload == "w9"):
            break
    return record


def trial(args):
    s = settings(args)
    workload, engine = args.workload, args.engine
    if args.survey and args.kind == "sizing":
        PLAN.update(SURVEY_SIZING)
    if args.kind == "capacity":
        # A diagnostic outside the plan: what the service completes when the client waits.
        PLAN["deadline_ms"] = dict.fromkeys(PLAN["deadline_ms"], CAPACITY_TIMEOUT_MS)
    work = Path(tempfile.mkdtemp(prefix=f"trial-{workload}-", dir=s["out"]))
    record = dict(plan=PLAN_HASH, workload=workload, engine=engine, kind=args.kind, rep=args.rep,
                  host=str(args.pg_host if workload in ("w2", "w7") else args.host),
                  cpu=cpu_model(), hold=os.environ.get("SCORE_HOLD"))
    database = origins = None
    try:
        if workload in ("w2", "w7"):
            database = Postgres(s)
            database.create()
            database.__enter__()
            if workload == "w7":
                database.psql("w7", "TRUNCATE bench_w7.audit, bench_w7.receipts; CHECKPOINT;")
        if workload in ("w3", "w10"):
            origins = Origins(s)
        candidate = args.candidates
        load = Load(args, s, workload, engine, candidate, database, origins, work)
        record.update(candidate=candidate, ready_s=load.ready_s, command=load.command)
        try:
            if workload == "w5":
                record.update(idle(load, s))
            else:
                load.generate(warmup=PLAN["prewarm_seconds"], duration=0.1)
                if workload == "w6":
                    c = args.capacity
                    phases = f"{0.8 * c:.1f}:20,{2 * c:.1f}:20,{0.8 * c:.1f}:20"
                    record["capacity"] = c
                    record["overload"] = load.generate("-phases", phases)
                elif args.kind == "capacity":
                    record.update(closed=load.generate(), ladder=[], sustained=None)
                else:
                    record.update(measure(load, workload))
            if workload == "w7":
                record["audit"] = database.audit_writes(load.confirmed, load.uncertain)
        finally:
            load.stop()
    except (RuntimeError, subprocess.SubprocessError, OSError) as error:
        record["error"] = str(error)[-1500:]
        stderr = getattr(error, "stderr", None)
        if stderr:
            record["stderr"] = stderr[-1500:]
    finally:
        if origins:
            origins.stop()
        if database and hasattr(database, "pid"):
            database.__exit__()
        record["loadavg"] = os.getloadavg()
    with open(s["out"] / "results.jsonl", "a") as out:
        out.write(json.dumps(record) + "\n")
    shutil.rmtree(work, ignore_errors=True)
    print(summarise(record), flush=True)


def idle(load, s):
    resource.setrlimit(resource.RLIMIT_NOFILE, (max(resource.getrlimit(resource.RLIMIT_NOFILE)),) * 2)
    levels = []
    for level in PLAN["w5_levels"]:
        command = ["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"], s["loadgen"], "-mode", "idle",
                   "-addr", load.address, "-level", level, "-service-pid", load.service.pid, "-timeout", "1s"]
        try:
            result = json.loads(run(command, capture_output=True, text=True, timeout=60).stdout)
        except subprocess.SubprocessError as error:
            levels.append(dict(level=level, error=str(error)[-600:]))
            break
        levels.append(result)
        if result["failures"]:
            break
        time.sleep(1)
    return dict(levels=levels)


def summarise(record):
    head = f"{record['workload']} {record['engine']} [{record.get('candidate')}] {record['kind']} rep {record['rep']}"
    if "error" in record:
        return f"{head}: ERROR {record['error'][:400]}"
    if "levels" in record:
        return head + ": " + " ".join(f"{level['level']}:{level.get('failures', 'err')}" for level in record["levels"])
    if "overload" in record:
        phases = record["overload"]["phases"]
        return head + ": " + " ".join(f"{p['ok_per_second']:.0f}/{p['offered']:.0f} p99={p['p99_ms']}" for p in phases)
    closed, best = record["closed"], record["sustained"]
    text = (f"{head}: peak {closed['ok_per_second']:.0f}/s p99 {closed['p99_ms']} bad {closed['failure_fraction']:.4f} "
            f"cpu {closed.get('service_cpu_ms_per_request')}")
    if best:
        return text + (f"; sustained {best['ok_per_second']:.0f}/s p99 {best['p99_ms']} "
                       f"dispatch {best.get('dispatch_p99_ms')}")
    last = record["ladder"][-1] if record["ladder"] else {}
    return text + f"; NO passing step (last p99 {last.get('p99_ms')} fail {last.get('failure_fraction')})"


# ------------------------------------------------------------------ the whole run

def results(s):
    path = s["out"] / "results.jsonl"
    if not path.exists():
        return []
    rows = [json.loads(line) for line in path.read_text().splitlines()]
    return [r for r in rows if r["plan"] == PLAN_HASH]


def find(rows, workload, engine, kind, rep=None):
    found = [r for r in rows if r["workload"] == workload and r["engine"] == engine and r["kind"] == kind
             and (rep is None or r["rep"] == rep) and "error" not in r]
    return found


def candidates_for(workload, engine):
    sizing = PLAN["sizing"]
    group = "io" if workload in sizing["io_workloads"] else "cpu"
    if engine == "java":
        return ["G1", "Parallel"]
    key = "neura_inproc_workers" if engine == "neura-inproc" else "neura_oneshot_workers"
    return [str(n) for n in sizing[key][group]]


def cpu_model():
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return "unknown"


def same_hold(row, reference):
    """A ratio needs Java and Neura from one hold of one machine."""
    return all(row.get(key) == reference.get(key) for key in ("cpu", "hold"))


def paired(rows, workload, engines, rep):
    """The run rows of one repetition that may be compared: those of one hold,
    the latest of the holds with Java and the most engines."""
    holds = {}
    for engine in engines:
        for row in find(rows, workload, engine, "run", rep):
            holds.setdefault((row.get("cpu"), row.get("hold")), {})[engine] = row
    if not holds:
        return {}
    ranked = [(("java" in group), len(group), index, group) for index, group in enumerate(holds.values())]
    return max(ranked, key=lambda entry: entry[:3])[3]


def rate_of(row):
    return row["sustained"]["ok_per_second"] if row.get("sustained") else 0.0


def run_all(args):
    s = settings(args)
    engines = args.engines.split(",")
    lock = args.lock.split() if args.lock else []
    base = [sys.executable, str(Path(__file__).resolve()), "trial", "--out", args.out, "--host", args.host,
            "--pg-host", args.pg_host, "--neura", args.neura, *(["--survey"] if args.survey else [])]

    def take(*trials):
        """One hold of the machine; the trials in it run back to back."""
        script = f"export SCORE_HOLD={os.getpid()}-{time.time_ns()}; " + "; ".join(
            shlex.join([*base, *map(str, extra)]) for extra in trials)
        subprocess.run([*lock, "sh", "-c", script], check=True)

    for workload in args.workloads.split(","):
        sized = "w1" if workload in ("w5", "w6") else workload
        if workload not in ("w5", "w6"):
            sizing = [["--workload", workload, "--engine", engine, "--kind", "sizing", "--rep", 0,
                       "--candidates", candidate]
                      for engine in engines for candidate in candidates_for(workload, engine)
                      if not any(r["candidate"] == candidate
                                 for r in find(results(s), workload, engine, "sizing"))]
            # A survey's short ladders share one hold; full ladders take one each.
            for trials in [sizing] if args.survey else [[one] for one in sizing]:
                if trials:
                    take(*trials)
        chosen = {}
        for engine in engines:
            tried = find(results(s), sized, engine, "sizing")
            chosen[engine] = max(tried, key=lambda r: (rate_of(r), r["closed"]["ok_per_second"]))["candidate"] if tried else None
        for rep in range(1, min(args.reps, PLAN["repetitions"]) + 1):
            # Java and the in-process host share a hold: the machine's speed
            # moves by tens of percent between holds.
            # One hold has every engine, so that each ratio is measured in it. A
            # survey keeps one-shot apart, to leave a short hold for the others.
            groups = (tuple(engines),)
            if args.survey and "neura-inproc" in engines:
                groups = (("java", "neura-inproc"), ("neura-oneshot",))
            for group in groups:
                trials = []
                for engine in group if rep % 2 else reversed(group):
                    if engine not in engines:
                        continue
                    if not chosen[engine]:
                        print(f"{workload} {engine}: no sizing result, skipped")
                        continue
                    extra = []
                    if workload == "w6":
                        measured = [rate_of(r) for r in find(results(s), "w1", engine, "run")]
                        capacity = statistics.median(measured) if measured else 0
                        if not capacity:
                            print(f"w6 {engine}: no W1 sustainable rate, not run")
                            continue
                        extra = ["--capacity", capacity]
                    trials.append(["--workload", workload, "--engine", engine, "--kind", "run", "--rep", rep,
                                   "--candidates", chosen[engine], *extra])
                # A hold that was cut off is measured again as a whole.
                wanted = {trial[3] for trial in trials}
                if wanted <= set(paired(results(s), workload, engines, rep)):
                    continue
                if "neura-oneshot" in group and workload not in ("w5", "w6", "w9"):
                    trials += [["--workload", workload, "--engine", engine, "--kind", "capacity", "--rep", rep,
                                "--candidates", chosen[engine]]
                               for engine in group if engine in engines and chosen.get(engine)
                               and not find(results(s), workload, engine, "capacity", rep)]
                if trials:
                    take(*trials)


# ------------------------------------------------------------------ report

def value(workload, row, field):
    """One engine's score of one trial: field is 'sustained' or 'peak'."""
    if workload == "w6":
        return row["overload"]["phases"][1]["ok_per_second"]
    if workload == "w5":
        good = {level["level"]: level for level in row["levels"] if level.get("failures") == 0}
        return good
    if workload == "w9" and field == "sustained":
        return row["sustained"]["offered"] if row["sustained"] else 0.0
    if field == "sustained":
        return rate_of(row)
    return row["closed"]["ok_per_second"]


def geomean(pairs):
    total = sum(w for w, _ in pairs)
    return math.exp(sum(w * math.log(r) for w, r in pairs) / total)


def median_of(rows, path):
    found = []
    for row in rows:
        node = row
        for key in path:
            node = node.get(key) if isinstance(node, dict) else None
        if node is not None:
            found.append(node)
    return statistics.median(found) if found else None


def cell(x, digits=0):
    return "-" if x is None else f"{x:,.{digits}f}"


def statuses(window):
    counts = " ".join(f"{code}x{count}" for code, count in sorted((window.get("statuses") or {}).items()))
    return (f"ok {window['ok']}/{window['sent']}; {counts or 'no responses'}; "
            f"timeouts {window['timeouts']}, errors {window['errors']}")


def failures_table(rows):
    """What a closed loop with failures answered, and the long-timeout diagnostic."""
    print()
    for r in rows:
        closed = r.get("closed")
        if r["kind"] == "run" and closed and closed["failure_fraction"] >= PLAN["max_failure_fraction_exclusive"]:
            print(f"- {r['workload']} {r['engine']} closed loop: {statuses(closed)}")
    for r in rows:
        if r["kind"] == "capacity" and "closed" in r:
            closed = r["closed"]
            print(f"- diagnostic, NOT the score: {r['workload']} {r['engine']} closed loop with a "
                  f"{CAPACITY_TIMEOUT_MS / 1000:.0f} s client timeout: {closed['ok_per_second']:.0f} ok/s, "
                  f"p99 {closed['p99_ms']} ms, {statuses(closed)}")


def window_table(rows):
    """Peak, sustained rate and every window's p99 side by side, per run."""
    print(f"\nCPU: {', '.join(sorted({r.get('cpu', 'not recorded') for r in rows}))}")
    print("\n| W | engine | rep | peak /s | peak p99 | sustained /s | window p99 ms at that rate | lowest failing rate | its window p99 ms |")
    print("|---|---|---|---|---|---|---|---|---|")
    p99s = lambda step: " ".join(cell(w["p99_ms"], 2) for w in step["windows"]) if step else "-"
    for r in rows:
        if r["kind"] != "run" or "ladder" not in r:
            continue
        failing = next((step for step in reversed(r["ladder"]) if not step["passed"]), None)  # just above
        best = r["sustained"]
        print(f"| {r['workload']} | {r['engine']} | {r['rep']} | {cell(r['closed']['ok_per_second'])} | "
              f"{cell(r['closed']['p99_ms'], 2)} | {cell(best['ok_per_second'] if best else 0)} | {p99s(best)} | "
              f"{cell(failing['offered'] if failing else None)} | {p99s(failing)} |")


def report(args):
    s = settings(args)
    rows = results(s)
    if args.survey:
        print(f"**{SURVEY}**. Geomeans below only summarise the survey.\n")
    print(f"CPU: {', '.join(sorted({r.get('cpu', 'not recorded') for r in rows}))}")
    print(f"server hosts: {', '.join(sorted({r['host'] for r in rows if r['engine'] != 'java'}))}")
    engines = ["java", "neura-inproc", "neura-oneshot"]
    print(f"plan {PLAN_HASH}. neura-inproc gives NO process isolation between requests; neura-oneshot is the default.\n")
    print("| W | engine | n | sizing | sustainable /s (min-max) | p99 ms | peak /s | peak p99 | CPU ms/req | ratio sust. | ratio peak |")
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    ratios = {e: {"sustained": {}, "peak": {}} for e in engines[1:]}
    notes = []
    for workload in WORKLOADS:
        data = {e: [] for e in engines}
        for rep in sorted({r["rep"] for r in rows if r["workload"] == workload and r["kind"] == "run"}):
            for engine, row in paired(rows, workload, engines, rep).items():
                data[engine].append(row)
        for engine in engines:
            errors = [r for r in rows if r["workload"] == workload and r["engine"] == engine and "error" in r]
            if errors:
                notes.append(f"{workload} {engine}: {len(errors)} failed trial(s), last: {errors[-1]['error'][:300]}")
        if not any(data.values()):
            notes.append(f"{workload}: not run")
            continue
        base = data["java"]
        for engine in engines:
            found = data[engine]
            if not found:
                continue
            values = {}
            line = []
            broken = max((r["closed"]["incorrect"] / max(1, r["closed"]["sent"])
                          for r in found if "closed" in r), default=0)
            if args.survey and broken >= PLAN["max_failure_fraction_exclusive"]:
                print("| " + " | ".join([workload, engine, str(len(found)), found[-1]["candidate"],
                                         f"FAILS: {broken:.1%} of responses at closed loop wrong",
                                         "-", "-", "-", "-", "-", "-"]) + " |")
                if engine != "java":
                    ratios[engine]["sustained"][workload] = ratios[engine]["peak"][workload] = 0
                continue
            if workload == "w5":
                common = set.intersection(*[set(value("w5", r, "")) for r in found])
                reference = set.intersection(*[set(value("w5", r, "")) for r in base]) if base else set()
                level = max(common & reference, default=None)
                if level:
                    def per_gib(group):
                        return statistics.median(level * 1048576 / max(1, value("w5", r, "")[level]["pss_idle_kib"]
                                                 - value("w5", r, "")[level]["pss_before_kib"]) for r in group)
                    values = dict(sustained=per_gib(found), peak=per_gib(found))
                    reference_value = dict(sustained=per_gib(base), peak=per_gib(base))
                line = [workload, engine, str(len(found)), f"level {level}",
                        f"{cell(values.get('sustained'))} conns/GiB", "-", "-", "-", "-"]
            else:
                fields = ["sustained"] if workload == "w6" else ["sustained", "peak"]
                for field in fields:
                    values[field] = statistics.median(value(workload, r, field) for r in found)
                if base:
                    reference_value = {f: statistics.median(value(workload, r, f) for r in base) for f in fields}
                spread = [value(workload, r, "sustained") for r in found]
                if workload == "w6":
                    gate = all(passes("w1", [r["overload"]["phases"][2]]) for r in found)
                    p99 = statistics.median(r["overload"]["phases"][1]["p99_ms"] for r in found)
                    line = [workload, engine, str(len(found)), f"recovery {'pass' if gate else 'FAIL'}",
                            f"{cell(values['sustained'])} ({cell(min(spread))}-{cell(max(spread))})",
                            cell(p99, 2), "-", "-", "-"]
                else:
                    line = [workload, engine, str(len(found)), found[-1]["candidate"],
                            f"{cell(values['sustained'])} ({cell(min(spread))}-{cell(max(spread))})",
                            cell(median_of(found, ["sustained", "p99_ms"]), 2), cell(values["peak"]),
                            cell(median_of(found, ["closed", "p99_ms"]), 2),
                            cell(median_of(found, ["closed", "service_cpu_ms_per_request"]), 4)]
            out = ["-", "-"]
            apart = engine != "java" and base and not all(same_hold(r, b) for r, b in zip(found, base))
            if apart:
                notes.append(f"{workload} {engine}: no ratio, not measured in one hold of one machine with Java")
            if engine != "java" and base and values and not apart:
                for index, field in enumerate(("sustained", "peak")):
                    if field in values and reference_value.get(field):
                        ratio = values[field] / reference_value[field]
                        ratios[engine][field][workload] = ratio
                        out[index] = f"{ratio:.3f}"
            print("| " + " | ".join(line + out) + " |")
            audits = [r["audit"] for r in found if "audit" in r]
            if audits and not all(a["ok"] for a in audits):
                notes.append(f"{workload} {engine}: COMMIT AUDIT FAILED {audits}")
    window_table(rows)
    failures_table(rows)
    print()
    for engine in engines[1:]:
        for field, title in (("sustained", "sustainable"), ("peak", "closed-loop peak (diagnostic)")):
            have = ratios[engine][field]
            missing = [w for w in WORKLOADS if w not in have]
            if not have:
                print(f"{engine} {title}: no ratio")
                continue
            failed = [w for w, r in have.items() if r == 0 and w in PLAN["mandatory"]]
            zero = [w for w, r in have.items() if r == 0]
            label = "North Star score" if not missing and field == "sustained" and not args.survey else "PARTIAL geomean"
            if failed:
                print(f"{engine} {title}: NOT QUALIFIED, no rate meets the SLO on {', '.join(failed)}")
                have = {w: r for w, r in have.items() if r > 0}
                label = "geomean over the other workloads only (not a score)"
            elif zero:
                have = {w: r for w, r in have.items() if r > 0}
                label = f"geomean without {', '.join(zero)} (no passing rate)"
            if have:
                print(f"{engine} {title}: {label} {geomean([(PLAN['weights'][w], r) for w, r in have.items()]):.3f} "
                      f"over {', '.join(have)} (weight {sum(PLAN['weights'][w] for w in have):.2f}); "
                      f"not in it: {', '.join(missing + zero) or 'none'}")
    for note in notes:
        print("- " + note)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("prepare", "run", "trial", "report"))
    parser.add_argument("--out", required=True, help="build outputs and results (outside the repository)")
    parser.add_argument("--neura", default=str(ROOT / "build/neura"))
    parser.add_argument("--host", default=str(ROOT / "build/neura-server-host"))
    parser.add_argument("--pg-host", help="server host built with NEURA_ENABLE_POSTGRES (W2, W7)")
    parser.add_argument("--jars", help="prepare: directory with already fetched jars")
    parser.add_argument("--lock", default="", help="run: command that gives a trial the machine")
    parser.add_argument("--workloads", default=",".join(WORKLOADS))
    parser.add_argument("--engines", default="java,neura-inproc,neura-oneshot")
    parser.add_argument("--reps", type=int, default=PLAN["repetitions"])
    parser.add_argument("--survey", action="store_true", help="one repetition, short sizing; not a score")
    parser.add_argument("--workload")
    parser.add_argument("--engine")
    parser.add_argument("--kind")
    parser.add_argument("--rep", type=int, default=0)
    parser.add_argument("--candidates")
    parser.add_argument("--capacity", type=float)
    args = parser.parse_args()
    args.pg_host = args.pg_host or args.host
    if args.survey:
        args.reps = 1
    dict(prepare=prepare, run=run_all, trial=trial, report=report)[args.command](args)


if __name__ == "__main__":
    main()

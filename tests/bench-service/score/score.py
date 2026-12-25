#!/usr/bin/env python3
"""Neura against a Java virtual-thread service on W1-W10, as plan.json declares.

    score.py prepare                    build generator, Java classes, images
    score.py run [--workloads w1,w4]    every missing trial, each under --lock
    score.py report                     ratios, weighted geomean, what is missing
    score.py merge --from OTHER         copy the rows of OTHER that still hold here

`run` takes each trial (one service instance) under the lock command, so other
work on the machine waits. Results accumulate in OUT/results.jsonl; a trial
already recorded is not repeated. Nothing here changes the plan.
"""

import argparse
import ast
import contextlib
import functools
import ctypes
import hashlib
import io
import json
import math
import os
from pathlib import Path
import random
import re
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
import threading
import time
import types

SOURCE = Path(__file__).resolve().parent
BENCH = SOURCE.parent
ROOT = BENCH.parent.parent
PLAN = json.loads((SOURCE / "plan.json").read_text())
FILED_PLAN = json.loads((SOURCE / "plan.json").read_text())  # PLAN is adjusted within a trial, this never
PLAN_HASH = hashlib.sha256((SOURCE / "plan.json").read_bytes()).hexdigest()[:16]
if os.environ.get("SCORE_SMOKE"):  # wiring check only: tiny windows, its own plan hash
    PLAN.update(prewarm_window_seconds=0.25, prewarm_min_seconds=3, prewarm_max_seconds=4, max_outside_cpus=1000, max_steal_fraction=1, prewarm_max_rise=1000,
                warmup_seconds=0.5, measure_seconds=1, windows_per_step=2, second_look_after_seconds=2, ladder_fractions_of_own_closed_loop=[0.2],
                ladder_extension_step=2, ladder_resolution=1, by_workload={},
                w5_level=1000, fixed_rates=dict(w1=[1000], w9=[5]), w6_max_pss_mib=10**6, w5_warmup_seconds=1, connections=16, w9_connections=16,
                w9_measure_seconds=3, prewarm_max_seconds_by_workload=dict(w9=40),  # twelve windows, as warm() needs
                p99_ms=dict.fromkeys(PLAN["p99_ms"], 5000),  # so that W6 has a W1 rate to double
                max_dispatch_over_limit=1000, control_p99_over_limit=1000)  # a busy machine is expected
    PLAN["sizing"]["java_configs"] = PLAN["sizing"]["java_configs"][:1]
    PLAN_HASH = "smoke"
DEFAULT_QUEUE = "-dq"  # ends a candidate that runs with its engine's default queue length
SURVEY = "survey, 1 repetition, not a score"
CAPACITY_TIMEOUT_MS = 10000
# A survey only shortens candidate sizing; the measured trials follow the plan.
SURVEY_SIZING = dict(warmup_seconds=1, measure_seconds=3, windows_per_step=1,
                     ladder_fractions_of_own_closed_loop=[0.75, 0.45, 0.25, 0.12, 0.05])
WORKLOADS = [f"w{i}" for i in range(1, 11)]
IMAGES = {"w1": BENCH / "w1/info.nra", "w2": BENCH / "w2/record.nra",
          "w3": BENCH / "w3/fanout.nra", "w4": BENCH / "w4/digest.nra", "w7": BENCH / "w7/write.nra",
          "w8": BENCH / "w8/private.nra", "w9": BENCH / "w9/stream.nra", "w10": BENCH / "w10/mixed.nra"}
IMAGES["w5"] = IMAGES["w6"] = IMAGES["w1"]
SERVLETS = {"w1": "TomcatInfo", "w2": "TomcatRecord", "w3": "TomcatFanout", "w4": "TomcatDigest",
            "w5": "TomcatIdle", "w6": "TomcatInfo", "w7": "TomcatWrite", "w8": "TomcatPrivate",
            "w9": "TomcatStream", "w10": "TomcatMixed"}
# The Java services: engine -> name in the report and main class of each workload it has.
# The others are java-servers/, one class for every workload, and W6 follows W1.
JAVA_SERVERS = {"java": ("Tomcat 11", SERVLETS),
                "java-jetty": ("Jetty 12", dict.fromkeys(SERVLETS, "JettyServer")),
                "java-helidon": ("Helidon 4", dict.fromkeys(SERVLETS, "HelidonServer"))}


TOMCAT, FASTEST = "Tomcat 11", "the fastest Java server per workload"


def is_java(engine):
    return engine in JAVA_SERVERS


def file_digest(*paths):
    """One hash over names and contents; a missing file counts as missing."""
    total = hashlib.sha256()
    for path in map(Path, paths):
        total.update(path.name.encode() + b"\0")
        total.update(hashlib.sha256(path.read_bytes()).digest() if path.is_file() else b"missing")
    return total.hexdigest()[:16]


def plan_part(workload, engine):
    """Hash of what plan.json says about one workload, so that a change to another one,
    or to Neura's candidates for a row of Java, leaves the row valid. The history, the
    cost and the list of deviations are not part of it; every rule and number is."""
    if PLAN_HASH == "smoke":
        return PLAN_HASH
    mine = {workload, "w1"} if workload == "w6" else {workload}  # W6 runs at W1's rate

    def part(node):
        if isinstance(node, dict):
            if node and set(node) <= set(WORKLOADS):
                return {k: part(v) for k, v in node.items() if k in mine}
            return {k: part(v) for k, v in node.items()
                    if not ((own := re.match(r"(w\d+)_", k)) and own[1] not in mine)
                    and not (is_java(engine) and re.match(r"(w5_)?neura|event_loops|more_inproc", k))}
        if isinstance(node, list) and node and set(map(str, node)) <= set(WORKLOADS):
            return [w for w in node if w in mine]
        return node
    told = {k: v for k, v in FILED_PLAN.items()
            if not k.startswith("changes_in_") and k not in ("plan", "declared", "cost_minutes", "deviations_from_design")}
    return hashlib.sha256(json.dumps(part(told), sort_keys=True).encode()).hexdigest()[:16]


def runner_part(workload):
    return runner_code(SOURCE / "score.py", workload == "w6")


@functools.lru_cache(None)
def runner_code(source, flood):
    """Hash of this file as far as it decides how a trial of the workload is measured: `trial`
    and what it reaches. Changes to the report, to the choice among recorded rows, or to W6's
    flood leave the other rows valid. Comments do not count."""
    tree, defined = ast.parse(source.read_text()), {}
    named = (ast.FunctionDef, ast.ClassDef)
    # Every statement at the top runs in every trial, whether it names something or not, and
    # main() makes the arguments; what main() calls for other commands does not matter.
    always = [node for node in tree.body if not isinstance(node, named) or node.name == "main"]
    for node in tree.body:
        for name in ([node.name] if hasattr(node, "name") else
                     [t.id for t in getattr(node, "targets", []) if isinstance(t, ast.Name)]):
            defined.setdefault(name, []).append(node)
    # Printing a row and this bookkeeping measure nothing; the plan's hash covers PLAN.
    seen = {"summarise", "identity", "PLAN", "FILED_PLAN", "PLAN_HASH"} | (set() if flood else {"overload"})
    used, todo = [], ["trial"]
    while todo:
        name = todo.pop()
        if name in seen or name not in defined:
            continue
        seen.add(name)
        used.append(name)
        todo += [n.id for node in defined[name] for n in ast.walk(node) if isinstance(n, ast.Name)]
    text = "\n".join(map(ast.dump, always + [node for name in sorted(used) for node in defined[name]]))
    return hashlib.sha256(text.encode()).hexdigest()[:16]


# What a trial depends on besides its programs and the plan.
SEEDS = [BENCH / "w2/seed.sql", BENCH / "w7/seed.sql"]
SYSTEM = {"huge pages": "/sys/kernel/mm/transparent_hugepage/enabled", "somaxconn": "/proc/sys/net/core/somaxconn"}


def database_release():
    try:
        return subprocess.run([PG_BIN / "postgres", "--version"], capture_output=True, text=True, check=True).stdout.strip()
    except OSError:
        return "none"


def machine_id():
    """A random name of this machine, outside --out, which is copied between machines."""
    path = Path.home() / ".neura-score-machine"
    if not path.exists():
        path.write_text(secrets.token_hex(8) + "\n")
    return path.read_text().strip()


def java_classes(folder, main, workload):
    """The class files that a server's main class can reach. Service names the classes of all
    workloads, Service$W1 and so on; only this workload's, and those that it uses, belong to it."""
    files = {f.stem: f for f in folder.glob("*.class")}
    own = "Service$" + ("W1" if workload in ("w5", "w6") else workload.upper())
    found, todo = {}, [main]
    while todo:
        name = todo.pop()
        if name in found:
            continue
        found[name] = files[name]
        code = files[name].read_bytes()
        todo += [other for other in files if b"\1" + len(other).to_bytes(2, "big") + other.encode() in code
                 and (other == own or not re.match(r"Service\$W\d", other) or re.match(r"Service\$W\d", name))]
    return [found[name] for name in sorted(found)]


def java_part(s, workload, engine):
    """Hash of the JDK's release, the jars and the classes behind a row of a Java server, so that
    a change to one workload's program leaves the others valid. Neura's rows have that of all
    Java servers of their workload, which they are compared with."""
    if not is_java(engine):
        return hashlib.sha256("".join(java_part(s, workload, e) for e in JAVA_SERVERS if workload in JAVA_SERVERS[e][1]
                                      ).encode()).hexdigest()[:16]
    main, files = JAVA_SERVERS[engine][1][workload], sorted(s["java"].glob("*.jar"))
    if engine == "java":
        files += java_classes(s["java"] / "classes", main, workload)
    else:
        files += sorted((s["java"] / "servers").glob("*.jar")) + java_classes(s["java"] / "servers/classes", main, workload)
        files += [s["java"] / "classes" / f"{name}.class" for name in ("Info", "TomcatRecord")[:1 + (workload == "w2")]]
    return hashlib.sha256((file_digest(*files) + java_release(s)).encode()).hexdigest()[:16]


def identity(args, s, workload=None, engine=None):
    """What a result depends on. Rows are compared and reused only when equal. Without a
    workload, "java" holds the hash of every one, for misfits()."""
    return dict(cpu=cpu_model(), kernel=os.uname().release, microcode=cpu_model("microcode"), machine=machine_id(),
                **({"plan": plan_part(workload, engine), "runner": runner_part(workload)} if workload else {}),
                generator=file_digest(s["loadgen"]), database=f"{database_release()}, seeds {file_digest(*SEEDS)}",
                python=".".join(map(str, sys.version_info[:2])), survey=bool(getattr(args, "survey", False)),
                system={name: Path(path).read_text().strip() if Path(path).exists() else None for name, path in SYSTEM.items()},
                java=java_part(s, workload, engine) if workload else
                {f"{w} {e}": java_part(s, w, e) for e in [*JAVA_SERVERS, "neura"] for w in JAVA_SERVERS.get(e, (0, WORKLOADS))[1]},
                neura=file_digest(args.host, args.pg_host, *core_libraries(args.host),
                                  *core_libraries(args.pg_host), *sorted(s["images"].glob("*.nvr"))))


def identity_keys(row):
    """Java's candidate sizing does not depend on Neura and survives a merge."""
    keys = ("cpu", "kernel", "microcode", "machine", "plan", "python", "runner", "survey", "system", "generator", "java")
    if row["workload"] in ("w2", "w7"):
        keys += ("database",)
    return keys if is_java(row["engine"]) and row["kind"] == "sizing" else keys + ("neura",)


def scope(key, row):
    """The rows among which a key must be equal: all, but the plan's part is the workload's
    (and Java's or Neura's), and only one workload has to stay on one machine (W6 on W1's)."""
    if key == "plan":
        return key, row["workload"], is_java(row["engine"])
    if key == "java":
        return key, row["workload"], row["engine"] if is_java(row["engine"]) else "neura"
    if key == "runner":
        return key, row["workload"] == "w6"
    return (key, "w1" if row["workload"] == "w6" else row["workload"]) if key == "machine" else (key,)


def misfits(row, current):
    """The keys in which a row differs from what would be measured now."""
    now = dict(current, plan=plan_part(row["workload"], row["engine"]), runner=runner_part(row["workload"]),
               java=current["java"].get(f"{row['workload']} {row['engine'] if is_java(row['engine']) else 'neura'}"))
    return [key for key in identity_keys(row) if row.get("identity", {}).get(key) != now[key]]


def check_identity(rows, current=None, workloads=()):
    """Stop on a mixed set: rows must match each other, and `current` when resuming; the
    machine only for the `workloads` that are to be measured here."""
    expected, wrong = {}, {}
    here = {"w1" if w == "w6" else w for w in workloads}
    for row in rows:
        have = row.get("identity")
        if have is None:
            sys.exit("results.jsonl has rows without an identity (an older runner wrote them); use another --out")
        bad = {key for key in identity_keys(row) if expected.setdefault(scope(key, row), have.get(key)) != have.get(key)}
        if current:
            bad |= {key for key in misfits(row, current) if key != "machine" or scope(key, row)[1] in here}
        for key in bad:
            wrong[key] = wrong.get(key, 0) + 1
    if wrong:
        sys.exit("mixed result set, refused: " + ", ".join(f"{count} row(s) differ in {key}"
                 for key, count in wrong.items())
                 + ". A changed host, image, Java build, JDK, generator, runner, plan, kernel or CPU, or a workload "
                   "measured on two machines, needs a new --out. `merge --from` copies the rows that still hold.")


def merge(args):
    """Copy into --out the rows of other result sets that would be measured the same way now."""
    s = settings(args)
    current, have = identity(args, s), results(s)
    for source in args.source:
        kept, dropped = [], {}
        for row in results(dict(out=Path(source))):
            bad = [key for key in misfits(row, current) if key != "machine"]
            if bad:
                dropped[", ".join(bad)] = dropped.get(", ".join(bad), 0) + 1
            elif row not in have:
                kept.append(row)
        check_identity(have + kept)
        with open(s["out"] / "results.jsonl", "a") as out:
            out.writelines(json.dumps(row) + "\n" for row in kept)
        have += kept
        print(f"{source}: {len(kept)} row(s) copied" + "".join(f"; {n} left, other {why}" for why, n in dropped.items()))


def java_release(s):
    """What `java -version` says; the plan fixes the feature release, so another one stops the run."""
    said = subprocess.run([s["jdk"] / "bin/java", "-version"], capture_output=True, text=True, env=clean_env()).stderr
    want = PLAN["java"]["release"]
    if f'version "{want}' not in said:
        sys.exit(f"the plan measures JDK {want}, --java-home {s['jdk']} has: {said.splitlines()[:1]}")
    return said


def settings(args):
    """Paths of everything outside the source tree."""
    out = Path(args.out).resolve()
    return dict(out=out, jdk=Path(args.java_home), java=out / "java", images=out / "images", loadgen=out / "scoreload",
                keys=out / "w8.keys", passwords=out / "db.passwords", pg=out / "pg")


def clean_env(extra=None):
    """The environment without what would change a server, the generator or PostgreSQL unseen."""
    unwanted = r"JAVA_TOOL_OPTIONS|_JAVA_OPTIONS|JDK_JAVA_OPTIONS|GO(MAXPROCS|GC|DEBUG|MEMLIMIT)|MALLOC_.*|GLIBC_TUNABLES|LD_.*|PG.*"
    env = {k: v for k, v in os.environ.items() if not re.fullmatch(unwanted, k)}
    env.update(extra or {})
    return env


def run(command, **kwargs):
    kwargs.setdefault("env", clean_env())
    return subprocess.run([str(c) for c in command], check=True, **kwargs)


# ------------------------------------------------------------------ prepare

def prepare(args):
    s = settings(args)
    s["out"].mkdir(parents=True, exist_ok=True)
    run(["go", "build", "-trimpath", "-buildvcs=false", "-o", s["loadgen"], "."], cwd=SOURCE / "loadgen")
    s["java"].mkdir(exist_ok=True)
    if args.jars:
        for jar in Path(args.jars).glob("*.jar"):
            shutil.copy(jar, s["java"])
    run(["sh", BENCH / "w2/build.sh", "fetch", s["java"]])
    java_release(s)
    javac = s["jdk"] / "bin/javac"
    run(["sh", BENCH / "w2/build.sh", "build", s["java"]], env=clean_env(dict(JAVAC=str(javac))))
    classpath = f"{s['java']}/classes:{s['java']}/*"
    run([javac, "--release", "21", "-cp", classpath, "-d", s["java"] / "classes",
         *[BENCH / p for p in ("Info.java", "TomcatInfo.java", "w3/TomcatFanout.java", "w4/TomcatDigest.java",
                               "w5/TomcatIdle.java", "w7/TomcatWrite.java", "w8/TomcatPrivate.java",
                               "w9/TomcatStream.java", "w10/TomcatMixed.java", "w2/TomcatRecord.java")]])
    (s["java"] / "servers").mkdir(exist_ok=True)
    if args.jars:
        for jar in Path(args.jars).glob("servers/*.jar"):
            shutil.copy(jar, s["java"] / "servers")
    for step in ("fetch", "build"):
        run(["sh", BENCH / "java-servers/build.sh", step, s["java"]], env=clean_env(dict(JAVAC=str(javac))))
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
        self.port = 25532  # below ip_local_port_range: no outgoing connection can hold it

    def as_postgres(self, command, **kwargs):
        prefix = ["runuser", "-u", "postgres", "--"] if os.geteuid() == 0 else []
        return run([*prefix, *command], **kwargs)

    def psql(self, database, sql, capture=False):
        return self.as_postgres([PG_BIN / "psql", "-X", "-q", "-A", "-t", "-v", "ON_ERROR_STOP=1", "-h",
                                 self.dir, "-p", self.port, "-d", database], input=sql, text=True,
                                capture_output=capture, cwd="/")

    def create(self):
        made = self.dir.with_name("pg.made")  # what the cluster was made from; outside, as initdb wants it empty
        if (self.dir / "PG_VERSION").exists():
            if not made.exists() or made.read_text() != self.origin():
                raise RuntimeError(f"{self.dir} was made from other seeds or its configuration was changed; delete it")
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
        made.write_text(self.origin())

    def origin(self):
        return file_digest(*SEEDS, *(self.dir / name for name in ("postgresql.conf", "postgresql.auto.conf", "pg_hba.conf")))

    def __enter__(self):
        if (self.dir / "postmaster.pid").exists():  # left by a hold that was cut off
            try:
                self.__exit__()
            except subprocess.CalledProcessError:
                pass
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

def die_with_parent():
    """For the servers, which run in their own session: kill them when the runner goes."""
    ctypes.CDLL(None).prctl(1, signal.SIGKILL)  # PR_SET_PDEATHSIG


def autogroup():
    """kernel.sched_autogroup_enabled: with 1 the kernel shares the CPUs by session
    first, so nice does not work across the sessions servers are started in."""
    try:
        return int(Path("/proc/sys/kernel/sched_autogroup_enabled").read_text())
    except OSError:
        return 0


def refuse_autogroup():
    if autogroup() and not os.environ.get("SCORE_SMOKE"):
        sys.exit("kernel.sched_autogroup_enabled is 1: the priority a hold runs at has no effect on the "
                 "services it starts. Set it to 0 before scoring.")


def cpu_sample():
    """(busy ticks of all CPUs, {pid: (parent, own ticks with reaped children)})."""
    fields = Path("/proc/stat").read_text().split("\n", 1)[0].split()
    busy = sum(map(int, fields[1:4]))  # user, nice, system; interrupt and steal time are nobody's
    found = {}
    for entry in os.listdir("/proc"):
        if entry.isdigit():
            try:
                stat = Path(f"/proc/{entry}/stat").read_text().rsplit(")", 1)[1].split()
            except OSError:
                continue
            found[int(entry)] = (int(stat[1]), sum(map(int, stat[11:15])))
    return busy, found


def outside_cpus(before, after, seconds, roots):
    """CPUs busy between two samples, less those of the processes below `roots`."""
    parents = {pid: entry[0] for pid, entry in [*before[1].items(), *after[1].items()]}

    def ours(pid):
        while pid > 1:
            if pid in roots:
                return True
            pid = parents.get(pid, 0)
        return False
    own = sum(total - before[1].get(pid, (0, 0))[1] for pid, (_, total) in after[1].items() if ours(pid))
    # One of ours that ended is in its parent's count with all it ever used.
    own -= sum(total for pid, (_, total) in before[1].items() if pid not in after[1] and ours(pid))
    return max(0, after[0] - before[0] - max(0, own)) / os.sysconf("SC_CLK_TCK") / seconds


def generator_run(command, timeout, database=None):
    """One generator run, with the CPU that others used during it."""
    before, start = cpu_sample(), time.monotonic()
    result = json.loads(run(command, capture_output=True, text=True, timeout=timeout).stdout)
    roots = {os.getpid()} | ({database.pid} if database else set())
    result["outside_cpus"] = round(outside_cpus(before, cpu_sample(), time.monotonic() - start, roots), 3)
    return result


class Service:
    def __init__(self, command, env, work, cpus):
        self.log = open(work / "service.log", "w+b")
        self.process = subprocess.Popen(["taskset", "-c", cpus, *map(str, command)], env=env, stdout=self.log,
                                        stderr=subprocess.STDOUT, start_new_session=True,
                                        preexec_fn=die_with_parent)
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
                                         str(s["loadgen"]), "-mode", "origins"], stdout=subprocess.PIPE, text=True,
                                        preexec_fn=die_with_parent)
        self.ports = self.process.stdout.readline().split()

    def stop(self):
        self.process.kill()
        self.process.wait()


def java_flags(candidate):
    """JVM options of a candidate COLLECTOR-HEAP[-pN][-blocking]: a fixed heap, N carrier
    threads (default: the JDK's, one per CPU) and the blocking W3 client."""
    collector, heap, *rest = candidate.split("-")
    flags = [f"-Xms{heap}", f"-Xmx{heap}", "-XX:+AlwaysPreTouch", f"-XX:+Use{collector}GC"]
    for part in rest:
        if part == "blocking":  # its pool keeps 5 idle connections per host unless told otherwise
            flags += ["-Dfanout.client=blocking", f"-Dhttp.maxConnections={PLAN['connections']}"]
        elif part[:1] == "p" and part[1:].isdigit():
            flags.append(f"-Djdk.virtualThreadScheduler.parallelism={part[1:]}")
        else:
            raise ValueError(f"unknown Java candidate {candidate}")
    return flags


def core_libraries(host):
    """The libneura-core files that belong to a server host: beside it, or in the lib of its prefix."""
    home = Path(host).resolve().parent
    return sorted({f.resolve() for d in (home, home / "lib/neura", home.parent / "lib/neura")
                   for f in d.glob("libneura-core*.so*")})


def mapped_files(pid, host):
    """Path and hash of the executable and of the libneura-core that a running host maps.
    Stops the run if either is not the host's own: a copied host can load the library
    of the tree it was built in, and then measures that tree."""
    program = Path(f"/proc/{pid}/exe").resolve()
    maps = {line.split(None, 5)[5] for line in Path(f"/proc/{pid}/maps").read_text().splitlines()
            if "libneura-core" in line}
    if program != Path(host).resolve():
        sys.exit(f"the service runs {program}, not {host}")
    if len(maps) != 1 or Path(next(iter(maps))).resolve() not in core_libraries(host):
        sys.exit(f"{host} maps {sorted(maps) or 'no libneura-core'}, which is not the library beside it: refused")
    library = Path(next(iter(maps))).resolve()
    return dict(host=dict(path=str(program), sha=file_digest(program)),
                core=dict(path=str(library), sha=file_digest(library)))


def command_for(args, s, workload, engine, candidate, work, database, origins):
    """The service command line and environment."""
    env = clean_env()
    short, candidate = candidate.endswith(DEFAULT_QUEUE), candidate.removesuffix(DEFAULT_QUEUE)
    queues = PLAN["sizing"]["default_queue"] if short else PLAN["sizing"]["long_queue"]
    if database:
        env.update(json.loads(s["passwords"].read_text()))
    ports = origins.ports if origins else []
    if is_java(engine):
        if workload == "w5":  # a growing heap: idle connections are measured, not a preallocated heap
            collector, heap = candidate.split("-")
            flags = ["-Xms8m", f"-Xmx{heap}", f"-XX:+Use{collector}GC"]
        else:
            flags = java_flags(candidate)
        tail = [0, 200000 if workload == "w5" else PLAN["sizing"]["java_tomcat"]["max_connections"],
                queues["java_accept_count"], work / "instance"]
        (work / "instance").mkdir()
        if workload == "w8":
            tail.append(s["keys"])
        elif workload == "w10":
            tail += [s["keys"], *ports]
        elif workload == "w3":
            tail += ports
        elif workload in ("w2", "w7"):
            tail.append(database.port)
        classpath = f"{s['java']}/classes:{s['java']}/*"
        if engine != "java":
            flags.append("-Dworkload=" + ("w1" if workload == "w6" else workload))
            classpath = f"{s['java']}/servers/classes:{s['java']}/servers/*:{classpath}"
        return [s["jdk"] / "bin/java", *flags, "-XX:ActiveProcessorCount=2",
                "-Djava.net.preferIPv4Stack=true", "-cp", classpath,
                JAVA_SERVERS[engine][1][workload], *tail], env
    host = args.pg_host if workload in ("w2", "w7") else args.host
    loops = int(candidate[5:]) if candidate.startswith("loops") else 0
    group = "io" if workload in PLAN["sizing"]["io_workloads"] else "cpu"
    threads = PLAN["sizing"]["w5_neura_inproc_workers"] if workload == "w5" else (
        PLAN["sizing"]["neura_inproc_workers"][group] + PLAN["sizing"]["more_inproc_workers"].get(workload, []))
    workers = max(threads) if loops else int(candidate)
    command = [host, "--listen", "127.0.0.1:0", "--max-workers", workers, "--max-client-workers", workers,
               "--max-queue", queues["neura_max_queue"]]
    if engine == "neura-inproc":
        command.append("--isolation=in-process")
    if loops:
        command += ["--in-process-executors", loops]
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
    command += ["--max-connections", 200000 if workload == "w5" else PLAN["sizing"]["neura_max_connections"]]
    command.append(s["images"] / f"{IMAGES[workload].stem}.nvr")
    return command, env


def keys_used(result, rate, warmup, duration):
    """Upper bound on the keys (W7: eight digits) one generator run can have sent."""
    if rate:
        return int(rate * (warmup + duration)) + 10_000
    measured = result.get("sent", 0) * (warmup + duration) / max(duration, 0.1)
    return int(2 * max(measured, result.get("confirmed_all", 0) + result.get("uncertain_all", 0))) + 100_000


def connections(workload):
    return PLAN.get(f"{workload}_connections", PLAN["connections"])


class Load:
    """One service instance and the generator invocations against it."""

    def __init__(self, args, s, workload, engine, candidate, database, origins, work):
        command, env = command_for(args, s, workload, engine, candidate, work, database, origins)
        self.s, self.workload, self.engine, self.database, self.origins = s, workload, engine, database, origins
        self.command = [str(c) for c in command]
        self.next_key = 0
        self.outside_max = 0
        self.engines = set()
        self.confirmed = self.uncertain = 0
        self.wrong, self.wrong_seen = 0, []
        started = time.monotonic()
        self.service = Service(command, env, work, PLAN["cpus"]["service"])
        try:
            self.address = self.service.address(not is_java(engine))
        except RuntimeError:
            self.service.stop()
            raise
        self.ready_s = round(time.monotonic() - started, 3)

    def generate(self, *extra, warmup=None, duration=None, rate=0, workload=None):
        workload = workload or {"w5": "w1", "w6": "w1"}.get(self.workload, self.workload)
        deadline = PLAN["deadline_ms"]["w1" if self.workload in ("w5", "w6") else self.workload]
        conns = connections(self.workload)
        if workload == "w9":  # longer than one paced stream, whatever the service
            warmup = PLAN["w9_warmup_seconds"] if warmup is None else warmup
            duration = PLAN["w9_measure_seconds"] if duration is None else duration
        command = ["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"], self.s["loadgen"],
                   "-addr", self.address, "-workload", workload, "-conns", conns, "-timeout", f"{deadline}ms",
                   "-warmup", PLAN["warmup_seconds"] if warmup is None else warmup,
                   "-duration", PLAN["measure_seconds"] if duration is None else duration, "-rate", rate,
                   "-service-pid", self.service.pid, "-id-base", self.next_key, "-engine",
                   PLAN["generator"]["engine"][workload], "-assign", PLAN["generator"]["assign"], *extra]
        if workload in ("w8", "w10"):
            command += ["-keys", self.s["keys"]]
        if self.database:
            command += ["-dep-pid", self.database.pid]
        if self.origins:
            command += ["-dep-pid", self.origins.process.pid]
        seconds = sum(float(command[command.index(flag) + 1]) for flag in ("-warmup", "-duration"))
        result = generator_run(command, 120 + seconds, self.database)
        self.outside_max = max(self.outside_max, result["outside_cpus"])
        if result.get("engine"):
            self.engines.add((result["engine"], result.get("engine_mode", ""), result.get("gen_threads"), result.get("assign")))
        self.next_key += keys_used(result, rate, float(command[command.index("-warmup") + 1]),
                                   float(command[command.index("-duration") + 1]))
        for part in result.get("phases") or [result]:
            if wrong := wrong_answers(part):
                self.wrong += wrong
                self.wrong_seen.append(dict(offered=part["offered"], wrong=wrong, statuses=part.get("statuses")))
        if result.get("repeated_ids"):
            self.wrong += result["repeated_ids"]
            self.wrong_seen.append(dict(offered=rate, repeated_ids=result["repeated_ids"]))
        self.confirmed += result.get("confirmed_all", 0)
        self.uncertain += result.get("uncertain_all", 0)
        return result

    def stop(self):
        self.service.stop()


def wrong_answers(window):
    """Wrong answers. 502 and 504 are the fixtures' explicit refusals (no load
    expects them), so like 503 and 429 they are failures that sound() counts,
    not wrong answers: an overloaded closed loop may produce them."""
    found = window.get("statuses") or {}
    return max(0, window.get("incorrect", 0) - found.get("502", 0) - found.get("504", 0))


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


def epoch_parts(phases):
    """W6's phases: one-second bins of normal load, the flood, and one-second bins again."""
    middle = len(phases) // 2
    return phases[:middle], phases[middle], phases[middle + 1:]


def unhealthy(bins):
    return sum(not (w["failure_fraction"] < PLAN["max_failure_fraction_exclusive"] and w["p99_ms"] <= PLAN["p99_ms"]["w1"])
               for w in bins)


def recovered(phases):
    """After the first five seconds no more unhealthy bins than the whole normal phase had, plus
    one, and 99% of the phase answered within the deadline."""
    before, _, after = epoch_parts(phases)
    lost = sum(w["sent"] - w["ok"] for w in after) / max(1, sum(w["sent"] for w in after))
    return lost < 0.01 and unhealthy(after[PLAN["w6_recovery_start_seconds"]:]) <= unhealthy(before) + 1


def on_wire(phase):
    """Requests that were really sent; the others found no free connection before their deadline."""
    return phase["sent"] - phase["expired"] - phase["overflow"]


def memory_failures(samples):
    """W6's bound on [(seconds since the flood began, MiB)]: a ceiling during the flood, and
    its last quarter not above its third."""
    length, found = PLAN["w6_phase_seconds"], []
    during = [mib for at, mib in samples if 0 <= at < length]
    third = [mib for at, mib in samples if length / 2 <= at < 0.75 * length]
    last = [mib for at, mib in samples if 0.75 * length <= at < length]
    if not third or not last:
        return ["the memory was not sampled during the flood"]
    if max(during) > PLAN["w6_max_pss_mib"]:
        found.append(f"{max(during):.0f} MiB of memory under overload")
    if max(last) > 1.05 * max(third) + 16:
        found.append(f"memory still grew at the end of the overload, from {max(third):.0f} to {max(last):.0f} MiB")
    return found


def tree_pss(root):
    """Memory (PSS, MiB) of a process and its descendants."""
    parents = {pid: entry[0] for pid, entry in cpu_sample()[1].items()}
    total = 0
    for pid in parents:
        above = pid
        while above not in (root, 0, 1):
            above = parents.get(above, 0)
        if above == root:
            try:
                text = Path(f"/proc/{pid}/smaps_rollup").read_text()
            except OSError:
                continue  # ended meanwhile
            total += int(text.split("\nPss:", 1)[1].split()[0])
    return total / 1024


class MemoryWatch(threading.Thread):
    """Samples a service's memory once a second while a generator runs; zero is the flood's begin."""

    def __init__(self, pid):
        super().__init__(daemon=True)
        self.pid, self.samples, self.over = pid, [], threading.Event()
        self.flood = time.monotonic() + PLAN["warmup_seconds"] + PLAN["w6_phase_seconds"]

    def run(self):
        while not self.over.wait(1):
            self.samples.append((round(time.monotonic() - self.flood, 2), round(tree_pss(self.pid), 1)))

    def stop(self):
        self.over.set()
        self.join()
        return self.samples


def overload(load, capacity, peak):
    """W6's epoch: normal, flood, and the return in bins of one second."""
    normal, seconds = max(1, round(0.8 * capacity)), PLAN["w6_phase_seconds"]  # whole: the bins join exactly
    bins = [f"{normal}:1"] * seconds
    phases = ",".join([*bins, f"{PLAN['w6_overload_factor'] * peak:.1f}:{seconds}", *bins])
    record, discarded = dict(capacity=capacity, peak=peak), []

    def epoch():
        watch = MemoryWatch(load.service.pid)
        watch.start()
        try:
            return load.generate("-phases", phases, "-timeout", f"{PLAN['w6_answer_ms']}ms")
        finally:
            record["memory"] = watch.stop()
    found = valid_window("w1", epoch, discarded)
    record["discarded"] = discarded
    if found is None:
        raise Invalid(f"no valid overload window: {flaws([epoch_parts(discarded[-1]['phases'])[1]])}")
    record["overload"] = found
    before, flood, _ = epoch_parts(found["phases"])
    why = not_overloaded(flood, peak)
    if (sick := unhealthy(before)) > PLAN["w6_max_unhealthy_normal_bins"]:
        why = f"{sick} of the {len(before)} seconds before the overload were unhealthy already"
    if why and not os.environ.get("SCORE_SMOKE"):
        # Java's result decides nothing in W6, so it must not void Neura's either (see results()).
        record["not_overloaded" if is_java(load.engine) else "invalid"] = why
    return record


def not_overloaded(flood, peak):
    """Why a flood proves nothing: the generator did not offer it, or the engine took all of it
    at a rate that it reaches anyway."""
    seconds = PLAN["w6_phase_seconds"]
    offered = PLAN["w6_overload_factor"] * peak
    if flood["sent"] < PLAN["min_achieved_over_offered"] * offered * seconds:
        return f"the generator offered {flood['sent'] / seconds:.0f}/s of the flood of {offered:.0f}/s"
    if on_wire(flood) == flood["sent"] and not flood["rejected"] and on_wire(flood) / seconds <= peak:
        return f"no slot expired unsent or was refused, and no more than the closed-loop peak of {peak:.0f}/s was sent"
    return None


def overload_failures(row):
    """Why a W6 trial does not pass; W6 is a gate and has no rate of its own."""
    found = [row["not_overloaded"]] if "not_overloaded" in row else []
    if "overload" not in row:
        return found or ["no overload was measured"]
    flood = epoch_parts(row["overload"]["phases"])[1]
    wire = max(1, on_wire(flood))
    if any(p.get("incorrect") for p in row["overload"]["phases"]):
        found.append("answers that are neither correct nor a 503 or 429")
    broken = (flood["errors"] + flood["timeouts"]) / wire
    if broken >= PLAN["w6_max_broken_fraction_exclusive"]:
        found.append(f"{broken:.1%} of the requests sent under overload got no answer in {PLAN['w6_answer_ms']} ms "
                     "or a broken connection")
    floor = PLAN["w6_min_goodput_over_capacity"] * row["capacity"]
    # From the send: a slot that waited for a free connection was late before the service saw it.
    correct = (flood["ok"] + flood["late"]) / PLAN["w6_phase_seconds"]
    if correct < floor:
        found.append(f"only {correct:.0f} correct answers/s under overload, the floor is {floor:.0f}")
    found += memory_failures(row["memory"])
    if not recovered(row["overload"]["phases"]):
        found.append("not healthy again in time")
    return found


def timing_limit(workload):
    """The latency limit the generator's own lateness is judged against."""
    return PLAN["generator_limit_ms"].get(workload, PLAN["p99_ms"][workload])


def of(workload, key):
    """A run parameter, which plan.json may give a workload of its own."""
    return PLAN["by_workload"].get(workload, {}).get(key, PLAN[key])


def stolen(window):
    """Share of the machine's CPU time that the hypervisor took during a window."""
    return window.get("steal_ms", 0) / 1000 / max(window.get("seconds", 0), 0.001) / os.cpu_count()


def precise(workload, window):
    """The generator sent this window on time (closed loop has no dispatch time)
    and others, on this machine or beside it, left the CPUs alone."""
    dispatch = window.get("dispatch_p99_ms")
    return ((dispatch is None or dispatch <= PLAN["max_dispatch_over_limit"] * timing_limit(workload))
            and window.get("outside_cpus", 0) <= PLAN["max_outside_cpus"]
            and (not window.get("steal_ms") or stolen(window) <= PLAN["max_steal_fraction"])
            and not window.get("snapshot_in_window"))  # the generator read CPU counters while measuring


def valid_window(workload, make, discarded):
    """make() until the window is valid, at most window_retries times more; else None."""
    for _ in range(1 + PLAN["window_retries"]):
        window = make()
        if all(precise(workload, part) for part in [window, *window.get("phases", [])]):
            return window
        discarded.append(window)
    return None


def flaws(windows):
    return (f"dispatch p99 {[w.get('dispatch_p99_ms') for w in windows]} ms, "
            f"CPUs used outside {[w.get('outside_cpus') for w in windows]}, "
            f"steal {[w.get('steal_ms') for w in windows]} ms, "
            f"counter snapshot in the window {[bool(w.get('snapshot_in_window')) for w in windows]}")


class Invalid(Exception):
    """The generator, not a service, failed: there is no ratio."""


def run_step(load, workload, rate):
    """windows_per_step valid windows; a step whose windows disagree on the latency
    target is measured again and decided on all of them."""
    count = total = PLAN["windows_per_step"]
    windows, discarded = [], []
    while len(windows) < total:
        window = valid_window(workload, lambda: load.generate(rate=rate), discarded)
        if window is None:
            raise Invalid(f"no valid window at {rate}/s: {flaws(discarded)}")
        windows.append(window)
        if not sound(windows[-1]):
            break
        over = sum(any(v > limit for v, limit in latency_gates(workload, w)) for w in windows)
        if workload != "w9" and total == count and len(windows) == count and 0 < over < count:
            total = 2 * count
        elif workload != "w9" and over > total // 2 and (over == len(windows) or total > count):
            break
    median = lambda key: statistics.median(w[key] for w in windows if w.get(key) is not None)
    return dict(offered=rate, ok_per_second=median("ok_per_second"), p99_ms=median("p99_ms"),
                failure_fraction=max(w["failure_fraction"] for w in windows),
                dispatch_p99_ms=median("dispatch_p99_ms"), discarded=discarded,
                passed=len(windows) == total and passes(workload, windows), windows=windows)


def control_check(s, workload, rate, engine=None):
    """The same generator, on time and fast, against a server that does nothing."""
    conns, workload = connections(workload), "w1" if workload in ("w5", "w6") else workload
    deadline = PLAN["deadline_ms"][workload]
    # Streams are checked with streams: their readers cost the generator most.
    sent, warmup, seconds = ("w9", PLAN["w9_warmup_seconds"], PLAN["w9_measure_seconds"]) if workload == "w9" else (
        "w1", PLAN["warmup_seconds"], PLAN["measure_seconds"])
    work = Path(tempfile.mkdtemp(prefix="control-", dir=s["out"]))
    service = Service([s["loadgen"], "-mode", "control", "-addr", "127.0.0.1:0"], clean_env(), work,
                      PLAN["cpus"]["service"])
    try:
        command = ["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"], s["loadgen"], "-addr",
                   service.address(False), "-workload", sent, "-conns", conns, "-timeout",
                   f"{deadline}ms", "-warmup", warmup, "-duration", seconds,
                   "-rate", round(rate, 1), "-service-pid", service.pid, "-assign", PLAN["generator"]["assign"], *(["-engine", engine] if engine else [])]
        make = lambda: generator_run(command, 120)
        discarded = []
        window = valid_window(workload, make, discarded)
    finally:
        service.stop()
        shutil.rmtree(work, ignore_errors=True)
    limit = PLAN["control_p99_over_limit"] * timing_limit(workload)
    result = dict(rate=round(rate, 1), window=window, discarded=discarded, p99_limit_ms=limit)
    late = [window[c]["first_byte_p99_ms"] for c in ("fast", "paced")] if window and sent == "w9" else (
        [window["p99_ms"]] if window else [])
    result["response_p99_ms"] = max(late, default=None)  # streams: of the first byte
    result["passed"] = bool(window) and sound(window) and max(late) <= limit
    return result


def warm(load, workload):
    """Closed-loop windows until the mean of the last six is at most
    prewarm_max_rise above that of the six before. Returns the rate of every
    window; raises Invalid if it is still rising after prewarm_max_seconds."""
    seconds = PLAN["w9_measure_seconds"] if workload == "w9" else PLAN["prewarm_window_seconds"]
    limit, half = PLAN["prewarm_max_seconds_by_workload"].get(workload, PLAN["prewarm_max_seconds"]), 6
    curve = []
    while len(curve) * seconds < limit:
        curve.append(load.generate(warmup=0, duration=seconds)["ok_per_second"])
        if len(curve) >= 2 * half and len(curve) * seconds >= PLAN["prewarm_min_seconds"] and (
                statistics.fmean(curve[-half:])
                <= (1 + PLAN["prewarm_max_rise"]) * statistics.fmean(curve[-2 * half:-half])):
            return curve, True
    return curve, False


def keep_busy(load, record, rate, since):
    """Until second_look_after_seconds after `since`: the load of a rate that needs no look. Its
    windows judge nothing, but are kept."""
    while time.monotonic() - since < PLAN["second_look_after_seconds"]:
        record["between"].append(load.generate(rate=rate))


def measure(load, workload, wait=keep_busy):
    discarded = []
    closed = valid_window(workload, load.generate, discarded)
    if closed is None:
        raise Invalid(f"no valid closed-loop window: {flaws(discarded)}")
    record = dict(closed=closed, ladder=[], between=[], sustained=None, discarded_closed=discarded)
    peak = closed["ok_per_second"]
    rates = [round(peak * f, 1) for f in of(workload, "ladder_fractions_of_own_closed_loop") if peak * f >= 1] or [1.0]
    low = high = None  # highest passing and lowest failing rate found
    failed, twice, looked = set(), set(), {}

    def take(rate):
        nonlocal low, high
        step = run_step(load, workload, rate)
        looked[rate] = time.monotonic()
        record["ladder"].append(step)
        if step["passed"]:
            low, record["sustained"] = rate, step
            failed.discard(rate)
        else:
            high = rate
            failed.add(rate)
        return step["passed"]

    try:
        for rate in rates:
            if take(rate):
                break
        while True:
            # Open loop may hold more than the closed loop did: look above the top.
            while low is not None and high is None:  # no cap: up for as long as steps pass
                take(round(low * (1 + of(workload, "ladder_extension_step")), 1))
            while low is not None and high > low * (1 + of(workload, "ladder_resolution")):
                take(round((low + high) / 2, 2))
            if high in twice:
                break
            # One disturbance must not end the search: the lowest failing rate has to fail twice,
            # the second time when no other rate is left to try and a minute has gone by.
            twice.add(high)
            wait(load, record, low or high, looked[high])
            if not take(high):
                break
            high = min((rate for rate in failed if rate > low), default=None)
    except Invalid as problem:
        record["invalid"] = str(problem)
    return record


def fixed_rates(load, workload):
    """What the service does at the plan's fixed rates: information, no search and no verdict."""
    steps, discarded = [], []
    for rate in PLAN["fixed_rates"][workload]:
        windows = [valid_window(workload, lambda: load.generate(rate=rate), discarded)
                   for _ in range(PLAN["windows_per_step"])]
        steps.append(dict(offered=rate, windows=[w for w in windows if w]))
    return dict(closed=valid_window(workload, load.generate, discarded), fixed=steps, discarded=discarded)


def trial(args):
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))  # so that services and the database are stopped
    s = settings(args)
    workload, engine = args.workload, args.engine
    if args.survey and args.kind == "sizing":
        PLAN.update(SURVEY_SIZING)
    if args.kind == "warmup":
        PLAN["prewarm_max_seconds"], PLAN["prewarm_max_seconds_by_workload"] = PLAN["warmup_pass_max_seconds"], {}
    work = Path(tempfile.mkdtemp(prefix=f"trial-{workload}-", dir=s["out"]))
    record = dict(plan=PLAN_HASH, workload=workload, engine=engine, kind=args.kind, rep=args.rep, candidate=args.candidates,
                  host=str(args.pg_host if workload in ("w2", "w7") else args.host),
                  cpu=cpu_model(), hold=os.environ.get("SCORE_HOLD"), identity=identity(args, s, workload, engine))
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
        if not is_java(engine):
            try:
                record["mapped"] = mapped_files(load.service.pid, record["host"])
            except SystemExit:
                load.stop()
                raise
        record.update(candidate=candidate, ready_s=load.ready_s, command=load.command, sched_autogroup=autogroup())
        record["nice"] = dict(service=os.getpriority(os.PRIO_PROCESS, int(load.service.pid)),
                              database=database and os.getpriority(os.PRIO_PROCESS, int(database.pid)))
        try:
            try:
                if args.kind == "warmup":
                    curve, warmed = warm(load, workload)
                    record.update(prewarm=curve, warmed=warmed)
                elif workload == "w5":  # no throughput part: a light load, so no heap is grown for it
                    load.generate(rate=PLAN["w5_warmup_rate"], warmup=0, duration=PLAN["w5_warmup_seconds"])
                else:
                    curve, warmed = warm(load, workload)
                    record["prewarm"] = curve
                    if not warmed:
                        raise Invalid(f"not warm after {len(curve)} windows: the last were "
                                      f"{[round(rate) for rate in curve[-6:]]}/s")
                if args.kind == "warmup":
                    pass
                elif args.kind == "capacity":  # the longer deadline is for the measurement only
                    PLAN["deadline_ms"] = dict.fromkeys(PLAN["deadline_ms"], CAPACITY_TIMEOUT_MS)
                if workload == "w5":
                    if args.kind in ("run", "sizing"):
                        record["open_control"] = [open_control(s)]  # the service is idle meanwhile
                    record.update(idle(load, s))
                elif workload == "w6":
                    record.update(overload(load, args.capacity, args.peak))
                elif args.kind == "fixed":
                    record.update(fixed_rates(load, workload))
                elif args.kind == "confirm":
                    seconds = PLAN["confirm_seconds"]
                    window = load.generate(rate=args.capacity, warmup=PLAN["confirm_warmup_seconds"],
                                           duration=seconds)
                    if not precise(workload, window):
                        raise Invalid(f"dispatch p99 {window['dispatch_p99_ms']} ms")
                    record.update(window=window, seconds=seconds, passed=passes(workload, [window]))
                elif args.kind == "capacity":
                    record.update(closed=load.generate(), ladder=[], sustained=None)
                else:
                    record.update(measure(load, workload))
            except Invalid as problem:
                record["invalid"] = str(problem)
            record["outside_cpus_max"] = load.outside_max
            record.update(wrong_answers=load.wrong, wrong_seen=load.wrong_seen[:5])
            exited = load.service.process.poll()
            if exited is not None:
                record["error"] = f"the service exited during the trial (status {exited})"
            load.stop()  # the control server takes the service's CPUs
            if "open_control" in record and "levels" in record:
                record["open_control"].append(open_control(s))
                slow = slow_opening(record["levels"][0], record["open_control"])
                if slow:
                    record.setdefault(*slow)
            if args.kind in ("run", "confirm") and args.control_rate:
                if len(load.engines) > 1:
                    raise Invalid(f"the generator changed engine within the trial: {sorted(load.engines)}")
                used = sorted(load.engines)[0] if load.engines else None
                record["generator_engine"] = used and list(used)
                record["control"] = control_check(s, workload, args.control_rate, used and used[0])
                if not record["control"]["passed"]:
                    record.setdefault("invalid", "the generator against a trivial server at "
                                      f"{record['control']['rate']}/s is late, slow or disturbed")
            if args.kind == "fixed":
                record["controls"] = [control_check(s, workload, rate, sorted(load.engines)[0][0])
                                      for rate in PLAN["fixed_rates"][workload]]
            if workload == "w7":
                record["audit"] = database.audit_writes(load.confirmed, load.uncertain)
        finally:
            load.stop()
    except Invalid as problem:  # raised after the measurement: still a row, marked and counted
        record["invalid"] = str(problem)
    except Exception as error:  # whatever went wrong, the trial must not vanish
        record["error"] = "; ".join(filter(None, [record.get("error"),
                                                  f"{type(error).__name__}: {error}"]))[-1500:]
        stderr = getattr(error, "stderr", None)
        if stderr:
            record["stderr"] = stderr[-1500:]
    finally:
        for stop in (origins and origins.stop,
                     database and hasattr(database, "pid") and (lambda: database.__exit__())):
            try:
                if stop:
                    stop()
            except Exception as error:  # the row is written all the same
                record.setdefault("error", f"stopping: {type(error).__name__}: {error}"[-1500:])
        record["loadavg"] = os.getloadavg()
    off = {name: nice for name, nice in record.get("nice", {}).items()
           if nice is not None and nice != PLAN["required_nice"]}
    if off and args.kind in ("run", "confirm", "sizing", "fixed") and not args.survey and not os.environ.get("SCORE_SMOKE"):
        record.setdefault("invalid", f"not at nice {PLAN['required_nice']}: {off}")
    # The warm-up pass fixes the plan, so it is kept apart from what the plan's hash covers.
    with open(s["out"] / ("warmup.jsonl" if args.kind == "warmup" else "results.jsonl"), "a") as out:
        out.write(json.dumps(record) + "\n")
    shutil.rmtree(work, ignore_errors=True)
    print(summarise(record), flush=True)


def idle(load, s):
    resource.setrlimit(resource.RLIMIT_NOFILE, (max(resource.getrlimit(resource.RLIMIT_NOFILE)),) * 2)
    level = PLAN["w5_level"]
    command = ["taskset", "-c", PLAN["cpus"]["generator_and_dependencies"], s["loadgen"], "-mode", "idle",
               "-addr", load.address, "-level", level, "-service-pid", load.service.pid, "-timeout", "1s"]
    try:
        levels = [json.loads(run(command, capture_output=True, text=True, timeout=300).stdout)]
    except subprocess.SubprocessError as error:
        said = str(getattr(error, "stderr", "") or "")
        if "smaps_rollup" in said:
            raise Invalid(f"memory could not be read: {said[-300:]}")
        levels = [dict(level=level, error=str(error)[-600:])]
    for found in levels:
        if found.get("failures") == 0 and min(found.get("pss_before_kib", 0), found.get("pss_idle_kib", 0)) <= 0:
            raise Invalid("memory could not be read: a PSS of 0")
    return dict(levels=levels)


def open_control(s):
    """The W5 idle epoch against a server that does nothing."""
    work = Path(tempfile.mkdtemp(prefix="control-", dir=s["out"]))
    service = Service([s["loadgen"], "-mode", "control", "-addr", "127.0.0.1:0"], clean_env(), work,
                      PLAN["cpus"]["service"])
    try:
        return idle(types.SimpleNamespace(address=service.address(False), service=service), s)["levels"][0]
    finally:
        service.stop()
        shutil.rmtree(work, ignore_errors=True)


def slow_opening(found, controls):
    """(field, reason) for a W5 trial with a slow opening, or None. "invalid": a
    control, right before or right after, was slow too, so the generator decided the
    time. "failed": both controls opened in time and the service did not."""
    floor = PLAN["w5_open_floor_seconds"]
    for when, control in zip(("before", "after"), controls):
        if control.get("failures") != 0 or control.get("open_s", floor + 1) > floor:
            return ("invalid", f"the generator could not open the connections to a server that does nothing in "
                    f"{floor} s, right {when} (open {control.get('open_s', '-')} s, failures "
                    f"{control.get('failures', control.get('error', '-'))})")
    usual = max(control["open_s"] for control in controls)
    limit = max(floor, PLAN["w5_open_over_control"] * usual)
    if found.get("open_s", 0) > limit:
        return ("failed", f"opening the connections took {found['open_s']} s, and at most {usual} s for a server "
                f"that does nothing right before and after (limit {limit:.1f} s)")
    return None


def p99_of(workload, window):
    """The p99 a workload is judged by; for W9 the worse first byte of its two classes."""
    return max(window[c]["first_byte_p99_ms"] for c in ("fast", "paced")) if workload == "w9" else window["p99_ms"]


def summarise(record):
    head = f"{record['workload']} {record['engine']} [{record.get('candidate')}] {record['kind']} rep {record['rep']}"
    if "error" in record:
        return f"{head}: ERROR {record['error'][:400]}"
    if "warmed" in record:
        return f"{head}: warm={record['warmed']} after {len(record['prewarm'])} windows, last {record['prewarm'][-3:]}"
    if "invalid" in record:
        return f"{head}: INVALID, {record['invalid'][:400]}"
    if "window" in record:
        return f"{head}: {record['window']['ok_per_second']:.0f}/s p99 {record['window']['p99_ms']} passed {record['passed']}"
    if "failed" in record:
        return f"{head}: FAILED, {record['failed'][:400]}"
    if "levels" in record:
        return head + ": " + " ".join(f"{level['level']}:{level.get('failures', 'err')}" for level in record["levels"])
    if "fixed" in record:
        return head + ": " + "; ".join(f"{x['offered']}/s p99 {[p99_of(record['workload'], w) for w in x['windows']]}"
                                       for x in record["fixed"])
    if "overload" in record:
        phases = record["overload"]["phases"]
        before, flood, after = epoch_parts(phases)
        return (f"{head}: flood {(flood['ok'] + flood['late']) / PLAN['w6_phase_seconds']:.0f}/{flood['offered']:.0f} correct, "
                f"sent {on_wire(flood)} of {flood['sent']}, unhealthy seconds {unhealthy(before)} before, {unhealthy(after)} after; gate: {'; '.join(overload_failures(record)) or 'passed'}")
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
    for row in rows:  # Java's side of W6 is information, so it can never void a round
        if row["workload"] == "w6" and is_java(row["engine"]) and "invalid" in row:
            row["not_overloaded"] = row.pop("invalid")
    return rows


def find(rows, workload, engine, kind, rep=None):
    found = [r for r in rows if r["workload"] == workload and r["engine"] == engine and r["kind"] == kind
             and (rep is None or r["rep"] == rep) and "error" not in r]
    return found


def sized_enough(rows, workload, engine, candidate):
    found = [r for r in rows if (r["workload"], r["engine"], r["kind"], r.get("candidate")) ==
             (workload, engine, "sizing", candidate)]
    return any("invalid" not in r and "error" not in r for r in found) or len(found) > PLAN["hold_retries"]


def control_rate(rows, workload):
    """The trivial-server check's rate: fixed from sizing, the same for every engine."""
    if workload == "w5":
        return None
    sized = "w1" if workload == "w6" else workload
    top = [r["sustained"]["offered"] for r in rows if r["workload"] == sized and r["kind"] == "sizing"
           and r.get("sustained") and "invalid" not in r]
    factor = PLAN["control_rate_factor"]  # W6: for its normal phases; its flood is judged by what was sent
    return round(factor * max(top), 1) if top else None


def choose(rows, workload, engine, queues=True):
    """The sizing row whose candidate is measured, or None: the highest sustained rate; W5
    the smallest total; W6 the engine's default queue unless only the long one passes."""
    tried = [r for r in find(rows, workload, engine, "sizing") if queues or not r["candidate"].endswith(DEFAULT_QUEUE)]
    if workload == "w5":
        held = [r for r in tried if "invalid" not in r and w5_total(r)]
        return min(held, key=w5_total) if held else tried[-1] if tried else None
    if workload == "w6":
        tried = [r for r in tried if "overload" in r]
        return max(tried, key=lambda r: ("invalid" not in r, value("w6", r, "sustained"),
                                         r["candidate"].endswith(DEFAULT_QUEUE)), default=None)
    return max(tried, key=lambda r: ("invalid" not in r, rate_of(r), r.get("closed", {}).get("ok_per_second", 0)),
               default=None)


def fastest_java(rows, workload, engines=None):
    """The Java server that sizing found best for a workload (W6 follows W1), Tomcat if equal."""
    sized = "w1" if workload == "w6" else workload
    found = [(e, choose(rows, sized, e)) for e in JAVA_SERVERS if not engines or e in engines]
    found = [(e, r) for e, r in found if r and "invalid" not in r]
    if workload == "w5":
        found = [(e, r) for e, r in found if w5_total(r)]
        return min(found, key=lambda one: w5_total(one[1]), default=("java", None))[0]
    return max(found, key=lambda one: rate_of(one[1]), default=("java", None))[0]


def against_fastest(rows):
    """(rows, {workload: server}) with the fastest Java server of each workload in the place
    of Tomcat. A server whose sizing the generator lost may be the fastest: then the
    workload is not measurable for this comparison."""
    best = {w: fastest_java(rows, w) for w in WORKLOADS}
    return [dict(r, engine="java") if is_java(r["engine"]) else r for r in rows
            if not is_java(r["engine"]) or r["engine"] == best[r["workload"]] or r["kind"] == "unsized"], best


def queue_trials(rows, workload, engine):
    """[(candidate, further arguments)] of the queue sizing: the chosen configuration with the long
    queue and with its engine's default, where more connections than that can ask at once."""
    if workload not in PLAN["sizing"]["queue_workloads"]:
        return []
    best = choose(rows, "w1" if workload == "w6" else workload, engine, queues=False)
    if not best or not rate_of(best):
        return []
    if workload == "w6":
        at = ["--capacity", rate_of(best), "--peak", best["closed"]["ok_per_second"]]
        return [(best["candidate"] + end, at) for end in ("", DEFAULT_QUEUE)]
    return [(best["candidate"] + DEFAULT_QUEUE, [])]


def not_a_release(files, read=None):
    """Why these programs are not what plan.json's neura_build describes, from the programs themselves."""
    read = read or (lambda path: subprocess.run(["readelf", "-W", "-S", "-d", "-p", ".comment", path], capture_output=True,
                                                text=True, check=True).stdout)
    found = []
    for path in files:
        text, name = read(path), Path(path).name
        if ".symtab" in text:
            found.append(f"{name} is not stripped")
        if "Shared library: [libstdc++" in text:
            found.append(f"{name} needs the host's C++ runtime")
        if f") {PLAN['neura_build']['gcc']}." not in text:
            found.append(f"{name} was not built with GCC {PLAN['neura_build']['gcc']}")
    return found


def has_event_loops(host):
    done = subprocess.run([str(host), "--help"], capture_output=True, text=True, timeout=30)
    return "--in-process-executors" in done.stdout + done.stderr


def candidates_for(workload, engine, host=None):
    sizing = PLAN["sizing"]
    group = "io" if workload in sizing["io_workloads"] else "cpu"
    if is_java(engine) and workload not in JAVA_SERVERS[engine][1]:
        return []
    if workload == "w5":  # sized for the smallest total memory, not W1's choice
        if is_java(engine):
            return [f"{collector}-{heap}" for collector in sizing["w5_java_collectors"]
                    for heap in sizing["w5_java_heaps"]]
        if engine == "neura-oneshot":
            return [str(n) for n in sizing["w5_neura_oneshot_workers"]]
        found = [str(n) for n in sizing["w5_neura_inproc_workers"]]
        if host and has_event_loops(host):
            found += [f"loops{n}" for n in sizing["neura_inproc_event_loops"]]
        return found
    if is_java(engine):
        clients = [""] if workload not in ("w3", "w10") else ["", "-blocking"] if engine == "java" else ["-blocking"]
        return [config + client for config in sizing["java_configs"] for client in clients]
    key = "neura_inproc_workers" if engine == "neura-inproc" else "neura_oneshot_workers"
    found = [str(n) for n in sizing[key][group]]
    if engine == "neura-inproc":
        found += [str(n) for n in sizing["more_inproc_workers"].get(workload, [])]
    if engine == "neura-inproc" and host and has_event_loops(host):
        found += [f"loops{n}" for n in sizing["neura_inproc_event_loops"]]
    return found


def cpu_model(field="model name"):
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith(field):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return "unknown"


def invalid_holds(rows, workload, rep, kind="run", engine=None):
    """Holds in which some engine's step or trivial-server check was invalid."""
    found = {r.get("hold") for r in rows if r["workload"] == workload and r["kind"] == kind
             and r["rep"] == rep and "invalid" in r}
    if engine:  # of the holds that had this engine
        found &= {r.get("hold") for r in rows if r["workload"] == workload and r["engine"] == engine}
    return found


def paired(rows, workload, engines, rep):
    """The run rows of one repetition that may be compared: those of one hold,
    one with every wanted engine first, then a valid one, then the latest with Java
    and the most engines."""
    holds = {}
    for engine in engines:
        for row in find(rows, workload, engine, "run", rep) or (
                [r for r in rows if workload == "w6" and engine == "java" and r["workload"] == "w6"
                 and r["engine"] == "java" and r["kind"] == "run" and r["rep"] == rep
                 and "the service exited" in r.get("error", "")]):
            holds.setdefault((row.get("cpu"), row.get("hold")), {})[engine] = row
    if not holds:
        return {}
    ranked = [(len(group) == len(engines), not any("invalid" in row for row in group.values()), "java" in group,
               len(group), index, group) for index, group in enumerate(holds.values())]
    return max(ranked, key=lambda entry: entry[:5])[5]


def rate_of(row):
    return row["sustained"]["ok_per_second"] if row.get("sustained") else 0.0


def warmup_pass(args, s, take):
    """Every candidate's warm-up curve and nothing else, up to a generous maximum: the
    prewarm maxima of plan.json are set from it before anything is sized."""
    path = s["out"] / "warmup.jsonl"

    def rows():
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []
    for workload in args.workloads.split(","):
        if workload in ("w5", "w6"):  # W5 has no prewarm; W6 warms with W1's load
            continue
        for engine in args.engines.split(","):
            for candidate in candidates_for(workload, engine, args.pg_host if workload in ("w2", "w7") else args.host):
                if not any((r["workload"], r["engine"], r.get("candidate")) == (workload, engine, candidate)
                           and "prewarm" in r for r in rows()):
                    take(["--workload", workload, "--engine", engine, "--kind", "warmup", "--rep", 0,
                          "--candidates", candidate])
    print("\n| W | engine | candidate | warm | seconds | last three /s |")
    for r in rows():
        if "prewarm" in r:
            seconds = PLAN["w9_measure_seconds"] if r["workload"] == "w9" else PLAN["prewarm_window_seconds"]
            print(f"| {r['workload']} | {r['engine']} | {r['candidate']} | {r['warmed']} | "
                  f"{len(r['prewarm']) * seconds} | {' '.join(f'{x:.0f}' for x in r['prewarm'][-3:])} |")
        else:
            print(f"| {r['workload']} | {r['engine']} | {r.get('candidate')} | ERROR {r.get('error', '')[:200]} | | |")


def run_all(args):
    if not args.survey:
        refuse_autogroup()
    s = settings(args)
    if not os.environ.get("SCORE_SMOKE") and not all(map(is_java, args.engines.split(","))):
        files = {str(f): f for host in (args.neura, args.host, args.pg_host) for f in (host, *core_libraries(host))}
        if wrong := not_a_release(files.values()):
            sys.exit("Neura is scored as it is shipped (plan.json, neura_build): " + "; ".join(wrong))
    engines = args.engines.split(",")
    lock = args.lock.split() if args.lock else []
    base = [sys.executable, str(Path(__file__).resolve()), "trial", "--out", args.out, "--host", args.host,
            "--pg-host", args.pg_host, "--neura", args.neura, "--java-home", args.java_home, *(["--survey"] if args.survey else [])]

    if not args.warmup_only:
        check_identity(results(s), identity(args, s), args.workloads.split(","))

    def take(*trials):
        """One hold of the machine; the trials in it run back to back."""
        # Java's sizing alone may fill gaps in the machine's queue.
        filler = all("java" in one and "sizing" in one for one in trials)
        tag = "export SCORE_TAG=java-sizing; " if filler else ""
        script = tag + f"export SCORE_HOLD={os.getpid()}-{time.time_ns()}; " + " && ".join(
            shlex.join([*base, *map(str, extra)]) for extra in trials)
        subprocess.run([*lock, "sh", "-c", script], check=True,
                       env=dict(os.environ, SCHED_BENCH_LIMIT=str(PLAN["hold_limit_seconds"])))
        # A queue that does not give the priority does not give it to the next hold either.
        rows = [] if args.survey or args.warmup_only or os.environ.get("SCORE_SMOKE") else results(s)
        for row in rows[-len(trials):]:
            off = {name: nice for name, nice in row.get("nice", {}).items()
                   if nice is not None and nice != PLAN["required_nice"]}
            if off:
                sys.exit(f"the hold did not run at nice {PLAN['required_nice']} ({off}). Fix the queue, "
                         "then use a new --out.")

    if args.warmup_only:
        warmup_pass(args, s, take)
        return

    def measure_rounds(rounds):
        for workload in args.workloads.split(","):
            if workload == "w6" and all(unmeasurable(results(s), "w1", e) for e in [e for e in engines if not is_java(e)] or ["java"]):
                print("w6: follows W1, which is not measurable on this machine: not run")
                continue
            for stage in ("configuration", "queue"):
                wanted = [(engine, candidate, more) for engine in engines for candidate, more in (
                    queue_trials(results(s), workload, engine) if stage == "queue" else [] if workload == "w6" else
                    [(c, []) for c in candidates_for(workload, engine,
                                                       args.pg_host if workload in ("w2", "w7") else args.host)])]
                sizing = [["--workload", workload, "--engine", engine, "--kind", "sizing", "--rep", 0,
                           "--candidates", candidate, *more]
                          for engine, candidate, more in wanted
                          if not sized_enough(results(s), workload, engine, candidate)]
                # A survey's short ladders share one hold; full ladders take one each.
                for trials in [sizing] if args.survey else [[one] for one in sizing]:
                    while trials:
                        take(*trials)
                        trials = [one for one in trials
                                  if not sized_enough(results(s), workload, one[3], one[9])]
            # A candidate the generator or a cold start lost would silently not compete.
            tried = [r for r in results(s) if r["workload"] == workload and r["kind"] == "sizing"]
            names = sorted({(r["engine"], r["candidate"]) for r in tried if "invalid" in r})
            lost = {}  # engine -> its candidates that have no result at all
            for name in names:
                of_it = [r for r in tried if (r["engine"], r["candidate"]) == name]
                if not any("invalid" not in r and "error" not in r for r in of_it):
                    lost.setdefault(name[0], []).append(
                        f"{name[0]} [{name[1]}]: {[r['invalid'] for r in of_it if 'invalid' in r][-1]}")
            if workload == "w5":  # many candidates cannot hold the level; an engine needs one result
                for r in tried:
                    if "invalid" not in r and "error" not in r:
                        lost.pop(r["engine"], None)
            every = "; ".join(one for found in lost.values() for one in found)
            gone = set()
            if lost and not args.survey:
                if "not warm" in every:
                    sys.exit(f"{workload}: sizing lost every attempt of {every}. Nothing is measured until that is "
                             "fixed (a prewarm maximum in plan.json, or the generator); then use a new --out.")
                # No passing control, so not measurable here: named, and left out for the engine
                # that lost its sizing, or for all if Java did.
                for engine, found in lost.items():
                    with open(s["out"] / "results.jsonl", "a") as out:
                        out.write(json.dumps(dict(plan=PLAN_HASH, workload=workload, engine=engine, kind="unsized",
                                                  rep=0, host=str(args.host), cpu=cpu_model(),
                                                  identity=identity(args, s, workload, engine), reason="; ".join(found))) + "\n")
                    print(f"{workload} {engine}: not measurable on this machine, sizing lost every attempt of "
                          f"{'; '.join(found)}")
                if "java" in lost:
                    continue
                gone = set(lost)
            if args.sizing_only:
                continue
            chosen = {}
            for engine in engines:
                best = choose(results(s), workload, engine)
                chosen[engine] = best and best["candidate"]
            left = set(gone)  # engines not measurable here: further holds could change nothing
            for rep in rounds:
                # A ratio needs Java and Neura from one hold: the machine's speed moves
                # by tens of percent between holds. One Neura engine per hold, so that
                # warming up all of them fits a hold.
                neura = [e for e in engines if not is_java(e)]
                best = fastest_java(results(s), workload, engines)
                javas = tuple(dict.fromkeys(e for e in ("java", best) if e in engines))
                groups = tuple(javas + (e,) for e in neura) or (javas,)
                for group in groups:
                    if group[-1] in left:
                        continue
                    trials = []
                    for engine in group if rep % 2 else reversed(group):
                        if engine not in engines or (engine == "neura-oneshot" and not args.survey
                                                     and rep > rounds_of(engine)):
                            continue
                        if not chosen[engine]:
                            print(f"{workload} {engine}: no sizing result, skipped")
                            continue
                        extra = []
                        if workload == "w6":
                            measured = [r for r in find(results(s), "w1", engine, "run") if "invalid" not in r]
                            capacity = statistics.median(map(rate_of, measured)) if measured else 0
                            if not capacity:
                                print(f"w6 {engine}: no W1 sustainable rate, not run")
                                continue
                            extra = ["--capacity", capacity, "--peak",
                                     statistics.median(r["closed"]["ok_per_second"] for r in measured)]
                        rate = control_rate(results(s), workload)
                        extra += ["--control-rate", rate] if rate else []
                        trials.append(["--workload", workload, "--engine", engine, "--kind", "run", "--rep", rep,
                                       "--candidates", chosen[engine], *extra])
                    if not is_java(group[-1]) and all(is_java(trial[3]) for trial in trials):
                        continue  # no Neura trial in this round: Java alone forms no pair
                    # A hold that was cut off is measured again as a whole.
                    wanted = {trial[3] for trial in trials}
                    found = paired(results(s), workload, group, rep)
                    if wanted <= set(found) and not any("invalid" in row for row in found.values()):
                        continue
                    if "neura-oneshot" in group and workload not in ("w5", "w6", "w9"):
                        trials += [["--workload", workload, "--engine", engine, "--kind", "capacity", "--rep", rep,
                                    "--candidates", chosen[engine]]
                                   for engine in group if engine in engines and chosen.get(engine)
                                   and rep <= rounds_of(engine)
                                   and not find(results(s), workload, engine, "capacity", rep)]
                    # An invalid hold is taken again as a whole, by validity alone.
                    while trials:
                        before = invalid_holds(results(s), workload, rep, engine=group[-1])
                        if len(before) > PLAN["hold_retries"]:
                            break
                        take(*trials)
                        if invalid_holds(results(s), workload, rep, engine=group[-1]) == before:
                            break
                    why = unmeasurable(results(s), workload, group[-1])  # after the retries, not between them
                    if why:
                        print(f"{workload}: not measurable on this machine against {group[-1]}, left: {why}")
                        left.add(group[-1])

    def measure_fixed(rounds):
        """Every engine at the plan's fixed rates, all in one hold per round."""
        for rep in rounds:
            for workload in [w for w in args.workloads.split(",") if w in PLAN["fixed_rates"]]:
                rows = results(s)
                best = {e: choose(rows, workload, e) for e in engines}
                trials = [["--workload", workload, "--engine", e, "--kind", "fixed", "--rep", rep,
                           "--candidates", best[e]["candidate"]] for e in (engines if rep % 2 else reversed(engines)) if best[e]]
                done = [{r["engine"] for r in rows if r.get("hold") == hold and "error" not in r and "invalid" not in r}
                        for hold in {r.get("hold") for r in rows if (r["workload"], r["kind"], r["rep"]) == (workload, "fixed", rep)}]
                if trials and not any({t[3] for t in trials} <= have for have in done):
                    take(*trials)

    rounds = range(1, min(args.reps, PLAN["repetitions"]) + 1)
    measure_rounds(rounds)
    if not (args.survey or args.sizing_only):
        measure_fixed(rounds)
    # Further rounds, one over every workload at a time, while the score's interval is too wide.
    if not (args.survey or args.sizing_only) and args.reps >= PLAN["repetitions"]:
        done = PLAN["repetitions"]
        while done < PLAN["max_repetitions"] and more_rounds_needed(results(s), engines):
            done += 1
            measure_rounds([done])


# ------------------------------------------------------------------ report

def w5_total(row):
    """Total PSS (KiB) of the service's process tree holding every connection of
    the level, or None if it did not hold them all."""
    for level in [] if "failed" in row else row.get("levels", []):
        if level["level"] == PLAN["w5_level"] and level.get("failures") == 0 and level.get("pss_idle_kib", 0) > 0:
            return level["pss_idle_kib"]
    return None


def value(workload, row, field):
    """One engine's score of one trial: field is 'sustained' or 'peak'."""
    if workload == "w6":
        return 0.0 if overload_failures(row) else 1.0
    if workload == "w5":
        return w5_total(row)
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

    def refused(window):
        return window["failure_fraction"] >= PLAN["max_failure_fraction_exclusive"] or any(
            code in (window.get("statuses") or {}) for code in ("429", "502", "503", "504"))
    for r in rows:
        closed = r.get("closed")
        if r["kind"] != "run":
            continue
        if closed and refused(closed):
            print(f"- {r['workload']} {r['engine']} rep {r['rep']} closed loop: {statuses(closed)}")
        for step in r.get("ladder", []):
            for window in step["windows"]:
                if refused(window):
                    print(f"- {r['workload']} {r['engine']} rep {r['rep']} at {step['offered']:.0f}/s: "
                          f"{statuses(window)}")
                    break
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
        mark = " (invalid hold)" if r.get("hold") in invalid_holds(rows, r["workload"], r["rep"]) else ""
        print(f"| {r['workload']} | {r['engine']}{mark} | {r['rep']} | {cell(r['closed']['ok_per_second'])} | "
              f"{cell(r['closed']['p99_ms'], 2)} | {cell(best['ok_per_second'] if best else 0)} | {p99s(best)} | "
              f"{cell(failing['offered'] if failing else None)} | {p99s(failing)} |")


def gate_failures(workload, rows, engine):
    """Why this engine's side of a workload does not count, over every repetition."""
    if workload == "w6" and is_java(engine):
        return []  # W6 is a gate for Neura; how Java did is a note (java_overload)
    return failures_of(workload, rows, engine)


def java_overload(rows):
    """Notes on Java in W6, which change nothing."""
    return [f"w6 java, for information, no effect on the score: {why}" for why in failures_of("w6", rows, "java")]


def failures_of(workload, rows, engine):
    reasons = []
    errors = [r for r in rows if r["workload"] == workload and r["engine"] == engine
              and r["kind"] == "run" and "error" in r]
    if errors:
        reasons.append(f"{len(errors)} trial(s) crashed or errored, last: {errors[-1]['error'][-300:]}")
    for row in rows:  # not one, in any window of any trial: warm-up, sizing and ladder included
        if row["workload"] == workload and row["engine"] == engine and row.get("wrong_answers"):
            reasons.append(f"{row['wrong_answers']} wrong answer(s) ({row['kind']} [{row.get('candidate')}] rep "
                           f"{row['rep']}): {row.get('wrong_seen')}")
    for row in find(rows, workload, engine, "run"):
        rep = f"rep {row['rep']}"
        if "audit" in row and not row["audit"]["ok"]:
            reasons.append(f"commit audit failed ({rep}): {row['audit']}")
        best = row.get("sustained")
        phases = row["overload"]["phases"] if "overload" in row else []
        if row.get("hold") in invalid_holds(rows, workload, row["rep"]):
            continue  # a late generator proves neither pass nor fail
        if phases:
            reasons += [f"{why} ({rep})" for why in overload_failures(row)]
        if "failed" in row:
            reasons.append(f"{row['failed']} ({rep})")
        elif workload == "w5" and not w5_total(row):
            reasons.append(f"did not hold all {PLAN['w5_level']:,} idle connections ({rep})")
        if workload not in ("w5", "w6") and not best:
            reasons.append(f"no passing rate ({rep})")
    return reasons


def unmeasurable(rows, workload, engine):
    """Why this machine cannot measure a latency workload between Java and `engine`,
    or None: a trivial server, driven alike in the same hold, did not pass either.
    Each Neura engine is judged by its own holds ("java": by all of them)."""
    for row in rows:
        if row["workload"] == workload and row["kind"] == "unsized" and row["engine"] in ("java", engine):
            return f"sizing lost every attempt: {row['reason'][:300]}"
    if workload == "w5":  # memory only: no latency, so no control of that
        return None
    if workload == "w6" and unmeasurable(rows, "w1", engine):
        return "its rate and recovery gate are W1's, which is not measurable"
    for one in ("neura-inproc", "neura-oneshot") if engine == "java" else (engine,):
        # Its own holds, also those where its trial crashed beside Java's.
        own = {r.get("hold") for r in rows if (r["workload"], r["engine"], r["kind"]) == (workload, one, "run")}
        for pair in pairs_of(rows, workload, one):
            for row in pair.values():
                if row.get("hold") not in own:
                    continue
                control = row.get("control")
                if not control:
                    if "invalid" in row or "error" in row:
                        continue  # reported as that
                    return f"no control: {row['engine']} rep {row['rep']} was measured without a trivial server"
                if not control["passed"]:
                    window = control.get("window") or (control.get("discarded") or [{}])[-1]
                    return (f"no passing control: trivial server at {control['rate']:.0f}/s, response p99 "
                            f"{control.get('response_p99_ms') or window.get('p99_ms', '-')} ms (limit {control.get('p99_limit_ms')}), dispatch p99 "
                            f"{window.get('dispatch_p99_ms', '-')} ms, steal {window.get('steal_ms', '-')} ms, "
                            f"CPUs used outside {window.get('outside_cpus', '-')}, counter snapshot in the window "
                            f"{window.get('snapshot_in_window', '-')}")
    return None


def pairs_of(rows, workload, engine):
    """One dict of Java and `engine` per repetition, from one hold each."""
    reps = sorted({r["rep"] for r in rows if r["workload"] == workload and r["kind"] == "run"})
    group = [engine] if engine == "java" else ["java", engine]
    return [paired(rows, workload, group, rep) for rep in reps]


def invalid_reasons(workload, rows, engines):
    """Repetitions that have no valid hold, or whose sides the generator drove differently."""
    mixed = [f"rep {pair[neura]['rep']}: the generator ran Java as {pair['java'].get('generator_engine')} "
             f"and {neura} as {pair[neura].get('generator_engine')}"
             for neura in engines if neura != "java" for pair in pairs_of(rows, workload, neura)
             if "java" in pair and neura in pair and not same_generator(pair["java"], pair[neura])]
    grouped = [f"{r['engine']} rep {r['rep']}: measured with sched_autogroup_enabled=1"
               for r in rows if r["workload"] == workload and r["engine"] in engines
               and r["kind"] == "run" and r.get("sched_autogroup")]
    for r in rows:
        if r["workload"] == workload and r["engine"] in engines and r["kind"] == "run":
            chosen = choose(rows, workload, r["engine"])
            if chosen and chosen["candidate"] != r["candidate"]:
                grouped.append(f"{r['engine']} rep {r['rep']}: ran as {r['candidate']}, but sizing chooses {chosen['candidate']}")
    return mixed + grouped + [f"{engine} rep {pair[engine]['rep']}: {pair[engine]['invalid']}"
            for neura in engines if neura != "java" for pair in pairs_of(rows, workload, neura)
            for engine in pair if "invalid" in pair[engine]]


def same_generator(java, neura):
    """Whether a generator drove both sides alike; a failed row says nothing."""
    if "error" in java or "error" in neura or "invalid" in java or "invalid" in neura:
        return True
    return java.get("generator_engine") == neura.get("generator_engine")


def pair_ratios(workload, pairs, engine):
    """Neura/Java of each repetition, both from one hold; (sustained, peak) lists."""
    both = [(p["java"], p[engine]) for p in pairs
            if "java" in p and engine in p and same_generator(p["java"], p[engine])]
    if workload == "w5":  # less memory is better: Java's total over Neura's
        return [w5_total(j) / w5_total(n) for j, n in both if w5_total(j) and w5_total(n)], [], PLAN["w5_level"]
    if workload == "w6":  # a gate: parity when Neura passes, whatever Java did
        return [value("w6", p[engine], "sustained") for p in pairs if engine in p and "java" in p], [], None
    ratios = {"sustained": [], "peak": []}
    for java, neura in both:
        # W9's closed loop is as fast as the generator, not the service.
        for field in ("sustained",) if workload == "w9" else ("sustained", "peak"):
            reference = value(workload, java, field)
            if reference and value(workload, neura, field) > 0:  # a zero is never a ratio
                ratios[field].append(value(workload, neura, field) / reference)
    return ratios["sustained"], ratios["peak"], None


def mean_ratio(values):
    """A workload's ratio: the geometric mean of its per-hold ratios."""
    return math.exp(statistics.fmean(map(math.log, values)))


def starved(rows, engine):
    """Workloads where Java or `engine` sustains under the plan's share of its own closed-loop peak."""
    found = set()
    for workload in WORKLOADS:
        if workload in ("w5", "w6"):
            continue
        for pair in pairs_of(rows, workload, engine):
            for name, row in pair.items():
                peak = row.get("closed", {}).get("ok_per_second", 0)
                if row.get("sustained") and value(workload, row, "sustained") < PLAN["min_sustained_over_peak"] * peak:
                    found.add(f"{workload}/{name}")
    return sorted(found)


def claim(rows, ratios, engine, explained):
    """(claimed, lines): the plan's claim rule."""
    cap = PLAN["claim_ratio_cap"]
    capped, low_capped, _ = score_interval({w: [min(v, cap) for v in values] for w, values in ratios.items()})
    low = score_interval(ratios)[1]
    lines = [f"  ratios capped at {cap}: {capped:.3f}" + (f", lower end {low_capped:.3f}" if low_capped else "")]
    for left in ratios:
        rest = {w: values for w, values in ratios.items() if w != left}
        if rest:
            lines.append(f"  without {left}: {score_interval(rest)[0]:.3f}")
    unexplained = False
    for one in starved(rows, engine):
        text = explained.get(one)
        given = isinstance(text, str) and bool(text.strip())  # a blank line explains nothing
        unexplained |= not given
        lines.append(f"  {one} sustains under {PLAN['min_sustained_over_peak']:.0%} of its own closed-loop peak: "
                     + (f"explained: {text}" if given else
                        "NOT EXPLAINED (explanations.json), so nothing is claimed"))
    allowance, biases = bias_allowance(rows, ratios, engine)
    lines.append(f"  allowance for the ladder's bias: {allowance:.1%} (floor {PLAN['bias_allowance_floor']:.0%}); by workload, "
                 "Neura's advantage: " + (", ".join(f"{w} {math.exp(b) - 1:+.1%}" for w, b in biases.items()) or "none"))
    met = all(end is not None and end / (1 + allowance) > PLAN["target"] for end in (low, low_capped))
    return met and not unexplained, lines


def ladder_bias(rows, workload, engine, runs=300):
    """Mean log of (rate the plan's ladder finds / rate that just meets the limit), by
    running the ladder on a service whose p99 crosses the limit at a rate of 1 with the slope
    measured in this engine's runs, and scatters by their windows' deviations."""
    found = [r for r in find(rows, workload, engine, "run") if r.get("sustained") and "invalid" not in r]
    if not found:
        return 0.0
    over = lambda window: math.log(max(max(v, 1e-3) / limit for v, limit in latency_gates(workload, window)))
    scatter, slopes, peaks = [], [], []
    for row in found:
        held, points = row["sustained"]["offered"], []
        peaks.append(row["closed"]["ok_per_second"] / held)
        for step in row["ladder"] or [row["sustained"]]:
            values = [over(w) for w in step["windows"]]
            # The median of three is one of them, which makes normal scatter look 0.884 as wide.
            scatter += [1.13 * (v - statistics.median(values)) for v in values]
            if 0.5 <= step["offered"] / held <= 1.5:
                points.append((math.log(step["offered"]), statistics.median(values)))
        slopes += [(b[1] - a[1]) / (b[0] - a[0]) for a in points for b in points if b[0] - a[0] > 0.02]
    slope = min(50.0, max(1.0, statistics.median(slopes))) if slopes else 1.0
    chance = random.Random(f"{workload} {engine}")

    class Model:
        def generate(self, rate=0):
            x = math.exp(chance.choice(scatter)) * (rate or 1) ** slope
            fast, paced = (dict(p99_ms=limit * x, first_byte_p99_ms=150 * x) for limit in (1200, 5000))
            limit = PLAN["p99_ms"][workload]
            return dict(offered=rate, ok_per_second=rate or self.peak, failure_fraction=0, p99_ms=limit * x,
                        dispatch_p99_ms=0, **(dict(fast=fast, paced=paced) if workload == "w9" else {}))
    logs = []
    for _ in range(runs):
        model = Model()
        model.peak = statistics.median(peaks) * math.exp(chance.uniform(-0.15, 0.15))  # rungs at no special place
        # The ladder drops rungs under 1/s, so the model's unit is far above that.
        unit = 1e4
        scaled = types.SimpleNamespace(generate=lambda rate=0, m=model: {
            k: v * unit if k in ("offered", "ok_per_second") else v for k, v in m.generate(rate / unit).items()})
        best = measure(scaled, workload, wait=lambda *_: None)["sustained"]  # a model has no bad minute
        logs.append(math.log(best["offered"] / unit) if best else math.log(0.04))
    return statistics.fmean(logs)


def bias_allowance(rows, workloads, engine):
    """(allowance, {workload: log bias of the ratio}): what the ladder, at the scatter measured,
    may favour one side by. Every workload's counts as if against the claim; never under the
    plan's floor."""
    found = {w: ladder_bias(rows, w, engine) - ladder_bias(rows, w, "java")
             for w in workloads if w not in ("w5", "w6")}
    total = sum(PLAN["weights"][w] for w in workloads)
    sums = math.exp(sum(PLAN["weights"][w] * abs(b) for w, b in found.items()) / total) - 1
    return max(PLAN["bias_allowance_floor"], sums), found


def rounds_of(engine):
    return PLAN["oneshot_repetitions"] if engine == "neura-oneshot" else PLAN["repetitions"]


def valid_ratios(rows, engines, engine, needed):
    """The per-hold sustained ratios of the workloads that count for an engine."""
    found = {}
    for workload in WORKLOADS:
        if (unmeasurable(rows, workload, engine) or gate_failures(workload, rows, "java") or gate_failures(workload, rows, engine)
                or invalid_reasons(workload, rows, ("java", engine))):
            continue
        ratios = pair_ratios(workload, pairs_of(rows, workload, engine), engine)[0]
        if len(ratios) >= needed and min(ratios) > 0:
            found[workload] = ratios
    return found


def score_interval(ratios):
    """(score, low, high) over the rounds every workload has completed; no
    bounds from a single round."""
    rounds = min(map(len, ratios.values()))
    ratios = {w: values[:rounds] for w, values in ratios.items()}
    low, high = interval(ratios) if rounds > 1 else (None, None)
    return geomean([(PLAN["weights"][w], mean_ratio(v)) for w, v in ratios.items()]), low, high


def more_rounds_needed(rows, engines):
    """plan.json repetition_rule: only the width of the interval decides, and
    only the in-process score's (one-shot has one round)."""
    if "neura-inproc" in engines:
        ratios = valid_ratios(rows, engines, "neura-inproc", PLAN["repetitions"])
        if ratios and len(ratios) == sum(not unmeasurable(rows, w, "neura-inproc") for w in WORKLOADS):
            g, low, high = score_interval(ratios)
            return (high - low) / 2 > PLAN["interval_half_width"] * g
    return False


def t_quantile(df, central=0.95):
    """t with P(|T| < t) = central, for df >= 1 (also fractional): T = sqrt(df)
    tan(a) has density proportional to cos(a) ** (df - 1)."""
    total = math.sqrt(math.pi) / 2 * math.exp(math.lgamma(df / 2) - math.lgamma((df + 1) / 2))

    def mass(angle, steps=400):
        h = angle / steps
        return h / 3 * sum((1 if i in (0, steps) else 4 if i % 2 else 2) * max(0.0, math.cos(i * h)) ** (df - 1)
                           for i in range(steps + 1))
    low, high = 0.0, math.pi / 2
    for _ in range(40):
        middle = (low + high) / 2
        low, high = (middle, high) if mass(middle) < central * total else (low, middle)
    return math.sqrt(df) * math.tan(low)


def interval(ratios):
    """95% interval of the score: Student's t on the weighted mean of the log
    ratios, with Welch-Satterthwaite degrees of freedom. Needs two holds."""
    total = sum(PLAN["weights"][w] for w in ratios)
    centre, parts = 0.0, []
    for workload, values in ratios.items():
        share, logs = PLAN["weights"][workload] / total, [math.log(v) for v in values]
        centre += share * statistics.fmean(logs)
        parts.append((share * share * statistics.variance(logs) / len(logs), len(logs) - 1))
    variance = sum(v for v, _ in parts)
    half = 0.0
    if variance > 0:
        half = t_quantile(variance ** 2 / sum(v * v / n for v, n in parts)) * math.sqrt(variance)
    return math.exp(centre - half), math.exp(centre + half)


def spread(values, digits=0):
    if not values:
        return "-"
    return f"{cell(statistics.median(values), digits)} ({cell(min(values), digits)}-{cell(max(values), digits)})"


def ratio_spread(values):
    if not values:
        return "-"
    return f"{mean_ratio(values):.3f} ({min(values):.3f}-{max(values):.3f})"


def report(args):
    s = settings(args)
    rows = results(s)
    check_identity(rows)
    if args.survey:
        print(f"**{SURVEY}**.\n")
    print(f"CPU: {', '.join(sorted({r['cpu'] for r in rows}))}")
    print(f"server hosts: {', '.join(sorted({r['host'] for r in rows if not is_java(r['engine'])}))}")
    cores = sorted({f"{r['mapped']['core']['sha']} ({r['mapped']['core']['path']})" for r in rows if r.get("mapped")})
    print(f"libneura-core mapped by the measured hosts: {', '.join(cores) or 'not recorded'}")
    for r in rows:
        if r["kind"] == "sizing" and "error" in r:
            print(f"sizing attempt without a result: {summarise(r)[:300]}")
    older = sorted({r["plan"] for r in rows} - {PLAN_HASH})
    if older:
        print(f"rows recorded under other versions of the plan: {', '.join(older)}")
    machines = {r["identity"].get("machine"): r for r in rows}
    for name, r in machines.items():
        on = [w for w in WORKLOADS if any(x["workload"] == w and x["identity"].get("machine") == name for x in rows)]
        print(f"machine {name}: {r['cpu']}, kernel {r['identity'].get('kernel')}, microcode "
              f"{r['identity'].get('microcode')}: {', '.join(on)}")
    details, lines = io.StringIO(), []
    with contextlib.redirect_stdout(details):
        print("\n# Against Tomcat 11\n")
        lines += report_against(args, s, [r for r in rows if not is_java(r["engine"]) or r["engine"] == "java"], TOMCAT)
        print("\n# Against the fastest Java server of each workload. What cannot be measured against it is not "
              "replaced by the figure against Tomcat\n")
        if {r["engine"] for r in rows if is_java(r["engine"])} - {"java"}:
            found, best = against_fastest(rows)
            print("chosen by sizing: " + ", ".join(f"{w} {JAVA_SERVERS[best[w]][0]}" for w in WORKLOADS
                                                     if any(r["kind"] == "sizing" and is_java(r["engine"]) for r in rows
                                                            if r["workload"] == ("w1" if w == "w6" else w))) + "\n")
            lines += report_against(args, s, found, FASTEST)
        else:
            print("Not measured: Tomcat is the only Java server in these results.")
            lines += [(engine, FASTEST, "not measured", "-", "") for engine in ("neura-inproc", "neura-oneshot")]
    print("\n# Both aggregates. Which one counts for design section 14 is the owner's decision; neither is called the "
          "score here\n\n| Neura | against | result | weight with a ratio | without a ratio |\n|---|---|---|---|---|")
    for line in sorted(lines, key=lambda one: one[0]):
        print("| " + " | ".join(line) + " |")
    print("\nA factor over less than the full weight is renormalised and is not the target of design section 14.")
    print(details.getvalue(), end="")
    window_table([dict(r, engine=JAVA_SERVERS[r["engine"]][0]) if is_java(r["engine"]) else r for r in rows])
    failures_table(rows)
    dependency_table(rows)
    fixed_table(rows)
    java_table(rows)
    for r in rows:
        if r["kind"] == "confirm" and "window" in r:
            print(f"- confirmation {r['workload']} {r['engine']}: {r['window']['offered']:.0f}/s for "
                  f"{r['seconds']:.0f} s, p99 {r['window']['p99_ms']} ms: {'PASS' if r['passed'] else 'FAIL'}")


def fixed_table(rows):
    """W1 and W9 at rates that this machine can generate: every engine, and the control."""
    found = {}
    for r in rows:
        if r["kind"] == "fixed" and "fixed" in r and "invalid" not in r:
            for step, control in zip(r["fixed"], r["controls"]):
                found.setdefault((r["workload"], step["offered"], r["engine"], r["candidate"]), []).append((r, step, control))
    if found:
        print("\nInformation, no part of any score: p99 in ms at fixed rates (W9: of the first byte), closed loop and cost.\n\n"
              "| W | offered /s | service | windows | p99 median (min-max) | on time /s | control p99 (limit) | closed loop /s | "
              "service CPU ms/req, closed loop |\n|---|---|---|---|---|---|---|---|---|")
    for (workload, rate, engine, candidate), parts in sorted(found.items()):
        windows = [w for _, step, _ in parts for w in step["windows"]]
        closed = [r["closed"] for r, _, _ in parts if r.get("closed")]
        late = max((c["response_p99_ms"] or math.inf for _, _, c in parts), default=math.inf)
        name = JAVA_SERVERS[engine][0] if is_java(engine) else titled(engine)
        print(f"| {workload} | {rate} | {name} [{candidate}] | {len(windows)} | "
              f"{spread([p99_of(workload, w) for w in windows], 2)} | {spread([w['ok_per_second'] for w in windows])} | "
              f"{late:.2f} ({parts[0][2]['p99_limit_ms']}){'' if all(c['passed'] for _, _, c in parts) else ' NOT PASSED'} | "
              + ("the generator's limit | " if workload == "w9" else f"{spread([c['ok_per_second'] for c in closed])} | ")
              + f"{cell(median_of(closed, ['service_cpu_ms_per_request']), 4)} |")


def java_table(rows):
    """Every Java server as sized, also where this machine's generator cannot vouch for a ratio."""
    found = [(w, e, r) for w in WORKLOADS if w not in ("w5", "w6") for e in JAVA_SERVERS
             if (r := choose(rows, w, e)) and "invalid" not in r and rate_of(r)]
    if found:
        print("\nInformation, no part of any score: each Java server in its best sizing trial, one trial each. Whether the "
              "generator could follow such a rate is decided by the control, not here.\n\n"
              "| W | server | sustained /s | closed loop /s | p99 ms at the sustained rate |\n|---|---|---|---|---|")
    for workload, engine, r in found:
        print(f"| {workload} | {JAVA_SERVERS[engine][0]} [{r['candidate']}] | {rate_of(r):.0f} | "
              f"{r['closed']['ok_per_second']:.0f} | {cell(r['sustained'].get('p99_ms'), 2)} |")


def report_against(args, s, rows, reference):
    """Print the ratios, the aggregate and the claim against one choice of Java servers (engine
    "java" in rows); returns one line for each Neura engine: engine, reference, result, weight, rest."""
    summary = []
    engines = ["java", "neura-inproc", "neura-oneshot"]
    needed = lambda engine: 1 if args.survey else rounds_of(engine)
    print(f"plan {PLAN_HASH}. neura-inproc gives NO process isolation between requests; neura-oneshot is the default.\n")
    print("| W | engine | n | sizing | sustainable /s (min-max) | peak /s (min-max) | CPU ms/req | "
          "ratio sust. (min-max) | ratio peak | result |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    valid = {e: {} for e in engines[1:]}
    refused = {e: [] for e in engines[1:]}
    invalid, notes = [], []
    missing = {e: {w: why for w in WORKLOADS if (why := unmeasurable(rows, w, e))} for e in engines[1:]}
    ran = [e for e in engines[1:] if any(r["engine"] == e and r["kind"] == "run" for r in rows)] or engines[1:]
    for workload in WORKLOADS:
        java_bad = gate_failures(workload, rows, "java")
        gone = {e: missing[e][workload] for e in engines[1:] if workload in missing[e]}
        for why in sorted(set(gone.values())):  # neither service did anything wrong by being slow here
            sides = " and ".join(e for e in gone if gone[e] == why)
            notes.append(f"{workload} NOT MEASURABLE ON THIS MACHINE against {sides}, for both sides: {why}")
        if all(e in gone for e in ran):
            java_bad = [x for x in java_bad if not x.startswith("no passing rate")]
            if java_bad:
                notes.append(f"{workload} java also: {'; '.join(java_bad[:4])}")
            java_bad = []
        if java_bad:
            invalid.append(workload)
            notes.append(f"{workload} INVALID, our Java service or setup is at fault: {'; '.join(java_bad[:4])}")
        for engine in engines:
            if engine == "java":  # every hold's Java run, one per Neura engine and repetition
                pairs = [p for neura in engines[1:] for p in pairs_of(rows, workload, neura)]
                unique = {(row["rep"], row.get("hold")): row for p in pairs
                          for name, row in p.items() if name == "java"}
                found = list(unique.values())
            else:
                pairs = pairs_of(rows, workload, engine)
                found = [p[engine] for p in pairs if engine in p]
            bad = gate_failures(workload, rows, engine) if engine != "java" else java_bad
            if not found and not bad:
                if engine != "java" and workload not in missing[engine]:
                    refused[engine].append(f"{workload} not run")
                continue
            late = invalid_reasons(workload, rows, engines if engine == "java" else (engine,))
            usable = [p for p in pairs if not any("invalid" in row for row in p.values())]
            sustained, peak, level = pair_ratios(workload, usable, engine) if engine != "java" else ([], [], None)
            if workload in missing["neura-inproc" if engine == "java" else engine]:
                result = "NOT MEASURABLE ON THIS MACHINE"
                wrong = [x for x in bad if not x.startswith("no passing rate")]
                if wrong and engine != "java":
                    notes.append(f"{workload} {engine} also: {'; '.join(wrong[:4])}")
            elif engine == "java":
                result = "INVALID" if java_bad else "not measured" if late else "reference"
            elif workload in invalid:
                result = "INVALID (Java)"
                refused[engine].append(f"{workload} invalid on the Java side")
            elif bad:
                result = "ratio 0"
                refused[engine].append(f"{workload}: {'; '.join(bad[:3])}")
                notes.append(f"{workload} {engine} ratio 0: {'; '.join(bad[:4])}")
            elif late:
                result = "not measured (invalid holds)"
                refused[engine].append(f"{workload}: no valid hold")
                notes.append(f"{workload} {engine} no ratio, no valid hold: {'; '.join(late[:4])}")
            elif len(sustained) < needed(engine) or min(sustained) <= 0:
                result = f"incomplete ({len(sustained)} of {needed(engine)} paired repetitions)"
                refused[engine].append(f"{workload} {result}")
            else:
                valid[engine][workload] = sustained
                result = "valid" + (f", total PSS at {level:,} connections" if level else "")
            numbers = [r for r in found if "closed" in r]
            rates = ([value(workload, r, "sustained") for r in found if "invalid" not in r]
                     if workload != "w5" else [])
            memory = [(w5_total(r), r) for r in found if workload == "w5" and w5_total(r)]
            total = (f"total {statistics.median(x for x, _ in memory) / 1024:,.0f} MiB, increment "
                     f"{statistics.median(x - r['levels'][0]['pss_before_kib'] for x, r in memory) / 1024:,.0f} MiB"
                     if memory else None)
            candidate = found[-1]["candidate"] if found else "-"
            cpu_ms = median_of(numbers, ["closed", "service_cpu_ms_per_request"])
            ratio = ratio_spread(sustained) if result.startswith("valid") else "0" if result == "ratio 0" else "-"
            print(f"| {workload} | {engine} | {len(found)} | {candidate} | {total or ('gate passed ' + str(sum(rates)) + ' of ' + str(len(rates)) if workload == 'w6' else spread(rates))} | "
                  f"{spread([r['closed']['ok_per_second'] for r in numbers])} | {cell(cpu_ms, 4)} | {ratio} | "
                  f"{ratio_spread(peak)} | {result} |")
    print("\nRatios are Neura/Java. Scattering windows shift what the ladder finds, up or down, and not alike on both "
          f"sides. {PLAN['target']:.2f}x is claimed only if the lower end of the interval, less the allowance for that "
          f"(simulated from the measured windows, at least {PLAN['bias_allowance_floor']:.0%}), is above it. "
          "W6 is a gate: it adds its weight at a ratio of 1 if Neura passes, whatever Java did, and can never lift "
          "the score above parity. The Java services send a 35-byte Date header that "
          "Neura's do not.")
    if not any(r["engine"] == "neura-inproc" and str(r.get("candidate")).startswith("loops") for r in rows):
        print("Event loops were not sized: the host has no --in-process-executors.")
    repeated = [f"{w} {sum(len(invalid_holds(rows, w, rep)) for rep in {r['rep'] for r in rows})}"
                for w in WORKLOADS if any(invalid_holds(rows, w, r["rep"]) for r in rows)]
    print(f"Invalid holds (generator or not warm), repeated at most {PLAN['hold_retries']} times each: "
          f"{', '.join(repeated) or 'none'}.")
    w1_information(rows)
    print()
    notes += java_overload(rows)
    for note in notes:
        print("- " + note)
    for engine in engines[1:]:
        have = valid[engine]
        weight = sum(PLAN["weights"][w] for w in have)
        line = ""
        if have:
            g, low, high = score_interval(have)
            line = f"{g:.3f} ({min(map(len, have.values()))} round(s)" + (
                f", 95% interval {low:.3f}-{high:.3f})" if low is not None else ", no interval)")
            if (engine == "neura-inproc" and len(have) == len(WORKLOADS) and not args.survey
                    and more_rounds_needed(rows, engines)
                    and min(map(len, have.values())) < PLAN["max_repetitions"]):
                line += f"; INTERVAL WIDER than +/-{PLAN['interval_half_width']:.0%}: run again for more rounds"
        met = None
        if len(have) == len(WORKLOADS) and not missing[engine] and not args.survey:
            note = s["out"] / "explanations.json"  # {"w3/java": "why", ...}, written by hand
            met, lines = claim(rows, have, engine, json.loads(note.read_text()) if note.exists() else {})
        kind = "INCOMPLETE" if missing[engine] else "NOT QUALIFIED" if met is None else "claimed" if met else "not claimed"
        summary.append((titled(engine), reference, f"{kind}: {line or 'no factor'}", f"{weight:.2f} of 1.00",
                        ", ".join(w + (" (not measurable)" if w in missing[engine] else "") for w in WORKLOADS if w not in have) or "none"))
        if missing[engine]:
            print(f"{titled(engine)} against {reference}: North Star score INCOMPLETE, NOT QUALIFIED, nothing is claimed. Not measurable on "
                  "this machine: " + ", ".join(f"{w} (weight {PLAN['weights'][w]:.2f})" for w in missing[engine])
                  + f"; together {sum(PLAN['weights'][w] for w in missing[engine]):.2f} of the score.")
            if refused[engine]:
                print(f"{titled(engine)} against {reference}: also without a ratio: {' | '.join(refused[engine])}")
            if have:
                print(f"{titled(engine)} against {reference}: WITHOUT {', '.join(missing[engine])}: over the measurable workloads with a ratio ({', '.join(have)}), weights "
                      f"renormalised from {weight:.2f}, NOT the target of design section 14: {line}")
            continue
        if met is not None:
            print(f"{titled(engine)} against {reference}: North Star score {line}, target {PLAN['target']:.2f}: "
                  f"{'CLAIMED' if met else 'not claimed'}; closed-loop peaks are diagnostic only")
            print("\n".join(lines))
            continue
        print(f"{titled(engine)} against {reference}: NOT QUALIFIED. {' | '.join(refused[engine]) or 'no results'}")
        if have:
            print(f"{titled(engine)} against {reference}: over the {len(have)} valid workloads ({', '.join(have)}), weight {weight:.2f}, "
                  f"not a score: {line}")
    return summary


def titled(engine):
    """An engine's name on every line that carries a score or a claim."""
    return engine + (" (EXPERIMENTAL in-process mode, no process isolation between requests, not the default mode)"
                     if engine == "neura-inproc" else "")


def dependency_table(rows):
    """CPUs that the generator took from the database or the origins, which share its CPUs."""
    lines = []
    for r in rows:
        if r["workload"] in ("w2", "w3", "w7", "w10") and r["kind"] in ("run", "sizing") and "closed" in r:
            at = [("closed loop", [r["closed"]])] + ([("sustained", r["sustained"]["windows"])] if r["sustained"] else [])
            for name, windows in at:
                cores = [cell(median_of(windows, [key]), 2) for key in ("gen_cpu_cores", "dep_cpu_cores", "service_cpu_cores")]
                lines.append(f"| {r['workload']} | {r['engine']} [{r['candidate']}] | {r['kind']} {r['rep']} | {name} | "
                             + " | ".join(cores) + " |")
    if lines:
        print("\n| W | service | trial | load | generator CPUs | database or origins CPUs | service CPUs |\n"
              "|---|---|---|---|---|---|---|")
        print("\n".join(lines))


def w1_information(rows):
    """W1's cost and closed-loop throughput of the configuration that is compared
    (information, never part of a score): its runs, valid holds if there are any,
    or without runs the sizing trial that would have chosen it."""
    for engine in ("java", "neura-inproc", "neura-oneshot"):
        found = [r for r in rows if r["workload"] == "w1" and r["engine"] == engine and "closed" in r]
        runs = [r for r in found if r["kind"] == "run"]
        source = "runs"
        if runs:
            valid = [r for r in runs if "invalid" not in r]
            runs, source = (valid, "valid runs") if valid else (runs, "runs, all in invalid holds")
        else:
            sizing = [r for r in found if r["kind"] == "sizing"]
            runs = [max(sizing, key=lambda r: ("invalid" not in r, rate_of(r),
                                                r["closed"]["ok_per_second"]))] if sizing else []
            source = "the best sizing trial"
        if runs:
            closed = [r["closed"] for r in runs]
            cpu = median_of(closed, ["service_cpu_ms_per_request"])
            print(f"W1 information, outside the score: {engine} [{runs[-1]['candidate']}] closed loop "
                  f"{spread([w['ok_per_second'] for w in closed])} /s, service CPU {cell(cpu, 4)} ms per request "
                  f"({source})")


def confirm(args):
    """Design 14.7: hold the sustained rate for 15 minutes, on both sides.

    It takes over half an hour per workload, so it is not run by `run` and
    does not fit a scheduler that stops a hold at 10 minutes."""
    refuse_autogroup()
    s = settings(args)
    rows = results(s)
    check_identity(rows, identity(args, s), args.workloads.split(","))
    lock = args.lock.split() if args.lock else []
    for workload in args.workloads.split(","):
        if workload in ("w5", "w6"):
            sys.exit(f"{workload} has no sustained rate to confirm")
        for engine in args.engines.split(","):
            found = [r for r in find(rows, workload, engine, "run") if r.get("sustained")]
            if not found:
                print(f"{workload} {engine}: no sustained rate to confirm")
                continue
            rate = statistics.median(value(workload, r, "sustained") for r in found)
            check = control_rate(rows, workload)
            subprocess.run([*lock, sys.executable, str(Path(__file__).resolve()), "trial", "--out", args.out,
                            "--host", args.host, "--pg-host", args.pg_host, "--neura", args.neura,
                            "--java-home", args.java_home,
                            "--workload", workload, "--engine", engine, "--kind", "confirm",
                            "--candidates", found[-1]["candidate"], "--capacity", str(rate),
                            *(["--control-rate", str(check)] if check else [])], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("prepare", "run", "trial", "report", "confirm", "merge"))
    parser.add_argument("--out", required=True, help="build outputs and results (outside the repository)")
    parser.add_argument("--neura", default=str(ROOT / "build/neura"))
    parser.add_argument("--host", default=str(ROOT / "build/neura-server-host"))
    parser.add_argument("--java-home", default=os.environ.get("JAVA_HOME", "/usr/lib/jvm/default-java"),
                        help="the JDK of the release that the plan names")
    parser.add_argument("--pg-host", help="server host built with NEURA_ENABLE_POSTGRES (W2, W7)")
    parser.add_argument("--jars", help="prepare: directory with already fetched jars")
    parser.add_argument("--from", dest="source", action="append", default=[],
                        help="merge: another --out directory whose rows are copied (repeatable)")
    parser.add_argument("--lock", default="", help="run: command that gives a trial the machine")
    parser.add_argument("--workloads", default=",".join(WORKLOADS))
    parser.add_argument("--engines", default="java,neura-inproc,neura-oneshot")
    parser.add_argument("--reps", type=int, default=PLAN["repetitions"])
    parser.add_argument("--survey", action="store_true", help="one repetition, short sizing; not a score")
    parser.add_argument("--warmup-only", action="store_true",
                        help="run: every candidate's warm-up curve into OUT/warmup.jsonl, nothing else")
    parser.add_argument("--sizing-only", action="store_true", help="run: candidate sizing and no repetitions")
    parser.add_argument("--workload")
    parser.add_argument("--engine")
    parser.add_argument("--kind")
    parser.add_argument("--rep", type=int, default=0)
    parser.add_argument("--candidates")
    parser.add_argument("--capacity", type=float)
    parser.add_argument("--peak", type=float)
    parser.add_argument("--control-rate", type=float)
    args = parser.parse_args()
    args.pg_host = args.pg_host or args.host
    if args.survey:
        args.reps = 1
    dict(prepare=prepare, run=run_all, trial=trial, report=report, confirm=confirm, merge=merge)[args.command](args)


if __name__ == "__main__":
    main()

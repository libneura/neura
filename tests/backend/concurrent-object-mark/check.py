#!/usr/bin/env python3
"""Check opt-in shadow marking through real SDK-generated NVR and neura-run."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

SUMMARY = re.compile(rb"gc-object-shadow: epochs=(\d+) verified=(\d+) overlaps=(\d+)"
                     rb" before_images=(\d+) fallback=(\d+) task_overlaps=(\d+) suspended_roots=(\d+)")


ARRAY = re.compile(rb"array_writes=(\d+) array_cut_rows=(\d+) array_verified_overlap=(\d+)"
                   rb" array_cap_fallback=(\d+) array_active_fallback=(\d+)")


REGION = re.compile(rb"region_array_releases=(\d+) region_array_verified_retire=(\d+)")


CURRENT = re.compile(rb"current_cut_verified=(\d+) current_cut_rejected=(\d+) current_cut_installed=(\d+)")


ROOTED = re.compile(rb"rooted_cut_installed=(\d+) rooted_cut_declined=(\d+) rooted_cut_pressure=(\d+)")


EARLY = re.compile(rb"early_launched=(\d+) early_adopted=(\d+) early_revoked=(\d+) early_pending=(\d+)"
                   rb" early_scalar_exits=(\d+)")
DETACHED = re.compile(rb"detached_submitted=(\d+) detached_completed=(\d+)")
HEAP_WRITE = re.compile(rb"early_scalar_heap_writes=(\d+)")
REF_WRITE = re.compile(rb"early_ref_rewrites=(\d+) early_ref_checked=(\d+) early_ref_revalidated=(\d+)")
ROLLING = re.compile(rb"gc-rolling-final: cuts=(\d+) posted=(\d+) checked=(\d+) mismatch=(\d+)"
                     rb" busy=(\d+) pressure=(\d+) poisoned=(\d+) root_changes=(\d+) mask_changes=(\d+)"
                     rb" first=(\d+) last=(\d+)")
PREMARK = re.compile(rb"gc-rolling-early: armed=(\d+) examined=(\d+) matched=(\d+)"
                     rb" declined=(\d+) stale=(\d+) changed=(\d+) avoided=(\d+)")
LIST_APPEND = re.compile(rb"gc-rolling-list: fast=(\d+) slow=(\d+) old_cut=(\d+)"
                         rb" incoming_cut=(\d+) temporary_only=(\d+) after_cut=(\d+)")
PREFLIGHT = re.compile(rb"gc-rolling-preflight: checked=(\d+) prepared=(\d+) agreed=(\d+) declined=(\d+)")


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def machine_outcome(result):
    return (result.returncode, result.stdout,
            [line for line in result.stderr.splitlines() if not line.startswith((b"gc-object-shadow:",b"gc-rolling-final:",b"gc-rolling-early:",
                                    b"gc-rolling-preflight:",b"gc-rolling-list:"))])


def main(compiler, runner):
    here = Path(__file__).parent
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NEURA_TIER", "NEURA_EXPERIMENT_", "NEURA_VERIFY_"))}
    # These programs are small: collections within a few hundred cells give
    # the collector its epochs (RunLimits::soft_heap_window).
    env["NEURA_GC_WINDOW"] = "256"
    env["NEURA_GPU"] = "off"
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)

        def build(fixture):
            image = base / (fixture + ".nvr")
            options = ["--no-optimize"] if fixture in ("array-overwrite", "early-cut", "early-scalar-write", "early-ref-write", "early-ref-pair",
                                                         "early-ref-same-field", "rolling-final", "rolling-early", "rolling-list") else []
            subprocess.run([compiler, "build", *options, here / (fixture + ".nra"), "-o", image],
                           env=env, check=True, timeout=30)
            return image

        image = build("overwrite")

        def run(mode,image_path=image,cells="600",before=(),args=(),closure=False,early=False,detach=False,
                scalar_write=False,ref_write=False,ref_pair=False,ref_same=False,rolling=False,premark=False,
                preflight=False,reference_list=False):
            child_env = dict(env)
            if closure:
                child_env["NEURA_EXPERIMENT_GC_CLOSURE_CUT"] = "1"
            if early:
                child_env["NEURA_EXPERIMENT_GC_EARLY_CUT"] = "1"
            if detach:
                child_env["NEURA_EXPERIMENT_GC_EARLY_DETACH"] = "1"
            if scalar_write:
                child_env["NEURA_EXPERIMENT_GC_EARLY_SCALAR_WRITE"] = "1"
            if ref_write:
                child_env["NEURA_EXPERIMENT_GC_EARLY_REF_WRITE"] = "1"
            if ref_pair:
                child_env["NEURA_EXPERIMENT_GC_EARLY_REF_PAIR"] = "1"
            if ref_same:
                child_env["NEURA_EXPERIMENT_GC_EARLY_REF_SAME_FIELD"] = "1"
            if rolling:
                child_env["NEURA_EXPERIMENT_GC_ROLLING_FINAL"] = "1"
            if premark:
                child_env["NEURA_EXPERIMENT_GC_ROLLING_EARLY"] = "1"
            if reference_list:
                child_env["NEURA_EXPERIMENT_GC_ROLLING_REFERENCE_LIST"] = "1"
            if preflight:
                child_env["NEURA_EXPERIMENT_GC_ROLLING_PREFLIGHT"] = "1"
            return subprocess.run([runner, "--stats", "--tier=0", "--jit=off",
                "--max-heap-cells", str(cells), "--gc=" + mode, *before, image_path, "--", *args],
                env=child_env, capture_output=True, timeout=15)

        mode = "verify-concurrent-object-mark"
        base_result = run("serial")
        check(base_result.returncode == 0 and not SUMMARY.search(base_result.stderr), base_result.stderr)
        result = run(mode)
        check(machine_outcome(result) == machine_outcome(base_result), result.stderr)
        proof = SUMMARY.search(result.stderr)
        check(proof, result.stderr)
        epochs, verified, overlap, copies, fallback, children, suspended = map(int, proof.groups())
        check(epochs == verified + 1 and overlap > 0 and copies >= overlap and fallback == 1, proof.group())
        proof_current = CURRENT.search(result.stderr)
        check(proof_current and proof_current.groups() == (b"1", b"0", b"1"), result.stderr)

        # An oversized immutable startup collection exhausts the bounded
        # diagnostic representation before any epoch (normal execution still works).
        arguments = ["x"] * 17
        blocked = run(mode, args=arguments)
        check(machine_outcome(blocked) == machine_outcome(run("serial", args=arguments)), blocked.stderr)
        check(SUMMARY.search(blocked.stderr).groups() == (b"0", b"0", b"0", b"0", b"1", b"0", b"0") and
              CURRENT.search(blocked.stderr).groups() == (b"0", b"0", b"0"), blocked.stderr)

        low = run(mode, cells="1")
        check(low.returncode and machine_outcome(low) == machine_outcome(run("serial", cells="1")), low.stderr)
        tasks = build("tasks")
        task_options = ("--task-quantum", "7")
        task_base = run("serial", image_path=tasks, before=task_options)
        task_result = run(mode, image_path=tasks, before=task_options)
        check(task_base.returncode == 0 and machine_outcome(task_result) == machine_outcome(task_base), task_result.stderr)
        tasks_proof = SUMMARY.search(task_result.stderr)
        check(tasks_proof, task_result.stderr)
        te, tv, to, tc, tf, child, suspended = map(int, tasks_proof.groups())
        check(te == tv and to > 0 and tc >= to and tf == 0 and child > 0 and suspended > 0, tasks_proof.group())

        arrays = build("array-overwrite")
        array_base = run("serial", image_path=arrays)
        array_run = run(mode, image_path=arrays)
        check(array_base.returncode == 0 and machine_outcome(array_base) == machine_outcome(array_run),
              array_run.stderr)
        proof_array = ARRAY.search(array_run.stderr)
        check(proof_array and SUMMARY.search(array_run.stderr), array_run.stderr)
        writes, rows, verified, cap_fallback, active_fallback = map(int, proof_array.groups())
        check(writes == 1200 and rows >= verified > 0 and cap_fallback == active_fallback == 0, array_run.stderr)
        region = REGION.search(array_run.stderr)
        check(region and tuple(map(int, region.groups())) == (1, 1) and
              CURRENT.search(array_run.stderr).groups() == (b"1", b"0", b"1"), array_run.stderr)
        # One over-cap array allocated only after many ordinary stores. Its
        # exact active epoch is cancelled as a whole, not counted as a mark
        # result; canonical serial work continues with unchanged statistics.
        overflow = run(mode, image_path=arrays, args=("oversize",))
        check(machine_outcome(overflow) == machine_outcome(run("serial", image_path=arrays, args=("oversize",))),
              overflow.stderr)
        ow, orows, ov, oc, oa = map(int, ARRAY.search(overflow.stderr).groups())
        oe, finished, _, _, of, _, _ = map(int, SUMMARY.search(overflow.stderr).groups())
        check(0 < ow < writes and orows >= ov > 0 and oc == oa == of == 1 and oe == finished+1, overflow.stderr)

        for args, cells in ((("invalid", "index"), "600"), ((), "1")):
            ordinary_trap = run("serial", image_path=arrays, args=args, cells=cells)
            shadow_trap = run(mode, image_path=arrays, args=args, cells=cells)
            check(ordinary_trap.returncode and machine_outcome(ordinary_trap) == machine_outcome(shadow_trap),
                  shadow_trap.stderr)
            if args:
                trapped = ARRAY.search(shadow_trap.stderr)
                check(trapped and int(trapped[1]) == writes and int(trapped[3]) > 0, shadow_trap.stderr)

        check(ROOTED.search(result.stderr).groups() == (b"0", b"0", b"0") and
              ROOTED.search(array_run.stderr).groups() == (b"0", b"0", b"0"), "closure activated without nested opt-in")
        for subject in (image, arrays):
            baseline = run("serial", image_path=subject)
            serial_with_env = run("serial", image_path=subject, closure=True)
            check(machine_outcome(serial_with_env) == machine_outcome(baseline) and
                  not ROOTED.search(serial_with_env.stderr), serial_with_env.stderr)
            rooted = run(mode, image_path=subject, closure=True)
            adoption = ROOTED.search(rooted.stderr)
            check(machine_outcome(rooted) == machine_outcome(baseline) and adoption and
                  adoption.groups() == (b"1", b"0", b"0") and
                  CURRENT.search(rooted.stderr).groups() == (b"0", b"0", b"0"), rooted.stderr)
            print(adoption.group().decode())

        scope_declined = run(mode, image_path=tasks, before=task_options, closure=True)
        check(machine_outcome(scope_declined) == machine_outcome(task_base) and
              ROOTED.search(scope_declined.stderr).groups() == (b"0", b"1", b"0"), scope_declined.stderr)
        # Below the 256-cell initial soft threshold, but above this
        # compiled image's measured 30-cell startup floor. Require actual
        # guest execution and a live diagnostic epoch, not a setup trap.
        for pressure_cells, should_finish in (("48", True), ("40", False)):
            pressure = run(mode, image_path=arrays, cells=pressure_cells, closure=True)
            pressure_steps = re.search(rb"stats: steps ([1-9][0-9]*),", pressure.stderr)
            pressure_epoch = SUMMARY.search(pressure.stderr)
            pressure_cut = ROOTED.search(pressure.stderr)
            check((pressure.returncode == 0) == should_finish and
                  (should_finish or b"heap limit exceeded" in pressure.stderr) and
                  machine_outcome(pressure) == machine_outcome(run("serial", image_path=arrays, cells=pressure_cells)) and
                  pressure_steps and pressure_epoch and int(pressure_epoch[1]) > 0 and
                  pressure_cut and pressure_cut.groups() == (b"0", b"1", b"1"), pressure.stderr)
        low_rooted = run(mode, image_path=arrays, cells="1", closure=True)
        check(low_rooted.returncode and machine_outcome(low_rooted) ==
              machine_outcome(run("serial",image_path=arrays,cells="1")) and
              ROOTED.search(low_rooted.stderr)[1] == b"0", low_rooted.stderr)

        overlap_subject = build("early-cut")
        for args in ((), ("mutate",)):
            baseline = run("serial", image_path=overlap_subject, args=args)
            overlapped = run(mode, image_path=overlap_subject, args=args, closure=True, early=True)
            evidence = EARLY.search(overlapped.stderr)
            check(baseline.returncode == 0 and machine_outcome(overlapped) == machine_outcome(baseline) and
                  evidence and int(evidence[5]) >= 16, overlapped.stderr)
            expected = (b"1", b"0", b"1", b"0") if args else (b"1", b"1", b"0", b"0")
            check(evidence.groups()[:4] == expected and ROOTED.search(overlapped.stderr)[1] == b"0",
                  overlapped.stderr)
            print(evidence.group().decode())

        scalar_subject = build("early-scalar-write")
        for args, enabled, expected in (
            ((), True, (1,1,0,0,1)),
            (("reference",), True, (1,0,1,0,1)),
            (("twice","again"), True, (1,0,1,0,1)),
            ((), False, (1,0,1,0,0)),
        ):
            baseline = run("serial",image_path=scalar_subject,args=args)
            trial = run(mode,image_path=scalar_subject,args=args,closure=True,early=True,scalar_write=enabled)
            early_witness, heap_write = EARLY.search(trial.stderr), HEAP_WRITE.search(trial.stderr)
            check(baseline.returncode == 0 and machine_outcome(trial) == machine_outcome(baseline) and
                  early_witness and heap_write and int(early_witness[5]) >= 16 and
                  (*map(int,early_witness.groups()[:4]),int(heap_write[1])) == expected and
                  DETACHED.search(trial.stderr).groups() == (b"0",b"0"), trial.stderr)
            print(early_witness.group().decode(),heap_write.group().decode())
        unsupported_combo = run(mode,image_path=scalar_subject,closure=True,early=True,detach=True,scalar_write=True)
        check(unsupported_combo.returncode and b"excludes detached release" in unsupported_combo.stderr and
              not SUMMARY.search(unsupported_combo.stderr),unsupported_combo.stderr)

        ref_subject = build("early-ref-write")
        for args, enabled, expected in (
            ((), True, (1,1,0,0,1,1,1)),
            (("x",), True, (1,0,1,0,1,1,0)),
            (("x","y"), True, (1,0,1,0,0,0,0)),
            ((), False, (1,0,1,0,0,0,0)),
        ):
            baseline = run("serial",image_path=ref_subject,args=args)
            trial = run(mode,image_path=ref_subject,args=args,closure=True,early=True,ref_write=enabled)
            early_witness, edge = EARLY.search(trial.stderr), REF_WRITE.search(trial.stderr)
            check(baseline.returncode == 0 and machine_outcome(trial) == machine_outcome(baseline) and
                  early_witness and edge and int(early_witness[5]) >= 16 and
                  (*map(int,early_witness.groups()[:4]),*map(int,edge.groups())) == expected and
                  DETACHED.search(trial.stderr).groups() == (b"0",b"0"), trial.stderr)
            print(early_witness.group().decode(),edge.group().decode())
        for combined in ({"detach":True},{"scalar_write":True}):
            refused = run(mode,image_path=ref_subject,closure=True,early=True,ref_write=True,**combined)
            check(refused.returncode and b"early reference write verification excludes" in refused.stderr and
                  not SUMMARY.search(refused.stderr),refused.stderr)

        pair_subject = build("early-ref-pair")
        for args, enabled, expected in (
            ((), True, (1,1,0,0,2,1,1)),
            (("x",), True, (1,0,1,0,2,1,0)),
            (("x","y"), True, (1,0,1,0,1,0,0)),
            (("x","y","z"), True, (1,0,1,0,2,0,0)),
            ((), False, (1,0,1,0,0,0,0)),
        ):
            baseline = run("serial",image_path=pair_subject,args=args)
            trial = run(mode,image_path=pair_subject,args=args,closure=True,early=True,ref_pair=enabled)
            early_witness, edge = EARLY.search(trial.stderr), REF_WRITE.search(trial.stderr)
            check(baseline.returncode == 0 and machine_outcome(trial) == machine_outcome(baseline) and
                  early_witness and edge and int(early_witness[5]) >= 16 and
                  (*map(int,early_witness.groups()[:4]),*map(int,edge.groups())) == expected and
                  DETACHED.search(trial.stderr).groups() == (b"0",b"0"), trial.stderr)
            print(early_witness.group().decode(),edge.group().decode())
        for combined in ({"ref_write":True},{"detach":True},{"scalar_write":True}):
            refused = run(mode,image_path=pair_subject,closure=True,early=True,ref_pair=True,**combined)
            check(refused.returncode and b"requires its exclusive private trial" in refused.stderr and
                  not SUMMARY.search(refused.stderr),refused.stderr)

        same_subject = build("early-ref-same-field")
        for args, enabled, expected in (
            ((), True, (1,1,0,0,2,1,1)),
            (("x",), True, (1,0,1,0,2,1,0)),
            (("x","y"), True, (1,0,1,0,1,0,0)),
            (("x","y","z"), True, (1,0,1,0,2,0,0)),
            (("x","y","z","w"), True, (1,0,1,0,1,0,0)),
            ((), False, (1,0,1,0,0,0,0)),
        ):
            baseline = run("serial",image_path=same_subject,args=args)
            trial = run(mode,image_path=same_subject,args=args,closure=True,early=True,ref_same=enabled)
            early_witness, edge = EARLY.search(trial.stderr), REF_WRITE.search(trial.stderr)
            check(baseline.returncode == 0 and machine_outcome(trial) == machine_outcome(baseline) and
                  early_witness and edge and int(early_witness[5]) >= 16 and
                  (*map(int,early_witness.groups()[:4]),*map(int,edge.groups())) == expected and
                  DETACHED.search(trial.stderr).groups() == (b"0",b"0"), trial.stderr)
            print(early_witness.group().decode(),edge.group().decode())
        for combined in ({"ref_write":True},{"ref_pair":True},{"detach":True},{"scalar_write":True}):
            refused = run(mode,image_path=same_subject,closure=True,early=True,ref_same=True,**combined)
            check(refused.returncode and b"early same-field reference verification requires" in refused.stderr and
                  not SUMMARY.search(refused.stderr),refused.stderr)

        rolling_subject = build("rolling-final")
        baseline = run("serial",image_path=rolling_subject)
        still_serial = run("serial",image_path=rolling_subject,rolling=True)
        trial = run(mode,image_path=rolling_subject,rolling=True)
        witness = ROLLING.search(trial.stderr)
        check(baseline.returncode == 0 and machine_outcome(baseline) == machine_outcome(trial) ==
              machine_outcome(still_serial) and witness and not ROLLING.search(still_serial.stderr) and
              not SUMMARY.search(trial.stderr),trial.stderr)
        cuts,posted,checked,mismatch,_,_,poisoned,root_changes,mask_changes,first,last = map(int,witness.groups())
        check(cuts >= posted == checked >= 3 and mismatch == poisoned == 0 and root_changes > 0 and
              mask_changes > 0 and 0 < first < last <= cuts,witness.group())
        print(witness.group().decode())
        for subject, options, error in (
            (rolling_subject,{"closure":True},b"excludes closure trials"),
            (tasks,{},b"requires a non-task image"),
            (arrays,{},b"unsupported state operation"),
        ):
            refused=run(mode,image_path=subject,rolling=True,**options)
            check(refused.returncode and error in refused.stderr and not ROLLING.search(refused.stderr),refused.stderr)

        list_subject = build("rolling-list")
        serial_list = run("serial",image_path=list_subject,rolling=True,reference_list=True)
        check(serial_list.returncode == 0 and not LIST_APPEND.search(serial_list.stderr),serial_list.stderr)
        list_trial = run(mode,image_path=list_subject,rolling=True,reference_list=True)
        list_proof = LIST_APPEND.search(list_trial.stderr)
        list_oracle = ROLLING.search(list_trial.stderr)
        check(machine_outcome(list_trial)==machine_outcome(serial_list) and list_proof and
              list_oracle and int(list_oracle[3])>0 and list_oracle[4]==list_oracle[7]==b"0",
              list_trial.stderr)
        fast,slow,old,incoming,temporary_only,after = map(int,list_proof.groups())
        check(fast>0 and slow>=old>=incoming>0 and 0<=temporary_only<=incoming and after>0,
              list_proof.group())
        print(list_proof.group().decode())
        # With the soft watermark pinned to the hard limit, the same
        # append still collects and commits, but must never issue an
        # eligible old/incoming/new shadow receipt or mark comparison.
        pressure_base=run("serial",image_path=list_subject,cells="256")
        pressure=run(mode,image_path=list_subject,cells="256",rolling=True,reference_list=True)
        pressure_list=LIST_APPEND.search(pressure.stderr)
        pressure_oracle=ROLLING.search(pressure.stderr)
        check(pressure_base.returncode==0 and machine_outcome(pressure)==machine_outcome(pressure_base) and
              pressure_list and pressure_list.groups()==(b"1",b"1",b"0",b"0",b"0",b"0") and
              pressure_oracle and pressure_oracle[2]==pressure_oracle[3]==pressure_oracle[4]==b"0" and
              int(pressure_oracle[6])>0,pressure.stderr)
        print(pressure_list.group().decode(), pressure_oracle.group().decode())
        refused=run(mode,image_path=list_subject,cells="1",rolling=True,reference_list=True)
        failed=LIST_APPEND.search(refused.stderr)
        check(refused.returncode and machine_outcome(refused)==machine_outcome(run("serial",image_path=list_subject,cells="1")) and
              failed and failed.groups()==(b"0",)*6,refused.stderr)
        for subject, extra in ((list_subject,{"premark":True}),(build("unsupported"),{})):
            denied=run(mode,image_path=subject,rolling=True,reference_list=True,**extra)
            check(denied.returncode and b"rolling reference list shadow excludes early" in denied.stderr
                  if extra else denied.returncode and b"unsupported state operation" in denied.stderr,denied.stderr)

        early_subject = build("rolling-early")
        baseline = run("serial",image_path=early_subject)
        trial = run(mode,image_path=early_subject,rolling=True,premark=True)
        off = run("serial",image_path=early_subject,rolling=True,premark=True)
        counts = PREMARK.search(trial.stderr)
        rolling_tail = ROLLING.search(trial.stderr)
        check(baseline.returncode == 0 and machine_outcome(trial) == machine_outcome(baseline) ==
              machine_outcome(off) and counts and rolling_tail and not PREMARK.search(off.stderr),trial.stderr)
        armed,examined,matched,_,_,changed,avoided = map(int,counts.groups())
        check(armed >= examined >= matched > 0 and changed > 0 and avoided > 0 and
              rolling_tail[4] == b"0" and rolling_tail[7] == b"0",trial.stderr)
        print(counts.group().decode())

        preflight = run(mode,image_path=early_subject,rolling=True,premark=True,preflight=True)
        preflight_off = run("serial",image_path=early_subject,rolling=True,premark=True,preflight=True)
        receipt,serial_tail = PREFLIGHT.search(preflight.stderr),ROLLING.search(preflight.stderr)
        check(receipt and serial_tail and machine_outcome(preflight) == machine_outcome(baseline) ==
              machine_outcome(preflight_off) and not PREFLIGHT.search(preflight_off.stderr) and
              not PREFLIGHT.search(trial.stderr),preflight.stderr)
        visited,prepared,agreed,refused = map(int,receipt.groups())
        check(visited==prepared+refused and prepared==agreed>0 and serial_tail[4]==b"0",preflight.stderr)
        print(receipt.group().decode())

        # Exact immutable text is generated in temporary SDK fixture source,
        # not sent in argv or stored as a large file in the repository.
        def build_detached(name, retained=0, copies=12):
            src = base / (name + ".nra")
            target = base / (name + ".nvr")
            text = (here / "early-detached.nra.in").read_text()
            text = text.replace("@SEED@", "a" * (96 * 1024))
            text = text.replace("@DEAD_CHAIN@", " + ".join(["seed"] * copies))
            text = text.replace("@PADDING@", "\n".join(
                f"    last retained{i}: Node = new Node({i});" for i in range(retained)))
            text = text.replace("@USE_PADDING@", "".join(
                f" && retained{i}.id == {i}" for i in range(retained)))
            src.write_text(text)
            subprocess.run([compiler, "build", "--no-optimize", src, "-o", target],
                           env=env, check=True, timeout=30)
            return target

        text = build_detached("early-detached")
        pending_text = build_detached("early-detached-pending", retained=66)
        for fixture, cap, args, expected in (
            (text, "4194304", (), (1,1,0,0)),
            (text, "4194304", ("mutate",), (1,0,1,0)),
            (text, "1835008", (), (1,0,1,0)),
            (pending_text, "4194304", (), (1,0,1,1)),
        ):
            normal = run("serial", image_path=fixture, cells=cap, args=args)
            trial = run(mode, image_path=fixture, cells=cap, args=args,
                        closure=True, early=True, detach=True)
            witness, disposal = EARLY.search(trial.stderr), DETACHED.search(trial.stderr)
            check(normal.returncode == 0 and machine_outcome(normal) == machine_outcome(trial) and witness and
                  tuple(map(int, witness.groups()[:4])) == expected and int(witness[5]) >= 16 and disposal,
                  trial.stderr)
            submitted, completed = map(int, disposal.groups())
            check(completed == submitted and
                  ((12 * 96 * 1024 <= completed <= 2 * 1024 * 1024) if expected[1] else completed == 0),
                  trial.stderr)
            print(witness.group().decode(), disposal.group().decode())

        # Never combine the older verifier or the serial CLI with a new
        # release policy by setting only the environment variable.
        old = run(mode, image_path=text, cells="4194304", closure=True, early=True)
        check(old.returncode != 0 and b"unsupported state operation" in old.stderr and
              not DETACHED.search(old.stderr), old.stderr)
        no_closure = run(mode, image_path=text, cells="4194304", early=True, detach=True)
        check(no_closure.returncode != 0 and b"unsupported state operation" in no_closure.stderr and
              not DETACHED.search(no_closure.stderr), no_closure.stderr)
        still_serial = run("serial", image_path=text, cells="4194304", closure=True, early=True, detach=True)
        check(machine_outcome(still_serial) == machine_outcome(run("serial", image_path=text, cells="4194304")) and
              not DETACHED.search(still_serial.stderr), still_serial.stderr)
        wider = build_detached("early-detached-wide", copies=17)
        unsupported_text = run(mode,image_path=wider,cells="4194304",closure=True,early=True,detach=True)
        check(unsupported_text.returncode != 0 and b"unsupported state operation" in unsupported_text.stderr and
              not DETACHED.search(unsupported_text.stderr), unsupported_text.stderr)

        for name, diagnostic in (
            ("unsupported", b"unsupported state operation"), ("channels", b"unsupported scheduler operation"),
            ("alias", b"unsupported state operation"), ("soft", b"unsupported state operation"),
        ):
            subject = build(name)
            check(run("serial", image_path=subject).returncode == 0, name)
            refuses = run(mode, image_path=subject)
            check(refuses.returncode and diagnostic in refuses.stderr and not SUMMARY.search(refuses.stderr), refuses.stderr)

        trace = str(base / "serial.trace")
        check(run("serial", before=("--record", trace)).returncode == 0, "could not record control")
        # Both record and replay use the serial collector, even when selected
        # after another mode that normally excludes tracing.
        recorded = base / "concurrent.trace"
        for action, target in (("--record", recorded), ("--replay", trace)):
            control = run(mode, before=("--gc=concurrent", "--tier-stats", action, target))
            check(control.returncode == 0 and b"tier: concurrent GC:" not in control.stderr
                  and not SUMMARY.search(control.stderr), control.stderr)
        check(recorded.read_bytes() == Path(trace).read_bytes(), "GC selection changed the recorded trace")
        for options, message in (
            (("--tier=2",), b"requires an isolated tier-0"),
            (("--jit=auto",), b"requires an isolated tier-0"),
            (("--runtime=auto",), b"one direct run"),
            (("--trace-events", str(base / "must-not-exist.json")), b"excludes task event tracing"),
            (("--record", str(base / "must-not-exist.trace")), b"not available while recording"),
            (("--replay", trace), b"not available while replaying"),
        ):
            refused = run(mode, before=options)
            check(refused.returncode and message in refused.stderr and not SUMMARY.search(refused.stderr), refused.stderr)
        check(not any((base / ("must-not-exist." + suffix)).exists() for suffix in ("trace", "json")),
              "unsupported mode wrote a trace")
        print(proof.group().decode())
        print(proof_current.group().decode())
        print(tasks_proof.group().decode())
        print(proof_array.group().decode())
        print(region.group().decode())
        print(ARRAY.search(overflow.stderr).group().decode())


if __name__ == "__main__":
    main(*sys.argv[1:])

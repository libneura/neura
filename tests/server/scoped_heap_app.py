"""Build the one-heap SDK fixture with privately installed scope bindings."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

import dynamic_scoped_app
import private_credited_isolated
import private_staged_runner


def lookup_preflight(args, root, bin_dir, library):
    fixtures = args.fixtures.resolve()
    modules = library / "std" / "service"
    modules.mkdir(parents=True, exist_ok=True)
    legacy = modules / "scoped-duplex.nra"
    preview = modules / "scoped-lookup.nra"
    assert not legacy.exists() and not preview.exists(), "preflight must not shadow a shipped module"
    shutil.copy2(fixtures / "scoped-duplex-abi-v3.nra", legacy)
    v4_binding = (fixtures / "scoped-lookup-abi-v4.nra").read_text()
    v4_app = (fixtures / "scoped-lookup-app-v4.nra").read_text()

    def build(source, name):
        image = root / f"{name}.nvr"
        subprocess.run([bin_dir / "neura", "build", source, "-o", image], check=True, timeout=25)
        return image

    def changed(source, old, new):
        assert source.count(old) == 1, old
        return source.replace(old, new, 1)

    v3 = build(fixtures / "scoped-duplex-app-v3.nra", "lookup-v3")
    preview.write_text(v4_binding)
    good = build(fixtures / "scoped-lookup-app-v4.nra", "lookup-v4")
    key_app = root / "lookup-key32.nra"
    key_app.write_text(changed(v4_app, "7 as uint64", "7 as uint32"))
    preview.write_text(changed(v4_binding, "key: uint64", "key: uint32"))
    key32 = build(key_app, "lookup-key32")
    preview.write_text(changed(v4_binding, "Ok(int64)", "Ok(uint64)"))
    unsigned_value = build(fixtures / "scoped-lookup-app-v4.nra", "lookup-unsigned-value")
    preview.write_text(changed(v4_binding, "scoped.lookup.read_i64\"", "scoped.lookup.read_i64_alt\""))
    wrong_name = build(fixtures / "scoped-lookup-app-v4.nra", "lookup-wrong-name")
    subprocess.run([args.fixture, "--compiled-v4", good, v3, key32, unsigned_value, wrong_name],
                   check=True, timeout=10)
    subprocess.run([args.fixture, "--compiled-vm-receipts", good], check=True, timeout=10)
    if args.private_lookup_wire_bridge:
        subprocess.run([args.fixture, "--compiled-lookup-bridge", good], check=True, timeout=10)
    if args.private_lookup_reviewed_http_wall:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-wall", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_renewal:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-renewal", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_host_governance:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-host-governance", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_supervised_debt:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-supervised-debt", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_capacity:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-capacity", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_controlled_permit:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-controlled-permit", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_ingress_abort:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-ingress-abort", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http_assigned_loss:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http-assigned-loss", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_http:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-http", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_host_relay:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-host-relay", good], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_reviewed_prepared:
        result = subprocess.run([args.fixture, "--compiled-lookup-reviewed-prepared", good, v3], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_v4_escrow:
        subprocess.run([args.fixture, "--compiled-lookup-v4-escrow", good], check=True, timeout=15)
    if args.private_lookup_controlled_permit:
        subprocess.run([args.fixture, "--compiled-lookup-controlled-permit", good], check=True, timeout=15)
    if args.private_lookup_reviewed_worker:
        subprocess.run([args.fixture, "--compiled-lookup-reviewed-worker", good], check=True, timeout=15)
    if args.private_lookup_owned_overlap:
        subprocess.run([args.fixture, "--compiled-lookup-owned-overlap", good], check=True, timeout=15)
    if args.private_lookup_http_reset:
        result = subprocess.run([args.fixture, "--compiled-lookup-http-reset", good], timeout=15)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_http_owners:
        result = subprocess.run([args.fixture, "--compiled-lookup-http-owners", good], timeout=15)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_owner_exchange:
        result = subprocess.run([args.fixture, "--compiled-lookup-owner-exchange", good], timeout=15)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_outer_cancel:
        result = subprocess.run([args.fixture, "--compiled-lookup-outer-cancel", good], timeout=15)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_outer_overlap:
        result = subprocess.run([args.fixture, "--compiled-lookup-outer-overlap", good], timeout=15)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()
    if args.private_lookup_prepared:
        result = subprocess.run([args.fixture, "--compiled-lookup-prepared", good, v3, wrong_name], timeout=20)
        if result.returncode == 77:
            raise SystemExit(77)
        result.check_returncode()


def main():
    parser = argparse.ArgumentParser()
    for argument in ("neura", "neurac", "stdlib", "fixtures", "fixture", "work"):
        parser.add_argument(f"--{argument}", type=Path, required=True)
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument("--dynamic", action="store_true")
    profiles.add_argument("--prepared-host", type=Path,
                          help="installed host that must reject the scoped fixture profile")
    profiles.add_argument("--prepared-replay", action="store_true")
    profiles.add_argument("--reviewed-embedding", action="store_true")
    profiles.add_argument("--scoped-stream-v2", action="store_true")
    profiles.add_argument("--confined-stream-v2", action="store_true")
    profiles.add_argument("--scoped-duplex-v3", action="store_true")
    profiles.add_argument("--private-staged-runner", action="store_true")
    profiles.add_argument("--private-staged-canary", action="store_true")
    profiles.add_argument("--private-staged-retained-usage", action="store_true")
    profiles.add_argument("--private-lookup-preflight", action="store_true")
    profiles.add_argument("--private-lookup-wire-bridge", action="store_true")
    profiles.add_argument("--private-lookup-prepared", action="store_true")
    profiles.add_argument("--private-lookup-outer-overlap", action="store_true")
    profiles.add_argument("--private-lookup-http-reset", action="store_true")
    profiles.add_argument("--private-lookup-http-owners", action="store_true")
    profiles.add_argument("--private-lookup-owner-exchange", action="store_true")
    profiles.add_argument("--private-lookup-outer-cancel", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-host-relay", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-assigned-loss", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-ingress-abort", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-controlled-permit", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-capacity", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-supervised-debt", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-host-governance", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-renewal", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-http-wall", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-prepared", action="store_true")
    profiles.add_argument("--private-lookup-reviewed-worker", action="store_true")
    profiles.add_argument("--private-lookup-controlled-permit", action="store_true")
    profiles.add_argument("--private-lookup-v4-escrow", action="store_true")
    profiles.add_argument("--private-lookup-owned-overlap", action="store_true")
    parser.add_argument("--credited-runner", type=Path,
                        help="also qualify the distinct cold SDK App under the shared operator envelope")
    args = parser.parse_args()
    if args.credited_runner and not args.private_staged_retained_usage:
        parser.error("--credited-runner requires the private retained-usage qualification")

    duplex = (args.scoped_duplex_v3 or args.private_staged_runner or args.private_staged_canary or
              args.private_staged_retained_usage)
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as temporary:
        root = Path(temporary).resolve()
        bin_dir = root / "bin"
        bin_dir.mkdir()
        shutil.copy2(args.neura, bin_dir / "neura")
        shutil.copy2(args.neurac, bin_dir / "neurac")
        shared_libs = args.neura.resolve().parent / "lib"
        if shared_libs.is_dir():
            (bin_dir / "lib").symlink_to(shared_libs, target_is_directory=True)
        library = root / "stdlib"
        shutil.copytree(args.stdlib, library)
        if (args.private_lookup_preflight or args.private_lookup_wire_bridge or args.private_lookup_prepared or
                args.private_lookup_owned_overlap or args.private_lookup_outer_overlap or
                args.private_lookup_outer_cancel or args.private_lookup_owner_exchange or
                args.private_lookup_http_owners or args.private_lookup_http_reset or
                args.private_lookup_reviewed_worker or args.private_lookup_reviewed_prepared or
                args.private_lookup_controlled_permit or args.private_lookup_v4_escrow or
                args.private_lookup_reviewed_host_relay or args.private_lookup_reviewed_http or
                args.private_lookup_reviewed_http_assigned_loss or args.private_lookup_reviewed_http_ingress_abort or
                args.private_lookup_reviewed_http_controlled_permit or args.private_lookup_reviewed_http_capacity or
                args.private_lookup_reviewed_http_supervised_debt or args.private_lookup_reviewed_http_renewal or
                args.private_lookup_reviewed_http_wall or
                args.private_lookup_reviewed_http_host_governance):
            lookup_preflight(args, root, bin_dir, library)
            return
        stream_v2 = args.scoped_stream_v2 or args.confined_stream_v2
        overlay = "scoped-duplex" if duplex else "scoped-stream" if stream_v2 else "scoped-app"
        preview = library / "std" / "service" / f"{overlay}.nra"
        preview.parent.mkdir(parents=True, exist_ok=True)
        assert not preview.exists(), "test binding must not shadow a shipped SDK module"
        binding_source = ("scoped-duplex-abi-v3.nra" if duplex else
                          "scoped-stream-abi-v2.nra" if stream_v2 else "scoped-heap-app-binding.nra")
        shutil.copy2(args.fixtures / binding_source, preview)
        image = root / "app.nvr"
        if args.private_staged_retained_usage:
            source = "scoped-retained-usage-app.nra"
        elif duplex:
            source = "scoped-duplex-app-v3.nra"
        elif stream_v2:
            source = "scoped-stream-app-v2.nra"
        elif args.reviewed_embedding:
            source = "reviewed-scoped-app.nra"
        elif args.dynamic or args.prepared_host or args.prepared_replay:
            source = "dynamic-scoped-app.nra"
        else:
            source = "scoped-heap-app.nra"
        subprocess.run([bin_dir / "neura", "build", args.fixtures / source, "-o", image],
                       check=True, timeout=30)
        if duplex:
            prior = root / "v2.nvr"
            shutil.copy2(args.fixtures / "scoped-stream-abi-v2.nra", preview.with_name("scoped-stream.nra"))
            subprocess.run([bin_dir / "neura", "build", args.fixtures / "scoped-stream-app-v2.nra", "-o", prior],
                           check=True, timeout=20)
            foreign = root / "forbidden.nvr"
            preview.write_text(preview.read_text().replace("neura.service.scoped.duplex.permit", "neura.app.config", 1))
            subprocess.run([bin_dir / "neura", "build", args.fixtures / source, "-o", foreign], check=True, timeout=20)
            if args.private_staged_retained_usage:
                private_staged_runner.verify_retained_usage(args.fixture, image, prior, foreign)
                if args.credited_runner:
                    cold, denied = root / "cold-receipt.nvr", root / "cold-provider-denied.nvr"
                    for compiled, name in [(cold, "credited-receipt-app.nra"), (denied, "prepared-config-boundary.nra")]:
                        subprocess.run([bin_dir / "neura", "build", args.fixtures / name, "-o", compiled],
                                       check=True, timeout=30)
                    cold_pin = private_staged_runner.approval(cold)
                    hot_pin = private_staged_runner.approval(image)
                    cold_record = private_credited_isolated.approval(cold_pin)
                    hot_record = private_staged_runner.retained_manifest(image)
                    # Even with the matching digest of the other artifact,
                    # the correct role's typed child verification still
                    # happens before binding. A crossed envelope is denied
                    # earlier, by the operator policy (not just its digest).
                    private_staged_runner.refuses(args.fixture, cold,
                        private_staged_runner.retained_manifest(cold), "authenticate")
                    private_staged_runner.refuses(args.fixture, cold, cold_record,
                                                  "unsupported trusted retained App manifest")
                    for record, diagnostic in [(private_credited_isolated.approval(hot_pin), ""),
                                               (hot_record, "unsupported trusted credited App manifest")]:
                        refused = subprocess.run([args.credited_runner, "--trusted-credited-isolated", record, image],
                                                 capture_output=True, text=True, timeout=5)
                        assert refused.returncode == 1 and not refused.stdout and (
                            not diagnostic or diagnostic in refused.stderr), refused
                    private_credited_isolated.use_runner(args.credited_runner, cold_pin, cold, "receipt", denied)
                    print("exact operator lifecycle matrix: cold and retained App media cannot exchange authority")
                return
            if args.private_staged_canary:
                private_staged_runner.verify_canary(args.fixture, image, prior, foreign)
                return
            if args.private_staged_runner:
                private_staged_runner.verify(args.fixture, image, prior, foreign)
                return
            result = subprocess.run([args.fixture, "--verify-scoped-duplex", image, prior, foreign], timeout=30)
            if result.returncode == 77:
                raise SystemExit(77)
            result.check_returncode()
        elif args.confined_stream_v2:
            buffered = root / "buffered.nvr"
            shutil.copy2(args.fixtures / "scoped-heap-app-binding.nra", preview.with_name("scoped-app.nra"))
            subprocess.run([bin_dir / "neura", "build", args.fixtures / "reviewed-scoped-app.nra", "-o", buffered],
                           check=True, timeout=20)
            foreign = root / "forbidden.nvr"
            preview.write_text(preview.read_text().replace("neura.service.scoped.stream.permit", "neura.app.config", 1))
            subprocess.run([bin_dir / "neura", "build", args.fixtures / source, "-o", foreign], check=True, timeout=20)
            result = subprocess.run([args.fixture, image, buffered, foreign], timeout=25)
            if result.returncode == 77:
                raise SystemExit(77)
            result.check_returncode()
        elif args.dynamic:
            dynamic_scoped_app.run(args.fixture, image)
        elif args.prepared_replay or args.reviewed_embedding:
            result = subprocess.run([args.fixture, image], timeout=45)
            if result.returncode == 77:
                raise SystemExit(77)
            result.check_returncode()
        elif args.prepared_host:
            serial = root / "serial.nvr"
            subprocess.run([bin_dir / "neura", "build", args.fixtures / "mux-bodyless-app.nra", "-o", serial],
                           check=True, timeout=20)

            def build_reviewed(source_file, name):
                compiled = root / (name + ".nvr")
                subprocess.run([bin_dir / "neura", "build", source_file, "-o", compiled],
                               check=True, timeout=20)
                return compiled

            reviewed_source = args.fixtures / "reviewed-scoped-app.nra"
            reviewed = build_reviewed(reviewed_source, "reviewed")
            code = reviewed_source.read_text()
            # Each negative is a genuine SDK image, not hand-crafted
            # invalid NVR. It owns the exact features it is rejected for.
            one_lane_source = root / "one-lane.nra"
            one_lane_source.write_text(code
                .replace("            last second = spawn serve_requests(totals);\n", "", 1)
                .replace("            let _ = second.join();\n", "", 1))
            one_lane = build_reviewed(one_lane_source, "one-lane")

            timer_source = root / "timer.nra"
            timer_source.write_text("import Std.Concurrent.Timer as timers;\n" + code.replace(
                "last totals = guarded.create<Totals>(make_totals);",
                """last totals = guarded.create<Totals>(make_totals);
        last timer = new timers.Timer(1 as int64);
        let _ = timer.wait();""", 1))
            timer = build_reviewed(timer_source, "timer")

            # Type the alternate private import successfully, then prove
            # the reviewed host rejects that incompatible structural ABI.
            binding = preview.read_text()
            preview.write_text(binding.replace("permit = func(ticket: uint64)", "permit = func(ticket: uint32)", 1))
            wrong_abi_source = root / "wrong-abi.nra"
            wrong_abi_source.write_text(code.replace("wire.permit(request[0])", "wire.permit(request[0] as uint32)", 1))
            wrong_abi = build_reviewed(wrong_abi_source, "wrong-abi")
            preview.write_text(binding)
            subprocess.run([args.fixture, image, serial, args.prepared_host,
                            reviewed, wrong_abi, timer, one_lane], check=True, timeout=35)
        else:
            subprocess.run([args.fixture, image], check=True, timeout=10)


if __name__ == "__main__":
    main()

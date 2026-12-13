"""Run a real WebAssembly renderer and generated desktop dispatcher through Electron."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys

from run_shell_test import (PIPED_TEXT, WINDOWS, captured_fixture, electron_command, fixture_environment)

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURE = HERE / "fixtures/typed-bridge"


def build_fixture(scratch, neura, wasm, optimize):
    web = scratch / "web"
    web.mkdir()
    for target, source, image in (("desktop", "bridge.nra", scratch / "desktop.nvr"),
                                  ("web", "page.nra", web / "client.nvr")):
        options = [] if optimize else ["--no-optimize"]
        subprocess.run([neura, "build", f"--app-target={target}", *options, FIXTURE / source, "-o", image],
                       check=True, timeout=120)
    for file in ("nvm.wasm", "nvm.mjs"):
        shutil.copyfile(wasm / file, web / file)
    for file in ("nvm.js", "ui.mjs", "ui-wire.mjs", "dom.mjs"):
        shutil.copyfile(ROOT / "hosts/web" / file, web / file)
    shutil.copyfile(FIXTURE / "entry.mjs", web / "entry.mjs")
    (web / "index.html").write_text('<!doctype html><meta charset="utf-8"><main id="app"></main>'
                                    '<script type="module" src="entry.mjs"></script>', encoding="utf-8")
    types = {".html": "text/html", ".mjs": "text/javascript", ".js": "text/javascript", ".wasm": "application/wasm"}
    files = []
    for file in sorted(web.iterdir()):
        data = file.read_bytes()
        files.append({"path": file.name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(),
                      "media_type": types.get(file.suffix, "application/octet-stream"), "initial": True})
    image = next(row for row in files if row["path"] == "client.nvr")
    manifest = {"schema": 1, "kind": "web", "id": "example.neura.hooks", "files": files,
                "image": {"path": image["path"], "digest": image["sha256"]},
                "csp": "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; connect-src 'self'; "
                       "base-uri 'none'; form-action 'none'",
                "requires": {"browserAdapter": 1}, "capabilities": ["bridge"]}
    data = json.dumps(manifest).encode()
    (web / "bundle.json").write_bytes(data)
    return hashlib.sha256(data).hexdigest()


def run(engine, neura, wasm, optimize=True):
    with fixture_environment("Neura typed bridge 資-") as (scratch, env):
        digest = build_fixture(scratch, neura, wasm, optimize)
        env.update(NEURA_DESKTOP_TEST_DIGEST=digest, NEURA_DESKTOP_TEST_NEURA=str(neura))
        script = HERE / "typed-renderer.js"
        if sys.platform == "darwin":
            # This hidden window needs no X server or native application launcher.
            env.pop("ELECTRON_OZONE_PLATFORM_HINT", None)
            command = [engine, "--disable-background-networking", f"--user-data-dir={scratch / 'profile'}", script]
            result = subprocess.run(command, env=env, capture_output=True, timeout=60, **PIPED_TEXT)
            status, stdout, stderr = result.returncode, result.stdout, result.stderr
        else:
            status, stdout, stderr = captured_fixture(electron_command(engine, script), env, 60, "typed renderer")
    print(stdout, end="")
    if status != 0 or "Verified typed desktop renderer" not in stdout:
        print(stderr, end="", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("electron", type=Path)
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--wasm", type=Path, default=ROOT / "build/wasm-runtime")
    parser.add_argument("--no-optimize", action="store_true")
    args = parser.parse_args()
    if WINDOWS:
        from windows_desktop import skip_without_desktop
        if (status := skip_without_desktop("typed renderer")) is not None:
            sys.exit(status)
    sys.exit(run(args.electron.resolve(), args.neura.resolve(), args.wasm.resolve(), not args.no_optimize))

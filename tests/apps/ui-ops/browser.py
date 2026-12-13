"""Run the decoded UI operation corpus and the DOM adapter tests (dom-test.mjs) in headless browsers.

The browsers are the --browser options, by name on PATH or by path. A browser that is not found is left out, or
with --require-all-browsers fails the check; the check exits 77 (skipped) when none is found, as the other web
checks do. Without --browser it runs chromium and firefox, and fails when either is not found. A browser that
fails, times out or crashes is reported and the next one still runs."""

import argparse
import os
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tests/wasm"))
from importlib import import_module  # noqa: E402

host_check = import_module("check-host")

SKIP = 77
PAGE = """<!doctype html>
<html lang="en">
<meta charset="utf-8">
<title>Neura DOM adapter tests</title>
<script type="module" src="/dom-test.mjs"></script>
</html>
"""


class Handler(host_check.Handler):
    # The adapter must work under a policy that allows no inline style or script.
    def end_headers(self):
        self.send_header("Content-Security-Policy", "default-src 'self'; object-src 'none'; base-uri 'none'")
        super().end_headers()


def main():
    host_check.utf8_output()
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    host_check.add_browser_arguments(parser, default=("chromium", "firefox"))
    args = parser.parse_args()
    if not args.browser:
        args.require_all_browsers = True
    try:
        browsers = host_check.found_browsers(args)
    except host_check.BrowsersMissing as error:
        print(f"FAIL {error}", file=sys.stderr)
        return 1
    if not browsers:
        print("skipped: no browser found", file=sys.stderr)
        return SKIP
    with TemporaryDirectory(prefix="neura-dom-") as work:
        directory = Path(work)
        (directory / "index.html").write_text(PAGE, encoding="utf-8")
        for name in ("dom.mjs", "ui.mjs", "ui-wire.mjs"):
            shutil.copy(ROOT / "hosts/web" / name, directory / name)
        for name in ("dom-test.mjs", "batches.json", "attribute-cases.json", "attribute-cases.mjs"):
            shutil.copy(HERE / name, directory / name)
        # /dev/shm is small in containers, and a browser running as root needs the sandbox off.
        flags = ["--disable-dev-shm-usage"]
        if hasattr(os, "geteuid") and os.geteuid() == 0:
            flags.append("--no-sandbox")
        failed = False
        for browser in browsers:
            try:
                version = host_check.browser_version(browser)
                report = host_check.run_browser(browser, work, timeout=90, handler=Handler, chromium_flags=flags)
            except Exception as error:  # a timeout, a crash or a browser that would not start
                print(f"FAIL {browser}: {type(error).__name__}: {error}", file=sys.stderr)
                failed = True
                continue
            if "error" in report:
                print(f"FAIL {version}: {report['error']}", file=sys.stderr)
                failed = True
                continue
            print(f"{version}: {len(report['passed'])} tests passed "
                  f"(native state-preserving move: {report['preservingMove']})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

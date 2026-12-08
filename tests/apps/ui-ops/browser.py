"""Run the decoded UI operation corpus and the DOM adapter tests (dom-test.mjs) in headless browsers.

The browsers are the --browser options, by name on PATH or by path, chromium and firefox by default. A browser that
is not found is left out, or with --require-all-browsers fails the check. Exits 77 (skipped) when no browser is
found, as the other web checks do."""

import argparse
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
        shutil.copy(ROOT / "hosts/web/dom.mjs", directory / "dom.mjs")
        for name in ("dom-test.mjs", "batches.json"):
            shutil.copy(HERE / name, directory / name)
        failed = False
        for browser in browsers:
            version = host_check.browser_version(browser)
            report = host_check.run_browser(browser, work, timeout=90, handler=Handler)
            if "error" in report:
                print(f"FAIL {version}: {report['error']}", file=sys.stderr)
                failed = True
                continue
            print(f"{version}: {len(report['passed'])} tests passed "
                  f"(native state-preserving move: {report['preservingMove']})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

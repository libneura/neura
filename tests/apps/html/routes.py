"""Route checking, pattern disjointness and independently linked page codecs."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


NEURA = Path(sys.argv[1]).resolve()


def run(*args, error=None):
    result = subprocess.run([NEURA, *args], cwd=work, text=True, capture_output=True)
    if error:
        assert result.returncode and error in result.stderr, (error, args, result.stderr)
    else:
        assert not result.returncode, (args, result.stderr)
    return result.stdout


def check(source, error=None):
    (work / "test.nra").write_text(source, encoding="utf-8")
    run("check", "--error-format=short", "test.nra", error=error)


def pages(variants, arms, error=None):
    check(f"const Page = enum ({variants});\n.Route\nconst Pages = table<Page, string>({arms});", error)


with TemporaryDirectory() as directory:
    work = Path(directory)
    for pattern in ("relative", "/parts//{id}", "/parts/{id}/", "/parts/*", "/parts/{other}",
                    "/parts/{id}/{id}", "/parts/{id}#x", "/parts/{id}?x={tab}", "/parts?",
                    "/parts/{id}?tab={tab}&tab={tab}", "/parts/{id}/{tab}", "/parts/{id}", "/parts?tab={tab}"):
        pages("Part { id: int64, tab: string? }", f'Page.Part => "{pattern}"', ":3:48: error[E1051]")
    for field in ("float64", "string[]", "string??"):
        pages(f"Part {{ id: {field} }}", 'Page.Part => "/{id}"', "E1051")
    pages("Part(int64)", 'Page.Part => "/{id}"', "E1051")
    pages("Home, New", 'Page.Home => "/", Page.New => "/"', "overlap")
    pages("Home, New", 'Page.Home => "/", _ => "/new"', "E1051")
    pages("Home, New", 'Page.Home => "/"', "error[E0410]: non-exhaustive table, missing Page.New")
    pages("Home, New", 'Page.Home => "/", Page.Home => "/again"', "error[E0412]: duplicate table key")
    pages("Home, New", 'Page.Home => "/", Page.New => "/new", _ => "/other"', "error[E0491]: unreachable table arm")
    pages("Home, New", '_ => "/", Page.Home => "/home"', "error[E0412]: a wildcard table arm must be last")
    for kind, literal, overlap in [
        ("int8", "-128", True), ("int8", "-129", False), ("int8", "127", True),
        ("int8", "128", False), ("int64", "new", False), ("int64", "01", False),
        ("int64", "-0", False), ("uint64", "-1", False), ("uint64", "18446744073709551615", True),
        ("uint64", "18446744073709551616", False), ("string", "new", True), ("string", "café", True), ("bool", "false", True),
        ("bool", "0", False),
    ]:
        pages(f"Part {{ id: {kind} }}, Other", f'Page.Part => "/{{id}}", Page.Other => "/{literal}"',
              "overlap" if overlap else None)
    check('const E = enum (A); .Route const X = table(E.A => "/"); .Route const Y = table(E.A => "/y");',
          "second .Route")
    check('const E = enum (A); .Route const X = table(E.A => 2);', "E1051")
    check('const X = table<bool, string>(true => "t", false => "f"); const Y = X == X;', "E0413")
    check('const X = table<int, bool>(_ => true);', "E0418")
    check('const E = enum (A); const X = table(E.A => 1); X[E.A] = 2;', "error[")
    check('const E = enum (A); let x = html() { <a href={E.A}>X</a> };', "E1051")
    check('''import Std.Ui as ui;
        const Page = enum (Home, New);
        .Route const Pages = table(Page.Home => "/", Page.New => "/new");
        let view = html(page: Page?) { @match (page) { Page.Home => { <p>Home</p> }, nil => { <p>Missing</p> } } };
    ''', "E0410")
    (work / "catalog.nra").write_text('''export const Catalog = module (
        export const Page = enum (Home, Part { id: int64 }, Search { text: string, tab: string? });
        .Route
        export const Pages = table<Page, string>(
            Page.Home => "/", Page.Part => "/parts/{id}", Page.Search => "/search/{text}?tab={tab}"
        );
    );''', encoding="utf-8")
    (work / "main.nra").write_text('''import Std.Io.Console as console;
    import Std.Program as program;
    import Std.Ui.Routing as routing;
    import "./catalog.nir".Catalog as catalog;
    const Main = module:program.Entry (
        export const main = func(args: string[]) -> program.ExitCode {
            last page = catalog.Page.Search { text: "a/b", tab: "stock" };
            last link = routing.path(page);
            console.print_line(link);
            console.print_line(catalog.Pages[page]);
            console.print_line((routing.parse<catalog.Page>(link) == page).to_string());
            return program.ExitCode.Ok;
        };
    );''', encoding="utf-8")
    run("emit-ir", "catalog.nra", "-o", "catalog.nir")
    for options in ([], ["--no-optimize"]):
        run("build", *options, "--no-source-map", "--no-lift-hints", "main.nra", "-o", "pages.nvr")
        assert run("run", "pages.nvr") == "/search/a%2Fb?tab=stock\n/search/{text}?tab={tab}\ntrue\n"

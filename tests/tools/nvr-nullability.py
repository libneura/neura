#!/usr/bin/env python3
"""The optional OPTN section of an NVR image (docs/runtime/NVR.md, Nullability).

It records whether each parameter, result, field and global of a class,
interface or any type may be nil. It is metadata for tools: `neura
inspect-image` lists it and `neura decompile` prints `L5?` or `L5` from it.
Without it, a reference is shown as of unknown nullability. A section that
names no entity of the image is refused by both tools. The runtime never
reads it, so an image without the section, or with a tampered one, runs the
same.

Usage: nvr-nullability.py <neura>
"""

import json
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()

PROGRAM = """import Std.Io.Console as console;
import Std.Program as program;

let Box = class (export let size: int32 = 7;);
let Holder = class (
    export let box: Box = new Box();
    export let spare: Box? = nil;
);

let Shape = interface (let area = func() -> int32;);
let Square = class implements Shape (export let area = func() -> int32 => 4;);

const pick = func(first: any, second: any?, shape: Shape?) -> int32 {
    if (second == nil && shape != nil) {
        return shape.area();
    }
    return 0;
};

const boxes = iterator() -> Box? {
    yield nil;
};

const measure = func(box: Box, spare: Box?) -> Box? {
    if (spare != nil) {
        return spare;
    }
    return box;
};

export let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let holder = new Holder();
        let found = measure(holder.box, holder.spare);
        console.print_line(if (found != nil) found.size.to_string() else "nil");
        console.print_line(pick(1, nil, new Square()).to_string());
        let held: Box? = holder.spare;
        let firm: Box = holder.box;
        let peek = func() -> int32 => (held?.size ?? 0) + firm.size;
        let count = 0;
        for (let item: Box? in boxes()) {
            count += if (item == nil) 1 else 0;
        }
        console.print_line((peek() + count).to_string());
        return program.ExitCode.Ok;
    };
);
"""

UNKNOWN = "/* nullability unknown */"


def run(*arguments, status=0):
    result = subprocess.run([NEURA, *map(str, arguments)], capture_output=True, text=True, timeout=120)
    assert result.returncode == status, (arguments, result.returncode, result.stdout, result.stderr)
    return result


def sections(data):
    _, major, minor, profile, count, _ = struct.unpack_from("<4sHHIIQ", data, 0)
    found = []
    for i in range(count):
        tag, flags, offset, size = struct.unpack_from("<4sIQQ", data, 24 + 24 * i)
        found.append((tag.decode(), flags, data[offset:offset + size]))
    return (major, minor, profile), found


def image(header, parts):
    major, minor, profile = header
    offset = 24 + 24 * len(parts)
    directory, body = b"", b""
    for tag, flags, payload in parts:
        directory += struct.pack("<4sIQQ", tag.encode(), flags, offset + len(body), len(payload))
        body += payload
    return struct.pack("<4sHHIIQ", b"NEUR", major, minor, profile, len(parts), offset + len(body)) + directory + body


def measure_line(text):
    return next(line for line in text.splitlines() if line.startswith("function ") and line.endswith("measure"))


with tempfile.TemporaryDirectory(prefix="neura-optn-") as scratch:
    root = Path(scratch)
    (root / "prog.nra").write_text(PROGRAM, encoding="utf-8")
    built = root / "prog.nvr"
    run("build", root / "prog.nra", "-o", built)
    data = built.read_bytes()
    header, parts = sections(data)
    assert image(header, parts) == data, "the section reader does not reproduce the image"
    tags = [tag for tag, _, _ in parts]
    assert "OPTN" in tags, tags
    assert next(flags for tag, flags, _ in parts if tag == "OPTN") == 0, "OPTN is not required for execution"
    expected_run = run("run", built).stdout
    assert expected_run == "7\n4\n8\n", expected_run

    # With the section: inspect-image lists it, and the decompiler shows the
    # declared nullability of measure's parameters and result and Holder's
    # fields.
    listed = json.loads(run("inspect-image", "--json", built).stdout)["nullability"]
    assert listed["section"] == "present", listed
    declared = {(record["kind"], record.get("name")): record["mayBeNil"] for record in listed["records"]}
    for key, nil in ((("parameter", "box"), False), (("parameter", "spare"), True), (("result", "measure"), True),
                     (("field", "box"), False), (("field", "spare"), True)):
        assert declared.get(key) == nil, (key, listed)
    text = run("decompile", built).stdout
    line = measure_line(text)
    assert re.search(r"\(s0: L\d+, s1: L\d+\?\) -> L\d+\?  ", line), line
    # An interface reference is one word; an `any` and an `any?` take several,
    # and the record is a comment on the first.
    line = next(line for line in text.splitlines() if line.startswith("function ") and line.endswith("pick"))
    assert re.search(r"\(s0: uint32 /\* starts a value never nil \*/, .*"
                     r"s4: uint32 /\* starts a value that may be nil \*/, .*, s9: L\d+\?\) -> int32", line), line
    for key, nil in ((("parameter", "first.$any.tag"), False), (("parameter", "second.$optional.tag"), True),
                     (("parameter", "shape"), True)):
        assert declared.get(key) == nil, (key, listed)
    # A generator's image result is its sequence, never nil, whatever it
    # yields. A closure's captures keep the nullability of the locals.
    assert declared.get(("result", "boxes")) is False, listed
    captures = sorted((record["sub"], record["mayBeNil"]) for record in listed["records"]
                      if record["kind"] == "field" and record.get("name", "").startswith("$capture"))
    assert (0, True) in captures and (1, False) in captures, captures
    # The frame line marks a parameter's slot from its record and every
    # other reference slot as unknown (Main.main's below). measure's frame is
    # its two parameters and the local that holds spare's present reference
    # for the narrowed read (optional_layout.cpp, `$present`): a local, so
    # it has no record.
    frame = text.splitlines()[text.splitlines().index(measure_line(text)) + 1]
    assert re.search(r"frame: s0:L\d+\(box\) s1:L\d+\?\(spare\) s2:L\d+ /\* nullability unknown \*/$", frame), frame
    main = next(line for line in text.splitlines() if line.startswith("function ") and line.endswith("provenance: Main.main"))
    frame = text.splitlines()[text.splitlines().index(main) + 1]
    assert re.search(r" s\d+:L\d+\(holder\) /\* nullability unknown \*/", frame), frame
    holder = next(line for line in text.splitlines() if line.startswith("layout") and line.endswith("Holder"))
    assert re.search(r"\{ field0: L\d+, field1: L\d+\? \}", holder), holder

    # Without the section: every other section keeps its bytes, the program
    # runs the same, and the decompiler shows unknown nullability, as it does
    # when it reads no metadata at all.
    stripped = root / "stripped.nvr"
    stripped.write_bytes(image(header, [part for part in parts if part[0] != "OPTN"]))
    stripped_header, stripped_parts = sections(stripped.read_bytes())
    assert stripped_header == header and stripped_parts == [part for part in parts if part[0] != "OPTN"]
    assert run("run", stripped).stdout == expected_run
    assert json.loads(run("inspect-image", "--json", stripped).stdout)["nullability"] == {"section": "absent"}
    without = run("decompile", stripped).stdout
    line = measure_line(without)
    assert line.count(UNKNOWN) == 3 and "?" not in line, line
    # Without the section no reference is printed bare: every reference
    # slot of a frame line is marked unknown.
    slots = [match for frame in without.splitlines() if frame.startswith("  frame:")
             for match in re.finditer(r"s\d+:L\d+(\?)?(\([^)]*\))?( /\* nullability unknown \*/)?", frame)]
    assert slots and all(match[3] and not match[1] for match in slots), [match[0] for match in slots if not match[3]]
    plain = run("decompile", "--no-provenance", built).stdout
    assert plain == run("decompile", "--no-provenance", stripped).stdout, "metadata changed a decompilation without it"
    # With every optional section removed, decompile prints what
    # --no-provenance prints.
    bare_parts = [part for part in parts if part[1] & 1]
    no_metadata = root / "no-metadata.nvr"
    no_metadata.write_bytes(image(header, bare_parts))
    assert run("decompile", no_metadata).stdout == plain, "decompiling without metadata differs from --no-provenance"

    # A tampered section: a record names a function the image does not have.
    # Both tools refuse it; the runtime never reads it.
    tampered_parts = []
    for tag, flags, payload in parts:
        if tag == "OPTN":
            payload = bytearray(payload)
            struct.pack_into("<I", payload, 8 + 1, 999999)
            payload = bytes(payload)
        tampered_parts.append((tag, flags, payload))
    tampered = root / "tampered.nvr"
    tampered.write_bytes(image(header, tampered_parts))
    assert run("run", tampered).stdout == expected_run
    for command in (("inspect-image", "--json"), ("decompile",)):
        refused = run(*command, tampered, status=1)
        assert "OPTN: record 0 names no entity of the image" in refused.stderr, (command, refused.stderr)

    # Without debugging data the image has neither NAME nor OPTN.
    bare = root / "bare.nvr"
    run("build", "--no-source-map", root / "prog.nra", "-o", bare)
    assert "OPTN" not in [tag for tag, _, _ in sections(bare.read_bytes())[1]]

print("nvr-nullability: section listed and decompiled, stripped and tampered copies run the same")

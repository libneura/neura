#!/usr/bin/env python3
"""Check that Std.Ui.ModelHost can script every event a program's handlers take.

A program cannot construct Std.Ui's event values (their constructors are
#Internal), so a handler is unit-tested only through the model host. For each
event class of Std.Ui (an exported class whose name ends in `Event`), at
least one model-host method must take a handler of that class and a
parameter for every field of the event's constructor (`keys` for
`modifiers`). A new event class or field without one fails here.

Usage: model-host-events.py [<neura binary>] (the binary is not used)
"""

import pathlib
import re
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
UI = ROOT / "stdlib" / "std" / "ui.nra"
MODEL_HOST = ROOT / "stdlib" / "std" / "ui" / "model-host.nra"

# A field whose model-host parameter has another name.
RENAMED = {"modifiers": "keys"}

CLASS = re.compile(r"^    export const (\w+Event) = class \(\n(.*?)^    \);", re.MULTILINE | re.DOTALL)
INIT = re.compile(r"export const init = func\((.*?)\)", re.DOTALL)
METHOD = re.compile(r"^        export const (\w+) = func\(", re.MULTILINE)
HANDLER = re.compile(r"handler: func\(ui\.(\w+Event)\) -> void")


def balanced(source, start):
    """The text from `start`, just after an opening parenthesis, to its closing one."""
    depth = 1
    for at in range(start, len(source)):
        if source[at] == "(":
            depth += 1
        elif source[at] == ")":
            depth -= 1
            if depth == 0:
                return source[start:at]
    raise ValueError("unbalanced parentheses")


def parameter_names(text):
    """The names of a parameter list, ignoring the commas inside a function type."""
    names, depth, current = [], 0, ""
    for char in text:
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
        if char == "," and depth == 0:
            names.append(current)
            current = ""
        else:
            current += char
    names.append(current)
    return [name.split(":")[0].strip() for name in names if name.strip()]


def event_classes(source):
    """Each event class with the fields its constructor takes (none for one without a constructor)."""
    classes = {}
    for match in CLASS.finditer(source):
        init = INIT.search(match.group(2))
        classes[match.group(1)] = parameter_names(init.group(1)) if init else []
    return classes


def scripting_methods(source):
    """Each event class with the parameter lists of the model-host methods that take its handler."""
    methods = {}
    for match in METHOD.finditer(source):
        parameters = balanced(source, match.end())
        handler = HANDLER.search(parameters)
        if handler:
            methods.setdefault(handler.group(1), []).append((match.group(1), parameter_names(parameters)))
    return methods


def problems(ui_source, host_source):
    classes = event_classes(ui_source)
    methods = scripting_methods(host_source)
    found = []
    for name, fields in sorted(classes.items()):
        wanted = {RENAMED.get(field, field) for field in fields}
        candidates = methods.get(name, [])
        if not candidates:
            found.append(f"no model-host method scripts ui.{name}")
        elif not any(wanted <= set(parameters) for _, parameters in candidates):
            best = max(candidates, key=lambda item: len(wanted & set(item[1])))
            missing = ", ".join(sorted(wanted - set(best[1])))
            found.append(f"no model-host method scripts every field of ui.{name}: {best[0]} lacks {missing}")
    return classes, found


class ModelHostEvents(unittest.TestCase):
    def test_every_event_class_and_field_is_scriptable(self):
        classes, found = problems(UI.read_text(encoding="utf-8"), MODEL_HOST.read_text(encoding="utf-8"))
        self.assertGreaterEqual(len(classes), 10, sorted(classes))
        self.assertEqual(found, [])

    def test_a_new_event_class_fails(self):
        ui_source = UI.read_text(encoding="utf-8") + (
            "\n    export const DragEvent = class (\n        export last x: float64;\n\n"
            "        .Internal\n        export const init = func(x: float64) {\n            instance.x = x;\n        };\n    );\n")
        _, found = problems(ui_source, MODEL_HOST.read_text(encoding="utf-8"))
        self.assertEqual(found, ["no model-host method scripts ui.DragEvent"])

    def test_a_missing_field_fails(self):
        host_source = MODEL_HOST.read_text(encoding="utf-8").replace("return_value: string)", "value: string)")
        _, found = problems(UI.read_text(encoding="utf-8"), host_source)
        self.assertEqual(found, ["no model-host method scripts every field of ui.CloseEvent: close_dialog lacks "
                                 "return_value"])


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])

"""An exit reads its arguments before it assigns, and keeps what it read alive.

Each image passes on a value whose only holder is a slot that the same exit
overwrites, prints what arrived, and lets go of it. The run must equal the
reference scheduler's at tier 0. At a heap limit near what the program needs,
where every allocation collects, it may also stop at the limit, but not lose
the value. The compiler rarely builds such an exit, because the caller mostly
holds the value too, so the images are assembled.
"""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


neura = Path(sys.argv[1]).resolve()
TEXT, ARGUMENTS, INT, HANDLE, OBJECT, HOLDER, WORD, VOID, LONG, LIST = range(10)
TYPES = ("text", "array 0", "signed 32", "unsigned 64", "object 0", "object 1", "unsigned 32", "void", "signed 64",
         "list 0")
SEND = 1  # nvr::SelectArm::Send
KINDS = ("call", "return", "spawn", "spawn-return", "second-assignment", "guard-open", "channel-open", "timer-open",
         "channel-send", "channel-try-send", "rendezvous", "select", "write-field", "append-element", "concat-text",
         "text-slice", "host")


class Image:
    """Function 0 under construction. An exit continues at the next block."""

    def __init__(self):
        self.constants = []
        self.frame = [ARGUMENTS]
        self.blocks = []

    def constant(self, type, data):
        if (type, data) not in self.constants:
            self.constants.append((type, data))
        return f"constant:{type}:{self.constants.index((type, data))}"

    def text(self, value):
        return self.constant(TEXT, value.encode())

    def slot(self, type):
        self.frame.append(type)
        return f"slot:{type}:{len(self.frame) - 1}"

    def exit(self, head, arguments=(), result=None, tail="", assign=()):
        result = result.split(":")[2] if result else "-"
        self.blocks.append(f"exit {head} arguments [ {' '.join(arguments)} ] result {result} resume @{tail}"
                           f" assign [ {assignments(assign)} ]")

    def state(self, operation, arguments=(), result=None, immediate=0, assign=()):
        self.exit(f"state {operation} immediate {immediate}", arguments, result, assign=assign)

    def task(self, operation, arguments=(), result=None, target=0, assign=()):
        self.exit(f"scheduler {operation} target {target}", arguments, result, assign=assign)

    def fresh(self, value):
        result = self.slot(TEXT)
        self.state("concat-text", [self.text(value), self.text(".")], result)
        return result

    def object(self, type=OBJECT):
        result = self.slot(type)
        self.state("allocate-object", result=result, immediate=type - OBJECT)
        return result


def assignments(pairs):
    return " ".join(f"{slot.split(':')[2]} = {value}" for slot, value in pairs)


def function(index, parameters, result, frame, blocks):
    lines = [f"\nfunction {index} parameters {parameters} result {result} frame [ {' '.join(map(str, frame))} ]"]
    for number, block in enumerate(blocks):
        lines += [f"  block {number} graph 0 selector 0 inputs [ ]", "    " + block.replace("@", str(number + 1))]
    return "\n".join(lines) + "\n"


def build(kinds):
    image = Image()
    gone = image.text("gone")
    other = image.object()
    junk, error = image.slot(TEXT), image.slot(WORD)

    def dead_cells():
        for _ in range(8):
            image.state("concat-text", [image.text("dead"), image.text("cells")], junk)

    def show(value, assign=()):
        tail = f" error {error.split(':')[2]} error-resume @"
        image.exit("host import 0", [value], tail=tail, assign=assign)

    image.task("scope-enter")
    for kind in kinds:
        value, arrived = image.fresh("the value of " + kind), image.slot(TEXT)
        over = [(value, gone)]
        dead_cells()
        if kind in ("call", "return"):
            image.exit(f"call target {1 if kind == 'call' else 2}", [value], arrived, assign=over)
        elif kind in ("spawn", "spawn-return", "second-assignment"):
            child = image.slot(HANDLE)
            if kind == "second-assignment":
                over = [(junk, gone), *over]
            image.task("spawn", [value], child, 2 if kind == "spawn-return" else 1, over)
            image.task("join", [child], arrived)
        elif kind == "guard-open":
            guard = image.object()
            image.task(kind, [guard, value], assign=over)
            image.task("guard-enter", [guard], arrived)
            image.task("guard-exit", [guard])
        elif kind in ("channel-open", "timer-open"):
            opened, arrived = image.object(), value
            dead_cells()
            number = 2 if kind == "channel-open" else 1 << 62
            image.task(kind, [opened, image.constant(LONG, struct.pack("<q", number))], assign=[(opened, other)])
        elif kind in ("channel-send", "channel-try-send", "select", "rendezvous"):
            channel, child = image.object(), image.slot(HANDLE)
            capacity = image.constant(LONG, struct.pack("<q", 0 if kind == "rendezvous" else 1))
            image.task("channel-open", [channel, capacity], target=TEXT)
            if kind == "rendezvous":
                image.task("spawn", [channel], child, 3)
            if kind == "select":
                arm = image.constant(WORD, struct.pack("<I", SEND))
                image.task(kind, [arm, channel, value], image.slot(HANDLE), assign=over)
            else:
                send = "channel-send" if kind == "rendezvous" else kind
                image.task(send, [channel, value], image.slot(WORD), assign=over)
            dead_cells()
            if kind == "rendezvous":
                image.task("join", [child], arrived)
            else:
                image.task("channel-receive", [channel], image.slot(WORD))
                image.task("take", result=arrived)
        elif kind == "write-field":
            holder = image.object(HOLDER)
            image.state(kind, [holder, value], assign=over)
            dead_cells()
            image.state("read-field", [holder], arrived)
        elif kind == "append-element":
            values = image.slot(LIST)
            image.state("allocate-collection", [image.text("first")], values, LIST)
            image.state(kind, [values, value], assign=over)
            dead_cells()
            image.state("read-element", [values, image.constant(HANDLE, struct.pack("<Q", 1))], arrived)
        elif kind == "concat-text":
            image.state(kind, [value, value], arrived, assign=over)
        elif kind == "text-slice":
            ends = [image.constant(HANDLE, struct.pack("<Q", end)) for end in (4, 9)]
            image.state(kind, [value, *ends], arrived, assign=over)
        elif kind == "host":
            show(value, over)
            image.state("concat-text", [gone, gone], arrived)
        else:
            raise ValueError(kind)
        show(arrived)
        image.blocks.append(f"exit continue resume @ assign [ {assignments((s, gone) for s in sorted({value, arrived}))} ]")
    image.task("scope-exit")
    image.blocks.append(f"exit return arguments [ {image.constant(INT, bytes(4))} ] assign [ ]")

    functions = [
        function(0, 1, INT, image.frame, image.blocks),
        function(1, 1, TEXT, [TEXT], ["exit return arguments [ slot:0:0 ] assign [ ]"]),
        function(2, 1, TEXT, [TEXT], [f"exit return arguments [ slot:0:0 ] assign [ 0 = {gone} ]"]),
        function(3, 1, TEXT, [OBJECT, WORD, TEXT],
                 ["exit scheduler channel-receive target 0 arguments [ slot:4:0 ] result 1 resume @ assign [ ]",
                  "exit scheduler take target 0 arguments [ ] result 2 resume @ assign [ ]",
                  f"exit return arguments [ slot:0:2 ] assign [ 2 = {gone} ]"]),
    ]
    return "\n".join([
        "nvr 1.9 profile 1", "entry 0",
        *(f"type {index} {type}" for index, type in enumerate(TYPES)),
        "layout 0 parent - fields [ ] interfaces [ ]", f"layout 1 parent - fields [ {TEXT} ] interfaces [ ]",
        *(f"constant {index} type {type} bytes {data.hex()}" for index, (type, data) in enumerate(image.constants)),
        "graph 0 inputs 0 outputs [ ]",
        f'import 0 "neura.console.write_line" version 1 parameters [ {TEXT} ] success {VOID} error {WORD}',
        *functions, "transferable-layouts [ 0 1 ]", ""])


def run(image, options, cells=None):
    limit = [] if cells is None else ["--max-heap-cells", str(cells)]
    return subprocess.run([neura, "run", *options, *limit, image], capture_output=True, timeout=30)


def verify(work, name, kinds):
    text, image = work / (name + ".nvra"), work / (name + ".nvr")
    text.write_text(build(kinds))
    subprocess.run([neura, "assemble", text, "-o", image], check=True, timeout=30)
    expected = run(image, ["--scheduler=reference", "--tier=0"])
    assert expected.returncode == 0, (name, expected.stderr)
    lines = expected.stdout.splitlines()
    for kind in kinds:
        whole = f"the value of {kind}.".encode()
        arrived = {"concat-text": whole * 2, "text-slice": b"value"}.get(kind, whole)
        assert lines.count(arrived) == 1, (name, kind, lines)

    def completes(options, cells=None):
        result = run(image, options, cells)
        if cells is not None and result.returncode == 137:
            assert b"heap limit" in result.stderr, (name, options, cells, result.stderr)
            assert expected.stdout.startswith(result.stdout), (name, options, cells, result.stdout)
            return False
        assert (result.returncode, result.stdout) == (0, expected.stdout), (
            name, options, cells, result.stdout, result.stderr)
        return True

    parallel = ["--scheduler=parallel", "--scheduler-workers"]
    settings = (["--scheduler=reference"], [*parallel, "1"], [*parallel, "4"])
    for options in settings:
        completes(options)
    # The least limit that the parallel scheduler does not stop at.
    low, high = 1, 256 if len(kinds) == 1 else 1024
    while low < high:
        middle = (low + high) // 2
        if completes(settings[1], middle):
            high = middle
        else:
            low = middle + 1
    # A lost value shows at each of several limits in a row, as many as it has
    # cells, so the steps are smaller than a value. The reference scheduler
    # needs some cells more: the last steps are near its own least limit. With
    # several workers the least limit can depend on which task comes first.
    for more in (0, 3, 7, 13, 19):
        reference, alone, _ = [completes(options, low + more) for options in settings]
        assert alone, (name, low + more)
    assert reference or len(kinds) > 1, (name, low)


wrong = []
with tempfile.TemporaryDirectory() as directory:
    for name, kinds in [*((kind, (kind,)) for kind in KINDS), ("all", KINDS)]:
        try:
            verify(Path(directory), name, kinds)
        except AssertionError as error:
            wrong.append(str(error)[:400])
if wrong:
    sys.exit("\n".join(wrong))
print(f"exit order: {len(KINDS)} kinds")

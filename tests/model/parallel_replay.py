"""Finite M1 ordering model. Not a v5 codec, NVM execution or parallel qualification."""

from collections import deque
from dataclasses import dataclass, replace
from itertools import permutations
import unittest


@dataclass(frozen=True)
class Op:
    task: str
    ordinal: int
    kind: str
    obj: str
    argument: int = 0


@dataclass(frozen=True)
class Event:
    sequence: int
    op: Op
    result: int


class Diverged(Exception):
    pass


class Unsupported(Exception):
    pass


class Stalled(Exception):
    pass


# Fixed initial state: three structured children created by the root, two
# shared SC counters at zero. The last operation returns each child's result.
PROGRAM = {
    "0.0": (("add", "x", 1), ("read", "y", 0), ("read", "x", 0)),
    "0.1": (("add", "y", 2), ("read", "x", 0), ("add", "x", 3)),
    "0.2": (("submit", "sink", 7), ("answer", "sink", 0), ("read", "y", 0)),
}


class State:
    def __init__(self):
        self.cells = {"x": 0, "y": 0}
        self.pending = set()
        self.positions = dict.fromkeys(PROGRAM, 0)
        self.results = {}
        self.diagnostic = []

    def next_op(self, task):
        position = self.positions[task]
        if position < len(PROGRAM[task]):
            return Op(task, position, *PROGRAM[task][position])
        return None

    def commit(self, op, answer=None, expected=None):
        if op is None or self.next_op(op.task) != op:
            raise Diverged(f"not next: {op}")
        key = (op.task, op.obj)
        if op.kind in ("read", "add"):
            value = self.cells[op.obj]  # fetch-add returns the old value
        elif op.kind == "submit" and key not in self.pending:
            value = op.ordinal
        elif op.kind == "answer" and key in self.pending and answer in (0, 1):
            value = answer  # only the virtual provider supplies nondeterminism
        else:
            raise Diverged(f"illegal transition: {op}, answer={answer}")
        if expected is not None and expected != value:
            raise Diverged(f"{op}: expected {expected}, observed {value}")
        if op.kind == "add":
            self.cells[op.obj] += op.argument
        elif op.kind == "submit":
            self.pending.add(key)
            self.diagnostic.append(op)  # no outbound call
        elif op.kind == "answer":
            self.pending.remove(key)
        self.positions[op.task] += 1
        self.results[op.task] = value
        return value


def record(order, capacity, state, answer):
    # Fixed-size records. Each loop body models one indivisible transition.
    records = [None] * capacity
    for index, task in enumerate(order):
        if index == capacity:
            raise BufferError("strict capture out of space")
        op = state.next_op(task)
        value = state.commit(op, answer)
        records[index] = Event(index, op, value)
    if state.pending or any(state.next_op(task) for task in PROGRAM):
        raise ValueError("incomplete capture")
    return records[:len(order)]


def replay(events, initial, state):
    """One worker; event i depends on the committed prefix [0, i)."""
    ready = deque(initial)
    if len(set(ready)) != len(ready) or not set(ready).issubset(PROGRAM):
        raise ValueError("duplicate or unknown runnable task")
    waiting = set()
    parked = 0
    for index, event in enumerate(events):
        if event.sequence != index:
            raise ValueError(f"invalid sequence at {index}")
        task = event.op.task
        if task not in PROGRAM:
            raise Diverged(f"unknown task: {event.op}")
        if event.op.kind not in ("add", "read", "submit", "answer"):
            raise Unsupported(event.op.kind)
        if task in waiting:
            waiting.remove(task)
            ready.appendleft(task)
        while ready:
            candidate = ready.popleft()
            if candidate == task:
                break
            # Park a logical continuation, not the worker. No commit while
            # another task owns the next dependency.
            waiting.add(candidate)
            parked += 1
        else:
            raise Stalled(f"event {index}: expected {event.op}, parked={list(waiting)}")
        actual = state.next_op(task)
        if actual != event.op:
            raise Diverged(f"event {index}: expected {event.op}, observed {actual}")
        state.commit(actual, answer=event.result, expected=event.result)
        if state.next_op(task):
            ready.append(task)
    if state.pending or ready or waiting or any(state.next_op(t) for t in PROGRAM):
        raise ValueError("incomplete capture")
    return parked


def schedules(prefix=(), remaining=(3, 3, 3)):
    if not any(remaining):
        yield prefix
    for i, task in enumerate(PROGRAM):
        if remaining[i]:
            counts = list(remaining)
            counts[i] -= 1
            yield from schedules(prefix + (task,), counts)


class TestReplay(unittest.TestCase):
    def setUp(self):
        self.order = tuple(PROGRAM) * 3
        self.events = record(self.order, 9, State(), answer=0)

    def test_all_interleavings(self):
        count = 0
        for order in schedules():
            captured = State()
            events = record(order, 9, captured, answer=count % 2)
            # Independent SC oracle: x gets +1 from child 0's first event
            # and +3 from child 1's last. Neither task can read the future.
            last = {task: i for i, task in enumerate(order)}
            self.assertEqual(captured.results["0.0"], 1 + 3 * (last["0.0"] > last["0.1"]))
            self.assertEqual(captured.results["0.1"], int(order.index("0.0") < last["0.1"]))
            self.assertEqual(captured.results["0.2"], 2 * (order.index("0.1") < last["0.2"]))
            for initial in permutations(PROGRAM):
                restored = State()
                replay(events, initial, restored)
                self.assertEqual(restored.cells, {"x": 4, "y": 2})
                self.assertEqual(restored.results, captured.results)
                self.assertEqual(restored.diagnostic, [Op("0.2", 0, "submit", "sink", 7)])
            count += 1
        self.assertEqual(count, 1680)

    def test_invalid_ownership(self):
        with self.assertRaises(ValueError):
            replay(self.events, [*PROGRAM, "0.2"], State())

    def test_wrong_task_first(self):
        self.assertGreater(replay(self.events, reversed(PROGRAM), State()), 0)

    def test_impossible_results_do_not_commit(self):
        state = State()
        self.events[0] = replace(self.events[0], result=9)
        with self.assertRaises(Diverged):
            replay(self.events, PROGRAM, state)
        self.assertEqual(state.cells["x"], 0)

    def test_operation_identity(self):
        for change in (dict(ordinal=2), dict(obj="y"), dict(argument=4), dict(task="missing")):
            first = replace(self.events[0], op=replace(self.events[0].op, **change))
            with self.assertRaises(Diverged):
                replay([first, *self.events[1:]], PROGRAM, State())

    def test_invalid_virtual_answer(self):
        self.events[5] = replace(self.events[5], result=7)
        with self.assertRaises(Diverged):
            replay(self.events, PROGRAM, State())

    def test_dependency_stall(self):
        with self.assertRaisesRegex(Stalled, "event 0"):
            replay(self.events, ["0.1", "0.2"], State())

    def test_incomplete_and_reordered(self):
        for events in (self.events[:-1], self.events[1:], self.events + self.events):
            with self.assertRaises(ValueError):
                replay(events, PROGRAM, State())

    def test_unsupported_mode(self):
        self.events[0] = replace(self.events[0], op=replace(self.events[0].op, kind="relaxed"))
        with self.assertRaises(Unsupported):
            replay(self.events, PROGRAM, State())

    def test_reserve_before_effect(self):
        state = State()
        with self.assertRaises(BufferError):
            record(self.order, 2, state, answer=0)
        self.assertFalse(state.diagnostic)
        self.assertFalse(state.pending)
        self.assertEqual(state.positions["0.2"], 0)


if __name__ == "__main__":
    unittest.main()

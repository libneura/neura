"""Bounded M1 model. No runtime, timing, threads or external packages required."""

from collections import deque
from dataclasses import dataclass, replace
import unittest


# One slot, two lifetimes. Each task waits on a channel/timer select and
# then joins a child. A notification is a value key, never a task pointer.
WORKERS = (0, 1)
KEYS = tuple((generation, op) for generation in (1, 2) for op in (1, 2))
SOURCES = ("channel", "timer", "cancel", "child")


@dataclass(frozen=True)
class Task:
    phase: str = "created"
    generation: int = 1
    op: int = 0
    owners: tuple = ()
    tickets: tuple = ()
    outcome: str = ""
    cancelled: bool = False
    pins: tuple = ()
    commits: tuple = ()
    resumes: tuple = ()

    @property
    def key(self):
        return self.generation, self.op


def enqueue(s, queue):
    return replace(s, phase="runnable", owners=(), tickets=s.tickets + (queue,))


def notify(s, key, source):
    """The object operation and winning a wait are one linearization point."""
    if s.phase not in ("parking", "parked") or s.outcome or key != s.key:
        return s
    if (s.op == 2) != (source == "child"):
        return s
    if source == "cancel" and not s.cancelled:
        return s
    won = replace(s, outcome=source, commits=s.commits + (key,))
    return enqueue(won, "injection") if s.phase == "parked" else won


def transitions(s):
    # Only state-changing transitions count toward progress. Notification
    # retries (including stale callbacks) are checked separately at every node.
    if s.phase not in ("completed", "retired") and not s.cancelled:
        cancelled = replace(s, cancelled=True)
        yield "cancel scope", notify(cancelled, s.key, "cancel")
    for pin in s.pins:
        yield "release " + pin, replace(s, pins=tuple(p for p in s.pins if p != pin))

    if s.phase == "created":
        yield "admit", enqueue(s, "local")
    elif s.phase == "runnable":
        for worker in WORKERS:
            yield f"claim {worker}", replace(
                s, phase="running", tickets=s.tickets[1:], owners=s.owners + (worker,))
    elif s.phase == "running":
        if s.outcome:
            yield "consume " + s.outcome, replace(s, resumes=s.resumes + (s.key,), outcome="")
        elif s.op < 2:
            wait = replace(s, phase="parking", op=s.op + 1)
            if wait.op == 1:
                # A callback and a diagnostic snapshot can outlive logical wake.
                wait = replace(wait, pins=("provider", "diagnostic"))
                if wait.cancelled:
                    wait = notify(wait, wait.key, "cancel")
            yield "register", wait
        else:
            yield "finish", replace(s, phase="completed", owners=())
    elif s.phase == "parking":
        if s.outcome:
            yield "retain owner", replace(s, phase="running")
        else:
            yield "publish frames", replace(s, phase="parked", owners=())
    elif s.phase == "completed" and not s.pins:
        yield "destroy", replace(s, phase="retired")
    elif s.phase == "retired" and s.generation == 1:
        yield "reuse", Task(generation=2, commits=s.commits, resumes=s.resumes)

    if s.phase in ("parking", "parked"):
        for source in ("channel", "timer", "child"):
            changed = notify(s, s.key, source)
            if changed != s:
                yield "notify " + source, changed


def explore(start, edges, check):
    """Breadth-first search; report a shortest witness for a failed invariant."""
    paths = {start: ()}
    queue = deque([start])
    graph = {}
    while queue:
        state = queue.popleft()
        try:
            check(state)
            graph[state] = list(edges(state))
        except AssertionError as error:
            raise AssertionError(f"after {paths[state]}: {state}\n{error}") from error
        for action, target in graph[state]:
            if target not in paths:
                paths[target] = paths[state] + (action,)
                queue.append(target)
    return graph


def all_finish(graph, final):
    """Least fixed point: all paths finish, not just one path per state."""
    good = {s for s in graph if final(s) and not graph[s]}
    while True:
        more = {s for s, edges in graph.items()
                if s not in good and edges and all(t in good for _, t in edges)}
        if not more:
            return good == graph.keys()
        good.update(more)


@dataclass(frozen=True)
class Idle:
    worker: str = "checking"
    work: bool = False
    permit: bool = False


def idle_edges(s):
    # Publication is possible once. An armed worker is visible to a
    # producer even in the interval after rechecking and before sleeping.
    if not s.work and s.worker != "claimed":
        yield "inject", Idle(s.worker, True, s.worker != "checking")
    if s.worker == "checking":
        yield "arm", replace(s, worker="armed")
    elif s.worker == "armed":
        yield "recheck", replace(s, worker="awake" if s.work else "suspending")
    elif s.worker == "suspending":
        yield "suspend", replace(s, worker="sleeping")
    elif s.worker == "sleeping" and s.permit:
        yield "wake", replace(s, worker="awake")
    elif s.worker == "awake" and s.work:
        yield "take", Idle("claimed")


class Lifecycle(unittest.TestCase):
    def check_task(self, s):
        self.assertEqual(len(s.owners), int(s.phase in ("running", "parking")))
        self.assertEqual(len(s.tickets), int(s.phase == "runnable"))
        self.assertEqual(s.commits, KEYS[:len(s.commits)])
        self.assertEqual(s.resumes, s.commits[:len(s.resumes)])
        self.assertEqual(len(s.commits) - len(s.resumes), int(bool(s.outcome)))
        if s.outcome:
            self.assertEqual(s.commits[-1], s.key)
            self.assertIn(s.phase, ("parking", "runnable", "running"))
            self.assertEqual(s.outcome == "child", s.op == 2)
        if s.phase in ("completed", "retired"):
            self.assertEqual(s.resumes, KEYS[:2 * s.generation])
        if s.phase == "retired":
            self.assertFalse(s.pins)
        # Probe old epochs, reused slots, duplicate delivery and invalid
        # sources even in states where no progress transition would fire.
        for key in KEYS:
            for source in SOURCES:
                eligible = (s.phase in ("parking", "parked") and not s.outcome
                            and key == s.key and source in (
                                ("child",) if s.op == 2 else ("channel", "timer")))
                if not eligible:
                    self.assertEqual(notify(s, key, source), s)

    def test_task(self):
        graph = explore(Task(), transitions, self.check_task)
        self.assertTrue(all_finish(graph, lambda s: s.phase == "retired" and s.generation == 2))
        # Check that the search actually exercised both sides of the races.
        self.assertEqual({s.outcome for s in graph if s.phase == "parking" and s.outcome},
                         set(SOURCES))
        self.assertEqual({s.outcome for s in graph if s.phase == "runnable" and s.outcome},
                         set(SOURCES))
        self.assertTrue(any(s.phase == "completed" and s.pins for s in graph))
        self.assertTrue(any(s.phase == "parked" and s.op == 2 and s.cancelled for s in graph))
        self.assertEqual({s.owners[0] for s in graph if s.phase == "running"}, set(WORKERS))
        print(f"task: {len(graph)} states, {sum(map(len, graph.values()))} edges")

    def test_bad_transitions_are_detected(self):
        # Negative controls: distinguish an already-notified owner from a
        # second enqueued worker and expose a forgotten wake permit.
        early = notify(Task(phase="parking", owners=(0,), op=1), (1, 1), "timer")
        with self.assertRaises(AssertionError):
            self.check_task(replace(early, tickets=("injection",)))
        with self.assertRaises(AssertionError):
            self.check_task(replace(early, outcome=""))
        with self.assertRaises(AssertionError):
            self.check_task(Task(phase="retired", pins=("provider",),
                                 commits=KEYS[:2], resumes=KEYS[:2]))

        def lose_wake(s):
            for name, target in idle_edges(s):
                if name == "inject" and s.worker == "suspending":
                    target = replace(target, permit=False)
                yield name, target

        broken = explore(Idle(), lose_wake, lambda s: None)
        self.assertFalse(all_finish(broken, lambda s: s.worker == "claimed"))

    def test_idle(self):
        graph = explore(Idle(), idle_edges, lambda s: self.assertFalse(
            s.worker == "sleeping" and s.work and not s.permit))
        self.assertTrue(all_finish(graph, lambda s: s.worker == "claimed"))
        self.assertTrue(any(s.worker == "suspending" and s.work for s in graph))
        print(f"idle: {len(graph)} states, {sum(map(len, graph.values()))} edges")


if __name__ == "__main__":
    unittest.main()

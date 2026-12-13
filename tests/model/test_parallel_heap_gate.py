"""Bounded interpreter/HeapGate contract, not a substitute for a VM test."""

from collections import deque
from dataclasses import dataclass, replace
import unittest


@dataclass(frozen=True)
class Worker:
    phase: str = "ready"
    charge: int = 0
    commits: int = 0
    attempts: int = 0
    epoch: int = 0
    published: frozenset = frozenset()


@dataclass(frozen=True)
class World:
    mode: str = "idle"
    epoch: int = 0
    gate: int | None = None   # worker indexes; -1 is the collector
    workers: tuple = (Worker(), Worker())
    live: frozenset = frozenset({1, 2, 9})  # 9 is unrooted pressure
    swept: int = 0


def change_worker(state, i, **fields):
    workers = list(state.workers)
    workers[i] = replace(workers[i], **fields)
    return replace(state, workers=tuple(workers))


def semantic_roots(i, worker):
    # The allocator's input was consumed from its slot into a typed Builder.
    # The reference is rooted *only* through Builder/retry ownership until the
    # initialized result slot owns handle 3. Worker 1 owns an independent cell.
    if i == 0:
        return frozenset({3 if worker.phase == "done" else 1})
    return frozenset({2})


def closure(roots):
    # The freshly constructed object 3 holds typed edge 3 -> 1.
    return roots | ({1} if 3 in roots else set())


def successors(state, bug=None):
    if state.mode == "collecting":
        roots = frozenset().union(*(worker.published for worker in state.workers))
        yield "trace and sweep", replace(
            state, mode="idle", gate=None, live=state.live & closure(roots), swept=state.swept + 1)
        return

    if state.mode == "idle" and state.epoch < 2:
        yield "request collection", replace(state, mode="pending", epoch=state.epoch + 1)

    for i, worker in enumerate(state.workers):
        if state.mode == "idle" and state.gate is None and worker.phase in ("ready", "retry"):
            yield f"{i} borrow heap", change_worker(
                replace(state, gate=i), i, phase="heap", charge=1,
                attempts=worker.attempts + 1)

        if state.gate == i:
            if i == 0 and 9 in state.live:
                # Must carry only the typed Builder, no raw Ref, into the retry.
                # Request if none exists; do not await it while holding the gate.
                pending = state.mode == "pending"
                yield "allocator releases gate for collection", change_worker(
                    replace(state, mode="pending", epoch=state.epoch if pending else state.epoch + 1,
                            gate=None),
                    i, phase="retry")
            else:
                # Publishing the initialized destination and retiring the retry
                # roots occurs before borrow release. No intervening poll/GC.
                updated = state.live | ({3} if i == 0 else set())
                yield f"{i} commits once", change_worker(
                    replace(state, gate=None, live=updated), i, phase="done", commits=worker.commits + 1)

        if state.mode == "pending" and worker.epoch != state.epoch and (state.gate != i or bug == "borrow"):
            roots = semantic_roots(i, worker)
            if bug == "builder" and i == 0 and worker.phase != "done":
                roots = frozenset()
            yield f"{i} publishes epoch {state.epoch}", change_worker(
                state, i, epoch=state.epoch, published=roots)

    acknowledged = all(w.epoch == state.epoch for w in state.workers)
    if bug == "stale":
        acknowledged = all(w.epoch for w in state.workers)
    if state.mode == "pending" and acknowledged and state.gate is None:
        yield "collector owns world and heap", replace(state, mode="collecting", gate=-1)


def invariants(state):
    if state.gate in (0, 1):
        assert state.workers[state.gate].phase == "heap", "heap gate has no live owner"
        if state.mode == "pending":
            assert state.workers[state.gate].epoch < state.epoch, "worker acknowledged with a raw heap borrow"
    if state.mode == "collecting":
        assert state.gate == -1, "collector did not own the gate"
        for i, worker in enumerate(state.workers):
            assert worker.epoch == state.epoch, "collector accepted a stale view"
            assert worker.published == semantic_roots(i, worker), "collector lost a logical root"
    for i, worker in enumerate(state.workers):
        assert closure(semantic_roots(i, worker)) <= state.live, "reachable object reclaimed"
        assert worker.commits <= worker.charge <= 1, "duplicated charge or effect"
        assert worker.attempts <= (2 if i == 0 else 1), "unbounded retry"
        assert worker.phase != "done" or worker.commits == 1


def explore(bug=None):
    initial = World()
    paths = {initial: ()}
    todo = deque([initial])
    while todo:
        state = todo.popleft()
        try:
            invariants(state)
        except AssertionError as error:
            raise AssertionError(f"{error}: {paths[state]}") from error
        edges = list(successors(state, bug))
        if not edges:
            assert state.swept == 2 and all(w.phase == "done" for w in state.workers), paths[state]
        for action, new in edges:
            if new not in paths:
                paths[new] = paths[state] + (action,)
                todo.append(new)
    return paths


class HeapGateContract(unittest.TestCase):
    def test_every_interleaving_finishes_without_missing_roots(self):
        paths = explore()
        self.assertGreater(len(paths), 100)
        self.assertTrue(any(w.workers[0].attempts == 2 and w.workers[0].commits == 1 for w in paths))
        self.assertTrue(any(w.workers[0].epoch == 1 and w.workers[1].epoch == 2 for w in paths))

    def test_missing_builder_roots_have_a_witness(self):
        with self.assertRaisesRegex(AssertionError, "lost a logical root"):
            explore("builder")

    def test_acknowledging_with_an_active_borrow_has_a_witness(self):
        with self.assertRaisesRegex(AssertionError, "raw heap borrow"):
            explore("borrow")

    def test_stale_epoch_has_a_witness(self):
        with self.assertRaisesRegex(AssertionError, "stale view"):
            explore("stale")


if __name__ == "__main__":
    unittest.main()

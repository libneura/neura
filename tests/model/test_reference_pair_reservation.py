#!/usr/bin/env python3
"""Finite checks for the first proposed reference-compatible pair boundary.

Models only ordinary started children, FIFO, frozen nonworker inputs,
nontrapping private fragments and a terminal poll. It is not a VM scheduler,
and does not establish that fallible graph evaluation or deque publication
can be moved across the real scheduler boundary.
"""
from itertools import permutations, product
import unittest


def possible(reservation, queue, quantum, conditions):
    """Two fragments with positive logical charges and no other effects."""
    first, second, global_available, host_available, left_credit, right_credit = reservation
    return (len(queue) >= 2 and quantum == 1 and all(conditions)
            and first + second <= min(global_available, host_available)
            and first <= left_credit and second <= right_credit)


def reference(queue, costs, space, choose=lambda available: 0, quantum=1,
              first_fault=False):
    """Reference events at an ordinary dispatch with a bounded caller."""
    pending = list(queue)
    remaining = space
    events = []
    for cost in costs:
        if not remaining:
            break
        position = choose(pending)
        task = pending.pop(position if 0 <= position < len(pending) else 0)
        events.append(("dispatch", task))
        retired = min(cost, remaining)
        events.extend(("step", task) for _ in range(retired))
        remaining -= retired
        if first_fault or quantum != 1 or retired < cost:
            return tuple(events)
        events.append(("park", task))
        pending.append(task)
    return tuple(events)


class ReferencePairReservation(unittest.TestCase):
    def test_fifo_reservation_matches_both_turns(self):
        admitted = 0
        for queue in permutations((1, 2, 3)):
            for first, second in product((1, 2), repeat=2):
                for ceilings in product(range(5), repeat=4):
                    reservation = (first, second, *ceilings)
                    if not possible(reservation, queue, 1, (True,) * 5):
                        continue
                    a, b, *_ = queue
                    expected = (("dispatch", a),) + (("step", a),) * first + (("park", a),)
                    expected += (("dispatch", b),) + (("step", b),) * second + (("park", b),)
                    self.assertEqual(reference(queue, (first, second), min(ceilings[:2])), expected)
                    admitted += 1
        self.assertGreater(admitted, 100)

    def test_smaller_slice_or_frame_budget_cannot_precharge_peer(self):
        self.assertFalse(possible((1, 1, 2, 1, 1, 1), (1, 2), 1, (True,) * 5))
        self.assertFalse(possible((1, 2, 3, 3, 1, 1), (1, 2), 1, (True,) * 5))
        self.assertEqual(reference((1, 2), (1, 1), 1), (("dispatch", 1), ("step", 1), ("park", 1)))

    def test_reference_second_choice_not_given_by_preexisting_fifo_head(self):
        choices = iter((False, True))  # A parks after B, a legal chooser then selects A.
        chooser = lambda available: len(available) - 1 if next(choices) else 0
        self.assertEqual(reference((1, 2), (1, 1), 2, choose=chooser)[3:],
                         (("dispatch", 1), ("step", 1), ("park", 1)))
        self.assertEqual(reference((1, 2), (1, 1), 2, quantum=2), (("dispatch", 1), ("step", 1)))
        self.assertEqual(reference((1, 2), (1, 1), 2, first_fault=True), (("dispatch", 1), ("step", 1)))

    def test_every_unproven_condition_refuses_grant(self):
        for missing in range(5):
            guards = tuple(i != missing for i in range(5))
            self.assertFalse(possible((1, 1, 2, 2, 1, 1), (1, 2), 1, guards))


if __name__ == "__main__":
    unittest.main()

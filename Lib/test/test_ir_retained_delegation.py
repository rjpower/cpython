"""Generator delegation preserves behavior across leaf and suffix changes."""

import gc
import unittest
import weakref


def delegate(child):
    return (yield from child)


def chain(child, depth):
    for _ in range(depth - 1):
        child = delegate(child)
    return child


class RetainedDelegationTests(unittest.TestCase):
    def test_many_yields_and_return_value_at_bounded_depths(self):
        marker = object()

        def leaf():
            yield from range(40)
            return marker

        for depth in (1, 2, 8, 32, 64, 65):
            with self.subTest(depth=depth):
                root = chain(leaf(), depth)
                for value in range(40):
                    self.assertEqual(root.send(None), value)
                with self.assertRaises(StopIteration) as stopped:
                    next(root)
                self.assertIs(stopped.exception.value, marker)
                self.assertIsNone(root.gi_frame)

    def test_tree_left_return_parent_yield_and_right_descent(self):
        events = []

        def tree(value, depth):
            events.append(("enter", value))
            if depth:
                yield from tree(value * 2, depth - 1)
            events.append(("yield", value))
            yield value
            if depth:
                yield from tree(value * 2 + 1, depth - 1)
            events.append(("return", value))

        def expected(value, depth):
            if not depth:
                return [value]
            return (expected(value * 2, depth - 1) + [value]
                    + expected(value * 2 + 1, depth - 1))

        root = tree(1, 4)
        self.assertEqual(list(root), expected(1, 4))
        for value in range(1, 16):
            self.assertLess(events.index(("return", value * 2)),
                            events.index(("yield", value)))
            self.assertLess(events.index(("yield", value)),
                            events.index(("enter", value * 2 + 1)))

    def test_close_releases_leaf_owner_once(self):
        closed = []

        class Payload:
            pass

        def leaf():
            payload = Payload()
            reference = weakref.ref(payload)
            try:
                yield reference
                yield payload
            finally:
                closed.append("leaf")

        root = chain(leaf(), 32)
        reference = next(root)
        self.assertIsNotNone(reference())
        root.close()
        gc.collect()
        self.assertEqual(closed, ["leaf"])
        self.assertIsNone(reference())
        root.close()
        self.assertEqual(closed, ["leaf"])


if __name__ == "__main__":
    unittest.main()

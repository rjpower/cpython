"""Canonical sequence steps preserve binding, retirement and observation."""

import sys
import types
import unittest

from test.support import import_helper


_testinternalcapi = import_helper.import_module('_testinternalcapi')
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD + 10


def assert_specialized(test, function, name):
    test.assertIn(name, [word[0] for word in
                         _testinternalcapi.get_ir(function.__code__, True)])


def fresh_loop(function):
    return types.FunctionType(function.__code__.replace(), function.__globals__,
                              closure=function.__closure__)


class CanonicalIterationTests(unittest.TestCase):
    def test_values_and_exhaustion_preserve_destination(self):
        for container, handler in ((list, 'FOR_ITER_LIST'), (tuple, 'FOR_ITER_TUPLE')):
            with self.subTest(container=container):
                def loop(values, prior):
                    item = prior
                    seen = []
                    for item in values:
                        seen.append(item)
                    return item, seen

                loop = fresh_loop(loop)
                values = container((None, False, 17, -(1 << 50), 1 << 60,
                                    3.25, float('nan'), object()))
                prior = object()
                for _ in range(ROUNDS):
                    loop(values, prior)
                assert_specialized(self, loop, handler)
                result, seen = loop(values, prior)
                self.assertIs(result, values[-1])
                for actual, expected in zip(seen, values, strict=True):
                    self.assertIs(actual, expected)
                self.assertEqual(loop(container(), prior), (prior, []))

    def test_container_local_can_be_the_recipient(self):
        for container, handler in ((list, 'FOR_ITER_LIST'), (tuple, 'FOR_ITER_TUPLE')):
            with self.subTest(container=container):
                def loop(values):
                    for values in values:
                        pass
                    return values

                loop = fresh_loop(loop)
                last = object()
                values = container((1, last))
                for _ in range(ROUNDS):
                    self.assertIs(loop(values), last)
                assert_specialized(self, loop, handler)
                empty = container()
                self.assertIs(loop(empty), empty)
                self.assertIs(loop(values), last)

    def test_temporary_recipient_can_feed_unpacking(self):
        for container, handler in ((list, 'FOR_ITER_LIST'), (tuple, 'FOR_ITER_TUPLE')):
            with self.subTest(container=container):
                def loop(values):
                    total = 0
                    for left, right in values:
                        total += left + right
                    return total

                loop = fresh_loop(loop)
                values = container(((1, 2), (3, 4)))
                for _ in range(ROUNDS):
                    self.assertEqual(loop(values), 10)
                assert_specialized(self, loop, handler)
                self.assertEqual(loop(container()), 0)
                self.assertEqual(loop(values), 10)

    def test_displaced_finalizer_sees_binding_and_can_reenter(self):
        for container, handler in ((list, 'FOR_ITER_LIST'), (tuple, 'FOR_ITER_TUPLE')):
            with self.subTest(container=container):
                events = []
                first = object()

                def nested():
                    return sum((1, 2, 3))

                class Previous:
                    def __del__(self):
                        frame = sys._getframe(1)
                        events.append((frame.f_locals['item'], nested()))

                def loop(values):
                    item = Previous()
                    for item in values:
                        pass
                    return item

                loop = fresh_loop(loop)
                values = container((first,))
                for _ in range(ROUNDS):
                    self.assertIs(loop(values), first)
                assert_specialized(self, loop, handler)
                events.clear()
                self.assertIs(loop(values), first)
                self.assertEqual(events, [(first, 6)])

    def test_list_mutation_and_subclass_fallback(self):
        def loop(values, mutate):
            seen = []
            for item in values:
                seen.append(item)
                mutate(values, item)
            return seen

        def unchanged(values, item):
            pass

        for _ in range(ROUNDS):
            loop([1, 2], unchanged)
        assert_specialized(self, loop, 'FOR_ITER_LIST')

        def append_once(values, item):
            if item == 1:
                values.append(3)

        self.assertEqual(loop([1, 2], append_once), [1, 2, 3])
        self.assertEqual(loop([1, 2], lambda values, item: values.clear()), [1])

        class Reversed(list):
            def __iter__(self):
                return iter((9, 8))

        self.assertEqual(loop(Reversed([1, 2]), unchanged), [9, 8])

    def test_break_and_error_keep_the_last_committed_binding(self):
        for container, handler in ((list, 'FOR_ITER_LIST'), (tuple, 'FOR_ITER_TUPLE')):
            with self.subTest(container=container):
                def loop(values, action):
                    item = 'prior'
                    try:
                        for item in values:
                            if action == 'break':
                                break
                            if action == 'raise':
                                raise LookupError
                    except LookupError:
                        return item
                    return item

                loop = fresh_loop(loop)
                first, last = object(), object()
                values = container((first, last))
                for _ in range(ROUNDS):
                    self.assertIs(loop(values, None), last)
                assert_specialized(self, loop, handler)
                self.assertIs(loop(values, 'break'), first)
                self.assertIs(loop(values, 'raise'), first)
                self.assertEqual(loop(container(), 'raise'), 'prior')

    def test_observer_enable_disable_keeps_bindings(self):
        for container, handler in ((list, 'FOR_ITER_LIST'), (tuple, 'FOR_ITER_TUPLE')):
            with self.subTest(container=container):
                def loop(values):
                    item = 'prior'
                    for item in values:
                        pass
                    return item

                loop = fresh_loop(loop)
                values = container((11, 22))
                for _ in range(ROUNDS):
                    loop(values)
                assert_specialized(self, loop, handler)
                events = []

                def callback(code, line):
                    events.append(line)

                mon, tool = sys.monitoring, 2
                mon.use_tool_id(tool, 'canonical-iteration')
                try:
                    mon.register_callback(tool, mon.events.LINE, callback)
                    for enabled in (True, False, True):
                        events.clear()
                        mon.set_local_events(
                            tool, loop.__code__, mon.events.LINE if enabled else 0)
                        self.assertEqual(loop(values), 22)
                        self.assertEqual(loop(container()), 'prior')
                        self.assertEqual(bool(events), enabled)
                finally:
                    mon.set_local_events(tool, loop.__code__, 0)
                    mon.register_callback(tool, mon.events.LINE, None)
                    mon.free_tool_id(tool)


if __name__ == '__main__':
    unittest.main()

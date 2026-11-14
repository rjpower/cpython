"""Loop/send outcomes own their results and real continuations."""

import dis
import gc
import sys
import unittest
import weakref

from test.support import import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD + 10


def opnames(function):
    return [instruction.opname for instruction in dis.get_instructions(function)]


class SemanticCompletionTests(unittest.TestCase):
    def test_list_body_publishes_local_before_displaced_owner_reentry(self):
        def consume(factory, items):
            mutable = 0
            last = factory()
            for last in items:
                pass
            return last, mutable

        for _ in range(ROUNDS):
            self.assertEqual(consume(lambda: None, [37]), (37, 0))
        rows = _testinternalcapi.get_ir(consume.__code__, True)
        self.assertTrue(any(row[0] == "FOR_ITER_LIST" and row[1] < consume.__code__.co_nlocals
                            for row in rows))

        class Payload:
            pass

        items = [Payload()]
        reference = weakref.ref(items[0])
        events = []

        class Displaced:
            def __del__(self):
                frame = sys._getframe(1)
                while frame is not None and frame.f_code is not consume.__code__:
                    frame = frame.f_back
                if frame is None:
                    events.append("missing consumer")
                    return
                published = frame.f_locals["last"] is reference()
                frame.f_locals["mutable"] = 42
                items.clear()
                gc.collect()
                events.append((published, reference() is not None,
                               frame.f_locals["mutable"], _testinternalcapi.gc_verify()))

        result, mutable = consume(Displaced, items)
        self.assertIs(result, reference())
        self.assertEqual(mutable, 42)
        self.assertEqual(events, [(True, True, 42, [])])
        del result
        gc.collect()
        self.assertIsNone(reference())
        marker = object()
        self.assertEqual(consume(lambda: marker, []), (marker, 0))

    def test_monitored_generator_for_completion(self):
        item, returned = object(), object()

        def source():
            yield item
            return returned

        def consume():
            last = None
            for last in source():
                pass
            return last

        monitoring, tool = sys.monitoring, 4
        monitoring.use_tool_id(tool, 'generator completion decoder')
        self.addCleanup(monitoring.free_tool_id, tool)
        self.addCleanup(monitoring.register_callback, tool,
                        monitoring.events.STOP_ITERATION, None)
        self.addCleanup(monitoring.set_local_events, tool, consume.__code__, 0)
        stopped = []

        def on_stop(code, offset, exception):
            self.assertIs(code, consume.__code__)
            word = _testinternalcapi.get_ir(code, True)[offset]
            self.assertEqual(word[0], 'INSTRUMENTED_FOR_ITER')
            self.assertIs(type(exception), StopIteration)
            self.assertIs(exception.value, returned)
            stopped.append(offset)

        monitoring.register_callback(tool, monitoring.events.STOP_ITERATION,
                                     on_stop)
        for warm in (0, ROUNDS):
            with self.subTest(warm=warm):
                monitoring.set_local_events(tool, consume.__code__, 0)
                for _ in range(warm):
                    self.assertIs(consume(), item)
                stopped.clear()
                monitoring.set_local_events(tool, consume.__code__,
                                             monitoring.events.STOP_ITERATION)
                self.assertIs(consume(), item)
                self.assertEqual(len(stopped), 1)

    def test_for_iter_preserves_last_local_on_generator_return(self):
        item = object()
        returned = object()

        def source():
            yield item
            return returned

        def consume():
            last = None
            for last in source():
                pass
            return last

        for _ in range(ROUNDS):
            self.assertIs(consume(), item)
        self.assertNotIn("END_FOR", opnames(consume))
        self.assertNotIn("POP_ITER", opnames(consume))

    def test_native_for_iter_outcomes(self):
        class Iterator:
            def __init__(self):
                self.index = 0

            def __iter__(self):
                return self

            def __next__(self):
                self.index += 1
                if self.index == 4:
                    raise StopIteration("not a loop item")
                return self.index

        def consume(values):
            total = 0
            last = None
            for last in values:
                total += last
            return total, last

        for factory in (lambda: [1, 2, 3], lambda: (1, 2, 3),
                        lambda: range(1, 4), Iterator):
            with self.subTest(factory=factory):
                for _ in range(ROUNDS):
                    self.assertEqual(consume(factory()), (6, 3))
        self.assertEqual(consume([]), (0, None))
        self.assertNotIn("END_FOR", opnames(consume))
        self.assertNotIn("POP_ITER", opnames(consume))

    def test_send_completion_separate_from_yield_recipient(self):
        marker = object()

        def inner():
            yield "ready"
            return marker

        def outer():
            completed = yield from inner()
            return completed

        for _ in range(ROUNDS):
            generator = outer()
            self.assertEqual(next(generator), "ready")
            with self.assertRaises(StopIteration) as stopped:
                generator.send(None)
            self.assertIs(stopped.exception.value, marker)
        self.assertNotIn("END_SEND", opnames(outer))

    def test_cleanup_throw_completes_same_send_result(self):
        marker = object()

        class Delegate:
            def __iter__(self):
                return self

            def __next__(self):
                return "ready"

            def throw(self, *exception):
                raise StopIteration(marker)

        def outer():
            result = yield from Delegate()
            return result

        generator = outer()
        self.assertEqual(next(generator), "ready")
        with self.assertRaises(StopIteration) as stopped:
            generator.throw(ValueError("injected"))
        self.assertIs(stopped.exception.value, marker)
        self.assertNotIn("END_SEND", opnames(outer))

    def test_ignored_resume_input_and_created_send_validation(self):
        def ignore():
            yield "first"
            yield "second"

        generator = ignore()
        self.assertEqual(generator.gi_frame.f_code, ignore.__code__)
        with self.assertRaisesRegex(TypeError, "just-started generator"):
            generator.send(object())
        self.assertEqual(next(generator), "first")
        self.assertEqual(generator.send(object()), "second")
        with self.assertRaises(StopIteration):
            generator.send(object())
        self.assertNotIn("POP_TOP", opnames(ignore))

    def test_init_cleanup_real_continuation(self):
        class Normal:
            def __init__(self, value):
                self.value = value

        class Invalid:
            def __init__(self):
                return 17

        for _ in range(ROUNDS):
            self.assertEqual(Normal(31).value, 31)
            with self.assertRaisesRegex(TypeError, "__init__.*return None"):
                Invalid()


if __name__ == "__main__":
    unittest.main()

"""Frame ownership at normal and exceptional generator completion."""

import gc
import sys
import unittest
import weakref

from test.support import gc_collect


class Pause:
    def __await__(self):
        yield None


def last(*values):
    return values[-1]


class GeneratorCompletionTests(unittest.TestCase):
    def test_normal_result_aliases_closure_local(self):
        class Value:
            pass

        def generator(value):
            def closure():
                return value
            yield None
            return last(value, value, value, value, value, value,
                        value, value, value, value, value, closure())

        async def coroutine(value):
            def closure():
                return value
            await Pause()
            return last(value, value, value, value, value, value,
                        value, value, value, value, value, closure())

        for factory in (generator, lambda value: coroutine(value).__await__()):
            with self.subTest(factory=factory):
                value = Value()
                ref = weakref.ref(value)
                iterator = factory(value)
                del value
                self.assertIsNone(next(iterator))
                with self.assertRaises(StopIteration) as stopped:
                    next(iterator)
                result = stopped.exception.value
                self.assertIs(result, ref())
                del iterator, stopped, result
                gc_collect()
                self.assertIsNone(ref())

    def test_escaped_completed_frame_retains_locals(self):
        class Value:
            pass

        def generator():
            value = Value()
            yield sys._getframe()
            return value

        iterator = generator()
        frame = next(iterator)
        with self.assertRaises(StopIteration) as stopped:
            next(iterator)
        value = stopped.exception.value
        ref = weakref.ref(value)
        self.assertIs(frame.f_locals["value"], value)
        self.assertIsNone(iterator.gi_frame)
        del iterator, stopped, value
        gc_collect()
        self.assertIsNotNone(ref())
        frame.clear()
        gc_collect()
        self.assertIsNone(ref())

    def test_normal_local_retirement_can_reenter(self):
        events = []

        def inner():
            yield 17

        class Owner:
            def __del__(self):
                events.append(list(inner()))
                gc.collect()

        def generator():
            owner = Owner()
            yield None
            return 42

        iterator = generator()
        next(iterator)
        with self.assertRaises(StopIteration) as stopped:
            next(iterator)
        self.assertEqual(stopped.exception.value, 42)
        self.assertEqual(events, [[17]])
        self.assertIsNone(iterator.gi_frame)

    def test_suspended_expression_owners_close_throw_and_unwind(self):
        class Value:
            pass

        def fail(*values):
            raise TypeError("unwind")

        for action in ("close", "throw", "unwind"):
            with self.subTest(action=action):
                references = []

                def capture(value):
                    references.append(weakref.ref(value))
                    return value

                def suspended():
                    # The first argument owns scratch across suspension.
                    finish(capture(Value()), (yield None))

                finish = fail if action == "unwind" else last
                iterator = suspended()
                next(iterator)
                self.assertIsNotNone(references[0]())
                if action == "close":
                    iterator.close()
                elif action == "throw":
                    with self.assertRaisesRegex(ValueError, "stop"):
                        iterator.throw(ValueError("stop"))
                else:
                    # Resume the expression, then unwind its enclosing call.
                    with self.assertRaises(TypeError):
                        iterator.send(Value())
                del iterator
                gc_collect()
                self.assertIsNone(references[0]())

    def test_suspended_coroutine_scratch_close(self):
        class Value:
            pass

        references = []

        def capture(value):
            references.append(weakref.ref(value))
            return value

        async def coroutine():
            last(capture(Value()), await Pause())

        pending = coroutine()
        iterator = pending.__await__()
        self.assertIsNone(next(iterator))
        self.assertIsNotNone(references[0]())
        pending.close()
        del pending, iterator
        gc_collect()
        self.assertIsNone(references[0]())


if __name__ == "__main__":
    unittest.main()

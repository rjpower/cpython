"""Delegation keeps ordinary exception, alias and collection behavior."""

import sys
import textwrap
import unittest
import weakref

from test import support
from test.support import threading_helper
from test.support.script_helper import assert_python_ok


def delegate(child):
    return (yield from child)


def chain(child, depth):
    for _ in range(depth - 1):
        child = delegate(child)
    return child


class RetainedDelegationLifecycleTests(unittest.TestCase):
    @support.requires_subprocess()
    def test_recursion_failure_and_handled_exception_recover(self):
        source = textwrap.dedent("""
            import sys

            sys.setrecursionlimit(160)
            closed = []
            active = LookupError('active leaf exception')

            def delegate(child):
                return (yield from child)

            def nested(depth):
                if depth:
                    return nested(depth - 1)
                return sys.exception()

            def leaf():
                try:
                    yield 'ready'
                    try:
                        raise active
                    except LookupError as error:
                        try:
                            nested(160)
                        except RecursionError:
                            pass
                        else:
                            raise AssertionError('ordinary leaf call did not overflow')
                        assert sys.exception() is error
                        assert nested(4) is error
                        yield 'handled'
                        assert sys.exception() is error
                    yield 'after'
                    nested(160)
                finally:
                    closed.append('leaf')

            members = [leaf()]
            for _ in range(31):
                members.append(delegate(members[-1]))
            root = members[-1]

            def resume(depth):
                if depth:
                    return resume(depth - 1)
                return next(root)

            try:
                assert next(root) == 'ready'
                assert resume(30) == 'handled'
                assert resume(30) == 'after'
                try:
                    resume(140)
                except RecursionError:
                    pass
                else:
                    raise AssertionError('ordinary leaf call did not overflow')
            finally:
                for member in members:
                    member.close()
            assert closed == ['leaf'], closed
            assert nested(80) is None
        """)
        assert_python_ok("-c", source)

    def test_root_non_none_send_and_throw_preserve_identity(self):
        class Signal(Exception):
            pass

        incoming = object()
        returned = object()
        signal = Signal("root throw")
        closed = []

        def leaf():
            try:
                value = yield "ready"
                yield value
                try:
                    yield "before throw"
                except Signal as error:
                    self.assertIs(sys.exception(), signal)
                    yield error
                    self.assertIs(sys.exception(), signal)
                return returned
            finally:
                closed.append("leaf")

        root = chain(leaf(), 8)
        try:
            self.assertEqual(next(root), "ready")
            self.assertIs(root.send(incoming), incoming)
            self.assertEqual(next(root), "before throw")
            self.assertIs(root.throw(signal), signal)
            with self.assertRaises(StopIteration) as stopped:
                next(root)
            self.assertIs(stopped.exception.value, returned)
        finally:
            root.close()
        self.assertEqual(closed, ["leaf"])

    def test_interior_close_finishes_outer_delegation_once(self):
        closed = []

        def leaf():
            try:
                yield "ready"
                yield "unreached"
            finally:
                closed.append("leaf")

        interior = chain(leaf(), 4)
        root = chain(interior, 5)
        try:
            self.assertEqual(next(root), "ready")
            interior.close()
            self.assertEqual(closed, ["leaf"])
            with self.assertRaises(StopIteration) as stopped:
                next(root)
            self.assertIsNone(stopped.exception.value)
            interior.close()
        finally:
            root.close()
        self.assertEqual(closed, ["leaf"])

    def test_shared_receiver_alternates_between_roots(self):
        closed = []

        def leaf():
            try:
                yield from range(4)
            finally:
                closed.append("leaf")

        # The shared receiver itself has the transparent delegation shape,
        # even if the leaf's finally excludes it from retained admission.
        shared = delegate(leaf())
        first = chain(shared, 8)
        second = chain(shared, 8)
        try:
            self.assertEqual(next(first), 0)
            self.assertEqual(next(second), 1)
            self.assertEqual(next(first), 2)
        finally:
            first.close()
            second.close()
            shared.close()
        self.assertEqual(closed, ["leaf"])

    def test_generator_receiver_cycle_rejects_reentry(self):
        def receiver(index):
            yield index
            yield from receivers[1 - index]

        receivers = [receiver(0), receiver(1)]
        root = chain(receivers[0], 8)
        try:
            self.assertEqual(next(root), 0)
            self.assertEqual(next(root), 1)
            with self.assertRaises(ValueError):
                next(root)
        finally:
            root.close()
            for member in receivers:
                member.close()
        for member in receivers:
            with self.assertRaises(StopIteration):
                next(member)

    def test_cyclic_receivers_collect_with_interior_created_first(self):
        closed = []
        finalized = []

        class Payload:
            def __del__(self):
                finalized.append("payload")

        def leaf(holder, payload):
            try:
                yield "ready"
                yield holder, payload
            finally:
                closed.append("leaf")

        # Match the interior-before-root GC ordering fixture in test_yield_from.
        # The holder closes an ordinary owner cycle without publishing frames.
        with support.disable_gc():
            holder = {}
            payload = Payload()
            payload_reference = weakref.ref(payload)
            leaf_generator = leaf(holder, payload)
            members = [leaf_generator]
            for _ in range(7):
                members.append(delegate(members[-1]))
            root = members[-1]
            holder["root"] = root
            references = tuple(weakref.ref(member) for member in members)
            self.assertEqual(next(root), "ready")
            del root, members, leaf_generator, holder, payload
            support.gc_collect()
        self.assertTrue(all(reference() is None for reference in references))
        self.assertIsNone(payload_reference())
        self.assertEqual(closed, ["leaf"])
        self.assertEqual(finalized, ["payload"])

    def test_child_retirement_finalizer_rejects_parent_reentry(self):
        aliases = []
        observed = []

        class Payload:
            def __del__(self):
                parent = aliases[0]
                observed.append(("running", parent.gi_running))
                try:
                    next(parent)
                except ValueError:
                    observed.append(("rejected", True))
                else:
                    observed.append(("rejected", False))

        def left():
            payload = Payload()
            yield "left"
            return "left result"

        def right():
            yield "right"
            return "done"

        def parent():
            result = yield from left()
            yield "own", result
            return (yield from right())

        interior = parent()
        aliases.append(interior)
        root = chain(interior, 8)
        try:
            self.assertEqual(next(root), "left")
            self.assertEqual(next(root), ("own", "left result"))
            self.assertEqual(observed, [("running", True), ("rejected", True)])
            self.assertEqual(next(root), "right")
            with self.assertRaises(StopIteration) as stopped:
                next(root)
            self.assertEqual(stopped.exception.value, "done")
        finally:
            root.close()
        self.assertEqual(observed, [("running", True), ("rejected", True)])

    def test_leaf_exposes_and_updates_interior_locals(self):
        original = object()
        replacement = object()

        def leaf():
            yield "ready"
            frame = interior.gi_frame
            self.assertIs(frame.f_locals["marker"], original)
            frame.f_locals["marker"] = replacement
            yield "exposed"

        def parent(child, marker):
            yield from child
            yield marker

        interior = parent(leaf(), original)
        root = chain(interior, 8)
        try:
            self.assertEqual(next(root), "ready")
            self.assertEqual(next(root), "exposed")
            self.assertIs(next(root), replacement)
            with self.assertRaises(StopIteration):
                next(root)
        finally:
            root.close()

    def test_trace_enabled_inside_leaf_sees_resumed_parent_yields(self):
        seen = []

        def trace(frame, event, value):
            if (event == "return" and frame.f_code is delegate.__code__
                    and value == "traced"):
                seen.append(value)
            return trace

        def leaf():
            yield "before"
            sys.settrace(trace)
            yield "enabled"
            yield "traced"

        previous_trace = sys.gettrace()
        root = chain(leaf(), 8)
        try:
            self.assertEqual(next(root), "before")
            self.assertEqual(next(root), "enabled")
            self.assertEqual(next(root), "traced")
        finally:
            sys.settrace(previous_trace)
            root.close()
        self.assertEqual(seen, ["traced"] * 7)

    @threading_helper.requires_working_threading()
    def test_profile_change_materializes_parked_owner(self):
        import threading

        ready = threading.Event()
        release = threading.Event()
        values = []
        returned = []
        failures = []
        seen = []
        result = object()

        def profile(frame, event, value):
            if (event == "return" and frame.f_code is delegate.__code__
                    and value == "profiled"):
                seen.append(value)

        def leaf():
            yield "warm"
            ready.set()
            if not release.wait(support.SHORT_TIMEOUT):
                raise TimeoutError("parked generator was not released")
            yield "profiled"
            return result

        def run_worker():
            try:
                root = chain(leaf(), 8)
                try:
                    values.append(next(root))
                    values.append(next(root))
                    with self.assertRaises(StopIteration) as stopped:
                        next(root)
                    returned.append(stopped.exception.value)
                finally:
                    root.close()
            except BaseException as error:
                failures.append(error)

        previous_thread_profile = threading.getprofile()
        previous_main_profile = sys.getprofile()
        worker = threading.Thread(target=run_worker, daemon=True)
        worker.start()
        try:
            self.assertTrue(ready.wait(support.SHORT_TIMEOUT))
            threading.setprofile_all_threads(profile)
        finally:
            release.set()
            try:
                worker.join(support.SHORT_TIMEOUT)
            finally:
                try:
                    threading.setprofile_all_threads(previous_thread_profile)
                finally:
                    sys.setprofile(previous_main_profile)
        self.assertFalse(worker.is_alive())
        self.assertEqual(failures, [])
        self.assertEqual(values, ["warm", "profiled"])
        self.assertEqual(returned, [result])
        self.assertEqual(seen, ["profiled"] * 7)


if __name__ == "__main__":
    unittest.main()

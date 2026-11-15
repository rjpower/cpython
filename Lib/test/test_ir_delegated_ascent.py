"""Owners and observations across checked delegated-yield ascent.

Release GIL builds without DTrace can compose these chains. Debug builds
exercise the ordinary fallback; native diagnostics establish actual hop counts.
"""

import gc
import sys
import types
import unittest
import weakref

from test.support import import_helper
from test.test_ir_admission import replace_word


_testinternalcapi = import_helper.import_module("_testinternalcapi")


def delegate(child):
    return (yield from child)


def chain(child, depth):
    nodes = [child]
    for _ in range(depth):
        nodes.append(delegate(nodes[-1]))
    return nodes


def exchange(marker, seen):
    try:
        raise LookupError("handled in leaf")
    except LookupError as handled:
        received = yield marker
        seen.append((received, sys.exception() is handled))
        yield received
        return received


async def await_child(child):
    return await child


class DelegatedAscentTests(unittest.TestCase):
    def assert_suspended_chain(self, nodes):
        self.assertIsNone(nodes[0].gi_yieldfrom)
        for parent, child in zip(nodes[1:], nodes):
            self.assertIs(parent.gi_yieldfrom, child)
            self.assertIs(parent.gi_frame.f_locals["child"], child)

    def test_warm_chains_identity_send_exception_and_completion(self):
        rows = _testinternalcapi.get_ir(delegate.__code__)
        self.assertTrue(any(row[0] == "YIELD_DELEGATED" and row[1] == row[2]
                            for row in rows))
        for depth in (2, 8, 40):
            with self.subTest(depth=depth):
                for _ in range(32):
                    marker, sent = object(), object()
                    seen = []
                    nodes = chain(exchange(marker, seen), depth)
                    outer = nodes[-1]
                    try:
                        self.assertIs(next(outer), marker)
                        self.assert_suspended_chain(nodes)
                        self.assertIsNone(sys.exception())
                        self.assertIs(outer.send(sent), sent)
                        self.assertEqual(seen, [(sent, True)])
                        self.assert_suspended_chain(nodes)
                        with self.assertRaises(StopIteration) as stopped:
                            next(outer)
                        self.assertIs(stopped.exception.value, sent)
                        self.assertTrue(all(node.gi_frame is None for node in nodes))
                    finally:
                        outer.close()

    def test_nested_await_identity_send_and_suspended_receivers(self):
        rows = _testinternalcapi.get_ir(await_child.__code__)
        self.assertTrue(any(row[0] == "YIELD_DELEGATED" for row in rows))
        marker, sent = object(), object()

        @types.coroutine
        def pause():
            return (yield marker)

        for _ in range(32):
            nodes = [pause()]
            for _ in range(8):
                nodes.append(await_child(nodes[-1]))
            try:
                self.assertIs(nodes[-1].send(None), marker)
                for parent, child in zip(nodes[1:], nodes):
                    self.assertIs(parent.cr_await, child)
                    self.assertIs(parent.cr_frame.f_locals["child"], child)
                with self.assertRaises(StopIteration) as stopped:
                    nodes[-1].send(sent)
                self.assertIs(stopped.exception.value, sent)
            finally:
                nodes[-1].close()

    def test_throw_and_close_each_frame(self):
        for depth in (2, 8, 40):
            closed = []
            marker = object()

            def leaf():
                try:
                    try:
                        yield marker
                    except ValueError as error:
                        yield error
                finally:
                    closed.append(True)

            nodes = chain(leaf(), depth)
            outer = nodes[-1]
            try:
                self.assertIs(next(outer), marker)
                error = ValueError("sent through chain")
                self.assertIs(outer.throw(error), error)
                self.assert_suspended_chain(nodes)
            finally:
                outer.close()
            self.assertEqual(closed, [True])
            self.assertTrue(all(node.gi_frame is None for node in nodes))

    def test_aliased_cycle_survives_then_abandoned_chain_collects(self):
        class Payload:
            pass

        for _ in range(32):
            marker = Payload()
            marker.cycle = marker
            seen = []
            nodes = chain(exchange(marker, seen), 8)
            refs = [weakref.ref(node) for node in nodes]
            marker_ref = weakref.ref(marker)
            outer = nodes[-1]
            try:
                self.assertIs(next(outer), marker)
                self.assertIs(outer.send(marker), marker)
                gc.collect()
                self.assertIs(marker_ref(), marker)
                self.assert_suspended_chain(nodes)
            finally:
                del outer, nodes, marker, seen
            gc.collect()
            self.assertIsNone(marker_ref())
            self.assertTrue(all(ref() is None for ref in refs))

    def test_finalizer_reentry_after_final_publication(self):
        seen = []
        nodes = None

        class Result:
            def __del__(self):
                seen.append([node.gi_yieldfrom for node in nodes[1:]])
                try:
                    next(nodes[-1])
                except StopIteration:
                    seen.append("completed")
                gc.collect()

        def leaf():
            yield Result()

        nodes = chain(leaf(), 8)
        try:
            result = next(nodes[-1])
            self.assert_suspended_chain(nodes)
            del result
            gc.collect()
            self.assertEqual(seen, [nodes[:-1], "completed"])
            self.assertTrue(all(node.gi_frame is None for node in nodes))
        finally:
            nodes[-1].close()

    def test_custom_iterator_fallback(self):
        class Iterator:
            def __init__(self, child):
                self.child = child

            def __iter__(self):
                return self

            def __next__(self):
                return next(self.child)

            def send(self, value):
                return self.child.send(value)

            def close(self):
                self.child.close()

        seen = []
        marker, sent = object(), object()
        leaf = exchange(marker, seen)
        nodes = chain(Iterator(leaf), 8)
        try:
            self.assertIs(next(nodes[-1]), marker)
            self.assertIs(nodes[-1].send(sent), sent)
            with self.assertRaises(StopIteration) as stopped:
                next(nodes[-1])
            self.assertIs(stopped.exception.value, sent)
            self.assertEqual(seen, [(sent, True)])
        finally:
            nodes[-1].close()

    def test_monitoring_enabled_in_leaf_observes_every_parent(self):
        monitoring = sys.monitoring
        tool = monitoring.PROFILER_ID
        event = monitoring.events.PY_YIELD
        seen = []
        marker = object()
        monitoring.use_tool_id(tool, "delegated-ascent")

        def callback(code, offset, value):
            self.assertIs(code, delegate.__code__)
            seen.append(value)

        def leaf():
            monitoring.set_local_events(tool, delegate.__code__, event)
            yield marker

        nodes = chain(leaf(), 8)
        monitoring.register_callback(tool, event, callback)
        try:
            self.assertIs(next(nodes[-1]), marker)
            self.assertEqual(seen, [marker] * 8)
            self.assert_suspended_chain(nodes)
        finally:
            nodes[-1].close()
            monitoring.set_local_events(tool, delegate.__code__, 0)
            monitoring.register_callback(tool, event, None)
            monitoring.free_tool_id(tool)

    def test_trace_and_profile_observe_parent_returns(self):
        for setter in (sys.settrace, sys.setprofile):
            seen = []
            marker = object()

            def observer(frame, event, arg):
                if frame.f_code is delegate.__code__ and event == "return":
                    seen.append(arg)
                return observer

            nodes = chain(exchange(marker, []), 8)
            setter(observer)
            try:
                self.assertIs(next(nodes[-1]), marker)
            finally:
                setter(None)
                nodes[-1].close()
            self.assertEqual(seen, [marker] * 8)

    def test_constructed_recipient_or_receiver_mismatch_rejected(self):
        code = delegate.__code__
        rows = _testinternalcapi.get_ir(code)
        site = next(index for index, row in enumerate(rows)
                    if row[0] == "YIELD_DELEGATED")
        name, dst, outgoing, unused, receiver = rows[site]
        for replacement in ((name, receiver, outgoing, unused, receiver),
                            (name, dst, receiver, unused, receiver)):
            with self.subTest(replacement=replacement):
                with self.assertRaisesRegex(ValueError, "delegated suspension operands"):
                    code.replace(co_code=replace_word(code, site, replacement),
                                 co_exceptiontable=code.co_exceptiontable)


if __name__ == "__main__":
    unittest.main()

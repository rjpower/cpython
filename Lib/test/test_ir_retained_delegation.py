"""Generator delegation preserves behavior across leaf and suffix changes."""

import gc
import inspect
import unittest
import weakref

import _testinternalcapi
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import encoded


def delegate(child):
    return (yield from child)


def chain(child, depth):
    for _ in range(depth - 1):
        child = delegate(child)
    return child


class RetainedDelegationTests(unittest.TestCase):
    def test_pep479_keeps_exception_and_real_delegation_traceback(self):
        stopped = StopIteration("leaf return error")

        def leaf():
            yield "ready"
            raise stopped

        root = chain(leaf(), 8)
        self.assertEqual(next(root), "ready")
        try:
            next(root)
        except RuntimeError as error:
            self.assertIs(error.__cause__, stopped)
            self.assertIs(error.__context__, stopped)
            names = []
            traceback = error.__traceback__
            while traceback is not None:
                names.append(traceback.tb_frame.f_code.co_name)
                traceback = traceback.tb_next
            self.assertEqual(names.count("delegate"), 7)
            self.assertEqual(stopped.__traceback__.tb_frame.f_code.co_name, "leaf")
        else:
            self.fail("StopIteration escaping the leaf was not converted")
        self.assertIsNone(root.gi_frame)

    def test_native_frame_readers_before_publication(self):
        marker = object()

        def leaf():
            yield 1
            yield 2
            return marker

        for selector in ("code", "lasti", "line"):
            with self.subTest(selector=selector):
                root = chain(leaf(), 8)
                self.addCleanup(root.close)
                self.assertEqual(next(root), 1)
                result = _testinternalcapi.generator_iframe_read(root, selector)
                frame = root.gi_frame
                expected = {
                    "code": frame.f_code,
                    "lasti": frame.f_lasti,
                    "line": frame.f_lineno,
                }[selector]
                self.assertEqual(result, expected)
                self.assertEqual(next(root), 2)
                with self.assertRaises(StopIteration) as stopped:
                    next(root)
                self.assertIs(stopped.exception.value, marker)

    def test_public_images_share_transparent_loop_proof(self):
        expected = _testinternalcapi.get_ir_delegation_loops(delegate.__code__)
        self.assertEqual(len(expected), 1)
        words = _testinternalcapi.get_ir(delegate.__code__)
        (send, suspended, resumed, backedge,
         receiver, transfer, incoming, authority) = expected[0]
        self.assertEqual([words[i][0] for i in (send, suspended, resumed, backedge)],
                         ["SEND", "YIELD_DELEGATED", "RESUME",
                          "JUMP_BACKWARD_NO_INTERRUPT"])
        self.assertEqual(transfer, incoming)
        self.assertNotEqual(receiver, transfer)
        self.assertEqual(authority, "null-control")
        for code in routes(delegate.__code__):
            with self.subTest(code=code):
                self.assertEqual(_testinternalcapi.get_ir_delegation_loops(code),
                                 expected)

    def test_nonreturning_backedge_declines_optional_proof(self):
        code = delegate.__code__
        rows = _testinternalcapi.get_ir_delegation_loops(code)
        self.assertEqual(len(rows), 1)
        words = _testinternalcapi.get_ir(code)
        backedge = rows[0][3]
        # A self-loop is valid code to inspect, but never execute. It no
        # longer resumes the SEND that supplied the delegated receiver.
        words[backedge] = ("JUMP_BACKWARD_NO_INTERRUPT", 0, 0,
                           backedge & 4095, backedge >> 12)
        changed = code.replace(co_code=encoded(words), co_linetable=b"",
                               co_exceptiontable=b"")
        for image in routes(changed):
            self.assertEqual(_testinternalcapi.get_ir_delegation_loops(image), [])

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

    def test_member_state_and_frame_publication(self):
        members = []

        def leaf():
            for member in members:
                self.assertTrue(member.gi_running)
                self.assertFalse(member.gi_suspended)
                self.assertEqual(inspect.getgeneratorstate(member), "GEN_RUNNING")
            yield "first"
            yield "second"

        members.append(leaf())
        for _ in range(7):
            members.append(delegate(members[-1]))
        root = members[-1]
        self.assertEqual(next(root), "first")
        for index, member in enumerate(members):
            self.assertFalse(member.gi_running)
            self.assertTrue(member.gi_suspended)
            self.assertEqual(inspect.getgeneratorstate(member), "GEN_SUSPENDED")
            self.assertIs(member.gi_yieldfrom,
                          members[index - 1] if index else None)
        frame = members[3].gi_frame
        self.assertIs(frame.f_locals["child"], members[2])
        self.assertIs(frame.f_generator, members[3])
        self.assertEqual(next(root), "second")
        root.close()
        self.assertEqual(inspect.getgeneratorstate(root), "GEN_CLOSED")
        self.assertIsNone(root.gi_frame)

    def test_interior_send_and_throw(self):
        class Signal(Exception):
            pass

        marker = object()
        closed = []

        def leaf():
            try:
                incoming = yield "ready"
                yield incoming
                try:
                    yield "before throw"
                except Signal:
                    yield "handled"
                return marker
            finally:
                closed.append("leaf")

        interior = chain(leaf(), 4)
        root = chain(interior, 5)
        self.assertEqual(next(root), "ready")
        self.assertEqual(interior.send("sent"), "sent")
        self.assertEqual(next(root), "before throw")
        self.assertEqual(interior.throw(Signal), "handled")
        with self.assertRaises(StopIteration) as stopped:
            next(root)
        self.assertIs(stopped.exception.value, marker)
        self.assertEqual(closed, ["leaf"])

    def test_root_weakref_callback_can_resume_interior(self):
        events = []

        def leaf():
            try:
                yield "first"
                yield "callback yield"
            finally:
                events.append("closed")

        interior = leaf()
        root = delegate(interior)
        reference = weakref.ref(root, lambda ref: events.append(next(interior)))
        self.assertEqual(next(root), "first")
        del root
        gc.collect()
        self.assertIsNone(reference())
        self.assertEqual(events, ["callback yield", "closed"])


if __name__ == "__main__":
    unittest.main()

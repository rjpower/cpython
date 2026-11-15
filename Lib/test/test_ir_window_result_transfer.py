"""Input spans and independently committed builder results."""

import gc
import marshal
import sys
import types
import unittest

import _testinternalcapi
from test.test_ir_admission import construct
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import encoded, make_code


class WindowResultTransferTests(unittest.TestCase):
    def assert_rejected(self, code, words, message):
        replacement = encoded(words)
        for route in (construct, lambda co, **kw: co.replace(**kw)):
            with self.assertRaisesRegex(ValueError, message):
                route(code, co_code=replacement)
        payload = marshal.dumps(code)
        self.assertEqual(payload.count(code.co_code), 1)
        with self.assertRaisesRegex(ValueError, message):
            marshal.loads(payload.replace(code.co_code, replacement, 1))

    def test_only_actual_local_or_discard_moves_empty_the_source(self):
        for count in (0, 2):
            for destination in (0, 4095):
                with self.subTest(count=count, destination=destination):
                    words = [("POP_TOP", 4)]
                    words.extend(("LOAD_CONST", 2 + i) for i in range(count))
                    producer = len(words)
                    words.extend((("BUILD_LIST", destination, 2, count, 0),
                                  ("LOAD_CONST", 1),
                                  ("CALL_NO_SELF", 1, 1, 0, 0),
                                  ("RETURN_VALUE", 1)))
                    code = make_code(words, slots=6, locals=("local",))
                    for admitted in routes(code):
                        self.assertEqual(_testinternalcapi.get_ir(admitted, True),
                                         _testinternalcapi.get_ir(code))
                    bad = words.copy()
                    bad[producer] = ("BUILD_LIST", 2, 2, count, 0)
                    self.assert_rejected(code, bad, "virtual call input")
                    bad[producer] = ("BUILD_LIST", 3, 2, count, 0)
                    self.assert_rejected(code, bad, "child clobber home")
                    bad = words.copy()
                    bad[0] = ("LOAD_CONST", 4)
                    self.assert_rejected(code, bad, "child clobber home")

    def test_parallel_empty_list_assignment_then_call(self):
        def prepare(predicate):
            first, second = [], []
            return predicate(first, second)

        rows = _testinternalcapi.get_ir(prepare.__code__)
        self.assertTrue(any(row[0] == "BUILD_LIST" and
                            row[1] < prepare.__code__.co_nlocals for row in rows))
        for admitted in routes(prepare.__code__):
            function = types.FunctionType(admitted, globals())
            for _ in range(20):
                first, second = function(lambda a, b: (a, b))
                self.assertEqual(first, [])
                self.assertEqual(second, [])
                self.assertIsNot(first, second)

    def test_empty_local_result_has_no_scratch_output(self):
        def two_empty():
            first, second = [], []
            return first

        # Selected57 needed two scratch cells: the second empty builder's
        # local result still reserved a fictitious output above the first.
        self.assertEqual(two_empty.__code__.co_stacksize, 1)
        rows = _testinternalcapi.get_ir(two_empty.__code__)
        self.assertEqual(sum(row[0] == "BUILD_LIST" for row in rows), 2)
        self.assertTrue(any(row[0] == "BUILD_LIST" and row[1] == 1 and
                            row[2] == two_empty.__code__.co_nlocals + 1
                            for row in rows))
        for admitted in routes(two_empty.__code__):
            function = types.FunctionType(admitted, globals())
            first, other = function(), function()
            self.assertEqual(first, [])
            self.assertIsNot(first, other)

    def test_builder_recipient_reuses_a_physically_drained_call_argument(self):
        for builder in ("BUILD_LIST", "BUILD_TUPLE"):
            words = [("LOAD_CONST", 0), ("LOAD_CONST", 2),
                     ("CALL_NO_SELF", 4095, 0, 1, 0),
                     ("IR_JUMP", 0, 0, 4), (builder, 2, 6, 0, 0),
                     ("RETURN_VALUE", 2)]
            # Admission reasons about ownership independently of callability.
            # S2 is an actual argument drained by CALL, not its unused tail.
            code = make_code(words, slots=6)
            for admitted in routes(code):
                self.assertEqual(admitted.co_code, code.co_code)
            bad = words.copy()
            bad[3] = ("LOAD_CONST", 2)
            self.assert_rejected(code, bad, "unproved result recipient")
            # The unused tail has positive logical vacancy but no physical
            # NULL proof. A fresh write may use it; a preceding read may not.
            tail = words.copy()
            tail[4] = (builder, 4, 6, 0, 0)
            tail[5] = ("RETURN_VALUE", 4)
            tail_code = make_code(tail, slots=6)
            for admitted in routes(tail_code):
                self.assertEqual(admitted.co_code, tail_code.co_code)
            bad = tail.copy()
            bad[3] = ("COPY", 4, 1)
            self.assert_rejected(tail_code, bad, "reads unavailable scratch")

            # An opaque producer's touched result has no positive NO_HOME
            # fact. It cannot supply the fresh-write capability.
            words = [("LOAD_CONST", 4), ("POP_TOP", 4),
                     (builder, 4, 6, 0, 0), ("RETURN_VALUE", 4)]
            code = make_code(words, slots=6)
            bad = words.copy()
            bad[1] = ("GET_ITER", 4, 4, 0)
            self.assert_rejected(code, bad, "unproved result recipient")

        def prepare(fn, value):
            fn(value)
            first, second = [], []
            return first, second

        for admitted in routes(prepare.__code__):
            function = types.FunctionType(admitted, globals())
            for _ in range(20):
                first, second = function(lambda value: None, object())
                self.assertEqual((first, second), ([], []))
                self.assertIsNot(first, second)

    def test_builder_results_are_independent_of_the_input_span(self):
        for builder, expected in (("BUILD_LIST", list), ("BUILD_TUPLE", tuple)):
            for count in (0, 2):
                slots = count + 2
                base = slots + 1 if count == 0 else 1
                for destination in dict.fromkeys((0, 1, count + 1, 4095)):
                    with self.subTest(builder=builder, count=count,
                                      destination=destination):
                        words = [("LOAD_CONST", 1 + i) for i in range(count)]
                        words.append((builder, destination, base, count, 0))
                        if destination == 4095:
                            words.append(("LOAD_CONST", 1))
                            result = 1
                        else:
                            result = destination
                        words.append(("RETURN_VALUE", result))
                        code = make_code(words, slots=slots, locals=("local",),
                                         consts=(None,))
                        for admitted in routes(code):
                            function = types.FunctionType(admitted, globals())
                            self.assertEqual(function(), None if destination == 4095
                                             else expected([None] * count))

    def test_builder_rejects_live_result_and_invalid_empty_span(self):
        for builder in ("BUILD_LIST", "BUILD_TUPLE"):
            words = [("IR_JUMP", 0, 0, 1), (builder, 1, 3, 0, 0),
                     ("RETURN_VALUE", 1)]
            code = make_code(words, slots=3)
            bad = words.copy()
            bad[0] = ("LOAD_CONST", 1)
            self.assert_rejected(code, bad, "unproved result recipient")
            bad = words.copy()
            bad[1] = (builder, 1, 3, 1, 0)
            self.assert_rejected(code, bad, "invalid register window")
            bad[1] = (builder, 1, 4, 0, 0)
            self.assert_rejected(code, bad, "names slot")

    def test_builder_local_commit_precedes_displaced_owner_reentry(self):
        def build_list(factory, left, right):
            mutable = 0
            result = factory()
            result = [left, right]
            return result, mutable

        def build_tuple(factory, left, right):
            mutable = 0
            result = factory()
            result = (left, right)
            return result, mutable

        left, right = object(), object()
        for build, kind in ((build_list, list), (build_tuple, tuple)):
            for admitted in routes(build.__code__):
                function = types.FunctionType(admitted, globals())
                events = []

                class Displaced:
                    def __del__(self):
                        frame = sys._getframe(1)
                        while frame is not None and frame.f_code is not admitted:
                            frame = frame.f_back
                        if frame is None:
                            events.append("missing builder")
                            return
                        result = frame.f_locals["result"]
                        events.append((type(result), result[0] is left,
                                       result[1] is right))
                        frame.f_locals["mutable"] = 42
                        gc.collect()
                        events.append(_testinternalcapi.gc_verify())

                result, mutable = function(Displaced, left, right)
                self.assertIs(type(result), kind)
                self.assertEqual(result, kind((left, right)))
                self.assertEqual(mutable, 42)
                self.assertEqual(events, [(kind, True, True), []])


if __name__ == "__main__":
    unittest.main()

"""Prepared local arguments retain the two ordinary semantic sites."""

import gc
import marshal
import sys
import types
import unittest
import weakref

from test import support, test_ir_admission, test_ir_completion
from test.support import import_helper
from test.test_ir_transfer_admission import make_code

_testinternalcapi = import_helper.import_module("_testinternalcapi")
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD * 4
PENDING = "LOAD_FAST_CALL_PENDING"
PREFIX = "LOAD_FAST_CALL_"
_dict_get = dict.get


def image_routes(code):
    return (code, test_ir_admission.construct(code), code.replace(),
            marshal.loads(marshal.dumps(code)))


def words(function, adaptive=False):
    return _testinternalcapi.get_ir(function.__code__, adaptive)


def identity(value):
    return value


@unittest.skipIf(support.Py_GIL_DISABLED, "prepared nomination is GIL-only")
class PreparedCallTests(unittest.TestCase):
    def assert_prepared(self, function, expected):
        current = words(function, True)
        sites = [i for i, word in enumerate(current) if word[0] == expected]
        self.assertTrue(sites, current)
        immutable = words(function)
        for i in sites:
            self.assertEqual(immutable[i][0], "LOAD_FAST_BORROW")
            self.assertEqual(current[i][1:], immutable[i][1:])
            call = current[i + 1]
            self.assertEqual(call[0], expected.removeprefix("LOAD_FAST_"))
            self.assertGreaterEqual(current[i][1], call[2] + 2)
            self.assertLess(current[i][1], call[2] + 2 + call[3])
        return sites

    def test_both_consumers_and_roles_through_all_image_routes(self):
        class Receiver:
            def method(self, value):
                return value

        def exact(function, value):
            return function(value)

        def exact_self(receiver, value):
            return receiver.method(value)

        def descriptor(mapping, key):
            return mapping.get(key)

        def descriptor_no_self(mapping, key):
            return _dict_get(mapping, key)

        value = object()
        cases = (
            (exact, (identity, value), "LOAD_FAST_CALL_NO_SELF_PY_EXACT_ARGS"),
            (exact_self, (Receiver(), value), "LOAD_FAST_CALL_PY_EXACT_ARGS"),
            (descriptor, ({"key": value}, "key"), "LOAD_FAST_CALL_METHOD_DESCRIPTOR_FAST"),
            (descriptor_no_self, ({"key": value}, "key"),
             "LOAD_FAST_CALL_NO_SELF_METHOD_DESCRIPTOR_FAST"),
        )
        for template, args, expected in cases:
            for route, code in enumerate(image_routes(template.__code__)):
                with self.subTest(consumer=expected, route=route):
                    function = types.FunctionType(code, globals())
                    before = code.co_code
                    for _ in range(ROUNDS):
                        self.assertIs(function(*args), value)
                    self.assert_prepared(function, expected)
                    self.assertEqual(code.co_code, before)

    def test_shared_feedback_pending_alias_and_private_ids(self):
        code = make_code([
            ("RESUME", 0), ("LOAD_FAST_BORROW", 2, 0),
            ("LOAD_FAST_BORROW", 4, 1), ("CALL_NO_SELF", 2, 2, 1, 0),
            ("RETURN_VALUE", 2),
        ], slots=3, locals=("function", "value")).replace(co_argcount=2)
        for route in image_routes(code):
            function = types.FunctionType(route, {})
            marker = object()
            self.assertIs(function(identity, marker), marker)
            self.assertEqual(words(function, True)[2][0], PENDING)
            self.assertEqual(words(function)[2][0], "LOAD_FAST_BORROW")
        for name in (PENDING, "LOAD_FAST_CALL_PY_EXACT_ARGS",
                     "LOAD_FAST_CALL_NO_SELF_PY_EXACT_ARGS",
                     "LOAD_FAST_CALL_METHOD_DESCRIPTOR_FAST",
                     "LOAD_FAST_CALL_NO_SELF_METHOD_DESCRIPTOR_FAST"):
            with self.subTest(private=name):
                test_ir_admission.AdmissionTests.assert_rejected(self, code,
                    test_ir_admission.replace_word(code, 2, (name, 4, 1)), "execution-only")

    def test_live_scratch_owner_is_rejected_before_nomination(self):
        # Bypassing the release leaves a live owner in the argument home.
        code = make_code([
            ("LOAD_CONST", 4), ("POP_TOP", 4),
            ("LOAD_FAST_BORROW", 2, 0), ("LOAD_FAST_BORROW", 4, 1),
            ("CALL_NO_SELF", 2, 2, 1, 0), ("RETURN_VALUE", 2),
        ], slots=3, locals=("function", "value"))
        bad = test_ir_admission.replace_word(code, 1, ("IR_JUMP", 0, 0, 2))
        test_ir_admission.AdmissionTests.assert_rejected(
            self, code, bad, "overwrites scratch owner")

    def test_call_retirement_supplies_a_per_home_nomination(self):
        # The first CALL has an incomplete general normal summary, but its
        # consumed argument has an independent positive absence receipt.
        code = make_code([
            ("RESUME", 0), ("LOAD_FAST_BORROW", 2, 0),
            ("LOAD_FAST_BORROW", 4, 1), ("CALL_NO_SELF", 2, 2, 1, 0),
            ("LOAD_FAST_BORROW", 4, 1), ("CALL_NO_SELF", 2, 2, 1, 0),
            ("RETURN_VALUE", 2),
        ], slots=3, locals=("function", "value")).replace(co_argcount=2)
        for route in image_routes(code):
            function = types.FunctionType(route, {})
            marker = object()
            self.assertIs(function(lambda ignored: identity, marker), marker)
            current = words(function, True)
            self.assertEqual(current[2][0], PENDING)
            self.assertEqual(current[4][0], PENDING)

    def test_nomination_requires_positive_home_facts_not_global_completeness(self):
        # Retire both iterator outputs before using the unrelated argument home.
        code = make_code([
            ("RESUME", 0), ("LOAD_CONST", 5), ("GET_ITER", 5, 5),
            ("POP_ITER", 5, 6), ("LOAD_FAST_BORROW", 2, 0),
            ("LOAD_FAST_BORROW", 4, 1), ("CALL", 2, 2, 1, 0),
            ("RETURN_VALUE", 2),
        ], slots=5, locals=("function", "value"), consts=((),)).replace(co_argcount=2)
        for route in image_routes(code):
            function = types.FunctionType(route, {})
            marker = object()
            self.assertIs(function(identity, marker), marker)
            self.assertEqual(words(function, True)[5][0], PENDING)
        # An exceptional entry has no positive facts for the retained prefix
        # below its exception home. Build its executing copy without entering
        # the handler; an unchecked local snapshot must not create a certificate.
        unknown = make_code([
            ("LOAD_CONST", 5), ("UNARY_NEGATIVE", 5, 5), ("RETURN_VALUE", 5),
            ("LOAD_FAST_BORROW", 2, 0), ("LOAD_FAST_BORROW", 4, 1),
            ("CALL", 2, 2, 1, 0), ("RETURN_VALUE", 2),
        ], slots=6, locals=("function", "value")).replace(
            co_argcount=2,
            co_exceptiontable=test_ir_completion.exception_entry(1, 1, 3, 6 << 1))
        for route in image_routes(unknown):
            _testinternalcapi.get_feedback(route, 5)
            self.assertEqual(_testinternalcapi.get_ir(route, True)[4][0], "LOAD_FAST_BORROW")

    def test_miss_runs_call_once_and_keeps_argument_snapshot(self):
        def invoke(function, value):
            return function(value)

        marker = object()
        for _ in range(ROUNDS):
            self.assertIs(invoke(identity, marker), marker)
        self.assert_prepared(invoke, "LOAD_FAST_CALL_NO_SELF_PY_EXACT_ARGS")
        calls = []

        class Replacement:
            def __call__(self, value):
                frame = sys._getframe(1)
                self_value = object()
                frame.f_locals["value"] = self_value
                gc.collect()
                _testinternalcapi.gc_verify()
                calls.append(value)
                return value

        self.assertIs(invoke(Replacement(), marker), marker)
        self.assertEqual(calls, [marker])
        for _ in range(ROUNDS):
            self.assertIs(invoke(identity, marker), marker)
        with self.assertRaises(TypeError):
            invoke(lambda: None, marker)
        self.assertEqual(calls, [marker])

    def test_observation_revokes_head_and_preserves_both_instruction_events(self):
        def invoke(function, value):
            return function(value)

        marker = object()
        for _ in range(ROUNDS):
            invoke(identity, marker)
        sites = self.assert_prepared(invoke, "LOAD_FAST_CALL_NO_SELF_PY_EXACT_ARGS")
        monitoring, tool = sys.monitoring, 4
        monitoring.use_tool_id(tool, "prepared CALL sites")
        self.addCleanup(monitoring.free_tool_id, tool)
        self.addCleanup(monitoring.register_callback, tool, monitoring.events.INSTRUCTION, None)
        self.addCleanup(monitoring.set_local_events, tool, invoke.__code__, 0)
        seen = []

        def observe(code, offset):
            if code is invoke.__code__:
                seen.append(offset)

        monitoring.register_callback(tool, monitoring.events.INSTRUCTION, observe)
        monitoring.set_local_events(tool, invoke.__code__, monitoring.events.INSTRUCTION)
        self.assertIs(invoke(identity, marker), marker)
        for i in sites:
            self.assertIn(i, seen)
            self.assertIn(i + 1, seen)
        self.assertFalse(any(word[0].startswith(PREFIX) for word in words(invoke, True)))
        monitoring.set_local_events(tool, invoke.__code__, 0)
        self.assertIs(invoke(identity, marker), marker)

    def test_result_modes_provider_error_and_mortal_release(self):
        def scratch(function, value):
            return function(value)

        def local(function, value):
            result = function(value)
            return result

        def discard(function, value):
            function(value)

        class Payload:
            pass

        for function in (scratch, local, discard):
            value = Payload()
            reference = weakref.ref(value)
            for _ in range(ROUNDS):
                result = function(identity, value)
                self.assertIs(result, None if function is discard else value)
            self.assert_prepared(function, "LOAD_FAST_CALL_NO_SELF_PY_EXACT_ARGS")
            with self.assertRaisesRegex(RuntimeError, "provider"):
                function(lambda value: (_ for _ in ()).throw(RuntimeError("provider")), value)
            del result, value
            gc.collect()
            self.assertIsNone(reference())

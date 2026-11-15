"""Public-image and ownership behavior of fixed list storage roles."""

import gc
import marshal
import opcode
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test import support
from test import test_ir_admission as admission
from test.test_ir_call_roles import routes


FOR_PENDING = "FOR_ITER_LOCAL_PENDING"
FOR_LOCAL = "FOR_ITER_LIST_LOCAL"
APPEND_TEMP = "LIST_APPEND_TEMP"
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD * 3


def functions():
    namespace = {}
    exec("def last(values, result=None):\n"
         "    for result in values:\n"
         "        pass\n"
         "    return result\n"
         "def collect(values, identity):\n"
         "    return [identity(value) for value in values]\n", namespace)
    return namespace


def names(code, adaptive=True):
    return [word[0] for word in _testinternalcapi.get_ir(code, adaptive)]


@unittest.skipIf(support.Py_GIL_DISABLED, "initial role selection requires the GIL")
class RoleLoweringTests(unittest.TestCase):
    def test_list_item_values_empty_and_exhaustion_all_routes(self):
        template = functions()["last"]
        marker = object()
        for code in routes(template.__code__):
            with self.subTest(route=code):
                function = types.FunctionType(code, template.__globals__, argdefs=template.__defaults__)
                _testinternalcapi.get_feedback(code, 0)
                self.assertIn(FOR_PENDING, names(code))
                self.assertNotIn(FOR_PENDING, names(code, False))
                for _ in range(ROUNDS):
                    self.assertIs(function([1, 2.5, marker]), marker)
                self.assertIn(FOR_LOCAL, names(code))
                self.assertIs(function([], marker), marker)
                self.assertEqual(function([-1, 27]), 27)
                self.assertIs(type(function([2.5])), float)

    def test_consumed_append_result_and_mortal_lifetime_all_routes(self):
        template = functions()["collect"]

        class Payload:
            pass

        for code in routes(template.__code__):
            function = types.FunctionType(code, template.__globals__, argdefs=template.__defaults__)
            identity = lambda value: value
            for _ in range(ROUNDS):
                self.assertEqual(function(range(20), identity), list(range(20)))
            self.assertIn(APPEND_TEMP, names(code))
            self.assertNotIn(APPEND_TEMP, names(code, False))
            references = []

            def create(value):
                payload = Payload()
                references.append(weakref.ref(payload))
                return payload

            result = function(range(40), create)
            self.assertEqual(len(result), 40)
            self.assertTrue(all(reference() is payload
                                for reference, payload in zip(references, result)))
            del result
            gc.collect()
            self.assertTrue(all(reference() is None for reference in references))

    def test_local_replacement_reentry_gc_and_list_mutation(self):
        template = functions()["last"]
        first, second = object(), object()
        for code in routes(template.__code__):
            function = types.FunctionType(code, template.__globals__, argdefs=template.__defaults__)
            for _ in range(ROUNDS):
                function([first], None)
            self.assertIn(FOR_LOCAL, names(code))
            observed = []
            values = [first]

            class Previous:
                def __del__(self):
                    frame = sys._getframe(1)
                    observed.append(frame.f_locals["result"] is first)
                    frame.f_locals["result"] = 42
                    values.append(second)
                    gc.collect()
                    observed.append(_testinternalcapi.gc_verify())

            self.assertIs(function(values, Previous()), second)
            self.assertEqual(observed, [True, []])

    def test_guard_miss_and_provider_error_keep_ordinary_behavior(self):
        namespace = functions()
        last, collect = namespace["last"], namespace["collect"]
        for _ in range(ROUNDS):
            self.assertEqual(last([1, 2]), 2)
        self.assertIn(FOR_LOCAL, names(last.__code__))
        self.assertEqual(last((1, 2, 3)), 3)
        with self.assertRaises(TypeError):
            last(None)
        seen = []

        def create(value):
            seen.append(value)
            if value == 2:
                raise RuntimeError("element")
            return value

        with self.assertRaisesRegex(RuntimeError, "element"):
            collect(range(5), create)
        self.assertEqual(seen, [0, 1, 2])
        self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_instruction_observation_restores_ordinary_words(self):
        function = functions()["last"]
        for _ in range(ROUNDS):
            function([1, 2])
        self.assertIn(FOR_LOCAL, names(function.__code__))
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        events = []
        monitoring.use_tool_id(tool, "list storage roles")
        try:
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION,
                                         lambda code, offset: events.append((code, offset)))
            monitoring.set_local_events(tool, function.__code__, monitoring.events.INSTRUCTION)
            self.assertEqual(function([1, 2, 3]), 3)
            self.assertTrue(events)
            self.assertNotIn(FOR_LOCAL, names(function.__code__))
            self.assertNotIn(FOR_PENDING, names(function.__code__))
        finally:
            monitoring.set_local_events(tool, function.__code__, 0)
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION, None)
            monitoring.free_tool_id(tool)
        self.assertEqual(function([4]), 4)
        self.assertNotIn(FOR_PENDING, names(function.__code__))

    def test_private_roles_are_rejected_on_public_images(self):
        namespace = functions()
        for name, function, ordinary in ((FOR_PENDING, "last", "FOR_ITER"),
                                         (FOR_LOCAL, "last", "FOR_ITER"),
                                         (APPEND_TEMP, "collect", "LIST_APPEND")):
            code = namespace[function].__code__
            original = code.co_code
            index, word = next((index, word) for index, word in
                               enumerate(_testinternalcapi.get_ir(code))
                               if word[0] == ordinary)
            changed = admission.replace_word(code, index,
                (opcode._ir_opmap[name], *word[1:]))
            for route in (admission.construct, lambda co, **kw: co.replace(**kw)):
                with self.assertRaisesRegex(ValueError, "execution-only"):
                    route(code, co_code=changed)
            payload = marshal.dumps(code)
            self.assertEqual(payload.count(original), 1)
            with self.assertRaisesRegex(ValueError, "execution-only"):
                marshal.loads(payload.replace(original, changed, 1))


if __name__ == "__main__":
    unittest.main()

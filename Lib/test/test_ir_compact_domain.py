"""Finite domain cuts retain ordinary homes, owners and observation."""

import gc
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test import support, test_ir_admission
from test.test_ir_call_roles import routes
from test.test_ir_transfer_admission import encoded


ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD * 4


def templates():
    namespace = {}
    exec("def collect(values, receiver):\n"
         "    return [receiver.get(value) for value in values]\n"
         "def replace(values, factory, observe):\n"
         "    item = factory()\n"
         "    for item in values:\n"
         "        observe(item)\n"
         "    return item\n"
         "def window(values, receiver):\n"
         "    for receiver.value in values:\n"
         "        pass\n"
         "    return receiver.value\n", namespace)
    return namespace


def handlers(function, adaptive=True):
    return [row[0] for row in _testinternalcapi.get_ir(function.__code__, adaptive)]


@unittest.skipIf(support.Py_GIL_DISABLED, "GIL-only compact executor")
class CompactDomainTests(unittest.TestCase):
    def test_complete_mapping_loop_all_image_routes(self):
        class Payload:
            pass
        values = [1, 2.5, "x", object()]
        payloads = [Payload() for _ in values]
        receiver = dict(zip(values, payloads))
        template = templates()["collect"]
        for code in routes(template.__code__):
            function = types.FunctionType(code, template.__globals__)
            for _ in range(ROUNDS):
                result = function(values, receiver)
                self.assertTrue(all(actual is expected for actual, expected in zip(result, payloads)))
            active = handlers(function)
            self.assertIn("COMPACT_FOR_LIST_LOCAL", active)
            self.assertIn("COMPACT_METHOD_NO_DICT", active)
            self.assertIn("COMPACT_ARGUMENT", active)
            self.assertIn("COMPACT_APPEND", active)
            self.assertIn("COMPACT_BACKWARD", active)
            self.assertFalse(any(name.startswith("COMPACT_") for name in handlers(function, False)))
            self.assertEqual(function([], receiver), [])
            self.assertEqual(function(tuple(values), receiver), payloads)
            self.assertEqual(_testinternalcapi.gc_verify(), [])
        class WindowReceiver:
            __slots__ = ("value",)
        function = templates()["window"]
        owner = WindowReceiver()
        for _ in range(ROUNDS):
            self.assertIs(function(payloads, owner), payloads[-1])
        self.assertIn("COMPACT_FOR_LIST_WINDOW", handlers(function))
        self.assertIs(function([], owner), payloads[-1])

    def test_managed_method_guard_and_provider_cuts(self):
        class Receiver:
            def __init__(self):
                self.extra = object()
            def get(self, value):
                return value
        self.assertTrue(Receiver.__flags__ & (1 << 2))
        function = templates()["collect"]
        receiver = Receiver()
        for _ in range(ROUNDS):
            self.assertEqual(function([1, 2], receiver), [1, 2])
        self.assertIn("COMPACT_METHOD_WITH_VALUES", handlers(function))
        events = []
        def failing(instance, value):
            events.append(value)
            raise LookupError("provider")
        Receiver.get = failing
        with self.assertRaisesRegex(LookupError, "provider"):
            function([3], receiver)
        self.assertEqual(events, [3])
        self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_last_owner_local_uses_ordinary_publication_before_reentry(self):
        function = templates()["replace"]
        value = object()
        for _ in range(ROUNDS):
            self.assertIs(function([value], lambda: None, lambda item: None), value)
        self.assertIn("COMPACT_FOR_LIST_LOCAL", handlers(function))
        events = []
        class Previous:
            def __del__(self):
                frame = sys._getframe(1)
                events.append(frame.f_locals["item"] is value)
                frame.f_locals["item"] = 42
                gc.collect()
                events.append(_testinternalcapi.gc_verify())
        self.assertEqual(function([value], Previous, lambda item: None), 42)
        self.assertEqual(events, [True, []])

    def test_instruction_observation_restores_ordinary_execution(self):
        function = templates()["collect"]
        for _ in range(ROUNDS):
            function([1], {1: 2})
        self.assertIn("COMPACT_APPEND", handlers(function))
        monitoring = sys.monitoring
        tool = 5
        seen = []
        monitoring.use_tool_id(tool, "compact-domain instruction observation")
        monitoring.register_callback(tool, monitoring.events.INSTRUCTION,
            lambda code, offset: seen.append(offset))
        try:
            monitoring.set_local_events(tool, function.__code__, monitoring.events.INSTRUCTION)
            self.assertEqual(function([1, 2], {1: 2, 2: 3}), [2, 3])
            self.assertTrue(seen)
            self.assertFalse(any(name.startswith("COMPACT_") for name in handlers(function)))
            monitoring.set_local_events(tool, function.__code__, 0)
            self.assertEqual(function([1], {1: 2}), [2])
        finally:
            monitoring.set_local_events(tool, function.__code__, 0)
            monitoring.register_callback(tool, monitoring.events.INSTRUCTION, None)
            monitoring.free_tool_id(tool)

    def test_private_handlers_are_rejected_with_original_geometry(self):
        template = templates()["collect"].__code__
        words = _testinternalcapi.get_ir(template)
        families = {"FOR_ITER": ("COMPACT_FOR_LOCAL_PENDING", "COMPACT_FOR_LIST_LOCAL",
                                 "COMPACT_FOR_WINDOW_PENDING", "COMPACT_FOR_LIST_WINDOW"),
                    "LIST_APPEND": ("COMPACT_APPEND",),
                    "LOAD_ATTR": ("COMPACT_METHOD_PENDING", "COMPACT_METHOD_NO_DICT",
                                  "COMPACT_METHOD_WITH_VALUES"),
                    "LOAD_FAST_BORROW": ("COMPACT_ARGUMENT",),
                    "JUMP_BACKWARD": ("COMPACT_BACKWARD",)}
        reached = set()
        for index, (name, *fields) in enumerate(words):
            if name not in families or name in reached:
                continue
            reached.add(name)
            for private in families[name]:
                replacement = test_ir_admission.replace_word(template, index, (private, *fields))
                test_ir_admission.AdmissionTests.assert_rejected(self, template, replacement,
                                                               "execution-only")
        self.assertEqual(reached, set(families))

    def test_generator_code_keeps_ordinary_execution(self):
        namespace = {}
        exec("def iterate(values):\n    for value in values:\n        yield value\n", namespace)
        function = namespace["iterate"]
        for _ in range(ROUNDS):
            self.assertEqual(list(function([1, 2])), [1, 2])
        self.assertFalse(any(name.startswith("COMPACT_") for name in handlers(function)))

    def test_callable_self_argument_result_alias_lifetime(self):
        class Receiver:
            def __init__(self):
                self.extra = object()
            def get(self, value):
                return value
        function = templates()["collect"]
        receiver = Receiver()
        for _ in range(ROUNDS):
            result = function([receiver], receiver)
            self.assertIs(result[0], receiver)
        self.assertIn("COMPACT_METHOD_WITH_VALUES", handlers(function))
        reference = weakref.ref(receiver)
        del receiver
        gc.collect()
        self.assertIs(reference(), result[0])
        del result
        gc.collect()
        self.assertIsNone(reference())
        self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_forward_edge_and_consumed_append_allocation_failure(self):
        import struct
        import _testcapi
        words = [("RESUME", 0), ("LOAD_FAST_BORROW", 2, 0),
                 ("LOAD_FAST_BORROW", 3, 1), ("LIST_APPEND", 2, 3, 1),
                 ("JUMP_FORWARD", 0, 0, 6), ("LOAD_CONST", 3),
                 ("RETURN_VALUE", 2)]
        template = (lambda values, item: None).__code__.replace(
            co_code=encoded(words), co_stacksize=2, co_linetable=b"",
            co_exceptiontable=b"", co_fbinit=struct.pack("<I", 2))
        replacement = test_ir_admission.replace_word(
            template, 4, ("COMPACT_FORWARD", 0, 0, 6))
        test_ir_admission.AdmissionTests.assert_rejected(
            self, template, replacement, "execution-only")
        class Payload:
            pass
        for code in routes(template):
            function = types.FunctionType(code, {})
            for _ in range(ROUNDS):
                values = []
                item = Payload()
                self.assertIs(function(values, item), values)
                self.assertIs(values[0], item)
            self.assertIn("COMPACT_FORWARD", handlers(function))
            self.assertIn("COMPACT_APPEND", handlers(function))
            values = []
            item = Payload()
            reference = weakref.ref(item)
            failure = None
            was_enabled = gc.isenabled()
            gc.disable()
            try:
                _testcapi.set_nomemory(0, 1)
                try:
                    function(values, item)
                except MemoryError as error:
                    failure = error
            finally:
                _testcapi.remove_mem_hooks()
                if was_enabled:
                    gc.enable()
            self.assertIsNotNone(failure)
            self.assertEqual(values, [])
            trace = failure.__traceback__
            while trace.tb_next is not None:
                trace = trace.tb_next
            self.assertIs(trace.tb_frame.f_code, code)
            self.assertEqual(trace.tb_lasti, 3)
            trace = failure = None
            del item
            gc.collect()
            self.assertIsNone(reference())
            self.assertEqual(_testinternalcapi.gc_verify(), [])

        words = [("RESUME", 0), ("LOAD_FAST_BORROW", 2, 0),
                 ("LOAD_FAST_BORROW", 3, 1), ("DELETE_FAST", 1),
                 ("LIST_APPEND", 2, 3, 1), ("RETURN_VALUE", 2)]
        code = template.replace(co_code=encoded(words), co_linetable=b"",
                                co_exceptiontable=b"")
        function = types.FunctionType(code, {})
        for _ in range(ROUNDS):
            function([], object())
        self.assertIn("COMPACT_APPEND", handlers(function))
        monitoring, tool = sys.monitoring, 5
        monitoring.use_tool_id(tool, "compact append error retirement")
        events = []
        values = []

        class Released:
            def __del__(self):
                events.append("released")
                gc.collect()
                monitoring.set_local_events(tool, code, monitoring.events.INSTRUCTION)

        holder = [Released()]
        reference = weakref.ref(holder[0])
        failure = None
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            _testcapi.set_nomemory(0, 1)
            try:
                function(values, holder.pop())
            except MemoryError as error:
                failure = error
        finally:
            _testcapi.remove_mem_hooks()
            if was_enabled:
                gc.enable()
            monitoring.set_local_events(tool, code, 0)
            monitoring.free_tool_id(tool)
        self.assertIsNotNone(failure)
        self.assertEqual(events, ["released"])
        self.assertIsNone(reference())
        self.assertEqual(values, [])
        trace = failure.__traceback__
        while trace.tb_next is not None:
            trace = trace.tb_next
        self.assertIs(trace.tb_frame.f_code, code)
        self.assertEqual(trace.tb_lasti, 4)
        trace = failure = None
        self.assertEqual(_testinternalcapi.gc_verify(), [])


if __name__ == "__main__":
    unittest.main()

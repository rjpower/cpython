"""Checked home publications and consuming helper callback boundaries."""

import gc
import marshal
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test import support


def routes(code):
    "The same code reached by the public routes that rebuild a code object"
    return (code, code.replace(), marshal.loads(marshal.dumps(code)))


class HomeWriterTests(unittest.TestCase):
    @support.requires_specialization
    def test_native_argument_drain_detaches_before_finalizer_collection(self):
        def invoke(factory):
            current = 17
            result = max(factory(0), factory(1), factory(2))
            return result, current

        def suspend(factory):
            current = 17
            result = max(factory(0), factory(1), factory(2))
            yield result, current

        for original, suspended in ((invoke.__code__, False), (suspend.__code__, True)):
            for code in routes(original):
                function = types.FunctionType(code, globals())
                generator = None

                def run(factory):
                    nonlocal generator
                    if not suspended:
                        return function(factory)
                    generator = function(factory)
                    value = next(generator)
                    generator.close()
                    return value

                for _ in range(150):
                    self.assertEqual(run(lambda index: index), (2, 17))
                # max, a native callee, runs Call.BuiltinFastKeywords; the
                # factory calls are exact
                self.assertIn("Call.BuiltinFastKeywords+NO_SELF",
                              [row[0] for row in _testinternalcapi.get_ir(code, True)])
                observations = []
                references = []

                class Payload:
                    def __init__(self, index):
                        self.index = index
                        references.append(weakref.ref(self))

                    def __gt__(self, other):
                        return self.index > other.index

                    def __del__(self):
                        if self.index == 2:
                            return
                        frame = sys._getframe(1)
                        frame.f_locals["current"] = 42
                        remaining = True
                        if suspended and self.index == 1:
                            remaining = references[0]() in gc.get_referents(generator)
                        gc.collect()
                        # Runs the actual precise frame-root visitor when the
                        # tracing verifier is available, including in B.
                        _testinternalcapi.gc_verify()
                        observations.append((self.index, frame.f_code is code, remaining))

                result, current = run(Payload)
                self.assertEqual(result.index, 2)
                self.assertEqual(current, 42)
                # The call detaches all its temporary operands from the frame
                # before it releases the first, so the generator no longer
                # refers to the first payload when the second one finalizes
                self.assertEqual(sorted(observations),
                                 [(0, True, True), (1, True, not suspended)])
                del result
                self.assertTrue(all(reference() is None for reference in references))

    def test_container_success_vacates_before_displaced_local_callback(self):
        for opening, closing, handler in (("(", ")", "Build.Tuple"),
                                           ("[", "]", "Build.List")):
            namespace = {}
            exec("def build(factory):\n"
                 "    current = 17\n"
                 "    result = factory(-1)\n"
                 f"    result = {opening}factory(0), factory(1), factory(2){closing}\n"
                 "    return result, current\n", namespace)
            code = namespace["build"].__code__
            self.assertTrue(any(row[0] == handler and row[1] < code.co_nlocals
                                for row in _testinternalcapi.get_ir(code)))
            for admitted in routes(code):
                references = []
                observed = []

                class Previous:
                    def __del__(self):
                        frame = sys._getframe(1)
                        result = frame.f_locals["result"]
                        observed.append(tuple(item.index for item in result))
                        frame.f_locals["current"] = 42
                        gc.collect()

                class Payload:
                    def __init__(self, index):
                        self.index = index
                        references.append(weakref.ref(self))

                def factory(index):
                    return Previous() if index < 0 else Payload(index)

                result, current = types.FunctionType(admitted, globals())(factory)
                self.assertEqual(current, 42)
                self.assertEqual(observed, [(0, 1, 2)])
                self.assertEqual(tuple(item.index for item in result), (0, 1, 2))
                del result
                gc.collect()
                self.assertTrue(all(reference() is None for reference in references))

    @support.nomemtest
    def test_container_allocation_failure_retains_inputs_until_unwind(self):
        from test.support.script_helper import assert_python_ok
        assert_python_ok("-c", """if 1:
            import gc
            import types
            import weakref
            import _testcapi
            import _testinternalcapi
            import marshal
            from test.support.ir_dis import IRCode

            def routes(code):
                return (code, code.replace(), marshal.loads(marshal.dumps(code)))

            for opening, closing, handler in (("(", ")", "Build.Tuple"),
                                               ("[", "]", "Build.List")):
                # Twenty-four avoids the tuple freelist. Arm after every
                # element exists; exactly one allocation fails, so traceback
                # creation can identify the actual failing builder.
                elements = ", ".join(f"factory({i})" for i in range(24))
                namespace = {}
                exec(f"def build(factory):\\n    return {opening}{elements}{closing}\\n", namespace)
                original = namespace["build"].__code__
                assert any(row[0] == handler and row[2] == 24
                           for row in _testinternalcapi.get_ir(original))
                for code in routes(original):
                    references = []
                    armed = False
                    class Payload:
                        def __init__(self, index):
                            self.index = index
                            references.append(weakref.ref(self))
                    def factory(index):
                        value = Payload(index)
                        if armed and index == 23:
                            _testcapi.set_nomemory(0, 1)
                        return value
                    function = types.FunctionType(code, globals())
                    result = function(factory)
                    assert tuple(item.index for item in result) == tuple(range(24))
                    del result
                    references.clear()
                    gc.collect()
                    gc.disable()
                    armed = True
                    failure = None
                    try:
                        function(factory)
                    except MemoryError as error:
                        failure = error
                    finally:
                        _testcapi.remove_mem_hooks()
                        gc.enable()
                    assert failure is not None
                    trace = failure.__traceback__
                    while trace.tb_next is not None:
                        trace = trace.tb_next
                    assert trace.tb_frame.f_code is code
                    # tb_lasti is a byte offset into the stack bytecode; the
                    # words it lowers to are the ones that map to its unit
                    rows = _testinternalcapi.get_ir(code)
                    words = [rows[word] for word, unit in enumerate(IRCode(code)._pcmap)
                             if unit == trace.tb_lasti // 2]
                    assert any(row[0] == handler for row in words), (words, trace.tb_lasti)
                    failure = trace = None
                    gc.collect()
                    assert len(references) == 24
                    assert all(reference() is None for reference in references)
                    armed = False
                    result = function(factory)
                    assert tuple(item.index for item in result) == tuple(range(24))
                    del result
            """)

    def test_tuple_and_list_fill_preserve_physical_order(self):
        for count in (0, 3):
            names = [f"a{i}" for i in range(count)]
            target = ", ".join(names) if names else "()"
            result = "(" + ", ".join(names) + ")"
            namespace = {}
            exec(f"def unpack(values):\n    {target} = values\n    return {result}\n", namespace)
            code = namespace["unpack"].__code__
            self.assertTrue(any(row[0] == "Unpack.Generic"
                                for row in _testinternalcapi.get_ir(code)))
            values = tuple(object() for _ in range(count))
            for admitted in routes(code):
                function = types.FunctionType(admitted, globals())
                for factory in (tuple, list):
                    for _ in range(100):
                        self.assertEqual(function(factory(values)), values)

    @support.requires_specialization
    def test_tail_closes_finalize_in_order_after_the_write(self):
        # GetItem.ListIndex closes the spent temporary list before publishing
        # the result to x, then closes the old value that x held.  A collection
        # run by item's __del__ still observes old in x, and old's __del__
        # observes the newly published result (matching CPython).
        log = []

        class Log:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                gc.collect()
                val = sys._getframe(1).f_locals.get("x")
                log.append((self.name, val.name if isinstance(val, Log) else val))

        def make(i):
            return [Log(f"item{i}"), i]

        def f(n):
            x = None
            for i in range(n):
                x = Log(f"old{i}")
                x = make(i)[1]
            return x

        f(300)
        self.assertIn("GetItem.ListIndex",
                      {row[0] for row in _testinternalcapi.get_ir(f.__code__, True)})
        log.clear()
        self.assertEqual(f(2), 1)
        self.assertEqual(log, [("item0", "old0"), ("old0", 0), ("item1", "old1"), ("old1", 1)])

    def test_empty_set_builder_needs_no_input_home(self):
        def build():
            return {*()}

        self.assertTrue(any(row[0] == "Build.Set" and row[2] == 0
                            for row in _testinternalcapi.get_ir(build.__code__)))
        for code in routes(build.__code__):
            self.assertEqual(types.FunctionType(code, globals())(), set())

    def test_set_take_precedes_hash_and_drains_after_failure(self):
        def build(factory):
            current = 17
            result = {factory(0), factory(1), factory(2)}
            return result, current

        self.assertTrue(any(row[0] == "Build.Set"
                            for row in _testinternalcapi.get_ir(build.__code__)))
        for code in routes(build.__code__):
            for failing in (False, True):
                references = []
                released = []
                observed = []

                class Key:
                    def __init__(self, index):
                        self.index = index
                        references.append(weakref.ref(self))

                    def __hash__(self):
                        frame = sys._getframe(1)
                        frame.f_locals["current"] = 42
                        gc.collect()
                        observed.append(self.index)
                        if failing:
                            raise LookupError("hash")
                        return self.index

                    def __del__(self):
                        released.append(self.index)
                        gc.collect()

                function = types.FunctionType(code, globals())
                with self.subTest(failing=failing):
                    if failing:
                        with self.assertRaisesRegex(LookupError, "hash"):
                            function(Key)
                        self.assertEqual(observed, [0])
                    else:
                        result, current = function(Key)
                        self.assertEqual(current, 42)
                        self.assertEqual(len(result), 3)
                        self.assertEqual(observed, [0, 1, 2])
                        del result
                    gc.collect()
                    self.assertEqual(sorted(released), [0, 1, 2])
                    self.assertTrue(all(reference() is None for reference in references))

    def test_global_publication_preserves_callback_binding_writes(self):
        payload = object()

        class Builtins:
            def __getitem__(self, name):
                if name != "dynamic":
                    raise KeyError(name)
                frame = sys._getframe(1)
                frame.f_locals["current"] = 42
                gc.collect()
                return payload

        def read():
            current = 17
            value = dynamic
            return value, current

        self.assertTrue(any(row[0] == "GlobalRead.Generic"
                            for row in _testinternalcapi.get_ir(read.__code__)))
        for code in routes(read.__code__):
            function = types.FunctionType(code, {"__builtins__": Builtins()})
            value, current = function()
            self.assertIs(value, payload)
            self.assertEqual(current, 42)

    def test_map_builder_keeps_owners_during_hash_callback(self):
        class Key:
            def __hash__(self):
                frame = sys._getframe(1)
                frame.f_locals["current"] = 42
                gc.collect()
                return 17

        def build(key, value):
            current = 17
            result = {key: value}
            return result, current

        self.assertTrue(any(row[0] == "Build.Map"
                            for row in _testinternalcapi.get_ir(build.__code__)))
        payload = object()
        for code in routes(build.__code__):
            function = types.FunctionType(code, globals())
            result, current = function(Key(), payload)
            self.assertEqual(current, 42)
            self.assertEqual(list(result.values()), [payload])

    def test_string_builder_consumes_formatted_pieces(self):
        def build(first, second):
            return f"before:{first}:between:{second}:after"

        self.assertTrue(any(row[0] == "BuildText.Join"
                            for row in _testinternalcapi.get_ir(build.__code__)))
        for code in routes(build.__code__):
            function = types.FunctionType(code, globals())
            self.assertEqual(function("one", "two"), "before:one:between:two:after")

    def test_special_pair_survives_descriptor_callback(self):
        class Enter:
            def __get__(self, instance, owner):
                frame = sys._getframe(1)
                frame.f_locals["current"] = 42
                gc.collect()
                return lambda: None

        class Owner:
            __enter__ = Enter()

            def __exit__(self, *exc):
                return False

        def invoke(factory):
            current = 17
            with factory():
                pass
            return current

        self.assertTrue(any(row[0].startswith("SpecialLookup.")
                            for row in _testinternalcapi.get_ir(invoke.__code__)))
        for code in routes(invoke.__code__):
            function = types.FunctionType(code, globals())
            self.assertEqual(function(Owner), 42)


if __name__ == "__main__":
    unittest.main()

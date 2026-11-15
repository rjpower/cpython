"""Direct creation owns snapshots through allocation and recipient callbacks."""

import gc
import inspect
import marshal
import opcode
import sys
import threading
import types
import unittest
import warnings
import weakref

from test import support
from test.support import import_helper
from test.support import threading_helper
from test.test_ir_call_roles import routes
from test.test_ir_admission import construct, replace_word

_testinternalcapi = import_helper.import_module("_testinternalcapi")
ROUNDS = _testinternalcapi.SPECIALIZATION_THRESHOLD + 50
CREATORS = {"CALL_PY_CREATE_EXACT_ARGS", "CALL_NO_SELF_PY_CREATE_EXACT_ARGS"}


def functions(count, coroutine=True, destination="local"):
    names = [f"a{i}" for i in range(count)]
    arguments = ", ".join(names)
    result = "(" + arguments + ("," if count == 1 else "") + ")"
    namespace = {}
    target = (f"async def target({arguments}):\n    return {result}\n" if coroutine else
              f"def target({arguments}):\n    yield {result}\n")
    invoke = f"target({arguments})"
    if destination == "local":
        body = f"        child = {invoke}\n        yield child\n"
    elif destination == "scratch":
        body = f"        yield {invoke}\n"
    else:
        body = f"        {invoke}\n        yield None\n"
    exec(target + f"def parent(target{', ' if count else ''}{arguments}):\n"
         "    while True:\n" + body, namespace)
    return namespace


def warm_parent(parent, target, *args):
    iterator = parent(target, *args)
    for _ in range(ROUNDS):
        child = next(iterator)
        if child is not None:
            child.close()
    return iterator


@unittest.skipIf(support.Py_GIL_DISABLED, "direct creation requires the GIL")
class CreatedGeneratorTests(unittest.TestCase):
    def assert_creator(self, code):
        handlers = {row[0] for row in _testinternalcapi.get_ir(code, True)}
        self.assertTrue(CREATORS & handlers, handlers)

    def test_zero_and_nonzero_arguments_all_image_routes_and_recipients(self):
        class Payload:
            pass

        for coroutine in (False, True):
            for count in (0, 1, 12):
                for destination in ("scratch", "local", "discard"):
                    namespace = functions(count, coroutine, destination)
                    for image in routes(namespace["parent"].__code__):
                        with self.subTest(coroutine=coroutine, count=count,
                                          destination=destination, image=image):
                            parent = types.FunctionType(image, namespace)
                            args = tuple(Payload() for _ in range(count))
                            with warnings.catch_warnings():
                                warnings.simplefilter("ignore", RuntimeWarning)
                                iterator = warm_parent(parent, namespace["target"], *args)
                                try:
                                    self.assert_creator(image)
                                    child = next(iterator)
                                    if destination == "discard":
                                        self.assertIsNone(child)
                                        continue
                                    try:
                                        frame = child.cr_frame if coroutine else child.gi_frame
                                        self.assertIsNotNone(frame)
                                        self.assertEqual(frame.f_locals,
                                            {f"a{i}": arg for i, arg in enumerate(args)})
                                        if coroutine:
                                            with self.assertRaises(StopIteration) as stopped:
                                                child.send(None)
                                            value = stopped.exception.value
                                        else:
                                            value = next(child)
                                        self.assertEqual(len(value), count)
                                        for actual, expected in zip(value, args):
                                            self.assertIs(actual, expected)
                                    finally:
                                        child.close()
                                finally:
                                    iterator.close()

    def test_collection_after_creation_preserves_bound_code_and_arguments(self):
        class Payload:
            pass

        namespace = functions(1)
        target = namespace["target"]
        old_code = weakref.ref(target.__code__)
        parent = namespace["parent"]
        payload = Payload()
        payload_ref = weakref.ref(payload)
        iterator = warm_parent(parent, target, payload)
        self.assert_creator(parent.__code__)
        child = next(iterator)
        self.assertIsNone(child.cr_origin)
        changed = {}
        exec("async def replacement(a0):\n    return 99\n", changed)
        replacement = changed["replacement"].__code__
        events = []
        old_depth = sys.get_coroutine_origin_tracking_depth()

        def during_collection(phase, info):
            if phase != "start" or events:
                return
            events.append("collection")
            frame = iterator.gi_frame
            frame.f_locals["child"] = None
            target.__code__ = replacement
            frame.f_locals["target"] = None
            frame.f_locals["a0"] = None
            sys.set_coroutine_origin_tracking_depth(2)

        del payload
        was_enabled = gc.isenabled()
        gc.disable()
        gc.callbacks.append(during_collection)
        try:
            gc.collect()
        finally:
            gc.callbacks.remove(during_collection)
            sys.set_coroutine_origin_tracking_depth(old_depth)
            if was_enabled:
                gc.enable()
        try:
            self.assertEqual(events, ["collection"])
            self.assertEqual(_testinternalcapi.gc_verify(), [])
            self.assertIsNone(child.cr_origin)
            self.assertIs(child.cr_code, old_code())
            self.assertIs(child.cr_frame.f_locals["a0"], payload_ref())
            with self.assertRaises(StopIteration) as stopped:
                child.send(None)
            self.assertIs(stopped.exception.value[0], payload_ref())
            del stopped
        finally:
            child.close()
            iterator.close()
        del child, iterator
        gc.collect()
        self.assertIsNone(old_code())
        self.assertIsNone(payload_ref())

    def test_allocation_failure_unwinds_original_input_homes(self):
        _testcapi = import_helper.import_module("_testcapi")
        for count in (0, 1, 12):
            with self.subTest(count=count):
                namespace = functions(count)
                target, parent = namespace["target"], namespace["parent"]
                events = []

                class Payload:
                    def __del__(self):
                        events.append(_testinternalcapi.gc_verify())

                value = Payload()
                reference = weakref.ref(value)
                args = (value,) * count
                iterator = warm_parent(parent, target, *args)
                self.assert_creator(parent.__code__)
                del value, args
                with self.assertRaises(MemoryError):
                    _testcapi.call_with_nomemory(0, 1, next, iterator)
                self.assertIsNone(iterator.gi_frame)
                iterator.close()
                gc.collect()
                self.assertIsNone(reference())
                self.assertEqual(events, [[]])
                self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_argument_and_callable_aliases_transfer_independent_owners(self):
        class Payload:
            pass

        namespace = functions(3)
        target = namespace["target"]
        for image in routes(namespace["parent"].__code__):
            with self.subTest(image=image):
                parent = types.FunctionType(image, namespace)
                value = Payload()
                reference = weakref.ref(value)
                iterator = warm_parent(parent, target, value, value, target)
                self.assert_creator(parent.__code__)
                child = next(iterator)
                try:
                    self.assertIs(child.cr_frame.f_locals["a0"], value)
                    self.assertIs(child.cr_frame.f_locals["a1"], value)
                    self.assertIs(child.cr_frame.f_locals["a2"], target)
                    with self.assertRaises(StopIteration) as stopped:
                        child.send(None)
                    result = stopped.exception.value
                    self.assertIs(result[0], value)
                    self.assertIs(result[1], value)
                    self.assertIs(result[2], target)
                    del result, stopped
                finally:
                    child.close()
                    iterator.close()
                del value, child, iterator
                gc.collect()
                self.assertIsNone(reference())
                self.assertEqual(_testinternalcapi.gc_verify(), [])

    def test_displaced_local_callback_observes_publication_and_eventual_release(self):
        namespace = functions(1)
        parent, target = namespace["parent"], namespace["target"]
        iterator = warm_parent(parent, target, object())
        self.assert_creator(parent.__code__)
        frame = iterator.gi_frame
        rows = _testinternalcapi.get_ir(parent.__code__)
        call = next(row for row in rows if row[0].startswith("CALL"))
        local = parent.__code__.co_varnames.index("child")
        self.assertEqual(call[1], local)
        events = []
        references = []

        class Previous:
            def __del__(self):
                created = frame.f_locals["child"]
                reference = weakref.ref(created)
                references.append(reference)
                created.close()
                events.append(inspect.getcoroutinestate(created))
                events.append(_testinternalcapi.gc_verify())
                frame.f_locals["a0"] = 42
                del created
                frame.f_locals["child"] = None
                gc.collect()

        frame.f_locals["child"] = Previous()
        try:
            self.assertIsNone(next(iterator))
            self.assertEqual(events, [inspect.CORO_CLOSED, []])
            self.assertEqual(frame.f_locals["a0"], 42)
        finally:
            iterator.close()
            frame = None
        # Proxy overwrites retain old fast locals to protect borrowed loads.
        # Their frame-owned references must disappear when the frame is freed.
        del iterator
        gc.collect()
        self.assertIsNone(references[0]())

    def test_learned_creation_entries_cannot_be_forged(self):
        namespace = functions(1)
        code = namespace["parent"].__code__
        rows = _testinternalcapi.get_ir(code)
        site = next(i for i, row in enumerate(rows) if row[0].startswith("CALL"))
        for name in CREATORS:
            invalid = replace_word(code, site, (opcode._ir_opmap[name], *rows[site][1:]))
            for factory in (construct, lambda co, **changes: co.replace(**changes)):
                with self.subTest(name=name, factory=factory):
                    with self.assertRaisesRegex(ValueError, "learned-only"):
                        factory(code, co_code=invalid, co_exceptiontable=code.co_exceptiontable)
            payload = marshal.dumps(code)
            self.assertEqual(payload.count(code.co_code), 1)
            with self.assertRaisesRegex(ValueError, "learned-only"):
                marshal.loads(payload.replace(code.co_code, invalid, 1))

    def test_supplied_self_is_an_exact_positional_input(self):
        namespace = {}
        exec("async def method(self, value):\n    return self, value\n"
             "def parent(owner, value):\n"
             "    while True:\n        yield owner.method(value)\n", namespace)

        class Holder:
            method = namespace["method"]

        owner, value = Holder(), object()
        parent = namespace["parent"]
        iterator = warm_parent(parent, owner, value)
        try:
            self.assert_creator(parent.__code__)
            child = next(iterator)
            try:
                with self.assertRaises(StopIteration) as stopped:
                    child.send(None)
                self.assertIs(stopped.exception.value[0], owner)
                self.assertIs(stopped.exception.value[1], value)
            finally:
                child.close()
        finally:
            iterator.close()

    def test_thread_defaults_and_observers_keep_fallback(self):
        namespace = functions(1)
        target = namespace["target"]

        def ordinary():
            return target(1)

        for _ in range(ROUNDS):
            ordinary().close()
        self.assertFalse(CREATORS & {row[0] for row in
            _testinternalcapi.get_ir(ordinary.__code__, True)})

        target.__defaults__ = (1,)
        parent = namespace["parent"]
        iterator = warm_parent(parent, target, 2)
        try:
            self.assertFalse(CREATORS & {row[0] for row in
                _testinternalcapi.get_ir(parent.__code__, True)})
        finally:
            iterator.close()
        target.__defaults__ = None
        iterator = warm_parent(parent, target, 3)
        try:
            self.assertFalse(CREATORS & {row[0] for row in
                _testinternalcapi.get_ir(parent.__code__, True)})
        finally:
            iterator.close()

        # Critical-attribute mutation permanently clears function versions.
        # The positive observer control needs an untouched MAKE_FUNCTION target.
        namespace = functions(1)
        target, parent = namespace["target"], namespace["parent"]
        iterator = warm_parent(parent, target, 3)
        self.assert_creator(parent.__code__)
        calls = []

        def traced(frame, event, arg):
            if frame.f_code is parent.__code__ and event == "line":
                calls.append(event)
            return traced

        sys.settrace(traced)
        try:
            child = next(iterator)
            self.assertEqual(inspect.getcoroutinestate(child), inspect.CORO_CREATED)
            child.close()
        finally:
            sys.settrace(None)
            iterator.close()
        self.assertTrue(calls)

    def test_eval_frame_hook_installed_after_nomination_observes_creation(self):
        namespace = functions(1)
        parent, target = namespace["parent"], namespace["target"]
        iterator = warm_parent(parent, target, 42)
        self.assert_creator(parent.__code__)
        records = []
        _testinternalcapi.set_eval_frame_record(records)
        try:
            child = next(iterator)
        finally:
            _testinternalcapi.set_eval_frame_default()
        try:
            self.assertEqual(records.count("target"), 1)
            with self.assertRaises(StopIteration) as stopped:
                child.send(None)
            self.assertEqual(stopped.exception.value, (42,))
        finally:
            child.close()
            iterator.close()

    def test_local_global_restart_and_disable_monitoring_after_nomination(self):
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        event = monitoring.events.PY_START
        for local in (False, True):
            namespace = functions(1)
            parent, target = namespace["parent"], namespace["target"]
            iterator = warm_parent(parent, target, 42)
            self.assert_creator(parent.__code__)
            seen = []

            def entered(code, offset):
                if code is target.__code__:
                    seen.append(offset)

            def run():
                child = next(iterator)
                try:
                    with self.assertRaises(StopIteration) as stopped:
                        child.send(None)
                    self.assertEqual(stopped.exception.value, (42,))
                finally:
                    child.close()

            monitoring.use_tool_id(tool, "direct generator creation")
            try:
                monitoring.register_callback(tool, event, entered)
                if local:
                    monitoring.set_local_events(tool, target.__code__, event)
                else:
                    monitoring.set_events(tool, event)
                run()
                self.assertEqual(len(seen), 1)
                monitoring.restart_events()
                run()
                self.assertEqual(len(seen), 2)
                monitoring.set_local_events(tool, target.__code__, 0)
                monitoring.set_events(tool, 0)
                run()
                self.assertEqual(len(seen), 2)
            finally:
                monitoring.set_local_events(tool, target.__code__, 0)
                monitoring.set_events(tool, 0)
                monitoring.register_callback(tool, event, None)
                monitoring.free_tool_id(tool)
                iterator.close()

    @threading_helper.requires_working_threading()
    def test_monitor_epoch_from_another_thread_after_nomination(self):
        namespace = functions(1)
        parent, target = namespace["parent"], namespace["target"]
        iterator = warm_parent(parent, target, 42)
        self.assert_creator(parent.__code__)
        monitoring = sys.monitoring
        tool = monitoring.DEBUGGER_ID
        seen = []

        def entered(code, offset):
            if code is target.__code__:
                seen.append(offset)

        def enable():
            monitoring.set_local_events(tool, target.__code__, monitoring.events.PY_START)

        monitoring.use_tool_id(tool, "cross-thread creation epoch")
        try:
            monitoring.register_callback(tool, monitoring.events.PY_START, entered)
            thread = threading.Thread(target=enable)
            thread.start()
            thread.join()
            child = next(iterator)
            try:
                with self.assertRaises(StopIteration) as stopped:
                    child.send(None)
                self.assertEqual(stopped.exception.value, (42,))
                self.assertEqual(len(seen), 1)
            finally:
                child.close()
        finally:
            monitoring.set_local_events(tool, target.__code__, 0)
            monitoring.register_callback(tool, monitoring.events.PY_START, None)
            monitoring.free_tool_id(tool)
            iterator.close()


if __name__ == "__main__":
    unittest.main()

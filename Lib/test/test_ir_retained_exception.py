"""Sparse exception retention stays visible during release and publication."""

import gc
import sys
import types
import unittest
import weakref

import _testinternalcapi
from test.support.ir_semantics import semantic_table
from test.test_ir_call_roles import routes
from test.test_ir_completion import exception_item
from test.test_ir_transfer_admission import encoded


def retained_code(lasti):
    def template(factory):
        mutable = 17
        keep_low = factory(0)
        release_low = factory(1)
        keep_high = factory(2)
        release_high = factory(3)

    original = template.__code__
    words = _testinternalcapi.get_ir(original)
    last_call = max(i for i, word in enumerate(words)
                    if word[0].startswith("CALL"))
    assert words[last_call][1] == original.co_varnames.index("release_high")
    words = words[:last_call + 1]
    nl = len(_testinternalcapi.get_co_localskinds(original))
    for index, name in enumerate(("keep_low", "release_low", "keep_high", "release_high")):
        words.append(("LOAD_FAST_AND_CLEAR", nl + index,
                      original.co_varnames.index(name)))
    error = LookupError("sparse transfer")
    words.append(("LOAD_CONST", nl + 6, len(original.co_consts)))
    site = len(words)
    words.extend((("RAISE_VARARGS", nl + 6, 1), ("NOP",)))
    target = len(words)
    words.append(("POP_TOP", nl + 4))
    if lasti:
        words.append(("POP_TOP", nl + 5))
    # Compact the two retained owners through a now-unbound named binding.
    # No raw pointer or implicit contiguous retained window is involved.
    local = original.co_varnames.index("keep_high")
    result = original.co_varnames.index("keep_low")
    words.extend((("STORE_FAST", nl + 2, local),
                  ("LOAD_FAST_AND_CLEAR", nl + 1, local),
                  ("BUILD_TUPLE", result, nl, 2),
                  ("RETURN_VALUE", result)))
    entry = bytearray(b"".join(exception_item(value) for value in (site, 1, 0)))
    entry[0] |= 128
    semantic = semantic_table(bytes(entry), transfers=(
        (target, 0, 2, nl + 4, nl + 5 if lasti else 4095),),
        ranges=((0, 1, 0, 0), (2, 3, 0, 0)))
    return original.replace(co_code=encoded(words), co_stacksize=7,
        co_consts=(*original.co_consts, error), co_linetable=b"",
        co_exceptiontable=semantic), error, site


class RetainedExceptionTests(unittest.TestCase):
    def test_sparse_release_and_handled_callback_shape(self):
        monitor = sys.monitoring
        tool = monitor.DEBUGGER_ID
        for lasti in (False, True):
            original, error, site = retained_code(lasti)
            for code in routes(original):
                for callback_fails in (False, True):
                    with self.subTest(lasti=lasti, callback_fails=callback_fails):
                        addresses = []
                        references = []
                        released = []
                        selected_at_release = []
                        handled = []
                        escaped = []

                        def target_frame():
                            frame = sys._getframe(1)
                            while frame is not None and frame.f_code is not code:
                                frame = frame.f_back
                            return frame

                        class Payload:
                            def __init__(self, index):
                                self.index = index
                                addresses.append(id(self))
                                references.append(weakref.ref(self))

                            def __del__(self):
                                released.append(self.index)
                                if self.index not in (1, 3):
                                    return
                                frame = target_frame()
                                if frame is None:
                                    selected_at_release.append(None)
                                    return
                                if not escaped:
                                    escaped.append(frame)
                                frame.f_locals["mutable"] = 42
                                selected = set(_testinternalcapi.get_frame_selected_object_ids(frame))
                                gc.collect()
                                selected_at_release.append((selected,
                                    _testinternalcapi.gc_verify()))

                        def callback(current, offset, exception):
                            self.assertIs(current, code)
                            frame = target_frame()
                            selected = set(_testinternalcapi.get_frame_selected_object_ids(frame))
                            self.assertTrue(_testinternalcapi.check_frame_exception_protocol(
                                frame, 0, exception, site))
                            self.assertFalse(_testinternalcapi.check_frame_exception_protocol(
                                frame, 0, None, site))
                            if lasti:
                                self.assertFalse(_testinternalcapi.check_frame_exception_protocol(
                                    frame, 0, exception, site + 1))
                            handled.append((selected, exception, frame.f_locals["mutable"]))
                            self.assertEqual(_testinternalcapi.gc_verify(), [])
                            if callback_fails:
                                raise RuntimeError("handled callback failed")

                        monitor.use_tool_id(tool, "retained exception view")
                        monitor.register_callback(tool, monitor.events.EXCEPTION_HANDLED, callback)
                        monitor.set_local_events(tool, code, monitor.events.EXCEPTION_HANDLED)
                        result = None
                        try:
                            function = types.FunctionType(code, {})
                            if callback_fails:
                                try:
                                    function(Payload)
                                except RuntimeError as failed:
                                    self.assertEqual(str(failed), "handled callback failed")
                                else:
                                    self.fail("the handled callback must fail")
                            else:
                                result = function(Payload)
                                self.assertEqual(tuple(item.index for item in result), (0, 2))
                            self.assertEqual(released[:2], [3, 1])
                            self.assertEqual(len(selected_at_release), 2)
                            for observation in selected_at_release:
                                self.assertIsNotNone(observation)
                                selected, holes = observation
                                self.assertEqual(holes, [])
                                self.assertIn(addresses[0], selected)
                                self.assertIn(addresses[2], selected)
                            self.assertIn(addresses[1], selected_at_release[0][0])
                            self.assertNotIn(addresses[1], selected_at_release[1][0])
                            self.assertEqual(len(handled), 1)
                            selected, exception, mutable = handled[0]
                            self.assertTrue({addresses[0], addresses[2], id(error)} <= selected)
                            self.assertTrue({addresses[1], addresses[3]}.isdisjoint(selected))
                            self.assertIs(exception, error)
                            self.assertEqual(mutable, 42)
                            self.assertEqual(escaped[0].f_locals["mutable"], 42)
                        finally:
                            monitor.set_local_events(tool, code, 0)
                            monitor.register_callback(tool, monitor.events.EXCEPTION_HANDLED, None)
                            monitor.free_tool_id(tool)
                            for frame in escaped:
                                frame.clear()
                            error.__traceback__ = None
                            result = None
                            gc.collect()
                        self.assertTrue(all(reference() is None for reference in references))


if __name__ == "__main__":
    unittest.main()

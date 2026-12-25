"""Regression tests for Iter 77 Track 77D extension-module Round-26 fixes."""

import gc
import io
import math
import re
import struct
import sys
import unittest
import xml.etree.ElementTree as ET
from test import support
from test.support import import_helper

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import ctypes
    import _ctypes
except ImportError:
    ctypes = None
    _ctypes = None

try:
    import _queue
except ImportError:
    _queue = None

try:
    import _asyncio
except ImportError:
    _asyncio = None

try:
    import ssl
except ImportError:
    ssl = None

try:
    from _zoneinfo import ZoneInfo
    from datetime import datetime, timedelta
except ImportError:
    ZoneInfo = None


class ElementTreeJoinedDeepcopyTests(unittest.TestCase):
    def test_deepcopy_memo_inline_text_and_tail(self):
        for attr in ("text", "tail"):
            for value in (5, 10**9, 1.5, -0.0):
                lst = ["x"]
                e = ET.Element("a")
                e.__setstate__({"tag": "a", attr: lst})
                c = e.__deepcopy__({id(lst): value})
                got = getattr(c, attr)
                self.assertEqual(got, value)
                self.assertIs(type(got), type(value))

    def test_deepcopy_memo_tuple_not_joined(self):
        for attr in ("text", "tail"):
            lst = ["x"]
            value = ("a", "b")
            e = ET.Element("a")
            e.__setstate__({"tag": "a", attr: lst})
            c = e.__deepcopy__({id(lst): value})
            self.assertEqual(getattr(c, attr), value)

    def test_treebuilder_flush_on_memo_inline_text(self):
        lst = ["x"]
        e = ET.Element("a")
        e.__setstate__({"tag": "a", "text": lst})
        c = e.__deepcopy__({id(lst): 5})
        tb = ET.TreeBuilder(element_factory=lambda tag, attrs: c)
        tb.start("a", {})
        tb.data("hi")
        with self.assertRaises((TypeError, SystemError)):
            tb.end("a")

    def test_deepcopy_normal_joined_list_still_joins(self):
        e = ET.Element("a")
        e.__setstate__({"tag": "a", "text": ["hello", " ", "world"], "tail": ["!", "!"]})
        c = e.__deepcopy__({})
        self.assertEqual(c.text, "hello world")
        self.assertEqual(c.tail, "!!")


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class SreScannerOOMTests(unittest.TestCase):
    def test_scanner_and_finditer_oom_uninit_state(self):
        pat = re.compile("a")

        def dirty():
            spray = [
                b"\x41" * n + bytes([i & 255])
                for i in range(500)
                for n in (229, 245)
            ]
            keep = spray[::3]
            del spray
            return keep

        for subject in (1.5, 10**6):
            for method in (pat.scanner, pat.finditer):
                for k in range(8):
                    keep = dirty()
                    gc.collect()
                    try:
                        _testcapi.set_nomemory(k, 0)
                        method(subject)
                    except (MemoryError, TypeError):
                        pass
                    finally:
                        _testcapi.remove_mem_hooks()
                    self.assertGreater(len(keep), 0)


@unittest.skipIf(ctypes is None, "requires ctypes")
class CtypesInlinePinningAndFromPtrTests(unittest.TestCase):
    def test_keepref_pins_inline_pyobject_boxes(self):
        py_object = ctypes.py_object

        class S(ctypes.Structure):
            _fields_ = [("a", py_object), ("b", py_object)]

        class Nested(ctypes.Structure):
            _fields_ = [("arr", py_object * 2), ("s", S)]

        want = [1.5, 2.5, 3.5, 10**9]
        arr = (py_object * 4)(*want)
        s = S(4.5, 10**9 + 1)
        nested = Nested()
        nested.arr[0] = 6.25
        nested.arr[1] = 10**9 + 2
        nested.s.a = 7.75
        nested.s.b = -(10**9)

        # Shared _objects via ctypes.cast
        p = ctypes.cast(arr, ctypes.POINTER(py_object))
        p[0] = 8.5

        # Overwrite inline -> non-inline -> inline to exercise pin replacement
        s.a = "replacement"
        s.a = 4.5

        churn = [py_object(float(i) + 0.25) for i in range(200)]
        gc.collect()
        self.assertEqual(len(churn), 200)

        self.assertEqual([arr[i] for i in range(4)], [8.5, 2.5, 3.5, 10**9])
        self.assertEqual((s.a, s.b), (4.5, 10**9 + 1))
        self.assertEqual(
            (nested.arr[0], nested.arr[1], nested.s.a, nested.s.b),
            (6.25, 10**9 + 2, 7.75, -(10**9)),
        )
        self.assertEqual(s._objects, {"0": 4.5, "1": 10**9 + 1})

    def test_pyobj_from_ptr_inline_identities(self):
        for val in (0, 5, 10**9, -(10**9), 0.0, -0.0, 1.5, 10**30, "abc"):
            got = _ctypes.PyObj_FromPtr(id(val))
            self.assertEqual(got, val)
            self.assertIs(type(got), type(val))
            if isinstance(val, float):
                self.assertEqual(math.copysign(1.0, got), math.copysign(1.0, val))
        nan = float("nan")
        got_nan = _ctypes.PyObj_FromPtr(id(nan))
        self.assertIs(got_nan, nan)


@unittest.skipIf(ZoneInfo is None or _testcapi is None, "requires _zoneinfo and _testcapi")
class ZoneInfoBuildTzruleOOMTests(unittest.TestCase):
    @staticmethod
    def _make_tzif(tz_bytes):
        header = b"TZif2" + b"\0" * 15 + struct.pack(">6l", 0, 0, 0, 0, 1, 4)
        data = struct.pack(">lbb", 0, 0, 0) + b"UTC\0"
        return (header + data) * 2 + b"\n" + tz_bytes + b"\n"

    def test_from_file_build_tzrule_oom_propagates(self):
        dt = datetime(2020, 1, 1)
        ZoneInfo.from_file(io.BytesIO(self._make_tzif(b"UTC0"))).utcoffset(dt)

        for n in range(250):
            secs = n + 1
            tz = b"AAA%d:%02d:%02d" % (secs // 3600, secs // 60 % 60, secs % 60)
            f = io.BytesIO(self._make_tzif(tz))
            zi = None
            leaked = False
            try:
                _testcapi.set_nomemory(n, n + 1)
                zi = ZoneInfo.from_file(f)
            except MemoryError:
                pass
            try:
                _testcapi.remove_mem_hooks()
            except SystemError:
                leaked = True
            self.assertFalse(leaked, f"stale exception leaked at n={n}")
            if zi is not None:
                self.assertEqual(zi.utcoffset(dt), timedelta(seconds=-secs))


@unittest.skipIf(_queue is None or _testcapi is None, "requires _queue and _testcapi")
class SimpleQueueOOMNoDataLossTests(unittest.TestCase):
    def test_get_nowait_inline_no_alloc_no_data_loss(self):
        q = _queue.SimpleQueue()
        q.put(3.14159)
        q.put(987654321)
        fn = q.get_nowait

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v1 = fn()
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v1, 3.14159)
        self.assertEqual(q.qsize(), 1)

        gc.collect()
        _testcapi.set_nomemory(0, 1)
        try:
            v2 = fn()
        finally:
            _testcapi.remove_mem_hooks()
        self.assertEqual(v2, 987654321)
        self.assertEqual(q.qsize(), 0)


@unittest.skipIf(_asyncio is None, "requires _asyncio")
class AsyncioInlineIdentityTests(unittest.TestCase):
    def test_inline_loop_and_task_identity(self):
        class FakeTask:
            def __init__(self, loop):
                self._loop = loop

            def done(self):
                return False

            def get_loop(self):
                return self._loop

        for val in (5, 10**6, 1.5):
            task = object()
            _asyncio._set_running_loop(val)
            try:
                _asyncio._enter_task(val, task)
                self.assertIs(_asyncio.current_task(val), task)
                prev = _asyncio._swap_current_task(val, val)
                self.assertIs(prev, task)
                _asyncio._leave_task(val, val)
                self.assertIsNone(_asyncio.current_task(val))
            finally:
                _asyncio._set_running_loop(None)

            ft = FakeTask(val)
            _asyncio._register_eager_task(ft)
            try:
                self.assertIn(ft, _asyncio.all_tasks(val))
            finally:
                _asyncio._unregister_eager_task(ft)


@unittest.skipIf(ssl is None, "requires ssl")
class SslVerifyLocationsMessageTests(unittest.TestCase):
    def test_error_messages_use_parameter_names(self):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        cases = [
            ({}, "cafile, capath and cadata cannot be all omitted"),
            ({"cafile": 10**6}, "cafile should be a valid filesystem path"),
            ({"capath": 1.5}, "capath should be a valid filesystem path"),
            ({"cadata": 10**6}, "cadata should be an ASCII string or a bytes-like object"),
            ({"cadata": "\xe9"}, "cadata should be an ASCII string or a bytes-like object"),
        ]
        for kwargs, expected in cases:
            with self.subTest(kwargs=kwargs):
                with self.assertRaises(TypeError) as cm:
                    ctx.load_verify_locations(**kwargs)
                self.assertEqual(str(cm.exception), expected)


class InterpretersXIBufferLifetimeTests(unittest.TestCase):
    def test_memoryview_released_early_in_subinterpreter_call(self):
        interpreters = import_helper.import_module("concurrent.interpreters")

        def callee(mv):
            mv.release()

        interp = interpreters.create()
        try:
            mv = memoryview(bytearray(16))
            interp.call(callee, mv)
            mv.release()
        finally:
            interp.close()


if __name__ == "__main__":
    unittest.main()

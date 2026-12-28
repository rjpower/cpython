"""Regression tests for Track 127B (Round 71 Opus Bugs 1 & 6 / Neon R71-N01, R71-N02, R71-N03).

Covers:
  - Opus Bug 1 / Neon R71-N02: _PyFinalizerQueue_EnterSyncTeardown() bookmarks
    q->draining and q->releasing alongside frame/activation so Py_Exit(0) /
    Py_FinalizeEx() called from inside __del__ or a weakref callback preserves
    synchronous shutdown finalizers (_PyGC_Fini, _PyCodec_Fini, nested drains).
  - Neon R71-N01: _PyException_MaterializeLazyTB() and _PyException_AttachLazyTB()
    re-validate lazy_tb slot ownership after allocating frame/traceback objects
    so re-entrancy (e.g. GC callbacks or PyRefTracer_CREATE) cannot clobber
    another exception's live slot or overwrite __traceback__.
  - Opus Bug 6 / Neon R71-N03: gc.get_referrers() and gc.get_objects()
    materialize active lazy exception tracebacks and lazy AttributeError args
    before scanning GC heaps so live tracebacks are visible and internal
    lazy_tp references (e.g. cls.__name__) are never exposed as referrers.
"""

import gc
import subprocess
import sys
import textwrap
import threading
import types
import unittest


def _run_python(code, *, timeout=60):
    return subprocess.run(
        [sys.executable, "-P", "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        timeout=timeout,
    )


class TestR71Bug1N02PyExitInFinalizerSyncTeardown(unittest.TestCase):
    """Opus Bug 1 / Neon R71-N02: Py_Exit(0) from __del__ or weakref callback."""

    def test_bug1a_pyexit_in_del_gc_fini(self):
        proc = _run_python("""
            import ctypes, gc, os

            class Late:
                def __init__(self, w, get_stats, _len):
                    self.w, self.get_stats, self._len = w, get_stats, _len
                def __call__(self, phase, info):
                    pass
                def __del__(self):
                    s = self.get_stats()
                    self.w(1, f"LATE_GC_OK len={self._len(s)}\\n".encode("ascii"))

            class Exit:
                def __del__(self):
                    ctypes.pythonapi.Py_Exit(0)

            gc.callbacks.append(Late(os.write, gc.get_stats, len))
            x = Exit()
            del x
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "LATE_GC_OK len=3")

    def test_bug1b_pyexit_in_del_codec_fini(self):
        proc = _run_python("""
            import codecs, ctypes, os

            class CodecDel:
                def __init__(self, w, lookup):
                    self.w, self.lookup = w, lookup
                def __call__(self, name):
                    return None
                def __del__(self):
                    self.lookup("utf-8")
                    self.w(1, b"CODEC_DEL_OK\\n")

            class Exit:
                def __del__(self):
                    ctypes.pythonapi.Py_Exit(0)

            codecs.register(CodecDel(os.write, codecs.lookup))
            x = Exit()
            del x
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "CODEC_DEL_OK")

    def test_n02_pyexit_in_del_codec_lookup_error(self):
        proc = _run_python("""
            import codecs, ctypes, os

            _write = os.write
            _lookup_error = codecs.lookup_error

            class CodecFinalizer:
                def __init__(self, write_fn, lookup_fn):
                    self._w = write_fn
                    self._lookup = lookup_fn
                def __call__(self, name):
                    return None
                def __del__(self):
                    self._lookup("strict")
                    self._w(1, b"CODEC_DEL_OK\\n")

            codecs.register(CodecFinalizer(_write, _lookup_error))

            class Trigger:
                def __del__(self):
                    _write(1, b"TRIGGER_CALLING_PY_EXIT\\n")
                    ctypes.pythonapi.Py_Exit(0)

            t = Trigger()
            del t
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.strip().splitlines(),
            ["TRIGGER_CALLING_PY_EXIT", "CODEC_DEL_OK"],
        )

    def test_n02_pyexit_in_weakref_callback(self):
        proc = _run_python("""
            import codecs, ctypes, os, weakref

            _write = os.write
            _lookup_error = codecs.lookup_error

            class CodecFinalizer:
                def __init__(self, write_fn, lookup_fn):
                    self._w = write_fn
                    self._lookup = lookup_fn
                def __call__(self, name):
                    return None
                def __del__(self):
                    self._lookup("strict")
                    self._w(1, b"CODEC_DEL_OK\\n")

            codecs.register(CodecFinalizer(_write, _lookup_error))

            class Target:
                pass

            t = Target()
            wr = weakref.ref(
                t,
                lambda r: (
                    _write(1, b"WR_CB_CALLING_PY_EXIT\\n"),
                    ctypes.pythonapi.Py_Exit(0),
                ),
            )
            del t
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.strip().splitlines(),
            ["WR_CB_CALLING_PY_EXIT", "CODEC_DEL_OK"],
        )

    def test_n02_pyexit_in_del_with_nested_teardown_del(self):
        """Nested __del__ inside a teardown finalizer runs cleanly when Py_Exit was called from __del__."""
        proc = _run_python("""
            import codecs, ctypes, os

            _write = os.write

            class NestedChild:
                def __init__(self, write_fn):
                    self._w = write_fn
                def __del__(self):
                    self._w(1, b"NESTED_CHILD_DEL\\n")

            class CodecParent:
                def __init__(self, write_fn, child):
                    self._w = write_fn
                    self.child = child
                def __call__(self, name):
                    return None
                def __del__(self):
                    self._w(1, b"CODEC_PARENT_DEL_START\\n")
                    self.child = None
                    self._w(1, b"CODEC_PARENT_DEL_END\\n")

            codecs.register(CodecParent(_write, NestedChild(_write)))

            class Trigger:
                def __del__(self):
                    _write(1, b"TRIGGER_DEL_CALLING_PY_EXIT\\n")
                    ctypes.pythonapi.Py_Exit(0)

            t = Trigger()
            del t
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(
            proc.stdout.strip().splitlines(),
            [
                "TRIGGER_DEL_CALLING_PY_EXIT",
                "CODEC_PARENT_DEL_START",
                "NESTED_CHILD_DEL",
                "CODEC_PARENT_DEL_END",
            ],
        )

    def test_n02_pyexit_in_nested_del_depth_2(self):
        """Py_Exit(0) called at finalizer draining depth 2 still runs teardown finalizers synchronously."""
        proc = _run_python("""
            import codecs, ctypes, gc, os

            class LateGC:
                def __init__(self, w, get_stats, _len):
                    self.w, self.get_stats, self._len = w, get_stats, _len
                def __call__(self, phase, info):
                    pass
                def __del__(self):
                    s = self.get_stats()
                    self.w(1, f"LATE_GC_D2 len={self._len(s)}\\n".encode("ascii"))

            class LateCodec:
                def __init__(self, w, lookup_error):
                    self.w, self.lookup_error = w, lookup_error
                def __call__(self, name):
                    return None
                def __del__(self):
                    self.lookup_error("strict")
                    self.w(1, b"LATE_CODEC_D2\\n")

            class InnerExit:
                def __del__(self):
                    ctypes.pythonapi.Py_Exit(0)

            class OuterDel:
                def __del__(self):
                    inner = InnerExit()
                    del inner

            gc.callbacks.append(LateGC(os.write, gc.get_stats, len))
            codecs.register(LateCodec(os.write, codecs.lookup_error))
            o = OuterDel()
            del o
        """)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.strip().splitlines()
        self.assertIn("LATE_GC_D2 len=3", lines)
        self.assertIn("LATE_CODEC_D2", lines)


class TestR71N01LazyTBReentrancy(unittest.TestCase):
    """Neon R71-N01: Re-entrancy during _PyException_MaterializeLazyTB / AttachLazyTB."""

    def test_n01_gc_callback_reentrant_materialize_and_cross_thread_slot_reuse(self):
        saved = [None]
        e2_ready = threading.Event()
        e2_go = threading.Event()
        e2_tbs = []
        th_box = []
        triggered = [False]

        def t_worker():
            try:
                1 / 0
            except ZeroDivisionError as e2:
                e2_ready.set()
                e2_go.wait(5.0)
                e2_tbs.append(e2.__traceback__)

        def gc_cb(phase, info):
            if phase == "start" and not triggered[0] and saved[0] is not None:
                triggered[0] = True
                gc.callbacks.remove(gc_cb)
                # Re-entrantly materialize saved[0] -> frees its lazy_tb slot.
                _ = saved[0].__traceback__
                # Another thread claims the freed lazy_tb slot while outer
                # _PyException_MaterializeLazyTB is suspended in allocation.
                th = threading.Thread(target=t_worker)
                th.start()
                e2_ready.wait(3.0)
                th_box.append(th)

        def trigger():
            try:
                raise ValueError("outer")
            except ValueError as e:
                saved[0] = e
                old_thresh = gc.get_threshold()
                gc.callbacks.append(gc_cb)
                gc.set_threshold(1, 0, 0)
                try:
                    tb = e.__traceback__
                finally:
                    gc.set_threshold(*old_thresh)
                    if gc_cb in gc.callbacks:
                        gc.callbacks.remove(gc_cb)
                return tb

        tb = trigger()
        e2_go.set()
        for th in th_box:
            th.join(5.0)

        self.assertIsInstance(tb, types.TracebackType)
        # Ensure outer materialization did not duplicate the frame in tb.
        frames = []
        cur = tb
        while cur is not None:
            frames.append(cur.tb_frame.f_code.co_name)
            cur = cur.tb_next
        self.assertEqual(frames, ["trigger"])
        if triggered[0]:
            self.assertEqual(len(e2_tbs), 1)
            self.assertIsInstance(e2_tbs[0], types.TracebackType)
            self.assertEqual(e2_tbs[0].tb_frame.f_code.co_name, "t_worker")

    def test_n01_gc_callback_reentrant_clear_traceback_not_overwritten(self):
        saved = [None]
        triggered = [False]

        def gc_cb(phase, info):
            if phase == "start" and not triggered[0] and saved[0] is not None:
                triggered[0] = True
                gc.callbacks.remove(gc_cb)
                saved[0].__traceback__ = None

        def trigger():
            try:
                raise ValueError("clear-me")
            except ValueError as e:
                saved[0] = e
                old_thresh = gc.get_threshold()
                gc.callbacks.append(gc_cb)
                gc.set_threshold(1, 0, 0)
                try:
                    return e.__traceback__
                finally:
                    gc.set_threshold(*old_thresh)
                    if gc_cb in gc.callbacks:
                        gc.callbacks.remove(gc_cb)

        tb = trigger()
        if triggered[0]:
            self.assertIsNone(tb)
        else:
            self.assertIsInstance(tb, types.TracebackType)

    def test_n01_attach_eviction_reentrancy_under_gc_callback(self):
        """Fill >16 concurrent lazy_tb slots across threads while GC callbacks re-enter."""
        n_threads = 18
        ready = threading.Barrier(n_threads + 1)
        go = threading.Event()
        errors = []
        reentered = [0]

        def worker(idx):
            try:
                try:
                    1 / 0
                except ZeroDivisionError as e:
                    ready.wait(5.0)
                    go.wait(5.0)
                    tb = e.__traceback__
                    if not isinstance(tb, types.TracebackType):
                        errors.append((idx, "bad-tb", tb))
            except BaseException as exc:
                errors.append((idx, "exc", exc))

        threads = [threading.Thread(target=worker, args=(i,)) for i in range(n_threads)]
        for th in threads:
            th.start()
        ready.wait(5.0)

        def gc_cb(phase, info):
            if phase == "start" and reentered[0] < 4:
                reentered[0] += 1
                try:
                    raise KeyError(reentered[0])
                except KeyError as inner_e:
                    _ = inner_e.__traceback__

        old_thresh = gc.get_threshold()
        gc.callbacks.append(gc_cb)
        gc.set_threshold(1, 0, 0)
        try:
            # Trigger additional lazy_tb attachments/evictions on the main thread.
            for _ in range(20):
                try:
                    object().missing_evict_attr
                except AttributeError as e:
                    self.assertIsInstance(e.__traceback__, types.TracebackType)
        finally:
            gc.set_threshold(*old_thresh)
            if gc_cb in gc.callbacks:
                gc.callbacks.remove(gc_cb)
            go.set()
            for th in threads:
                th.join(5.0)

        self.assertEqual(errors, [])


class TestR71Bug6N03GCLazyExceptions(unittest.TestCase):
    """Opus Bug 6 / Neon R71-N03: gc.get_referrers() & gc.get_objects() lazy exceptions."""

    def test_bug6_lazy_tb_visible_in_get_referrers_and_get_objects(self):
        def f():
            try:
                object().missing_attr
            except AttributeError:
                fr = sys._getframe()
                has_ref_tb = any(
                    isinstance(r, types.TracebackType)
                    for r in gc.get_referrers(fr)
                )
                has_obj_tb = any(
                    isinstance(o, types.TracebackType) and o.tb_frame is fr
                    for o in gc.get_objects()
                )
                return has_ref_tb, has_obj_tb

        self.assertEqual(f(), (True, True))

    def test_bug6_lazy_tb_visible_when_get_objects_called_first(self):
        def f():
            try:
                object().missing_attr_first
            except AttributeError:
                fr = sys._getframe()
                has_obj_tb = any(
                    isinstance(o, types.TracebackType) and o.tb_frame is fr
                    for o in gc.get_objects()
                )
                has_ref_tb = any(
                    isinstance(r, types.TracebackType)
                    for r in gc.get_referrers(fr)
                )
                return has_obj_tb, has_ref_tb

        self.assertEqual(f(), (True, True))

    def test_n03_zero_div_lazy_tb_and_lazy_attrerr_no_name_leak(self):
        class DynObj:
            pass

        def check_lazy_tb():
            try:
                1 / 0
            except ZeroDivisionError as e:
                fr = sys._getframe()
                tb_referrers = [
                    r for r in gc.get_referrers(fr)
                    if isinstance(r, types.TracebackType)
                ]
                tb_objects = [
                    o for o in gc.get_objects()
                    if isinstance(o, types.TracebackType) and o.tb_frame is fr
                ]
                return (len(tb_referrers), len(tb_objects), e is not None)

        def check_lazy_attrerr():
            o = DynObj()
            try:
                _ = o.no_such_attr_r71
            except AttributeError as e:
                leaked = e in gc.get_referrers(DynObj.__name__)
                msg = e.args[0]
                return leaked, msg

        self.assertEqual(check_lazy_tb(), (1, 1, True))
        leaked, msg = check_lazy_attrerr()
        self.assertFalse(leaked)
        self.assertEqual(msg, "'DynObj' object has no attribute 'no_such_attr_r71'")

    def test_n03_lazy_attrerr_get_objects_gen0_and_static_type(self):
        class LocalHeapCls:
            pass

        def check():
            o = LocalHeapCls()
            try:
                _ = o.nonexistent_gen0_attr
            except AttributeError as e:
                fr = sys._getframe()
                objs0 = gc.get_objects(0)
                has_tb = any(
                    isinstance(x, types.TracebackType) and x.tb_frame is fr
                    for x in objs0
                )
                # Ensure gc.get_referrers(LocalHeapCls.__name__) does not expose e.
                leaked = e in gc.get_referrers(LocalHeapCls.__name__)
                return has_tb, leaked, e.args[0]

        has_tb, leaked, msg = check()
        self.assertTrue(has_tb)
        self.assertFalse(leaked)
        self.assertEqual(msg, "'LocalHeapCls' object has no attribute 'nonexistent_gen0_attr'")


if __name__ == "__main__":
    unittest.main()

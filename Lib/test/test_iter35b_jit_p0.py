"""Behavioral regression tests for Buffer/MemoryView & Trace/Method JIT soundness."""

import gc
import os
import subprocess
import sys
import textwrap
import unittest


def _run_py_code(code, env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestBufferFormatEmptyNoOOB(unittest.TestCase):
    """P0-05: rop_parse_buffer_format() must check fmt[0] == '\\0' before fmt[1]."""

    @unittest.skipUnless(sys.platform.startswith("linux"), "uses Linux mprotect guard page")
    def test_empty_format_1d_and_2d_buffer_helpers_no_oob(self):
        code = """
        import array
        import ctypes
        import mmap

        pagesize = mmap.PAGESIZE
        buf_map = mmap.mmap(-1, 2 * pagesize, prot=mmap.PROT_READ | mmap.PROT_WRITE)
        buf_map[pagesize - 1] = 0  # 1-byte empty format "" right before PROT_NONE page
        arr = (ctypes.c_ubyte * (2 * pagesize)).from_buffer(buf_map)
        base_addr = ctypes.addressof(arr)
        fmt_addr = base_addr + pagesize - 1
        guard_addr = base_addr + pagesize

        libc = ctypes.CDLL(None)
        libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        libc.mprotect.restype = ctypes.c_int
        assert libc.mprotect(guard_addr, pagesize, 0) == 0

        class Py_buffer(ctypes.Structure):
            _fields_ = [
                ("buf", ctypes.c_void_p),
                ("obj", ctypes.py_object),
                ("len", ctypes.c_ssize_t),
                ("itemsize", ctypes.c_ssize_t),
                ("readonly", ctypes.c_int),
                ("ndim", ctypes.c_int),
                ("format", ctypes.c_void_p),
                ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
                ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
                ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
                ("internal", ctypes.c_void_p),
            ]

        PyMemoryView_FromBuffer = ctypes.pythonapi.PyMemoryView_FromBuffer
        PyMemoryView_FromBuffer.argtypes = [ctypes.POINTER(Py_buffer)]
        PyMemoryView_FromBuffer.restype = ctypes.py_object

        data = (ctypes.c_ubyte * 64)()
        shape1 = (ctypes.c_ssize_t * 1)(4)
        strides1 = (ctypes.c_ssize_t * 1)(0)
        raw1 = Py_buffer(
            ctypes.addressof(data), None, 0, 0, 0, 1, fmt_addr,
            shape1, strides1, None, None,
        )
        mv_empty_1d = PyMemoryView_FromBuffer(ctypes.byref(raw1))
        assert mv_empty_1d.format == ""

        def read_loop(buf, n):
            s = 0
            for i in range(n):
                s += buf[i % 4]
            return s

        def write_loop(buf, n):
            for i in range(n):
                buf[i % 4] = i & 0x7F

        # Warm up on valid 1D memoryviews (including non-IR-specialized 'h' format)
        # and array.array so both direct IR and generic BufferGet1D/Set1D compile.
        a_h = array.array("h", [1, 2, 3, 4])
        mv_h = memoryview(a_h)
        for _ in range(40):
            assert read_loop(mv_h, 40) >= 0
            write_loop(mv_h, 40)
            assert read_loop(a_h, 40) >= 0
            write_loop(a_h, 40)

        for fn in (read_loop, write_loop):
            try:
                fn(mv_empty_1d, 4)
                raise AssertionError("expected NotImplementedError")
            except NotImplementedError:
                pass

        libc.mprotect(guard_addr, pagesize, mmap.PROT_READ | mmap.PROT_WRITE)
        del arr
        buf_map.close()
        print("OK")
        """
        for env_extra in (
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"},
        ):
            res = _run_py_code(code, env_extra=env_extra)
            self.assertEqual(res.returncode, 0, f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}")
            self.assertEqual(res.stdout.strip(), "OK")


class TestReleasedManagedBufferGuard(unittest.TestCase):
    """P0-06: Both compile-time classifier and JIT runtime guards (1D, 2D, LICM)
    must reject memoryviews whose managed buffer has _Py_MANAGED_BUFFER_RELEASED."""

    def _run_mbuf_released_scenario(self, env_extra):
        code = """
        import array
        import ctypes
        import gc

        class _PyManagedBufferObject(ctypes.Structure):
            _fields_ = [
                ("ob_refcnt", ctypes.c_ssize_t),
                ("ob_type", ctypes.c_void_p),
                ("flags", ctypes.c_int),
            ]

        class _PyMemoryViewPrefix(ctypes.Structure):
            _fields_ = [
                ("ob_refcnt", ctypes.c_ssize_t),
                ("ob_type", ctypes.c_void_p),
                ("ob_size", ctypes.c_ssize_t),
                ("mbuf", ctypes.POINTER(_PyManagedBufferObject)),
                ("hash", ctypes.c_ssize_t),
                ("flags", ctypes.c_int),
            ]

        _Py_MANAGED_BUFFER_RELEASED = 0x001
        _Py_MEMORYVIEW_RELEASED = 0x001

        def mark_mbuf_released_only(mv):
            # Simulate cyclic GC running mbuf_clear() before memory_clear():
            # mbuf->flags gets _Py_MANAGED_BUFFER_RELEASED while mv->flags
            # stays clear.  Keep the saved flag so we restore before GC exit.
            mvp = _PyMemoryViewPrefix.from_address(id(mv))
            old_flags = mvp.mbuf.contents.flags
            assert (mvp.flags & _Py_MEMORYVIEW_RELEASED) == 0
            mvp.mbuf.contents.flags = old_flags | _Py_MANAGED_BUFFER_RELEASED
            return mvp, old_flags

        def read_1d(mv, n):
            s = 0.0
            for i in range(n):
                s += mv[i % 4]
            return s

        def write_1d(mv, n):
            for i in range(n):
                mv[i % 4] = float(i)

        def read_2d(mv, r, n):
            s = 0.0
            for j in range(n):
                s += mv[r, j]
            return s

        def write_2d(mv, r, n):
            for j in range(n):
                mv[r, j] = float(j)

        raw1 = array.array("d", [1.0, 2.0, 3.0, 4.0])
        mv1 = memoryview(raw1)
        mv1_slice = mv1[:]

        raw2 = array.array("d", [float(i) for i in range(16)])
        mv2 = memoryview(raw2).cast("B").cast("d", shape=[4, 4])

        # Warm up all 4 functions so Method JIT + LICM 2D preheader and Trace JIT compile.
        for _ in range(80):
            assert read_1d(mv1, 16) >= 0.0
            write_1d(mv1, 8)
            assert read_2d(mv2, 1, 4) == 22.0
            write_2d(mv2, 2, 4)

        # Case 1: 1D sliced view with mbuf released (mv1_slice->flags clear).
        mvp1, old1 = mark_mbuf_released_only(mv1_slice)
        try:
            for fn in (read_1d, write_1d):
                try:
                    fn(mv1_slice, 4)
                    raise AssertionError(f"{fn.__name__} did not raise ValueError")
                except ValueError as e:
                    assert "released" in str(e), repr(e)
        finally:
            mvp1.mbuf.contents.flags = old1

        # Case 2: 2D view in LICM-hoisted preheader with mbuf released.
        mvp2, old2 = mark_mbuf_released_only(mv2)
        try:
            for fn in (read_2d, write_2d):
                try:
                    fn(mv2, 1, 4)
                    raise AssertionError(f"{fn.__name__} did not raise ValueError")
                except ValueError as e:
                    assert "released" in str(e), repr(e)
        finally:
            mvp2.mbuf.contents.flags = old2

        # Case 3: Constant (closure) memoryview whose mbuf is released at compile time
        # exercises _PyJitIntrinsic_ClassifyMemViewFormat().
        raw3 = array.array("d", [1.0, 2.0, 3.0, 4.0])
        CONST_MV = memoryview(raw3)
        mvp3, old3 = mark_mbuf_released_only(CONST_MV)
        try:
            def read_const_mbuf_released():
                hits = 0
                for _ in range(120):
                    try:
                        _ = CONST_MV[0]
                    except ValueError:
                        hits += 1
                return hits

            assert read_const_mbuf_released() == 120
        finally:
            mvp3.mbuf.contents.flags = old3

        # Case 4: Real cyclic GC with memoryview slice & base cycle stays clean.
        class CyclicBA(bytearray):
            pass

        b = CyclicBA(b"abcd" * 4)
        m_cyc = memoryview(b)
        m_sub = m_cyc[:]
        b.ref = m_sub
        del b, m_cyc, m_sub
        gc.collect()
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(res.returncode, 0, f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_released_mbuf_jit_always(self):
        self._run_mbuf_released_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"}
        )

    def test_released_mbuf_trace_on(self):
        self._run_mbuf_released_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"}
        )


class TestTraceBufferSubclassGuard(unittest.TestCase):
    """P0-07: Trace 1D buffer fallbacks must guard exact receiver type/version so
    subclasses overriding __getitem__/__setitem__ are never bypassed."""

    def _run_subclass_scenario(self, env_extra):
        code = """
        import array

        class MyBA(bytearray):
            def __init__(self, *args, **kwargs):
                super().__init__(*args, **kwargs)
                self.gets = 0
                self.sets = 0

            def __getitem__(self, i):
                self.gets += 1
                return super().__getitem__(i) + 1000

            def __setitem__(self, i, v):
                self.sets += 1
                super().__setitem__(i, (v + 1) & 0xFF)

        class MyArray(array.array):
            def __init__(self, *args, **kwargs):
                self.gets = 0
                self.sets = 0

            def __getitem__(self, i):
                self.gets += 1
                return super().__getitem__(i) + 5000

            def __setitem__(self, i, v):
                self.sets += 1
                super().__setitem__(i, v + 7)

        def sum_1d(buf, n):
            total = 0
            for i in range(n):
                total += buf[i % 4]
            return total

        def write_1d(buf, n):
            for i in range(n):
                buf[i % 4] = i % 50

        # Warm up on plain array.array (hits obj.BufferGet1D / obj.BufferSet1D in trace)
        plain_arr = array.array("i", [1, 2, 3, 4])
        for _ in range(80):
            assert sum_1d(plain_arr, 40) == 100
            write_1d(plain_arr, 40)
            plain_arr[0], plain_arr[1], plain_arr[2], plain_arr[3] = 1, 2, 3, 4

        # Now pass a bytearray subclass AND an array.array subclass into the hot loops!
        my_ba = MyBA(b"\\x01\\x02\\x03\\x04")
        got_ba = sum_1d(my_ba, 20)
        assert my_ba.gets == 20, f"bytearray subclass __getitem__ bypassed: gets={my_ba.gets}"
        assert got_ba == 5 * (1 + 2 + 3 + 4) + 20 * 1000, got_ba

        write_1d(my_ba, 8)
        assert my_ba.sets == 8, f"bytearray subclass __setitem__ bypassed: sets={my_ba.sets}"
        assert list(my_ba) == [5, 6, 7, 8], list(my_ba)

        my_arr = MyArray("i", [1, 2, 3, 4])
        got_arr = sum_1d(my_arr, 20)
        assert my_arr.gets == 20, f"array subclass __getitem__ bypassed: gets={my_arr.gets}"
        assert got_arr == 5 * (1 + 2 + 3 + 4) + 20 * 5000, got_arr

        write_1d(my_arr, 8)
        assert my_arr.sets == 8, f"array subclass __setitem__ bypassed: sets={my_arr.sets}"
        assert list(my_arr) == [11, 12, 13, 14], list(my_arr)

        # Also test warming up on plain bytearray then switching to MyBA.
        def sum_ba(buf, n):
            total = 0
            for i in range(n):
                total += buf[i % 4]
            return total

        def write_ba(buf, n):
            for i in range(n):
                buf[i % 4] = i % 50

        plain_ba = bytearray(b"\\x01\\x02\\x03\\x04")
        for _ in range(80):
            assert sum_ba(plain_ba, 40) == 100
            write_ba(plain_ba, 40)
            plain_ba[:] = b"\\x01\\x02\\x03\\x04"

        my_ba2 = MyBA(b"\\x01\\x02\\x03\\x04")
        assert sum_ba(my_ba2, 20) == 50 + 20000
        assert my_ba2.gets == 20
        write_ba(my_ba2, 8)
        assert my_ba2.sets == 8
        assert list(my_ba2) == [5, 6, 7, 8]
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(res.returncode, 0, f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_subclass_override_trace_on(self):
        self._run_subclass_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"}
        )

    def test_subclass_override_jit_always(self):
        self._run_subclass_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"}
        )


class TestMemoryViewFormatPrefixAndLongSize(unittest.TestCase):
    """P1-01 & P1-02: Memoryview indexing must reject =/</> prefixes with
    NotImplementedError, and rop_parse_buffer_format must distinguish native
    vs standard l/L itemsize."""

    def _run_prefix_and_long_scenario(self, env_extra):
        code = """
        import array
        import ctypes
        import struct

        class Py_buffer(ctypes.Structure):
            _fields_ = [
                ("buf", ctypes.c_void_p),
                ("obj", ctypes.py_object),
                ("len", ctypes.c_ssize_t),
                ("itemsize", ctypes.c_ssize_t),
                ("readonly", ctypes.c_int),
                ("ndim", ctypes.c_int),
                ("format", ctypes.c_void_p),
                ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
                ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
                ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
                ("internal", ctypes.c_void_p),
            ]

        PyMemoryView_FromBuffer = ctypes.pythonapi.PyMemoryView_FromBuffer
        PyMemoryView_FromBuffer.argtypes = [ctypes.POINTER(Py_buffer)]
        PyMemoryView_FromBuffer.restype = ctypes.py_object

        def make_mv(fmt_bytes, itemsize, count=4):
            buf = (ctypes.c_ubyte * (itemsize * count))()
            for i in range(len(buf)):
                buf[i] = (i + 1) & 0xFF
            fmt_buf = ctypes.create_string_buffer(fmt_bytes)
            shape = (ctypes.c_ssize_t * 1)(count)
            strides = (ctypes.c_ssize_t * 1)(itemsize)
            raw = Py_buffer(
                ctypes.addressof(buf), None, itemsize * count, itemsize,
                0, 1, ctypes.addressof(fmt_buf), shape, strides, None, None,
            )
            mv = PyMemoryView_FromBuffer(ctypes.byref(raw))
            return mv, buf, fmt_buf, shape, strides

        def read_loop(mv, n):
            acc = 0
            for i in range(n):
                acc += mv[i % 4]
            return acc

        def write_loop(mv, n):
            for i in range(n):
                mv[i % 4] = i + 10

        # Warm up on valid 1D memoryview with 'h' (unclassified by IR oracle)
        # and 'i' (classified by IR oracle).
        ah = array.array("h", [1, 2, 3, 4])
        mvh = memoryview(ah)
        ai = array.array("i", [1, 2, 3, 4])
        mvi = memoryview(ai)
        for _ in range(80):
            assert read_loop(mvh, 40) >= 0
            write_loop(mvh, 40)
            assert read_loop(mvi, 40) >= 0
            write_loop(mvi, 40)

        # P1-01: memoryview with '=', '<', '>' prefixes MUST raise NotImplementedError
        # on BOTH reads and writes, leaving the underlying bytes untouched.
        for fmt_bytes, isz in (
            (b"=i", 4),
            (b"<i", 4),
            (b">i", 4),
            (b"=l", 4),
            (b"<l", 4),
            (b"=L", 4),
            (b"<d", 8),
        ):
            mv, buf, _f, _sh, _st = make_mv(fmt_bytes, isz)
            before = bytes(buf)
            try:
                read_loop(mv, 4)
                raise AssertionError(f"read_loop({fmt_bytes!r}) did not raise NotImplementedError")
            except NotImplementedError:
                pass
            try:
                write_loop(mv, 4)
                raise AssertionError(f"write_loop({fmt_bytes!r}) did not raise NotImplementedError")
            except NotImplementedError:
                pass
            assert bytes(buf) == before, f"buffer mutated on {fmt_bytes!r}"

        # P1-02: Native 'l'/'@l' vs standard '=l' itemsize check and native array('l')/('L').
        native_long_size = struct.calcsize("@l")
        al = array.array("l", [10, 20, 30, 40])
        aL = array.array("L", [10, 20, 30, 40])
        for _ in range(80):
            assert read_loop(al, 16) == 400
            write_loop(al, 8)
            al[0], al[1], al[2], al[3] = 10, 20, 30, 40
            assert read_loop(aL, 16) == 400
            write_loop(aL, 8)
            aL[0], aL[1], aL[2], aL[3] = 10, 20, 30, 40

        if native_long_size == 8:
            # Mismatched native 'l' with itemsize=4 or '=l' with itemsize=8 must not
            # misread/overwrite with the wrong width.
            mv_bad_std, buf_std, _f1, _sh1, _st1 = make_mv(b"=l", 8)
            before_std = bytes(buf_std)
            try:
                read_loop(mv_bad_std, 4)
                raise AssertionError("expected NotImplementedError for '=l' itemsize=8")
            except NotImplementedError:
                pass
            try:
                write_loop(mv_bad_std, 4)
                raise AssertionError("expected NotImplementedError for '=l' itemsize=8")
            except NotImplementedError:
                pass
            assert bytes(buf_std) == before_std

        # Native '@i' is valid on memoryview and must succeed.
        mv_at_i, buf_at_i, _f2, _sh2, _st2 = make_mv(b"@i", 4)
        write_loop(mv_at_i, 4)
        assert read_loop(mv_at_i, 4) == 10 + 11 + 12 + 13
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(res.returncode, 0, f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_prefix_and_long_size_trace_on(self):
        self._run_prefix_and_long_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"}
        )

    def test_prefix_and_long_size_jit_always(self):
        self._run_prefix_and_long_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"}
        )


class TestMethodVerifierV63AndSnapPlanV66(unittest.TestCase):
    """P1-05 & P1-06: Exercise Method JIT V63 path-intersection leaf proof on
    branching leaf-vs-reentrant-__del__ slots, and post-SnapPlan V66 ownership
    transfer verification across deferred temp stores and guard exits."""

    def _run_method_verifier_scenario(self, env_extra):
        code = """
        import sys

        del_log = []

        class ReentrantObj:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                del_log.append(self.tag)

        # P1-05: Branching slot that holds a leaf str on one branch and a
        # custom __del__ object on the other branch, then overwritten at join.
        def diamond_close(flag, n):
            acc = 0
            for i in range(n):
                if (i & 1) == 0 and flag:
                    x = "leaf_str"
                else:
                    x = ReentrantObj(i)
                # Overwrite x at the join: own.Close(x) MUST NOT be SAFE_DEALLOC!
                x = 123
                acc += x
            return acc

        assert diamond_close(True, 40) == 40 * 123
        assert len(del_log) == 20, f"expected 20 __del__ calls, got {len(del_log)}"
        del_log.clear()

        # P1-06: Deferred temp stores across guards (both hot path and cold
        # materialization exit) with counted objects & refcount accounting.
        class Box:
            def __init__(self, v):
                self.v = v

        def snap_materialization_stress(items, trigger_exit):
            total = 0
            for i in range(len(items)):
                a = items[i]
                b = Box(i)
                # Mix fast-path inline int ops with guard-failing object ops
                # so temp slots holding counted refs materialize on guard exit.
                if trigger_exit and i == len(items) - 1:
                    val = a + b.v
                else:
                    val = a + b.v
                total += val
            return total

        hot_items = list(range(60))
        for _ in range(40):
            assert snap_materialization_stress(hot_items, False) == sum(2 * i for i in range(60))

        # Trigger guard exit on the final element with a custom __add__ object.
        class CustomInt:
            def __init__(self, n):
                self.n = n

            def __add__(self, other):
                return self.n + other + 100

        cold_items = list(range(59)) + [CustomInt(59)]
        expected = sum(2 * i for i in range(59)) + 59 + 59 + 100
        assert snap_materialization_stress(cold_items, True) == expected
        print("OK")
        """
        res = _run_py_code(code, env_extra=env_extra)
        self.assertEqual(res.returncode, 0, f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}")
        self.assertEqual(res.stdout.strip(), "OK")

    def test_v63_and_snap_plan_v66_jit_always(self):
        self._run_method_verifier_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"}
        )

    def test_v63_and_snap_plan_v66_trace_on(self):
        self._run_method_verifier_scenario(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"}
        )


if __name__ == "__main__":
    unittest.main()

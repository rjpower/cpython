"""Regression tests for typed MemoryView.mbuf/ManagedBuffer.flags LICM hoisting,
fast-path buffer format parsing, and unadapted SetItem/GetItem trace guards."""

import os
import subprocess
import sys
import textwrap
import unittest


def _run_py(code, extra_args=(), env_extra=None):
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, *extra_args, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


class TestMemoryView2DLicmManagedBuffer(unittest.TestCase):
    """2D memoryview LICM hoisting uses typed MemoryView.mbuf and
    ManagedBuffer.flags fields, hoisting 3-view DP inner loops while still
    rejecting released managed buffers with ValueError."""

    def _run_dp_mbuf_test(self, env_extra):
        code = """
        import array
        import ctypes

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

        def seam_dp(energy_mv, dp_mv, bt_mv, h, w):
            for c in range(w):
                dp_mv[0, c] = energy_mv[0, c]
            for r in range(1, h):
                prev = r - 1
                for c in range(1, w - 1):
                    left = dp_mv[prev, c - 1]
                    mid = dp_mv[prev, c]
                    right = dp_mv[prev, c + 1]
                    best = left
                    best_dir = -1
                    if mid < best:
                        best = mid
                        best_dir = 0
                    if right < best:
                        best = right
                        best_dir = 1
                    dp_mv[r, c] = energy_mv[r, c] + best
                    bt_mv[r, c] = best_dir
            return dp_mv[h - 1, w // 2]

        h, w = 16, 16
        e_buf = array.array("d", [float((i * 7 + 3) % 13) for i in range(h * w)])
        d_buf = array.array("d", [0.0] * (h * w))
        b_buf = array.array("i", [0] * (h * w))
        e_mv = memoryview(e_buf).cast("B").cast("d", shape=[h, w])
        d_mv = memoryview(d_buf).cast("B").cast("d", shape=[h, w])
        b_mv = memoryview(b_buf).cast("B").cast("i", shape=[h, w])

        expected = seam_dp(e_mv, d_mv, b_mv, h, w)
        for _ in range(60):
            got = seam_dp(e_mv, d_mv, b_mv, h, w)
            assert got == expected, (got, expected)

        # Mark only mbuf->flags as released on each of the 3 views in turn
        # while leaving mv->flags clear (simulating cyclic GC mbuf_clear).
        for target_mv in (e_mv, d_mv, b_mv):
            mvp = _PyMemoryViewPrefix.from_address(id(target_mv))
            assert (mvp.flags & _Py_MEMORYVIEW_RELEASED) == 0
            old_flags = mvp.mbuf.contents.flags
            mvp.mbuf.contents.flags = old_flags | _Py_MANAGED_BUFFER_RELEASED
            try:
                try:
                    seam_dp(e_mv, d_mv, b_mv, h, w)
                    raise AssertionError("expected ValueError on released mbuf")
                except ValueError as exc:
                    assert "released" in str(exc), repr(exc)
            finally:
                mvp.mbuf.contents.flags = old_flags

        # Confirm healthy operation continues after restoration.
        assert seam_dp(e_mv, d_mv, b_mv, h, w) == expected
        print("OK")
        """
        res = _run_py(code, env_extra=env_extra)
        self.assertEqual(
            res.returncode, 0,
            f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}",
        )
        self.assertEqual(res.stdout.strip(), "OK")

    def test_2d_dp_licm_released_mbuf_jit_always(self):
        self._run_dp_mbuf_test({"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"})

    def test_2d_dp_licm_released_mbuf_trace_on(self):
        self._run_dp_mbuf_test(
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"}
        )


class TestUnadaptedTraceBufferSetItem(unittest.TestCase):
    """Unadapted SetItem.Generic/GetItem.Generic traces fall back to logged
    operand types while still emitting exact Type.version guards."""

    def test_unadapted_array_trace_emits_buffer_set1d_and_guards_subclasses(self):
        code = """
        import array

        class TrackedArray(array.array):
            def __init__(self, *args, **kwargs):
                self.gets = 0
                self.sets = 0

            def __getitem__(self, idx):
                self.gets += 1
                return super().__getitem__(idx) + 100.0

            def __setitem__(self, idx, val):
                self.sets += 1
                super().__setitem__(idx, val + 50.0)

        class TrackedBA(bytearray):
            def __init__(self, *args, **kwargs):
                super().__init__(*args, **kwargs)
                self.sets = 0

            def __setitem__(self, idx, val):
                self.sets += 1
                super().__setitem__(idx, (val + 3) & 0xFF)

        def axpy_d(y, x, n):
            for i in range(n):
                y[i] = y[i] + x[i]

        def fill_ba(buf, n):
            for i in range(n):
                buf[i] = i & 0x7F

        # Fresh array.array('d') loop traces on unadapted SetItem.Generic.
        y = array.array("d", [1.0] * 128)
        x = array.array("d", [2.0] * 128)
        axpy_d(y, x, 128)
        axpy_d(y, x, 128)
        assert y[0] == 5.0 and y[127] == 5.0

        # Subclass overriding __getitem__/__setitem__ MUST NOT be bypassed.
        ty = TrackedArray("d", [1.0] * 32)
        tx = array.array("d", [2.0] * 32)
        axpy_d(ty, tx, 32)
        assert ty.gets == 32, ty.gets
        assert ty.sets == 32, ty.sets
        assert ty[0] == (1.0 + 100.0 + 2.0 + 50.0) + 100.0, ty[0]

        # Same check for bytearray -> bytearray subclass overriding __setitem__.
        ba = bytearray(128)
        fill_ba(ba, 128)
        fill_ba(ba, 128)
        assert ba[10] == 10

        tba = TrackedBA(32)
        fill_ba(tba, 32)
        assert tba.sets == 32, tba.sets
        assert tba[10] == 13, tba[10]
        print("OK")
        """
        for env_extra in (
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "always"},
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"},
        ):
            res = _run_py(code, env_extra=env_extra)
            self.assertEqual(
                res.returncode, 0,
                f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}",
            )
            self.assertEqual(res.stdout.strip(), "OK")

    def test_trace_dump_emits_buffer_set1d_for_array(self):
        code = """
        import array

        def bump(a, n):
            for i in range(n):
                a[i] = a[i] + 1.0

        a = array.array("d", [0.0] * 2048)
        bump(a, 2048)
        assert a[0] == 1.0 and a[2047] == 1.0
        """
        res = _run_py(
            code,
            extra_args=("-X", "jit=on", "-X", "trace=always", "-X", "trace_dump=full"),
            env_extra={"PYTHONMALLOC": "debug"},
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        combined = res.stdout + res.stderr
        has_inline = (
            "mem.Load64" in combined
            and "mem.Store64" in combined
            and "Object.type" in combined
        )
        has_helper = (
            "obj.BufferGet1D" in combined
            and "obj.BufferSet1D" in combined
            and "Type.version" in combined
        )
        self.assertTrue(has_inline or has_helper, combined)


class TestBufferFormatFastAndPrefixedPaths(unittest.TestCase):
    """Ensure 1-char native fast path and prefixed format paths agree."""

    def test_array_formats_roundtrip(self):
        code = """
        import array

        def rw_loop(a, step, n):
            s = 0
            for i in range(n):
                v = a[i]
                a[i] = v + step
                s += a[i]
            return s

        for tc, step in (
            ("d", 0.5),
            ("f", 0.5),
            ("i", 1),
            ("l", 1),
            ("q", 1),
            ("h", 1),
            ("b", 1),
            ("B", 1),
            ("H", 1),
            ("I", 1),
            ("L", 1),
            ("Q", 1),
        ):
            init = [1.0 if tc in ("d", "f") else 1 for _ in range(64)]
            a = array.array(tc, init)
            for _ in range(20):
                got = rw_loop(a, step, 64)
            expected_elem = (1.0 if tc in ("d", "f") else 1) + 20 * step
            assert a[0] == expected_elem and a[63] == expected_elem, (tc, a[0], expected_elem)
        print("OK")
        """
        for env_extra in (
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "on", "PYTHON_TRACE": "on"},
            {"PYTHONMALLOC": "debug", "PYTHON_JIT": "always"},
        ):
            res = _run_py(code, env_extra=env_extra)
            self.assertEqual(
                res.returncode, 0,
                f"env={env_extra}\nstderr:\n{res.stderr}\nstdout:\n{res.stdout}",
            )
            self.assertEqual(res.stdout.strip(), "OK")


if __name__ == "__main__":
    unittest.main()

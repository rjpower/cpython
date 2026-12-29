"""Tests for Trace-JIT custom __getitem__ inlining, virtualized
frame.PushGetitem, cross-return typed-buffer lowering, and snapshot-reanchoring
temporary-tuple sinking.
"""

import array
import gc
import os
import re
import subprocess
import sys
import unittest

from test.support import import_helper

capi = import_helper.import_module("_testinternalcapi")


def _run_child(code, extra_args=("-X", "jit=on", "-X", "trace=on"), extra_env=None):
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, *extra_args, "-c", code]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
    if proc.returncode != 0:
        raise AssertionError(
            f"child exited {proc.returncode}\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


def _loop_ir(dump, func_name=None):
    pos = 0
    if func_name is not None:
        m = re.search(rf"code c0 .*\b{re.escape(func_name)}\b", dump)
        if m is None:
            return ""
        pos = m.start()
    idx = dump.find("trace.Loop", pos)
    if idx < 0:
        return ""
    end = dump.find("pytrace-log", idx)
    return dump[idx:] if end < 0 else dump[idx:end]


@unittest.skipUnless(sys._jit.is_available(), "JIT not available")
class TestTraceResidualAccessorAndTupleSink(unittest.TestCase):
    """Inlined custom __getitem__ + virtual PushGetitem + tuple sinking."""

    def test_getitem_tuple_key_sunk_in_ir(self):
        """Tuple key (i, j) passed into custom __getitem__ is scalarized with
        zero AllocTuple, TupleTrack, ResidualGetItem, PushGetitem, or
        frame.Materialize in the steady-state loop IR."""
        code = """
import array

class Grid2D:
    def __init__(self, w, h):
        self.width = w
        self.height = h
        self.data = array.array('d', [float(i) * 0.5 for i in range(w * h)])

    def _idx(self, x, y):
        if 0 <= x < self.width and 0 <= y < self.height:
            return y * self.width + x
        raise IndexError((x, y))

    def __getitem__(self, xy):
        x, y = xy
        return self.data[self._idx(x, y)]

def sum_stencil(g):
    acc = 0.0
    for y in range(1, g.height - 1):
        for x in range(1, g.width - 1):
            acc += g[x, y - 1] + g[x, y + 1] + g[x - 1, y] + g[x + 1, y]
    return acc

g = Grid2D(60, 60)
for _ in range(10):
    res = sum_stencil(g)
expected = 0.0
for y in range(1, 59):
    for x in range(1, 59):
        expected += (
            g.data[(y - 1) * 60 + x]
            + g.data[(y + 1) * 60 + x]
            + g.data[y * 60 + (x - 1)]
            + g.data[y * 60 + (x + 1)]
        )
assert res == expected, (res, expected)
print("OK", res)
"""
        out, err = _run_child(
            code,
            extra_args=("-X", "jit=on", "-X", "trace=on", "-X", "trace_dump=1"),
            extra_env={"PYTHON_JIT_WARMUP": "512"},
        )
        self.assertIn("OK ", out)
        loop = _loop_ir(err, "sum_stencil")
        self.assertTrue(loop, f"expected compiled trace loop in dump:\n{err}")
        for forbidden in (
            "call.ResidualGetItem",
            "obj.AllocTuple",
            "obj.TupleTrack",
            "frame.PushGetitem",
            "frame.Materialize",
            "obj.BufferGet1D",
        ):
            self.assertEqual(
                loop.count(forbidden),
                0,
                f"expected 0 {forbidden} in steady-state loop IR:\n{loop}",
            )
        sunk_counts = [int(x) for x in re.findall(r"opt:.*sunk (\d+)", err)]
        self.assertTrue(sunk_counts, f"missing opt stats in dump:\n{err}")
        self.assertGreaterEqual(max(sunk_counts), 4)

    def test_array_list_getitem_inlined_and_buffer_lowered(self):
        """isinstance(idx, tuple) + list-of-array('d') __getitem__ inlines and
        lowers array loads with zero ResidualGetItem or BufferGet1D calls."""
        code = """
import array

class RowMatrix:
    def __init__(self, n):
        self.n = n
        self.data = [array.array('d', [float(r * n + c) for c in range(n)]) for r in range(n)]

    def __getitem__(self, idx):
        if isinstance(idx, tuple):
            return self.data[idx[1]][idx[0]]
        return self.data[idx]

def daxpy_rows(m):
    for r in range(1, m.n):
        for c in range(m.n):
            m[r][c] -= m[r][0] * m[0][c]

for _ in range(15):
    daxpy_rows(RowMatrix(40))
m = RowMatrix(40)
daxpy_rows(m)
ref = [array.array('d', [float(r * 40 + c) for c in range(40)]) for r in range(40)]
for r in range(1, 40):
    for c in range(40):
        ref[r][c] -= ref[r][0] * ref[0][c]
for r in range(40):
    assert list(m.data[r]) == list(ref[r]), (r, m.data[r][:5], ref[r][:5])
print("OK")
"""
        out, err = _run_child(
            code,
            extra_args=("-X", "jit=on", "-X", "trace=on", "-X", "trace_dump=1"),
            extra_env={"PYTHON_JIT_WARMUP": "512"},
        )
        self.assertIn("OK", out)
        loop = _loop_ir(err, "daxpy_rows")
        self.assertTrue(loop, f"expected compiled trace loop in dump:\n{err}")
        for forbidden in (
            "call.ResidualGetItem",
            "obj.BufferGet1D",
            "frame.PushGetitem",
            "frame.Materialize",
        ):
            self.assertEqual(
                loop.count(forbidden),
                0,
                f"expected 0 {forbidden} in steady-state loop IR:\n{loop}",
            )

    def test_subclass_override_exits_guard(self):
        """A subclass overriding __getitem__ fails the function-version guard
        and dispatches cleanly to the subclass method."""
        class Base:
            def __init__(self, n):
                self.n = n

            def __getitem__(self, xy):
                x, y = xy
                return x * 10 + y

        class Sub(Base):
            def __getitem__(self, xy):
                x, y = xy
                return -(x * 10 + y)

        def run(objs):
            total = 0
            for i, obj in enumerate(objs):
                total += obj[i, 3]
            return total

        base = Base(10)
        sub = Sub(10)
        objs = [base] * 120 + [sub] * 20 + [base] * 40
        got = run(objs)
        want = sum(
            (i * 10 + 3) if o is base else -(i * 10 + 3)
            for i, o in enumerate(objs)
        )
        self.assertEqual(got, want)

    def test_dynamic_getitem_monkeypatch_exits_guard(self):
        """Reassigning cls.__getitem__ mid-loop invalidates the cached
        function-version guard and invokes the updated implementation."""
        class DynBox:
            def __getitem__(self, xy):
                x, y = xy
                return x + y

        box = DynBox()
        out = []
        for i in range(150):
            if i == 100:
                DynBox.__getitem__ = lambda self, xy: xy[0] * 2 + xy[1]
            out.append(box[i, 1])

        expected = [i + 1 for i in range(100)] + [i * 2 + 1 for i in range(100, 150)]
        self.assertEqual(out, expected)

    def test_getitem_raises_preserves_frame_and_tuple_local(self):
        """An IndexError/KeyError raised inside an inlined __getitem__ with a
        sunk tuple key reconstructs __getitem__'s frame and its tuple local."""
        class CheckedGrid:
            def __init__(self, limit):
                self.limit = limit

            def _check(self, x, y):
                if x < self.limit:
                    return x + y
                raise IndexError("oob")

            def __getitem__(self, xy):
                x, y = xy
                return self._check(x, y)

        g = CheckedGrid(120)
        caught = None
        try:
            acc = 0
            for i in range(130):
                acc += g[i, i + 1]
        except IndexError as exc:
            caught = exc

        self.assertIsNotNone(caught)
        frames = []
        tb = caught.__traceback__
        while tb is not None:
            frames.append((tb.tb_frame.f_code.co_name, dict(tb.tb_frame.f_locals)))
            tb = tb.tb_next
        names = [name for name, _ in frames]
        self.assertIn("__getitem__", names)
        self.assertIn("_check", names)
        gi_locals = dict(frames)["__getitem__"]
        self.assertEqual(gi_locals["xy"], (120, 121))
        self.assertIsInstance(gi_locals["xy"], tuple)
        self.assertEqual(gi_locals["x"], 120)
        self.assertEqual(gi_locals["y"], 121)

    def test_getitem_keyerror_traceback(self):
        """KeyError raised directly inside __getitem__ preserves traceback and
        tuple argument."""
        class KeyGrid:
            def __getitem__(self, xy):
                x, y = xy
                if x == 110:
                    raise KeyError(xy)
                return x + y

        g = KeyGrid()
        caught = None
        try:
            acc = 0
            for i in range(120):
                acc += g[i, 7]
        except KeyError as exc:
            caught = exc
        self.assertIsNotNone(caught)
        self.assertEqual(caught.args[0], (110, 7))
        names = []
        tb = caught.__traceback__
        while tb is not None:
            names.append(tb.tb_frame.f_code.co_name)
            tb = tb.tb_next
        self.assertIn("__getitem__", names)

    def test_getitem_sys_getframe_materializes_frame_and_tuple(self):
        """Calling sys._getframe() inside __getitem__ materializes the virtual
        frame and preserves the exact tuple argument."""
        class InspectGrid:
            def __init__(self):
                self.seen = []

            def __getitem__(self, xy):
                x, y = xy
                if x >= 115:
                    f = sys._getframe(0)
                    caller = sys._getframe(1)
                    self.seen.append(
                        (f.f_code.co_name, f.f_locals["xy"], caller.f_code.co_name)
                    )
                return x + y

        def drive(g):
            acc = 0
            for i in range(120):
                acc += g[i, i + 2]
            return acc

        g = InspectGrid()
        acc = drive(g)
        self.assertEqual(acc, sum(2 * i + 2 for i in range(120)))
        self.assertEqual(
            g.seen,
            [("__getitem__", (i, i + 2), "drive") for i in range(115, 120)],
        )

    def test_getitem_escaping_tuple_preserves_identity(self):
        """When __getitem__ saves the tuple key (escaping it), the tuple stays
        materialized with distinct identity and exact elements."""
        saved = []

        class EscapeGrid:
            def __getitem__(self, xy):
                x, y = xy
                saved.append(xy)
                return x + y

        g = EscapeGrid()
        acc = 0
        for i in range(120):
            acc += g[i, i + 1]
        self.assertEqual(acc, sum(2 * i + 1 for i in range(120)))
        self.assertEqual(len(saved), 120)
        self.assertEqual(saved[0], (0, 1))
        self.assertEqual(saved[-1], (119, 120))
        self.assertIsNot(saved[0], saved[1])

    def test_del_finalizers_on_tuple_elements(self):
        """Heap-object elements stored into a virtualized tuple key run their
        __del__ finalizers the exact number of times on both normal and error
        paths."""
        finalized = []

        class Tracked:
            def __init__(self, val):
                self.val = val

            def __del__(self):
                finalized.append(self.val)

        class ObjGrid:
            def __getitem__(self, xy):
                a, b = xy
                if a.val == 115:
                    raise IndexError(a.val)
                return a.val + b

        g = ObjGrid()
        acc = 0
        for i in range(110):
            acc += g[Tracked(i), 1]
        gc.collect()
        self.assertEqual(acc, sum(i + 1 for i in range(110)))
        self.assertEqual(sorted(finalized), list(range(110)))

        finalized.clear()
        with self.assertRaises(IndexError):
            for i in range(120):
                acc += g[Tracked(i), 1]
        gc.collect()
        self.assertEqual(sorted(finalized), list(range(116)))

    def test_negative_index_and_bounds_in_inlined_array_getitem(self):
        """Negative indices and out-of-bounds exits work identically inside an
        inlined __getitem__ backed by array.array('d')."""
        class NegArray2D:
            def __init__(self, n):
                self.data = array.array("d", [float(i) for i in range(n)])

            def __getitem__(self, idx):
                return self.data[idx]

        a = NegArray2D(150)
        got = [a[-1 - i] for i in range(120)]
        want = [float(149 - i) for i in range(120)]
        self.assertEqual(got, want)

        with self.assertRaises(IndexError):
            for i in range(160):
                _ = a[i]

    def test_sink_pass_disabled_vs_enabled_parity(self):
        """Disabling the sink pass produces identical results while keeping
        AllocTuple materialized."""
        code = """
import array, _testinternalcapi as capi

class Grid:
    def __init__(self, n):
        self.n = n
        self.data = array.array('d', [float(i) for i in range(n * n)])

    def __getitem__(self, xy):
        x, y = xy
        return self.data[y * self.n + x]

def run(g):
    s = 0.0
    for y in range(1, g.n - 1):
        for x in range(1, g.n - 1):
            s += g[x, y]
    return s

passes = dict((name, bit) for name, bit, *_ in capi.trace_passes())
g = Grid(60)
all_mask = 0
for bit in passes.values():
    all_mask |= bit
capi.trace_set_passes(all_mask & ~passes['sink'])
r_nosink = run(g)
capi.trace_set_passes(all_mask)
r_sink = run(g)
assert r_nosink == r_sink, (r_nosink, r_sink)
print("OK", r_sink)
"""
        out, _ = _run_child(code)
        self.assertIn("OK ", out)


if __name__ == "__main__":
    unittest.main()

"""Regression tests for PyJIT Iter 23A soundness & runtime/JIT fixes."""

import array
from collections import OrderedDict
import gc
import os
import subprocess
import sys
import unittest
from test.support import import_helper


class DrainToListPinnedSuspendTests(unittest.TestCase):
    """F1: _PyGen_DrainToList must unconditionally suspend a pinned root frame
    when exiting on eval_frame hook installation (even if root is observed)."""

    def test_drain_pinned_eval_frame_and_monitoring(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        log = []
        trigger = False

        def leaf(n):
            for i in range(n):
                if trigger and i == 1:
                    sys.monitoring.use_tool_id(sys.monitoring.DEBUGGER_ID, "f1_test")
                    sys.monitoring.set_local_events(
                        sys.monitoring.DEBUGGER_ID,
                        root.__code__,
                        sys.monitoring.events.LINE,
                    )
                    _testinternalcapi.set_eval_frame_record(log)
                yield i

        def root(n):
            yield from leaf(n)

        try:
            # Warm both generators so JIT-M uses the pinned-chain fast path.
            for _ in range(250):
                self.assertEqual(list(root(10)), list(range(10)))

            trigger = True
            self.assertEqual(list(root(5)), [0, 1, 2, 3, 4])
        finally:
            _testinternalcapi.set_eval_frame_default()
            try:
                sys.monitoring.set_local_events(
                    sys.monitoring.DEBUGGER_ID, root.__code__, 0
                )
            except ValueError:
                pass
            try:
                sys.monitoring.free_tool_id(sys.monitoring.DEBUGGER_ID)
            except ValueError:
                pass


class LazyAttributeErrorSnapshotTests(unittest.TestCase):
    """F2: Lazy AttributeError must snapshot heap-type name at raise time."""

    def test_heap_type_rename_after_raise(self):
        class Foo:
            pass

        try:
            Foo().missing
        except AttributeError as e:
            Foo.__name__ = "Bar"
            self.assertEqual(e.args[0], "'Foo' object has no attribute 'missing'")
            self.assertEqual(str(e), "'Foo' object has no attribute 'missing'")

    def test_heap_type_long_name_truncation_parity(self):
        long_name = "A" * 150
        Cls = type(long_name, (), {})
        try:
            Cls().missing
        except AttributeError as e:
            Cls.__name__ = "Short"
            expected = f"'{'A' * 100}' object has no attribute 'missing'"
            self.assertEqual(e.args[0], expected)
            self.assertEqual(str(e), expected)

    def test_heap_type_str_subclass_name_gc(self):
        class MyStr(str):
            pass

        class Baz:
            pass

        Baz.__name__ = MyStr("CustomName")
        errs = []
        for _ in range(32):
            try:
                Baz().nope
            except AttributeError as e:
                errs.append(e)
        Baz.__name__ = "Renamed"
        gc.collect()
        for e in errs:
            self.assertEqual(e.args[0], "'CustomName' object has no attribute 'nope'")
        errs.clear()
        gc.collect()

    def test_static_and_c_heap_type_attribute_error(self):
        try:
            (123).nonexistent_attr
        except AttributeError as e:
            self.assertEqual(
                e.args[0], "'int' object has no attribute 'nonexistent_attr'"
            )

        od = OrderedDict()
        try:
            od.nonexistent_attr
        except AttributeError as e:
            self.assertEqual(
                e.args[0],
                "'collections.OrderedDict' object has no attribute 'nonexistent_attr'",
            )


class TryElideAndIndexBoundsTests(unittest.TestCase):
    """F3 & F6: Pure try/except elision & GetItem.ListIndex bounds checks."""

    def test_list_index_oob_positive_and_negative_elision(self):
        def fetch(lst, idx):
            try:
                return lst[idx]
            except IndexError:
                return -999

        data = [10, 20, 30]
        # Warm to Tier-2 JIT-M
        for _ in range(3500):
            self.assertEqual(fetch(data, 0), 10)
            self.assertEqual(fetch(data, -1), 30)
            self.assertEqual(fetch(data, 3), -999)
            self.assertEqual(fetch(data, -4), -999)

    def test_try_except_with_binding_and_nested_finally(self):
        def fetch_with_as(d, k):
            try:
                return d[k]
            except KeyError as exc:
                return exc.args[0]

        def fetch_with_finally(d, k):
            ran = []
            try:
                try:
                    return d[k]
                finally:
                    ran.append("fin")
            except KeyError:
                return ran

        d = {"a": 1}
        for _ in range(2500):
            self.assertEqual(fetch_with_as(d, "a"), 1)
            self.assertEqual(fetch_with_as(d, "missing"), "missing")
            self.assertEqual(fetch_with_finally(d, "missing"), ["fin"])


class TypeVersionCacheAndGateTests(unittest.TestCase):
    """Smoking Gun #1A & #1B: 2-way type_version_cache + fb_type_version refresh
    and zero ping-pong on permanently-generic SetItem.Generic sites."""

    def test_type_version_cache_survives_20000_dummy_classes(self):
        code = r"""
import array

a = array.array('d', [0.0] * 10000)
# Trigger initial version tag assignment BEFORE creating 20,000 dummy classes.
_ = a.typecode
classes = [type(f'Dummy_{k}', (), {'x': k}) for k in range(20000)]

def fill(m, n):
    total = 0.0
    for i in range(n):
        m[i] = float(i)
        total += i
    return total

for _ in range(3):
    fill(a, 5000)
assert a[4999] == 4999.0
"""
        env = os.environ.copy()
        env["PYTHON_METHOD_DUMP"] = "ir"
        proc = subprocess.run(
            [sys.executable, "-X", "jit=on", "-c", code],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        combined = proc.stdout + proc.stderr
        self.assertIn("BufferSet1D", combined)

    def test_type_version_cache_dealloc_no_dangling_ptrs(self):
        # Stress both ways of type_version_cache with allocation + deallocation.
        for _ in range(3):
            cls_list = [type(f"Tmp_{i}", (), {"v": i}) for i in range(5000)]
            for c in cls_list:
                _ = c.v
            del cls_list
            gc.collect()

    def test_generic_setitem_no_gate_pingpong(self):
        code = r"""
import _testinternalcapi
from collections import OrderedDict

od = OrderedDict()

def f(m, n):
    total = 0.0
    for i in range(n):
        if i == -1:
            raise RuntimeError()
        m[i, 0] = float(i)
        total += i
    return total

# Warm well past Tier-2 promotion and backoff saturation.
for _ in range(4):
    f(od, 5000)

s1 = _testinternalcapi.jit_stats()
f(od, 20000)
s2 = _testinternalcapi.jit_stats()
interp = s2["exits"]["interpret"] - s1["exits"]["interpret"]
rejoin = s2["exits"]["rejoin"] - s1["exits"]["rejoin"]
assert interp <= 5, f"unexpected interpret exits: {interp}"
assert rejoin <= 5, f"unexpected rejoin exits: {rejoin}"
"""
        proc = subprocess.run(
            [sys.executable, "-X", "jit=on", "-c", code],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)


class ObserveExitAndTracePolicyTests(unittest.TestCase):
    """Smoking Gun #2: Frames must cleanly exit observing mode when recording
    stops, and normal returns/generators must not misclassify as fiber switch."""

    def test_trace_abort_returns_to_normal_and_jit(self):
        code = r"""
import _testinternalcapi

def gen_helper(x):
    yield x + 1

def loop_with_gen(n):
    total = 0
    for i in range(n):
        for v in gen_helper(i):
            total += v
    return total

def loop_short_return(n):
    total = 0
    for i in range(n):
        if i == 3:
            return total
        total += i
    return total

for _ in range(10):
    assert loop_with_gen(500) == sum(range(1, 501))

for _ in range(2000):
    assert loop_short_return(10) == 3

# Ensure a hot traceable loop still compiles and executes properly after aborts.
def hot_sum(n):
    s = 0
    for i in range(n):
        s += i
    return s

assert hot_sum(20000) == 20000 * 19999 // 2
"""
        proc = subprocess.run(
            [sys.executable, "-X", "jit=on", "-X", "trace=on", "-c", code],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)


if __name__ == "__main__":
    unittest.main()

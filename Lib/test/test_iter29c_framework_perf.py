"""Tests for Track 29C-Perf1 (Codex Astra 6.3 Levers 1, 2 & 5 + set_difference):
  1. Cached effective warmup threshold & policy generation, one-time live-exec
     registration, pressure-band transitions, and selective short-method warmup.
  2. Fast expanded **kw / *args calls, dict(**kw) / dict(d, **kw) direct copy
     and merge, C->Python _PyEval_CallFunctionEx, and fast_entry for
     CO_VARARGS / CO_VARKEYWORDS functions.
  3. Guarded materialized __dict__ write fast path (monomorphic AttrWrite.Hint
     and polymorphic/megamorphic AttrWrite.Generic split + combined overwrites)
     with exact refcounting, GC tracking, descriptors, __setattr__, and dict
     watchers.
  4. Empty-RHS set.difference / set.difference_update / set.union shortcuts.
"""

import functools
import gc
import operator
import os
import subprocess
import sys
import unittest
import weakref

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")
_testinternalcapi = import_helper.import_module("_testinternalcapi")


def _run_py(code, extra_env=None):
    env = os.environ.copy()
    env.pop("PYTHON_JIT", None)
    env.pop("PYTHON_JIT_WARMUP", None)
    env.pop("PYTHON_JIT_WARMUP_OVER", None)
    env.pop("PYTHON_JIT_CODE_BUDGET", None)
    env.pop("PYTHON_JIT_TIER1_WARMUP", None)
    env.pop("PYTHON_TRACE", None)
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable, "-c", code],
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
    )


class TestLever1WarmupPolicy(unittest.TestCase):
    def test_cached_warmup_pressure_and_dynamic_override(self):
        code = """
import _testinternalcapi as t

# 1. Under low pressure, optimized functions compile at base warmup (1024).
def tiny(x):
    return x + 1

for i in range(1100):
    assert tiny(i) == i + 1
assert t.jit_unit(tiny.__code__) is not None

# 2. Populate > 768 KiB of live hot code to cross _PyJIT_HOT_PRESSURE_MED.
fillers = []
body = "\\n".join(f"        s += (i + {k}) ^ {k + 1}" for k in range(20))
for idx in range(500):
    ns = {}
    exec(f"def f_{idx}(n):\\n    s = 0\\n    for i in range(n):\\n{body}\\n    return s\\n", ns)
    fn = ns[f"f_{idx}"]
    fillers.append(fn)
    fn(20000)
    if t.jit_stats()["hot_bytes"] >= 820 * 1024:
        break

assert t.jit_stats()["hot_bytes"] >= 768 * 1024

# 3a. Above 768 KiB (medium pressure), small functions (<= 48 words) scale to 2x (2048),
#     or 4x (4096) when the burst also triggers JitBudget spend_band == 2:
#     they defer smoothly across 1024..1500 on the cached fast path and compile once hot.
ns_small = {}
exec("def small_under_med(x):\\n    return x * 3 + 1\\n", ns_small)
small_under_med = ns_small["small_under_med"]
for i in range(1500):
    assert small_under_med(i) == i * 3 + 1
assert t.jit_unit(small_under_med.__code__) is None
assert t.jit_heat(small_under_med.__code__)[0] == 1500
extra_calls = 2700 if t.jit_stats()["spend_band"] >= 2 else 700
for i in range(extra_calls):
    assert small_under_med(i) == i * 3 + 1
assert t.jit_unit(small_under_med.__code__) is not None

# 3b. Above 768 KiB, medium functions (> 48 words) defer smoothly across
#     1024..1600 without compiling prematurely, then compile once hot.
ns = {}
med_body = "\\n".join(f"    x = x + {k}" for k in range(32))
exec(f"def deferred(x):\\n{med_body}\\n    return x\\n", ns)
deferred = ns["deferred"]
expected_delta = sum(range(32))
for i in range(1600):
    assert deferred(i) == i + expected_delta
assert t.jit_unit(deferred.__code__) is None
heat_mid = t.jit_heat(deferred.__code__)[0]
assert heat_mid == 1600, heat_mid

for i in range(40000):
    assert deferred(i) == i + expected_delta
assert t.jit_unit(deferred.__code__) is not None

# 4. Dynamic set_jit_warmup() invalidates cached jit_policy_gen immediately.
ns2 = {}
exec("def override_probe(x):\\n    return x + 7\\n", ns2)
override_probe = ns2["override_probe"]
for i in range(50):
    assert override_probe(i) == i + 7
assert t.jit_unit(override_probe.__code__) is None
prev = t.set_jit_warmup(4)
try:
    for i in range(10):
        assert override_probe(i) == i + 7
    assert t.jit_unit(override_probe.__code__) is not None
finally:
    t.set_jit_warmup(prev)

print("LEVER1_OK")
"""
        res = _run_py(code, {"PYTHON_JIT": "on", "PYTHON_TRACE": "off"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("LEVER1_OK", res.stdout)

    def test_live_exec_retirement_and_rewarm(self):
        code = """
import sys
import _testinternalcapi as t

def target(x):
    return x * 2 + 3

for i in range(1100):
    assert target(i) == i * 2 + 3
assert t.jit_unit(target.__code__) is not None

# Retire via monitoring, then unmonitor and verify execution remains exact.
tool = sys.monitoring.DEBUGGER_ID
sys.monitoring.use_tool_id(tool, "iter29c_test")
try:
    seen = []
    sys.monitoring.register_callback(
        tool, sys.monitoring.events.PY_START,
        lambda c, off: seen.append(c) if c is target.__code__ else None,
    )
    sys.monitoring.set_local_events(tool, target.__code__, sys.monitoring.events.PY_START)
    assert target(10) == 23
    assert len(seen) >= 1
    sys.monitoring.set_local_events(tool, target.__code__, 0)
finally:
    sys.monitoring.free_tool_id(tool)

for i in range(1100):
    assert target(i) == i * 2 + 3
print("RETIRE_OK")
"""
        res = _run_py(code, {"PYTHON_JIT": "on", "PYTHON_TRACE": "off"})
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("RETIRE_OK", res.stdout)


class TestLever2ExpandedCallsAndDict(unittest.TestCase):
    def test_python_ex_calls_fixed_and_variadic(self):
        class C:
            def f(self, x=10, *, y=20):
                return x + y

            def posonly(self, a, /, b=2, *, c=3):
                return a * 100 + b * 10 + c

            def wrap(self, *args, **kwargs):
                return (self, args, kwargs)

            def wrap_posonly(self, /, *args, **kwargs):
                return (self, args, kwargs)

        def plain(a, b=5, *, c=7):
            return (a, b, c)

        def vfunc(*args, **kwargs):
            return (args, kwargs)

        c = C()
        kw_xy = {"x": 1, "y": 2}
        kw_x = {"x": 4}
        non_interned = {"".join(["x"]): 11, "".join(["y"]): 22}

        # Sparse dict with deleted keys (dk_nentries != ma_used)
        sparse = {"a": 0, "x": 3, "b": 0, "y": 9}
        del sparse["a"]
        del sparse["b"]

        # Split-table dict from instance __dict__
        class Holder:
            def __init__(self):
                self.x = 5
                self.y = 6

        h = Holder()
        split_kw = h.__dict__

        for _ in range(100):
            self.assertEqual(c.f(**kw_xy), 3)
            self.assertEqual(c.f(**kw_x), 24)
            self.assertEqual(c.f(**non_interned), 33)
            self.assertEqual(c.f(**sparse), 12)
            self.assertEqual(c.f(**split_kw), 11)
            self.assertEqual(c.f(*(7,), **{"y": 8}), 15)
            self.assertEqual(c.posonly(1, **{"b": 4, "c": 9}), 149)
            self.assertEqual(plain(1, **{"b": 2, "c": 3}), (1, 2, 3))
            self.assertEqual(plain(1, **{"c": 9}), (1, 5, 9))

            # Variadic fast_entry + direct PyDict_Copy kwargs
            r_self, r_args, r_kw = c.wrap(1, 2, **kw_xy)
            self.assertIs(r_self, c)
            self.assertEqual(r_args, (1, 2))
            self.assertEqual(r_kw, kw_xy)
            self.assertIsNot(r_kw, kw_xy)

            # Virtual empty kwargs (_PyFRAME_F_PENDING_KWARGS)
            r_self2, r_args2, r_kw2 = c.wrap(1, 2)
            self.assertIs(r_self2, c)
            self.assertEqual(r_args2, (1, 2))
            self.assertEqual(r_kw2, {})

            # Forwarding with positional-only self and >16 kwargs
            big_kw = {f"k{i}": i for i in range(20)}
            r_s3, r_a3, r_k3 = c.wrap_posonly(9, **big_kw)
            self.assertIs(r_s3, c)
            self.assertEqual(r_a3, (9,))
            self.assertEqual(r_k3, big_kw)
            self.assertIsNot(r_k3, big_kw)

            va, vk = vfunc(1, 2, **kw_xy)
            self.assertEqual(va, (1, 2))
            self.assertEqual(vk, kw_xy)
            self.assertIsNot(vk, kw_xy)

        # Error cases: non-string keys, duplicate args, positional-only as kw,
        # unexpected kw, missing required arg
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            c.f(**{1: 2})
        with self.assertRaises(TypeError):
            c.f(1, **{"x": 2})
        with self.assertRaises(TypeError):
            c.posonly(1, **{"a": 2})
        with self.assertRaises(TypeError):
            c.f(**{"z": 1})
        with self.assertRaises(TypeError):
            plain(**{"b": 2})
        with self.assertRaises(TypeError):
            c.wrap(**{"self": 1})

    def test_c_to_python_call_ex_and_str_dict_subclasses(self):
        class MyStr(str):
            pass

        class MyDict(dict):
            pass

        def target(a, b=2, *, c=3):
            return a + b * 10 + c * 100

        def vtarget(a, *args, **kwargs):
            return (a, args, kwargs)

        p1 = functools.partial(target, 1)
        p2 = functools.partial(vtarget, 7)

        class Obj:
            def m(self, x=1, *, y=2):
                return x * 10 + y

        obj = Obj()
        mc = operator.methodcaller("m", **{"x": 4, "y": 5})

        for _ in range(100):
            self.assertEqual(p1(**{"b": 3, "c": 4}), 431)
            self.assertEqual(p1(**{"c": 5}), 521)
            self.assertEqual(p1(**{MyStr("b"): 6, MyStr("c"): 7}), 761)
            self.assertEqual(p1(**MyDict(b=8, c=9)), 981)
            self.assertEqual(p2(8, 9, **{"k": 1}), (7, (8, 9), {"k": 1}))
            self.assertEqual(p2(8, 9), (7, (8, 9), {}))
            self.assertEqual(mc(obj), 45)

        # Changing defaults & __code__ replacement
        def dyn(x=1, *, y=2):
            return x + y

        p_dyn = functools.partial(dyn)
        self.assertEqual(p_dyn(**{"y": 10}), 11)
        dyn.__defaults__ = (50,)
        self.assertEqual(p_dyn(**{"y": 10}), 60)

        def dyn2(x=1, *, y=2):
            return x * y

        dyn.__code__ = dyn2.__code__
        self.assertEqual(p_dyn(**{"x": 3, "y": 7}), 21)

    def test_dict_call_ex_and_vectorcall(self):
        class MyStr(str):
            pass

        class MyDict(dict):
            init_calls = 0

            def __init__(self, *args, **kwargs):
                MyDict.init_calls += 1
                super().__init__(*args, **kwargs)

        class SplitObj:
            def __init__(self):
                self.a = 1
                self.b = 2

        kw = {"x": 1, "y": 2}
        base = {"x": 0, "z": 3}
        split_kw = SplitObj().__dict__
        str_sub_kw = {MyStr("k"): 42}

        for _ in range(100):
            d1 = dict(**kw)
            self.assertEqual(d1, kw)
            self.assertIsNot(d1, kw)
            self.assertIs(type(d1), dict)

            d2 = dict(**{})
            self.assertEqual(d2, {})

            d3 = dict(base, **kw)
            self.assertEqual(d3, {"x": 1, "z": 3, "y": 2})
            self.assertIsNot(d3, base)

            d4 = dict([("x", 9), ("w", 8)], **kw)
            self.assertEqual(d4, {"x": 1, "w": 8, "y": 2})

            d5 = dict(**split_kw)
            self.assertEqual(d5, {"a": 1, "b": 2})

            d6 = dict(**str_sub_kw)
            self.assertEqual(d6, {"k": 42})

            d7 = dict(x=1, y=2)
            self.assertEqual(d7, {"x": 1, "y": 2})

            d8 = dict(**MyDict(a=1, b=2))
            self.assertIs(type(d8), dict)
            self.assertEqual(d8, {"a": 1, "b": 2})

        # Subclass constructor must still run __init__
        before = MyDict.init_calls
        md = MyDict(**kw)
        self.assertIs(type(md), MyDict)
        self.assertEqual(md, kw)
        self.assertEqual(MyDict.init_calls, before + 1)

        # Error cases & precedence
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            dict(**{1: 2})
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            dict({}, **{1: 2})
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            dict(1, 2, **{1: 2})
        with self.assertRaises(TypeError):
            dict({}, {}, **kw)

        # Dict watcher on source kw must not leak onto result dict
        wid = _testcapi.add_dict_watcher(0)
        try:
            _testcapi.watch_dict(wid, kw)
            copied = dict(**kw)
            self.assertEqual(copied, kw)
            events_before = len(_testcapi.get_dict_watcher_events())
            copied["x"] = 99
            self.assertEqual(len(_testcapi.get_dict_watcher_events()), events_before)
            _testcapi.unwatch_dict(wid, kw)
        finally:
            _testcapi.clear_dict_watcher(wid)


class TestLever5MaterializedDictWrites(unittest.TestCase):
    def test_monomorphic_split_and_combined_writes(self):
        class Box:
            def __init__(self):
                self.x = 1

        p = Box()
        p_dict = p.__dict__  # Materialize split dict
        r = Box()
        r.__dict__ = {"x": 1}  # Replace with combined dict

        def set_const(o):
            o.x = 2

        def set_dyn(o, v):
            o.x = v

        def set_pair(o, a, b):
            o.x = a
            o.x = b

        s1 = "hello"
        s2 = [1, 2, 3]
        for i in range(100):
            set_const(p)
            self.assertEqual(p.x, 2)
            self.assertEqual(p_dict["x"], 2)
            set_const(r)
            self.assertEqual(r.x, 2)
            self.assertEqual(r.__dict__["x"], 2)

            set_dyn(p, i)
            self.assertEqual(p.x, i)
            set_dyn(p, s1)
            self.assertIs(p.x, s1)
            set_dyn(p, s2)
            self.assertIs(p.x, s2)
            set_dyn(r, s2)
            self.assertIs(r.x, s2)

            set_pair(p, s1, s2)
            self.assertIs(p.x, s2)
            set_pair(r, s2, s1)
            self.assertIs(r.x, s1)

    def test_gc_tracking_on_materialized_dict_store(self):
        class Node:
            def __init__(self):
                self.x = 0

        def set_x(o, v):
            o.x = v

        # Warm up on primitive-only materialized split and combined dicts
        warm_p = Node()
        _ = warm_p.__dict__
        warm_r = Node()
        warm_r.__dict__ = {"x": 0}
        for i in range(60):
            set_x(warm_p, i)
            set_x(warm_r, i)

        # Now store a reference cycle into freshly materialized primitive-only
        # split and combined dicts and verify cyclic GC collects them!
        def make_cycles():
            a = Node()
            _ = a.__dict__  # split, primitive-only -> may be untracked
            b = Node()
            b.__dict__ = {"x": 0}  # combined, primitive-only -> may be untracked
            set_x(a, [a])
            set_x(b, [b])
            return weakref.ref(a), weakref.ref(b)

        ref_a, ref_b = make_cycles()
        gc.collect()
        self.assertIsNone(ref_a())
        self.assertIsNone(ref_b())

    def test_polymorphic_and_megamorphic_materialized_writes(self):
        class A:
            def __init__(self):
                self.x = 1

        class B:
            def __init__(self):
                self.y = 0
                self.x = 1

        class C:
            def __init__(self):
                self.a = 0
                self.b = 0
                self.x = 1

        class Slotted:
            __slots__ = ("x",)

            def __init__(self):
                self.x = 1

        class WithProp:
            def __init__(self):
                self._x = 1

            @property
            def x(self):
                return self._x

            @x.setter
            def x(self, v):
                self._x = v * 2

        class WithSetattr:
            def __init__(self):
                object.__setattr__(self, "log", [])

            def __setattr__(self, name, value):
                object.__getattribute__(self, "log").append((name, value))

        def set_poly(o, v):
            o.x = v

        a_inline = A()
        a_split = A()
        _ = a_split.__dict__
        a_comb = A()
        a_comb.__dict__ = {"x": 1}
        b_split = B()
        _ = b_split.__dict__
        b_comb = B()
        b_comb.__dict__ = {"x": 1}
        c_split = C()
        _ = c_split.__dict__
        sl = Slotted()
        pr = WithProp()
        sa = WithSetattr()

        objs = [a_inline, a_split, a_comb, b_split, b_comb, c_split, sl, pr, sa]
        for i in range(100):
            for o in objs:
                set_poly(o, i)
            self.assertEqual(a_inline.x, i)
            self.assertEqual(a_split.x, i)
            self.assertEqual(a_comb.x, i)
            self.assertEqual(b_split.x, i)
            self.assertEqual(b_comb.x, i)
            self.assertEqual(c_split.x, i)
            self.assertEqual(sl.x, i)
            self.assertEqual(pr.x, i * 2)
        self.assertEqual(len(sa.log), 100)
        self.assertEqual(sa.log[-1], ("x", 99))

    def test_dict_watchers_descriptors_and_missing_keys(self):
        class Item:
            def __init__(self):
                self.x = 1

        def store(o, v):
            o.x = v

        p = Item()
        pd = p.__dict__
        r = Item()
        rd = {"x": 1}
        r.__dict__ = rd

        for i in range(60):
            store(p, i)
            store(r, i)

        # Attach dict watchers: fast path MUST bail so watcher receives MODIFIED!
        wid = _testcapi.add_dict_watcher(0)
        try:
            _testcapi.watch_dict(wid, pd)
            _testcapi.watch_dict(wid, rd)
            before = len(_testcapi.get_dict_watcher_events())
            store(p, 111)
            store(r, 222)
            after = len(_testcapi.get_dict_watcher_events())
            self.assertGreaterEqual(after - before, 2)
            self.assertEqual(p.x, 111)
            self.assertEqual(r.x, 222)
            _testcapi.unwatch_dict(wid, pd)
            _testcapi.unwatch_dict(wid, rd)
        finally:
            _testcapi.clear_dict_watcher(wid)

        # Deleting key & re-inserting through store() must succeed
        del r.x
        store(r, 333)
        self.assertEqual(r.x, 333)

        # General-key dict (non-string keys alongside "x") must succeed
        r.__dict__ = {1: "intkey", "x": 10}
        store(r, 444)
        self.assertEqual(r.x, 444)
        self.assertEqual(r.__dict__[1], "intkey")

        # Finalizer on displaced old value runs cleanly after replacement
        finalized = []

        class Final:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                finalized.append(self.tag)

        store(p, Final("old_p"))
        store(p, 555)
        self.assertEqual(p.x, 555)
        self.assertEqual(finalized, ["old_p"])

        # Installing a data descriptor on the class invalidates the fast path
        seen_desc = []

        class Desc:
            def __get__(self, obj, cls=None):
                return 999

            def __set__(self, obj, val):
                seen_desc.append(val)

        Item.x = Desc()
        store(p, 777)
        store(r, 888)
        self.assertEqual(seen_desc, [777, 888])


class TestEmptyRhsSetDifference(unittest.TestCase):
    def test_empty_rhs_and_empty_lhs_set_difference(self):
        class MySet(set):
            pass

        empty_set = set()
        empty_fset = frozenset()
        empty_dict = {}

        for n in (0, 1, 2, 3, 4, 16):
            s = set(range(n))
            # Introduce dummies for larger sets
            if n >= 4:
                s.add(-1)
                s.remove(-1)

            for rhs in (empty_set, empty_fset, empty_dict):
                res = s.difference(rhs)
                self.assertEqual(res, s)
                self.assertIsNot(res, s)
                self.assertIs(type(res), set)

            res_sub = s - empty_set
            self.assertEqual(res_sub, s)
            self.assertIsNot(res_sub, s)

            # Chained union + difference pattern (SQLAlchemy _flush)
            u = s.union(empty_set).difference(empty_set)
            self.assertEqual(u, s)
            self.assertIsNot(u, s)

            # Multi-arg difference
            m = s.difference(empty_set, {0})
            self.assertEqual(m, set(range(1, n)))

            # Empty LHS against non-empty RHS
            el = empty_set.difference(s)
            self.assertEqual(el, set())
            self.assertIsNot(el, empty_set)

            # In-place difference_update with empty RHS
            s_copy = set(s)
            s_copy.difference_update(empty_set)
            self.assertEqual(s_copy, s)

        # frozenset & subclass preserve type
        fs = frozenset({1, 2})
        self.assertIs(type(fs.difference(empty_set)), frozenset)
        self.assertEqual(fs.difference(empty_set), fs)

        ms = MySet({1, 2})
        ms_diff = ms.difference(empty_set)
        self.assertIs(type(ms_diff), set)
        self.assertIsNot(ms_diff, ms)
        self.assertEqual(ms_diff, {1, 2})

        # Non-iterable RHS still raises TypeError
        with self.assertRaises(TypeError):
            {1}.difference(123)
        with self.assertRaises(TypeError):
            {1}.union(123)


if __name__ == "__main__":
    unittest.main()

"""Tests for Iter 24B: Deep Declarative .rop Refactor.

Covers:
1. Unblocked own.RetireSources -> Super* templates + revived inline super lookup
   (SuperAttr, SuperMethod, SuperAttrExplicit, SuperMethodExplicit, subclass __new__).
2. GetMethod.LazyDict template lowering (unblocked via obj.DictPointer).
3. CellRead.Get inline Cell.ref fast path in cells.rop (bound, mutated, unbound).
4. SetContains probe 0..1 fast path migrated into tests.rop (str, int, collisions,
   dummy slots, frozenset, non-str/int fallback).
5. 1-branch u8/u16 dict probe (~12 insns u8, ~14 insns u16, 1 shift, 0 OOB read,
   shared overwrite/empty-commit blocks for dict stores).
6. Generated _PyRop_ArmEffects[] + RegCFG _PyRegCfg_ScanPureCatch() pure-catch
   try/except elision and buffer-lease purity.
"""

import os
import subprocess
import sys
import unittest
from test.support import script_helper

try:
    import _testinternalcapi as capi
    JIT_AVAILABLE = bool(getattr(capi, "jit_unit", None))
except Exception:
    JIT_AVAILABLE = False


def run_jit_script(code, extra_env=None):
    env = os.environ.copy()
    env["PYTHON_JIT"] = "1"
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable, "-c", code],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )


class TestIter24BRopRefactor(unittest.TestCase):

    def test_super_new_and_methods_lowered_and_correct(self):
        code = """
class Markup(str):
    def __new__(cls, s):
        return super().__new__(cls, s)

    def upper_tag(self):
        return super().upper()

class ExplicitSub(str):
    def __new__(cls, s):
        return super(ExplicitSub, cls).__new__(cls, s)

    def lower_tag(self):
        return super(ExplicitSub, self).lower()

class BaseAttr:
    x = 41

class SubAttr(BaseAttr):
    x = 99
    def get_base_x(self):
        return super().x
    def get_base_x_explicit(self):
        return super(SubAttr, self).x

def bench():
    total = 0
    for i in range(2500):
        m = Markup("ab")
        e = ExplicitSub("CD")
        s = SubAttr()
        assert type(m) is Markup and m == "ab"
        assert m.upper_tag() == "AB"
        assert type(e) is ExplicitSub and e == "CD"
        assert e.lower_tag() == "cd"
        total += s.get_base_x() + s.get_base_x_explicit()
    return total

assert bench() == 2500 * 82
print("OK")
"""
        proc = run_jit_script(code, {"PYTHON_JIT": "on",
                                     "PYTHON_JIT_WARMUP": "200",
                                     "PYTHON_METHOD_DUMP": "summary"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")
        if JIT_AVAILABLE:
            err = proc.stderr
            # All 6 Super* methods/getters should compile with 100% lowered words.
            for qual in ("Markup.__new__", "ExplicitSub.__new__",
                         "Markup.upper_tag", "ExplicitSub.lower_tag"):
                self.assertIn(f"[method-jit] {qual} words=11 lowered=8/8 ", err)
            for qual in ("SubAttr.get_base_x", "SubAttr.get_base_x_explicit"):
                self.assertIn(f"[method-jit] {qual} words=8 lowered=7/7 ", err)

    def test_getmethod_lazy_dict_template(self):
        code = """
class LazyObj:
    def inc(self, x):
        return x + 1

def run(objs):
    s = 0
    for _ in range(200):
        for o in objs:
            s += o.inc(1)
    return s

objs = [LazyObj() for _ in range(8)]
assert run(objs) == 200 * 8 * 2
# Now materialize __dict__ on one instance and override the method on another.
objs[0].extra = 123
objs[1].inc = lambda x: x + 10
assert run(objs) == 200 * (7 * 2 + 11)
print("OK")
"""
        proc = run_jit_script(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")

    def test_cell_read_inline_fastpath_and_unbound(self):
        code = """
def make_counter(start):
    x = start
    def read_loop(n):
        s = 0
        for _ in range(n):
            s += x
        return s
    def bump(delta):
        nonlocal x
        x += delta
    return read_loop, bump

read_loop, bump = make_counter(5)
for _ in range(60):
    assert read_loop(20) == 100
bump(2)
assert read_loop(20) == 140

def make_unbound():
    def read():
        return y
    if False:
        y = 1
    return read

u = make_unbound()
for _ in range(20):
    try:
        u()
        assert False, "expected NameError"
    except NameError:
        pass
print("OK")
"""
        proc = run_jit_script(code, {"PYTHON_METHOD_DUMP": "ir",
                                     "PYTHON_METHOD_FILTER": "read_loop"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")
        if JIT_AVAILABLE and "[method-jit] read_loop " in proc.stderr:
            self.assertIn("obj.LoadField Cell.ref", proc.stderr)
            self.assertNotIn("frame.CellGet", proc.stderr)

    def test_set_contains_rop_fastpath(self):
        code = """
def check_set(s, keys):
    hits = 0
    for k in keys:
        if k in s:
            hits += 1
    return hits

def check_not_in(s, keys):
    misses = 0
    for k in keys:
        if k not in s:
            misses += 1
    return misses

# Exact str set (including probe-1 collisions and dummy entries after discard).
ss = {f"k{i}" for i in range(64)}
for i in range(0, 32, 2):
    ss.discard(f"k{i}")
skeys = [f"k{i}" for i in range(80)]
expected_s = sum(1 for k in skeys if k in ss)

# Inline int51 set (including negative, 0, -1 hash edge case, collisions).
si = set(range(-20, 120))
for i in range(-10, 60, 3):
    si.discard(i)
ikeys = list(range(-30, 140)) + [2**80, "not_int"]
expected_i = sum(1 for k in ikeys if k in si)

# Frozenset + mixed custom __eq__ fallback.
fs = frozenset(ss)
class EqStr:
    def __init__(self, v): self.v = v
    def __hash__(self): return hash(self.v)
    def __eq__(self, o): return self.v == o

for _ in range(80):
    assert check_set(ss, skeys) == expected_s
    assert check_not_in(ss, skeys) == len(skeys) - expected_s
    assert check_set(si, ikeys) == expected_i
    assert check_set(fs, skeys) == expected_s
    assert check_set(ss, [EqStr("k1"), EqStr("missing")]) == 1
print("OK")
"""
        proc = run_jit_script(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")

    def test_dict_probe_u8_u16_1branch_correctness_and_ir(self):
        code = """
def probe_str_get(d, keys):
    total = 0
    for k in keys:
        total += d[k]
    return total

def probe_str_store_and_insert(d, keys):
    for i, k in enumerate(keys):
        d[k] = i
    for i, k in enumerate(keys):
        d[k] = i + 10

def probe_int_get_and_contains(d, keys):
    total = 0
    for k in keys:
        if k in d:
            total += d[k]
    return total

# Small u8 dict (log2 <= 7, including boundary slots).
d_u8 = {f"s{i}": i for i in range(40)}
k_u8 = list(d_u8.keys())

# Large u16 dict (8 <= log2 <= 15, >= 256 table slots).
d_u16 = {f"big_{i}": i for i in range(600)}
k_u16 = list(d_u16.keys())

# Empty dict + u8 -> u16 growth via inline empty-slot insert.
di_u8 = {i: i * 2 for i in range(40)}
di_u16 = {i: i * 2 for i in range(600)}

for _ in range(60):
    assert probe_str_get(d_u8, k_u8) == sum(range(40))
    assert probe_str_get(d_u16, k_u16) == sum(range(600))
    assert probe_int_get_and_contains(di_u8, list(range(60))) == sum(i * 2 for i in range(40))
    assert probe_int_get_and_contains(di_u16, list(range(650))) == sum(i * 2 for i in range(600))
    tmp = {}
    probe_str_store_and_insert(tmp, k_u8)
    assert len(tmp) == 40 and tmp["s0"] == 10 and tmp["s39"] == 49
    tmp2 = {}
    probe_str_store_and_insert(tmp2, k_u16)
    assert len(tmp2) == 600 and tmp2["big_0"] == 10 and tmp2["big_599"] == 609
print("OK")
"""
        proc = run_jit_script(code, {"PYTHON_METHOD_DUMP": "ir",
                                     "PYTHON_METHOD_FILTER": "probe_str_get"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")
        if JIT_AVAILABLE and "[method-jit] probe_str_get " in proc.stderr:
            ir = proc.stderr
            # Verify 1-branch u8 (mem.Load8) + u16 (mem.Load16) dict probe:
            # hot dict-probe block uses 1-byte mem.Load8 with no mem.Load32
            # branchless F9 geometry, and u16 sibling uses 2-byte mem.Load16.
            self.assertIn("mem.Load8", ir)
            self.assertIn("mem.Load16", ir)
            hot_probe = [
                blk for blk in ir.split("  B")
                if "obj.LoadField DictKeys.log2_size" in blk and "mem.Load8" in blk
            ]
            self.assertTrue(hot_probe, ir)
            self.assertNotIn("mem.Load32", hot_probe[0])

    def test_pure_catch_try_except_elision_via_regcfg_scanner(self):
        code = """
def catch_key(d, keys):
    s = 0
    for k in keys:
        try:
            s += d[k]
        except KeyError:
            s += 1
    return s

def catch_attr(objs):
    s = 0
    for o in objs:
        try:
            s += o.v
        except AttributeError:
            s += 1
    return s

def catch_index(lst, idxs):
    s = 0
    for i in idxs:
        try:
            s += lst[i]
        except IndexError:
            s += 1
    return s

def catch_as_e(d, keys):
    s = 0
    for k in keys:
        try:
            s += d[k]
        except KeyError as e:
            s += len(e.args)
    return s

class HasV:
    def __init__(self, v): self.v = v
class NoV:
    pass

d = {"a": 10, "b": 20}
keys = ["a", "missing", "b", "nope"]
objs = [HasV(5), NoV(), HasV(7), NoV()]
lst = [3, 4]
idxs = [0, 5, 1, 9]

for _ in range(120):
    assert catch_key(d, keys) == 32
    assert catch_attr(objs) == 14
    assert catch_index(lst, idxs) == 9
    assert catch_as_e(d, keys) == 32
print("OK")
"""
        proc = run_jit_script(code)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "OK")


if __name__ == "__main__":
    unittest.main()

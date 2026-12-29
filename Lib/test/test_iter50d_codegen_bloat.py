"""Tests for PyJIT Iter 50 Track 50D: Method-JIT IR/codegen bloat reduction.

Covers both codegen-size/IR-compaction invariants and strict soundness across:
  1. Dead core.Const / dead pure op compaction (zero dead core.Const spam).
  2. Immutable Frame.funcobj -> Function.globals / Function.builtins identity
     preservation across fast_call boundaries (with multi-globals shared code).
  3. Guarded cache.Load constant folding on GetAttr.Module / GlobalRead.
  4. Adjacent call-result WriteSlot -> Retire.Close elision (both fast_call
     and intra-block) with __del__ observer fences and exception paths.
  5. Call.PyGeneral / CallKw.Plan redundant func_defaults / func_kwdefaults
     guard elimination and immortal default baking under Function.version.
  6. Compact loop_depth == 0 Return.Empty teardown for looping methods.
"""

import base64
import gc
import math
import os
import re
import subprocess
import sys
import types
import unittest

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


DATA = b"hello world" * 10
B64 = base64.b64encode(DATA)


def _run_ir_dump(snippet, func_names):
    env = os.environ.copy()
    env["PYTHON_JIT"] = "on"
    env["PYTHON_JIT_WARMUP"] = "512"
    env["PYTHON_TRACE"] = "off"
    env["PYTHON_METHOD_DUMP"] = "ir"
    proc = subprocess.run(
        [sys.executable, "-c", snippet],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"subprocess failed (rc={proc.returncode}):\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    metrics = {}
    for chunk in re.split(r"(?=^\[method-jit\] )", proc.stderr, flags=re.M):
        if not chunk.startswith("[method-jit] "):
            continue
        m = re.match(r"\[method-jit\] (\S+)", chunk.splitlines()[0])
        if not m or m.group(1) not in func_names:
            continue
        name = m.group(1)
        blocks = re.split(r"(?=^  B\d+ )", chunk, flags=re.M)[1:]
        hot_ir = hot_const = dead_const = hot_guards = 0
        func_glob = attr_loads = tuple_size_loads = 0
        for blk in blocks:
            bhdr = blk.splitlines()[0]
            if "[cold]" in bhdr:
                continue
            lines = blk.splitlines()[1:]
            blines = [l for l in lines if l.startswith("    ")]
            hot_ir += len(blines)
            used = set(
                re.findall(r"%\d+", bhdr.split("->", 1)[1] if "->" in bhdr else "")
            )
            for l in lines:
                rhs = l.split("=", 1)[1] if "=" in l else l
                for r in re.findall(r"%\d+", rhs):
                    used.add(r)
            for l in blines:
                if "core.Guard" in l:
                    hot_guards += 1
                if "Function.globals" in l:
                    func_glob += 1
                if "cache.Load AttrEntry." in l:
                    attr_loads += 1
                if "Tuple.size" in l:
                    tuple_size_loads += 1
                if "core.Const" in l:
                    hot_const += 1
                    lhs = l.split("=")[0].strip()
                    if lhs.startswith("%") and lhs not in used:
                        dead_const += 1
        metrics[name] = {
            "hot_ir": hot_ir,
            "hot_const": hot_const,
            "dead_const": dead_const,
            "hot_guards": hot_guards,
            "func_glob": func_glob,
            "attr_loads": attr_loads,
            "tuple_size_loads": tuple_size_loads,
        }
    return metrics


class TestIter50DCodegenBloatIR(unittest.TestCase):
    @unittest.skipIf(_testinternalcapi is None, "requires _testinternalcapi")
    def test_ir_compaction_and_guard_reduction(self):
        snippet = """
import base64, math
DATA = b"hello world" * 10
B64 = base64.b64encode(DATA)

def bench_b64_like(loops):
    r = range(loops)
    for _ in r:
        for _ in range(10):
            base64.b64encode(DATA)
            base64.b64decode(B64)
        base64.b64encode(DATA)
        base64.b64decode(B64)
    return 0

def getattr_mod_loop(n):
    acc = 0.0
    for i in range(n):
        acc += math.sin(0.5) + math.cos(0.5) + math.sqrt(4.0)
    return acc

def non_inlined_callee(x, y=10, z=None, *, k1=1, k2=2):
    s = x + y + k1 + k2
    for j in range(2):
        s += j
    return s

def stmt_call_retire_loop(n):
    for i in range(n):
        non_inlined_callee(i)
        non_inlined_callee(i + 1)
    return 0

bench_b64_like(2000)
getattr_mod_loop(20000)
stmt_call_retire_loop(20000)
"""
        m = _run_ir_dump(
            snippet,
            {"bench_b64_like", "getattr_mod_loop", "stmt_call_retire_loop"},
        )
        self.assertEqual(
            set(m.keys()),
            {"bench_b64_like", "getattr_mod_loop", "stmt_call_retire_loop"},
        )

        # 1. Zero dead core.Const spam across all compiled hot blocks.
        for name, stats in m.items():
            self.assertEqual(
                stats["dead_const"], 0,
                f"{name} emitted dead core.Const ops: {stats}",
            )

        # 2. Function.globals identity check hoisted/preserved across fast_call.
        self.assertLessEqual(m["bench_b64_like"]["func_glob"], 1)
        self.assertLessEqual(m["stmt_call_retire_loop"]["func_glob"], 1)

        # 3. Guarded cache.Load AttrEntry.* folded to immediates on GetAttr.Module.
        self.assertEqual(m["bench_b64_like"]["attr_loads"], 0)
        self.assertEqual(m["getattr_mod_loop"]["attr_loads"], 0)

        # 4. Hot guard budget stays compact after dead-const and attr folding
        #    (includes 4 val.Present guards paired with val.IsObject on call targets).
        self.assertLessEqual(m["bench_b64_like"]["hot_guards"], 104)


class TestIter50DCallDefaultsSoundness(unittest.TestCase):
    def test_defaults_mutation_and_deletion(self):
        def target(a, b=10, c=None, d=True):
            total = a + b
            for j in range(2):
                total += j
            return (total, c, d)

        def caller(n):
            res = None
            for i in range(n):
                res = target(i)
            return res

        # Warm up to Tier-2 Call.PyGeneral fast path.
        self.assertEqual(caller(2000), (2009 + 1, None, True))

        # Mutate __defaults__ (clears func_version -> must bail to fallback).
        target.__defaults__ = (100, "changed", False)
        self.assertEqual(caller(5), (104 + 1, "changed", False))

        # Mutate __defaults__ to shorter tuple (still valid for 1 arg? No, needs 3).
        target.__defaults__ = (False,)
        with self.assertRaises(TypeError):
            caller(1)

        # Delete __defaults__ -> must raise TypeError.
        target.__defaults__ = None
        with self.assertRaises(TypeError):
            caller(1)

        # Restore with mortal list default and verify aliasing/refcounting.
        mortal_default = [1, 2]
        target.__defaults__ = (5, mortal_default, False)
        val = caller(2000)
        self.assertEqual(val[0], 2004 + 1)
        self.assertIs(val[1], mortal_default)
        mortal_default.append(3)
        self.assertEqual(caller(3)[1], [1, 2, 3])

    def test_kwdefaults_in_place_mutation_delete_clear_replace(self):
        def target(a, b=1, *, k1=10, k2=20, k3="orig"):
            s = a + b + k1 + k2
            for j in range(2):
                s += j
            return (s, k3)

        def caller(n):
            res = None
            for i in range(n):
                res = target(i)
            return res

        # Warm up to Tier-2 Call.PyGeneral fast path.
        self.assertEqual(caller(2000), (1999 + 1 + 10 + 20 + 1, "orig"))

        # 1. In-place value replacement keeps dk_version unchanged; hot path
        #    must dynamically load the updated value.
        target.__kwdefaults__["k1"] = 500
        target.__kwdefaults__["k3"] = "updated"
        self.assertEqual(caller(10), (9 + 1 + 500 + 20 + 1, "updated"))

        # 2. Inserting extra keys forces dict resize / clears dk_version;
        #    DictKeys.version guard must bail and still return right values.
        for extra in range(32):
            target.__kwdefaults__[f"extra_{extra}"] = extra
        self.assertEqual(caller(10), (9 + 1 + 500 + 20 + 1, "updated"))

        # 3. Deleting a required kwdefault clears dk_version -> must raise TypeError.
        del target.__kwdefaults__["k2"]
        with self.assertRaises(TypeError):
            caller(1)

        # 4. Re-inserting k2 and clearing kwdefaults -> must raise TypeError.
        target.__kwdefaults__["k2"] = 30
        self.assertEqual(caller(10), (9 + 1 + 500 + 30 + 1, "updated"))
        target.__kwdefaults__.clear()
        with self.assertRaises(TypeError):
            caller(1)

        # 5. Replacing __kwdefaults__ dict (clears func_version).
        target.__kwdefaults__ = {"k1": 7, "k2": 8, "k3": "fresh"}
        self.assertEqual(caller(2000), (1999 + 1 + 7 + 8 + 1, "fresh"))

        # 6. Setting __kwdefaults__ = None -> must raise TypeError.
        target.__kwdefaults__ = None
        with self.assertRaises(TypeError):
            caller(1)

    def test_shared_code_distinct_function_defaults_not_baked(self):
        # Regression test: MAKE_FUNCTION assigns code->co_version to every
        # function created from the same code object, so distinct closures or
        # lambdas with different __defaults__ share Function.version and must
        # load defaults dynamically from fn_obj.
        fns = [lambda x, k=i: x + k for i in range(8)]

        def run(funcs, n):
            total = 0
            for _ in range(n):
                for fn in funcs:
                    total += fn(10)
            return total

        self.assertEqual(run([fns[0]], 2000), 2000 * 10)
        self.assertEqual(run(fns, 200), 200 * sum(10 + i for i in range(8)))


class TestIter50DGlobalsAndModuleAttrSoundness(unittest.TestCase):
    def test_shared_code_different_globals_across_calls(self):
        def helper(x):
            s = x
            for j in range(2):
                s += j
            return s

        ns1 = {"G1": 10, "G2": 20, "helper": helper, "range": range}
        ns2 = {"G1": 100, "G2": 200, "helper": helper, "range": range}
        src = (
            "def f(n):\n"
            "    total = 0\n"
            "    for i in range(n):\n"
            "        total += helper(G1)\n"
            "        total += helper(G2)\n"
            "    return total\n"
        )
        exec(src, ns1)
        f1 = ns1["f"]
        f2 = types.FunctionType(f1.__code__, ns2)

        # Warm up and compile with ns1.
        self.assertEqual(f1(2000), 2000 * ((10 + 1) + (20 + 1)))
        # Same code object called with different globals dict must see ns2.
        self.assertEqual(f2(50), 50 * ((100 + 1) + (200 + 1)))
        # Mutating watched global in ns1 after compile must be observed.
        ns1["G2"] = 77
        self.assertEqual(f1(10), 10 * ((10 + 1) + (77 + 1)))

    def test_module_attr_mutation_deletion_and_swap(self):
        mod_a = types.ModuleType("iter50d_mod_a")
        mod_a.val = 11
        mod_b = types.ModuleType("iter50d_mod_b")
        mod_b.val = 99

        def read_mod(m, n):
            acc = 0
            for _ in range(n):
                acc += m.val
            return acc

        # Compile monomorphic GetAttr.Module with frozen AttrEntry immediates.
        self.assertEqual(read_mod(mod_a, 2000), 22000)

        # 1. In-place module attribute value change.
        mod_a.val = 23
        self.assertEqual(read_mod(mod_a, 10), 230)

        # 2. Different module instance (different DictKeys.version).
        self.assertEqual(read_mod(mod_b, 10), 990)

        # 3. Force mod_a.__dict__ resize via new attributes.
        for k in range(40):
            setattr(mod_a, f"pad_{k}", k)
        mod_a.val = 31
        self.assertEqual(read_mod(mod_a, 10), 310)

        # 4. Delete attribute -> must raise AttributeError.
        del mod_a.val
        with self.assertRaises(AttributeError):
            read_mod(mod_a, 1)

        # 5. Non-module object -> must bail IsModule guard and work.
        class Box:
            val = 7
        self.assertEqual(read_mod(Box(), 5), 35)


class TestIter50DRetireCloseAndObserverFence(unittest.TestCase):
    def test_discarded_fast_call_result_del_observer(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                # Inspect caller frame locals during Retire.Close own.Close.
                f = sys._getframe(1)
                events.append((self.tag, f.f_locals.get("marker")))

        def make_tracked(x, *, scale=1):
            s = x * scale
            for j in range(2):
                s += j
            return Tracked(s)

        def driver(n):
            marker = "before"
            for i in range(n):
                marker = i
                make_tracked(i)
                make_tracked(i + 100)
            return marker

        # Warm up and compile fast_call -> Retire.Close elision path.
        last = driver(1500)
        self.assertEqual(last, 1499)
        gc.collect()
        self.assertEqual(len(events), 3000)
        # Verify exact ordering and frame-local visibility at each __del__.
        self.assertEqual(events[0], (1, 0))
        self.assertEqual(events[1], (101, 0))
        self.assertEqual(events[-2], (1500, 1499))
        self.assertEqual(events[-1], (1600, 1499))

    def test_discarded_call_del_mutates_caller_local_via_f_locals(self):
        class Mutator:
            def __del__(self):
                f = sys._getframe(1)
                if "acc" in f.f_locals:
                    f.f_locals["acc"] = f.f_locals["acc"] + 1

        def make_mut(x):
            for _ in range(2):
                pass
            return Mutator()

        def driver(n):
            acc = 0
            for i in range(n):
                make_mut(i)
            return acc

        self.assertEqual(driver(1500), 1500)

    def test_discarded_call_raises_exception_cleanly(self):
        def maybe_boom(i, *, limit=1500):
            for _ in range(2):
                pass
            if i == limit:
                raise ValueError("boom")
            return [i]

        def driver(n):
            for i in range(n):
                maybe_boom(i)
            return "ok"

        self.assertEqual(driver(1400), "ok")
        with self.assertRaisesRegex(ValueError, "boom"):
            driver(1501)

    def test_intrablock_writeslot_retire_close_observer(self):
        closed = []

        class Item:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                closed.append(self.v)

        def driver(n):
            for i in range(n):
                Item(i)
                len("abc")
            return n

        self.assertEqual(driver(1500), 1500)
        gc.collect()
        self.assertEqual(len(closed), 1500)
        self.assertEqual(closed[0], 0)
        self.assertEqual(closed[-1], 1499)

    def test_compact_loop_return_empty_retires_all_locals(self):
        closed = []

        class LocalObj:
            def __init__(self, name):
                self.name = name

            def __del__(self):
                closed.append(self.name)

        def looping_fn(n):
            a = LocalObj("a")
            b = LocalObj("b")
            c = LocalObj("c")
            d = LocalObj("d")
            s = 0
            for i in range(n):
                s += i
            return (s, a.name, b.name, c.name, d.name)

        res = looping_fn(2000)
        gc.collect()
        self.assertEqual(res, (2000 * 1999 // 2, "a", "b", "c", "d"))
        self.assertEqual(sorted(closed), ["a", "b", "c", "d"])

    def test_discarded_fast_call_with_pending_finalizer_on_return(self):
        # Regression test: when a fast_call whose result is discarded
        # (can_discard_ret) returns with _PY_FINALIZERS_PENDING_BIT set, the
        # drain1_lbl path must resume at ret_w (Retire.Close) rather than
        # cont_bid so dst_slot is closed and zeroed before frame pop.
        events = []

        class Finalized:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def callee_with_dying_local(i):
            # Dying local queues a pending finalizer right as callee returns
            # on its fast_entry return path.
            dead = Finalized(("local", i))
            return Finalized(("ret", i))

        def driver(n):
            for i in range(n):
                callee_with_dying_local(i)
            return n

        self.assertEqual(driver(1500), 1500)
        gc.collect()
        self.assertEqual(len(events), 3000)
        self.assertEqual(
            sum(1 for kind, _ in events if kind == "ret"),
            1500,
        )


if __name__ == "__main__":
    unittest.main()

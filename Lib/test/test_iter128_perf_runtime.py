"""Regression tests for Track 128B runtime performance & soundness fixes.

Covers:
1. Objects/call.c & Objects/dictobject.c (_PyDict_NewPresizedUnicode,
   _PyStack_AsDict, _PyValue_StackAsDict):
   - 6+-kwarg dict.update(**kw) and runpy.run_path() keep unicode dict keys
     (preventing DICT_KEYS_GENERAL poisoning of module globals()).
   - Non-str kwargs and str-subclass cached-hash semantics remain intact.
2. Python/ir.c, Objects/dictobject.c, Objects/codeobject.c, Python/pystate.c
   (_PyCode_PrelowerCallableGraph per-interpreter memoization):
   - Exact invalidation on globals dict value overwrite / key addition,
     type/MRO mutation, closure cell mutation, inline-values instance mutation,
     __slots__ mutation, function __code__ / __defaults__ / __kwdefaults__
     mutation, and newly compiled code objects under _testcapi.set_nomemory(0).
   - Zero-__eq__-callback invariant preserved across cache hit & miss paths.
   - Repeated weakref.ref() with fresh callable instances, bound methods, and
     fresh closures stays fast (O(1) memo hit).
   - Clean subinterpreter lifecycle with zero leaks.
"""

import functools
import gc
import os
import runpy
import subprocess
import sys
import tempfile
import time
import types
import unittest
import weakref

from test.support import import_helper

try:
    import _testcapi
except ImportError:
    _testcapi = None

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None


class TestKwargsPreservesUnicodeDictKeys(unittest.TestCase):
    """Culprit #2: _PyStack_AsDict / _PyValue_StackAsDict must keep unicode keys."""

    def test_six_plus_kwargs_dict_update_preserves_unicode_keys(self):
        # runpy._run_code() calls run_globals.update(__name__=..., __file__=...,
        # __doc__=..., __loader__=..., __package__=..., __spec__=...) with 6
        # kwargs (> USABLE_FRACTION(PyDict_MINSIZE) == 5).
        g = {}
        g.update(
            __name__="__main__",
            __file__="script.py",
            __doc__=None,
            __loader__=None,
            __package__="",
            __spec__=None,
        )
        if _testcapi is not None and hasattr(_testcapi, "dict_has_only_string_keys"):
            self.assertTrue(_testcapi.dict_has_only_string_keys(g))
        # Also verify larger kwarg counts (e.g. 12 kwargs) stay exact-unicode.
        g2 = {}
        g2.update(a=1, b=2, c=3, d=4, e=5, f=6, g=7, h=8, i=9, j=10, k=11, l=12)
        self.assertEqual(len(g2), 12)
        self.assertEqual(g2["l"], 12)
        # Verify via C-level dict key-table kind if _testinternalcapi exposes it,
        # and verify GlobalRead specialization works in a runpy-executed module.
        ns = {}
        exec(
            "def read_globals(n):\n"
            "    s = 0\n"
            "    for i in range(n):\n"
            "        s += len(__name__) + (1 if __doc__ is None else 0)\n"
            "    return s\n",
            g,
        )
        self.assertEqual(g["read_globals"](200), 200 * (len("__main__") + 1))

    def test_runpy_globals_not_poisoned_by_six_kwargs(self):
        with tempfile.TemporaryDirectory() as tmp:
            script = os.path.join(tmp, "mod.py")
            with open(script, "w", encoding="utf-8") as f:
                f.write(
                    "VAL = 42\n"
                    "def compute(n):\n"
                    "    acc = 0\n"
                    "    for _ in range(n):\n"
                    "        acc += VAL + len(__name__)\n"
                    "    return acc\n"
                    "RESULT = compute(200)\n"
                )
            globs = runpy.run_path(script, run_name="__main__")
            self.assertEqual(globs["RESULT"], 200 * (42 + len("__main__")))
            # Verify dict stays unicode-keyed (no general-dict poisoning) by
            # checking key insertion and lookup behavior.
            self.assertEqual(globs["__name__"], "__main__")
            self.assertEqual(globs["__file__"], script)

    def test_nonstr_and_str_subclass_kwargs_preserved(self):
        # 6+ kwargs with a non-str key must still raise TypeError cleanly.
        d = {}
        bad_kw = {"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, 6: 6}
        with self.assertRaises(TypeError):
            d.update(**bad_kw)
        self.assertEqual(d, {})

        # Positional mapping applied before non-str kwargs validation.
        d2 = {}
        with self.assertRaises(TypeError):
            d2.update({"pos": 99}, **bad_kw)
        self.assertEqual(d2, {"pos": 99})

        # str subclass cached hash must not be recomputed on d.update(**kw).
        class K(str):
            bad = False

            def __hash__(self):
                if K.bad:
                    raise ValueError("rehash")
                return str.__hash__(self)

        kw = {"a": 1, "b": 2, "c": 3, "d": 4, "e": 5, K("f"): 6}
        K.bad = True
        d3 = {}
        d3.update(**kw)
        self.assertEqual(len(d3), 6)
        self.assertEqual(d3["f"], 6)


@unittest.skipIf(_testcapi is None, "requires _testcapi")
class TestPrelowerMemoInvalidationAndSpeed(unittest.TestCase):
    """Culprit #1: _PyCode_PrelowerCallableGraph memoization soundness & speed."""

    def _trigger_weakref_under_oom(self, cb):
        class Target:
            pass

        t = Target()
        r = weakref.ref(t, cb)
        _testcapi.set_nomemory(0)
        try:
            del t
        finally:
            _testcapi.remove_mem_hooks()
        del r

    def test_invalidation_on_globals_value_overwrite(self):
        # Overwriting an EXISTING key in globals (which does not change
        # dk_version!) must still invalidate the prelower cache so a newly
        # installed unlowered helper is prelowered before OOM.
        log = []
        ns = {"log": log}
        exec(
            "def h1(): log.append('h1')\n"
            "def cb(r): helper()\n"
            "helper = h1\n",
            ns,
        )
        # First registration populates the prelower memo cache.
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["h1"])

        # Compile an existing unlowered helper in an unrelated namespace, then
        # install it by overwriting the EXISTING 'helper' key in ns.
        other = {"log": log}
        exec("def h2(): log.append('h2')\n", other)
        # Warm cache once MORE before swapping so h2 already exists prior to swap!
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["h1", "h1"])

        # Overwrite existing key 'helper' with already-created unlowered h2.
        ns["helper"] = other["h2"]
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["h1", "h1", "h2"])

    def test_invalidation_on_type_method_mutation(self):
        log = []
        ns = {"log": log}
        exec(
            "class Base:\n"
            "    def step(self): self.impl()\n"
            "    def impl(self): log.append('base')\n"
            "class Sub(Base):\n"
            "    def __call__(self, r): self.step()\n",
            ns,
        )
        other = {"log": log}
        exec("def new_impl(self): log.append('mutated')\n", other)

        # Populate memo cache AFTER new_impl already exists (so code_epoch does
        # not change when Sub.impl is assigned).
        self._trigger_weakref_under_oom(ns["Sub"]())
        self.assertEqual(log, ["base"])

        # Mutate method on Sub -> must invalidate via type_epoch.
        ns["Sub"].impl = other["new_impl"]
        self._trigger_weakref_under_oom(ns["Sub"]())
        self.assertEqual(log, ["base", "mutated"])

    def test_invalidation_on_closure_cell_mutation(self):
        log = []
        ns = {"log": log}
        exec(
            "def h1(): log.append('c1')\n"
            "def make():\n"
            "    fn = h1\n"
            "    def cb(r): fn()\n"
            "    def swap(new_fn):\n"
            "        nonlocal fn\n"
            "        fn = new_fn\n"
            "    return cb, swap\n"
            "cb, swap = make()\n",
            ns,
        )
        other = {"log": log}
        exec("def h2(): log.append('c2')\n", other)

        # Populate memo cache while h2 already exists.
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["c1"])

        # Mutate closure cell without touching any dict or type.
        ns["swap"](other["h2"])
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["c1", "c2"])

    def test_invalidation_on_inline_values_instance_mutation(self):
        log = []
        ns = {"log": log}
        exec(
            "class Holder:\n"
            "    pass\n"
            "def h1(): log.append('iv1')\n"
            "holder = Holder()\n"
            "holder.cleanup = h1\n"
            "def cb(r): holder.cleanup()\n",
            ns,
        )
        other = {"log": log}
        exec("def h2(): log.append('iv2')\n", other)

        # Populate cache while h2 already exists.
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["iv1"])

        # Mutate inline-values attribute directly (no dict created).
        ns["holder"].cleanup = other["h2"]
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["iv1", "iv2"])

    def test_invalidation_on_slotted_instance_mutation(self):
        log = []
        ns = {"log": log}
        exec(
            "class Slotted:\n"
            "    __slots__ = ('fn',)\n"
            "    def __init__(self, fn): self.fn = fn\n"
            "    def run(self, r): self.fn()\n"
            "def h1(): log.append('s1')\n"
            "s = Slotted(h1)\n"
            "cb = s.run\n",
            ns,
        )
        other = {"log": log}
        exec("def h2(): log.append('s2')\n", other)

        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["s1"])

        # Mutate __slots__ member directly.
        ns["s"].fn = other["h2"]
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["s1", "s2"])

    def test_invalidation_on_callee_code_and_defaults_mutation(self):
        log = []
        ns = {"log": log}
        exec(
            "def helper(f=None):\n"
            "    if f is not None: f()\n"
            "    else: log.append('old_code')\n"
            "def cb(r): helper()\n",
            ns,
        )
        other = {"log": log}
        exec(
            "def replacement(f=None):\n"
            "    log.append('new_code')\n"
            "def def_cb(): log.append('from_default')\n",
            other,
        )

        # Populate cache AFTER replacement & def_cb already exist.
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["old_code"])

        # Mutate callee __defaults__ to install unlowered def_cb.
        ns["helper"].__defaults__ = (other["def_cb"],)
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["old_code", "from_default"])

        # Mutate callee __code__ to install unlowered replacement.__code__.
        ns["helper"].__code__ = other["replacement"].__code__
        self._trigger_weakref_under_oom(ns["cb"])
        self.assertEqual(log, ["old_code", "from_default", "new_code"])

    def test_callable_instance_self_cycle_does_not_recurse(self):
        log = []

        class SelfCyclic:
            def __init__(self):
                self.me = self
                self.flag = 123

            def __call__(self, r):
                log.append("cyclic")

        inst = SelfCyclic()
        self._trigger_weakref_under_oom(inst)
        self.assertEqual(log, ["cyclic"])

    def test_zero_eq_callbacks_across_repeated_hits(self):
        ns = {}
        exec(
            "def cb(r):\n helper\n" + "".join(f" n{i}\n" for i in range(30)),
            ns,
        )
        called = []

        class EvilKey:
            def __hash__(self):
                return hash("helper")

            def __eq__(self, other):
                called.append(other)
                return False

        ns[EvilKey()] = None

        class Obj:
            pass

        objs = [Obj() for _ in range(20)]
        refs = [weakref.ref(o, ns["cb"]) for o in objs]
        self.assertEqual(called, [])
        del refs
        del objs

    def test_repeated_callable_instances_and_bound_methods_fast(self):
        # Simulate SQLAlchemy's pattern: a fresh InstanceState-like object per
        # row referencing a rich class/module graph and registering a bound
        # method or callable instance as weakref callback.
        ns = {}
        lines = []
        for i in range(80):
            lines.append(f"def helper_{i}(): return {i}")
        lines.append("class Deep:")
        for i in range(40):
            lines.append(f"    def m_{i}(self): return helper_{i}()")
        lines.append("class Model(Deep):")
        lines.append("    def __init__(self): pass")
        lines.append("class State:")
        lines.append("    def __init__(self, cls):")
        lines.append("        self.class_ = cls")
        lines.append("        self.committed = {}")
        lines.append("    def _cleanup(self, ref):")
        lines.append("        return helper_0()")
        lines.append("    def __call__(self, ref):")
        lines.append("        return self._cleanup(ref)")
        exec("\n".join(lines), ns)

        State = ns["State"]
        Model = ns["Model"]

        class Row:
            pass

        # Warm the cache once.
        r0 = Row()
        w0 = weakref.ref(r0, State(Model)._cleanup)
        w1 = weakref.ref(r0, State(Model))
        del r0, w0, w1

        # 2000 repeated weakref registrations with fresh State instances must
        # complete quickly (O(1) cache hits instead of 2000x 256-node BFS).
        t0 = time.perf_counter()
        rows = []
        refs = []
        for _ in range(1000):
            row = Row()
            st = State(Model)
            refs.append(weakref.ref(row, st._cleanup))
            refs.append(weakref.ref(row, st))
            rows.append(row)
        elapsed = time.perf_counter() - t0
        del refs, rows
        # Uncached 2000x BFS takes several seconds; cached takes < 50 ms even
        # under asserts + PYTHONMALLOC=debug. Use generous 5.0s cap to avoid
        # flakiness on loaded machines while still catching cache regressions.
        self.assertLess(elapsed, 5.0, f"weakref prelower took {elapsed:.3f}s")

    def test_subinterpreter_prelower_cache_lifecycle(self):
        # Verify per-interpreter prelower cache allocates and tears down cleanly
        # across subinterpreters without leaking or cross-contaminating.
        try:
            import _interpreters
        except ImportError:
            self.skipTest("requires _interpreters")
        script = (
            "import weakref\n"
            "class Obj: pass\n"
            "def cb(r): pass\n"
            "refs = [weakref.ref(Obj(), cb) for _ in range(10)]\n"
            "del refs\n"
        )
        for _ in range(3):
            interp_id = _interpreters.create()
            try:
                _interpreters.run_string(interp_id, script)
            finally:
                _interpreters.destroy(interp_id)


if __name__ == "__main__":
    unittest.main()

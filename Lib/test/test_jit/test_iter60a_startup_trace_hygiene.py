"""Iter 60A regression and behavioral tests:
1. O(1) empty/clean type-cache L1 & super_cache invalidation and lazy allocation.
2. Fast single-pass frozen-IR lookup + expanded encodings* startup frozen IR.
3. Trace-JIT Side-Before-Thrash dominant-exit grace & static declined-loop gate bypass.
"""

import ast
import codecs
import gc
import os
import subprocess
import sys
import textwrap
import threading
import unittest

from test.support import import_helper, script_helper
from test.test_jit._support import AVAILABLE

try:
    import _interpreters
except ImportError:
    _interpreters = None

_testinternalcapi = import_helper.import_module("_testinternalcapi")
JIT = unittest.skipUnless(AVAILABLE, "the JIT is not available")
TRACE = unittest.skipUnless(
    AVAILABLE and hasattr(_testinternalcapi, "trace_summary"),
    "tracing is not available",
)


def _run_python(args, extra_env=None):
    env = os.environ.copy()
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [sys.executable] + args,
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )


def _run_eval(source, *extra_args, jit="always", trace="on", extra_env=None):
    env = {"PYTHON_JIT": jit, "PYTHON_TRACE": trace, "__isolated": False}
    if extra_env:
        env.update(extra_env)
    res = script_helper.assert_python_ok(
        *extra_args, "-c", textwrap.dedent(source), **env)
    return ast.literal_eval(res.out.decode().splitlines()[-1])


class TestTypeCacheAndSuperInvalidation(unittest.TestCase):
    def test_unpopulated_type_creation_dealloc_and_clear_cache(self):
        # Create and destroy many heap types without populating attributes or
        # calling super(), interspersed with sys._clear_type_cache().
        sys._clear_type_cache()
        for i in range(200):
            cls = type(f"Ephemeral_{i}", (), {"x": i})
            del cls
        gc.collect()
        sys._clear_type_cache()
        # Repeated clears on an already-clean cache must stay safe.
        sys._clear_type_cache()

    def test_populated_l1_invalidation_on_mutation_bases_and_dealloc(self):
        class Base1:
            val = 10
            def meth(self):
                return "b1"

        class Base2:
            val = 20
            def meth(self):
                return "b2"

        class Child(Base1):
            pass

        c = Child()
        # Populate L2 and L1 caches thoroughly.
        for _ in range(50):
            self.assertEqual(c.val, 10)
            self.assertEqual(c.meth(), "b1")

        # Mutate attribute on base.
        Base1.val = 11
        Base1.meth = lambda self: "b1_mod"
        self.assertEqual(c.val, 11)
        self.assertEqual(c.meth(), "b1_mod")

        # Swap __bases__ (MRO mutation).
        Child.__bases__ = (Base2,)
        self.assertEqual(c.val, 20)
        self.assertEqual(c.meth(), "b2")

        # Clear L1 and re-populate, then destroy heap type.
        sys._clear_type_cache()
        self.assertEqual(c.val, 20)
        self.assertEqual(c.meth(), "b2")
        del c, Child, Base1, Base2
        gc.collect()

    def test_lazy_super_cache_and_invalidation(self):
        # Exercises lazy super_cache allocation, bloom-tracked invalidation on
        # base/child mutations, __bases__ changes, type dealloc, and clear.
        class RootA:
            def tag(self):
                return "A1"

        class RootB:
            def tag(self):
                return "B1"

        class Mid(RootA):
            def tag(self):
                return "M:" + super().tag()

        class Leaf(Mid):
            def tag(self):
                return "L:" + super().tag()

        leaf = Leaf()
        for _ in range(100):
            self.assertEqual(leaf.tag(), "L:M:A1")

        # Mutate RootA after super_cache is populated.
        RootA.tag = lambda self: "A2"
        for _ in range(50):
            self.assertEqual(leaf.tag(), "L:M:A2")

        # Mutate Mid's __bases__.
        Mid.__bases__ = (RootB,)
        for _ in range(50):
            self.assertEqual(leaf.tag(), "L:M:B1")

        # Clear type cache (resets super_cache + bloom) and re-populate.
        sys._clear_type_cache()
        for _ in range(50):
            self.assertEqual(leaf.tag(), "L:M:B1")

        RootB.tag = lambda self: "B2"
        self.assertEqual(leaf.tag(), "L:M:B2")

        # Create/destroy many super-using subclasses to stress bloom purge.
        for i in range(64):
            sub = type(f"Sub_{i}", (Mid,), {
                "tag": lambda self, i=i: f"{i}:" + super(sub, self).tag()
            })
            self.assertEqual(sub().tag(), f"{i}:M:B2")
            del sub
        gc.collect()
        self.assertEqual(leaf.tag(), "L:M:B2")

    @unittest.skipIf(_interpreters is None, "_interpreters unavailable")
    def test_subinterpreter_typecache_and_super_isolation(self):
        script = textwrap.dedent("""
            import gc, sys
            class A:
                def f(self): return 1
            class B(A):
                def f(self): return super().f() + 10
            b = B()
            for _ in range(40):
                assert b.f() == 11
            A.f = lambda self: 2
            assert b.f() == 12
            sys._clear_internal_caches()
            assert b.f() == 12
            del b, B, A
            gc.collect()
        """)
        errors = []

        def worker():
            interp_id = _interpreters.create()
            try:
                exc = _interpreters.run_string(interp_id, script)
                if exc is not None:
                    errors.append(exc)
            finally:
                _interpreters.destroy(interp_id)

        threads = [threading.Thread(target=worker) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])


class TestFastFrozenIRAndEncodings(unittest.TestCase):
    def test_startup_modes_and_encodings_roundtrip(self):
        script = (
            "import codecs, encodings, encodings.aliases, encodings.utf_8, "
            "encodings.latin_1, linecache\n"
            "assert codecs.encode('caf\\xe9', 'utf-8') == b'caf\\xc3\\xa9'\n"
            "assert codecs.decode(b'caf\\xc3\\xa9', 'utf-8') == 'caf\\xe9'\n"
            "assert codecs.encode('caf\\xe9', 'latin-1') == b'caf\\xe9'\n"
            "assert encodings.search_function('utf8') is not None\n"
            "assert 'utf8' in encodings.aliases.aliases\n"
            "print('enc-ok')\n"
        )
        for args in (
            ["-S", "-c", script],
            ["-c", script],
            ["-X", "frozen_modules=off", "-c", script],
            ["-X", "jit=off", "-c", script],
            ["-X", "jit=on", "-X", "trace=on", "-c", script],
            ["-X", "jit=always", "-c", script],
        ):
            with self.subTest(args=args[:-1]):
                proc = _run_python(args)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertIn("enc-ok", proc.stdout)

    def test_regcfg_verify_and_reload_encodings(self):
        script = (
            "import importlib, encodings, encodings.utf_8, encodings.latin_1, codecs\n"
            "importlib.reload(encodings.utf_8)\n"
            "importlib.reload(encodings.latin_1)\n"
            "assert codecs.encode('hello', 'utf-8') == b'hello'\n"
            "assert codecs.decode(b'\\xe9', 'latin-1') == '\\xe9'\n"
            "print('reload-ok')\n"
        )
        proc = _run_python(["-c", script], extra_env={"PYTHONREGCFGVERIFY": "1"})
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("reload-ok", proc.stdout)

    def test_dynamic_code_no_frozen_ir_collision(self):
        # Compile and execute many distinct dynamic functions with identical
        # structure/lengths to verify Bloom pre-filter + 128-bit hash safety.
        ns = {}
        for k in range(30):
            exec(f"def fn_{k}(x):\n    return x + {k}\n", ns)
        for k in range(30):
            self.assertEqual(ns[f"fn_{k}"](100), 100 + k)

    def test_settrace_on_encodings_with_frozen_ir(self):
        seen = []

        def tracer(frame, event, arg):
            if event in ("call", "line", "return") and "encodings" in frame.f_code.co_filename:
                seen.append((frame.f_code.co_name, event, frame.f_lineno))
            return tracer

        sys.settrace(tracer)
        try:
            out, n = codecs.getencoder("utf-8")("pyjit")
            self.assertEqual((out, n), (b"pyjit", 5))
            out2, n2 = codecs.getdecoder("latin-1")(b"\xe9")
            self.assertEqual((out2, n2), ("\xe9", 1))
        finally:
            sys.settrace(None)
        line_events = [ln for _, ev, ln in seen if ev == "line"]
        self.assertTrue(line_events)
        self.assertTrue(all(ln > 0 for ln in line_events))


@TRACE
class TestTraceSideBeforeThrashAndStaticDecline(unittest.TestCase):
    def test_minority_arm_root_attaches_side_before_early_thrash(self):
        # A 2-way numeric loop whose root trace records on the 10% minority arm
        # and then immediately sees 90% hits on a single dominant side-eligible
        # guard exit. With Side-Before-Thrash grace, the dominant exit is
        # accelerated before fast/early thrash unlinks the root, attaching a
        # linked side trace and staying active with zero thrash.
        got = _run_eval("""
            import _testinternalcapi as t

            def two_way_numeric(xs):
                acc = 0
                for x in xs:
                    if x < 0:
                        acc += (-x) * 3 + 1
                    else:
                        acc += x * 2 + 5
                return acc

            # Warm root exclusively on the negative arm so the root compiles
            # with x < 0 as its hot path.
            warm_neg = [-((i % 7) + 1) for i in range(600)]
            exp_warm = sum(((-x) * 3 + 1) for x in warm_neg)
            assert two_way_numeric(warm_neg) == exp_warm

            # Immediately switch to 90% positive / 10% negative so the very
            # first 32 exits are almost exclusively the single x < 0 guard!
            mixed = [(-((i % 5) + 1) if (i % 10 == 0) else ((i % 9) + 1))
                     for i in range(4000)]
            exp_mixed = sum(((-x) * 3 + 1) if x < 0 else (x * 2 + 5)
                            for x in mixed)
            for _ in range(3):
                assert two_way_numeric(mixed) == exp_mixed

            COMPILED = 2
            entries = t.trace_entries(two_way_numeric.__code__)
            states = [e[1] for e in entries]
            s = t.trace_summary()
            print((
                COMPILED in states,
                s["active_trees"],
                s["sides_installed"],
                s["aborts"].get("thrash", 0),
            ))
        """, jit="always", trace="on")
        is_compiled, active, sides_installed, thrash = got
        self.assertTrue(is_compiled, "2-way minority-arm root was killed before side attached")
        self.assertGreaterEqual(active, 1)
        self.assertGreaterEqual(sides_installed, 1)
        self.assertEqual(thrash, 0)

    def test_static_declined_loops_bypass_osr_gate_immediately(self):
        # Loops that are statically ineligible under TRACE_ROOT_COST_POLICY
        # (empty body with zero positive-signal ops, oversized >128 words,
        # >10 branches, or generator/yield loop) must be blacklisted with
        # bypassed OSR gates immediately upon Method-JIT unit publication
        # (even after a tiny 2-iteration call, well below t_loop=500!).
        got = _run_eval("""
            import _testinternalcapi as t

            def empty_loop(n):
                for _ in range(n):
                    pass
                return n

            def empty_list_loop(xs):
                last = None
                for x in xs:
                    last = x
                return last

            def branchy_loop(xs):
                acc = 0
                for x in xs:
                    if x == 0: acc += 1
                    if x == 1: acc += 2
                    if x == 2: acc += 3
                    if x == 3: acc += 4
                    if x == 4: acc += 5
                    if x == 5: acc += 6
                    if x == 6: acc += 7
                    if x == 7: acc += 8
                    if x == 8: acc += 9
                    if x == 9: acc += 10
                    if x == 10: acc += 11
                    if x == 11: acc += 12
                return acc

            # Run only 2 iterations (far below t_loop=500) so only static
            # unit-transition screening (or Method-JIT OSR site elision for
            # >10-branch loops) can have blacklisted & bypassed them.
            assert empty_loop(2) == 2
            assert empty_list_loop([1, 2]) == 2
            assert branchy_loop([0, 1]) == 3

            BLACKLISTED = 3
            e_empty = t.trace_entries(empty_loop.__code__)
            e_elist = t.trace_entries(empty_list_loop.__code__)
            e_branch = t.trace_entries(branchy_loop.__code__)
            s = t.trace_summary()
            print((
                [(e[1], e[6]) for e in e_empty],
                [(e[1], e[6]) for e in e_elist],
                [(e[1], e[6]) for e in e_branch],
                s["gates_bypassed"],
                s["roots_compiled"],
                s["aborts"].get("declined", 0),
            ))
        """, jit="always", trace="on")
        e_empty, e_elist, e_branch, bypassed, roots, declined = got
        BLACKLISTED = 3
        INT32_MAX = (1 << 31) - 1
        # Every statically declined loop entry must be BLACKLISTED immediately
        # with its OSR counter either bypassed (INT32_MAX) or completely elided
        # from the Method-JIT unit (-1).
        self.assertTrue(e_empty)
        self.assertTrue(e_elist)
        for entries in (e_empty, e_elist):
            for st, slot_cnt in entries:
                self.assertEqual(st, BLACKLISTED)
                self.assertIn(slot_cnt, (-1, INT32_MAX))
        for st, slot_cnt in e_branch:
            self.assertEqual(st, BLACKLISTED)
            self.assertIn(slot_cnt, (-1, INT32_MAX))
        self.assertEqual(roots, 0)
        self.assertEqual(declined, 0)

    def test_chaotic_multi_exit_loop_still_retires_promptly(self):
        # Side-Before-Thrash grace must NOT keep a genuinely chaotic, short-trip
        # or many-way thrashing loop alive.
        got = _run_eval("""
            import _testinternalcapi as t

            def chaotic_short(xs):
                acc = 0
                for x in xs:
                    acc += x * 2
                return acc

            # Compile root on long int list, then immediately hammer with
            # 1-element lists so terminal loop-exit thrash retires it.
            assert chaotic_short(list(range(600))) == sum(i * 2 for i in range(600))
            for i in range(400):
                assert chaotic_short([i]) == i * 2

            COMPILED = 2
            st = [e[1] for e in t.trace_entries(chaotic_short.__code__)]
            s = t.trace_summary()
            print((COMPILED in st, s["aborts"].get("thrash", 0), s["trees_unlinked"]))
        """, jit="always", trace="on")
        still_compiled, thrash, unlinked = got
        self.assertFalse(still_compiled)
        self.assertGreaterEqual(thrash, 1)
        self.assertGreaterEqual(unlinked, 1)


if __name__ == "__main__":
    unittest.main()

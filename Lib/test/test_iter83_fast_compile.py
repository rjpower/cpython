"""Tests for Iter 83 Track 83B (Wave V2-1: Compiler Fast-Path Quick Wins):
1. Unit-scoped LIFO _PyJitFactsScratch reuse across blocks in rc.c, snap.c,
   and codegen.c (no stale facts across blocks or nested leases).
2. Cached MJ_AN_KNOWN_ZERO in MJPassCtx / MJAnalysisCache across fwd_slots,
   sink_copies, snap, and codegen edge carries (V49/V64 honesty).
3. Unified MJCompileProfile for COMPACT vs TIER_BASELINE vs NORMAL/FULL.
4. Thin-cold expansion via MJFallbackPolicy across all 5 gated sites:
   - AttrWrite.ShapeAdd cold L1 + managed/combined-dict probe tree
   - GlobalRead watched-dict cold shadow copy
   - Secondary inline mi_heap fallback behind freelist
   - Dynamic isinstance 2-tuple cold slow-path trees
   - Monomorphic u8 dict u16/u32 cold siblings
"""

import os
import re
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def _run_py(src, *, jit="on", trace="off", extra_args=(), extra_env=None, timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_ANNOTATE", None)
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter83FastCompile(unittest.TestCase):

    def test_shape_add_init_lean_blocks_and_polymorphic_miss(self):
        """AttrWrite.ShapeAdd straight-line constructor must stay lean (no
        30-block cold L1 tree per ShapeAdd) while preserving exact descriptor,
        property, and custom __setattr__ behavior on misses."""
        src = """
        class PropMeta(type):
            pass

        class State:
            def __init__(self, obj, mgr):
                self.obj = obj
                self.mgr = mgr
                self.key = None
                self.session_id = 0
                self.parents = {}
                self.load_path = ()
                self.modified = False
                self.committed = {}

        class CustomState(State):
            def __setattr__(self, name, value):
                super().__setattr__(name, value)
                if name == "key":
                    super().__setattr__("hooked", True)

        class PropState(State):
            @property
            def key(self):
                return self._k
            @key.setter
            def key(self, v):
                self._k = ("prop", v)

        class Sub1(State):
            pass

        class Sub2(State):
            pass

        class Sub3(State):
            pass

        class Sub4(State):
            pass

        # Warm State.__init__ with occasional subclass misses so ShapeAdd arms
        # specialize, record miss_copies, and compile via AttrWrite.ShapeAdd.
        for i in range(25000):
            s = State(i, "m")
            assert s.obj == i and s.key is None and s.modified is False
            if i % 500 == 0:
                Sub1(i, "m"); Sub2(i, "m"); Sub3(i, "m"); Sub4(i, "m")

        # Trigger cold miss paths on subclasses with __setattr__ and property.
        cs = CustomState(42, "m2")
        assert cs.obj == 42 and cs.hooked is True
        ps = PropState(99, "m3")
        assert ps.obj == 99 and ps.key == ("prop", None)
        print("OK")
        """
        r = _run_py(
            src,
            jit="on",
            extra_args=("-X", "method_dump=summary"),
        )
        self.assertEqual(r.returncode, 0, msg=r.stderr)
        self.assertIn("OK", r.stdout)
        # Verify State.__init__ compiled cleanly without exploding into >150 blocks.
        m = re.search(
            r"\[method-jit\].*State\.__init__.*blocks=(\d+)\((\d+)/(\d+)\).*hot=(\d+)\s+cold=(\d+)",
            r.stderr,
        )
        self.assertIsNotNone(m, msg=f"missing summary line in stderr:\n{r.stderr}")
        total_blocks = int(m.group(1))
        cold_bytes = int(m.group(5))
        self.assertLess(
            total_blocks,
            100,
            msg=f"State.__init__ block count unexpectedly large: {r.stderr}",
        )
        self.assertLess(
            cold_bytes,
            8000,
            msg=f"State.__init__ cold bytes unexpectedly large: {r.stderr}",
        )

    def test_baked_global_thin_cold_and_loop_rejoin(self):
        """Non-loop watched-dict global/builtin reads bail cleanly on mutation
        without a 30-42-insn cold shadow copy; hot loops remain full-strength."""
        src = """
        G_VAL = 10
        G_SCALE = 3

        def straight_line(x):
            a = G_VAL
            b = G_SCALE
            return len(str(x + a * b))

        def in_loop(n):
            acc = 0
            for i in range(n):
                acc += G_VAL + len((i,))
            return acc

        for _ in range(1500):
            assert straight_line(5) == 2
            assert in_loop(4) == 44

        # Mutate watched globals after compilation.
        G_VAL = 100
        G_SCALE = 7
        assert straight_line(5) == 3
        assert in_loop(4) == 404

        # Shadow builtin len in module globals.
        def custom_len(x):
            return 999
        globals()["len"] = custom_len
        assert straight_line(5) == 999
        assert in_loop(2) == 200 + 2 * 999
        del globals()["len"]
        assert straight_line(5) == 3
        print("OK")
        """
        for mode in ("off", "on", "always"):
            r = _run_py(src, jit=mode)
            self.assertEqual(r.returncode, 0, msg=f"mode={mode}: {r.stderr}")
            self.assertEqual(r.stdout.strip(), "OK")

    def test_isinstance_dynamic_thin_cold_and_hot_loop(self):
        """Dynamic isinstance() outside loops guards single-type fast path and
        bails cleanly to C helper for tuples/metaclasses; hot loops keep tuple2."""
        src = """
        class Meta(type):
            def __instancecheck__(cls, inst):
                return isinstance(inst, int) and inst > 50

        class BigInt(metaclass=Meta):
            pass

        class A:
            pass

        class B(A):
            pass

        def check_straight(x, cls):
            return isinstance(x, cls)

        def check_loop(items, cls):
            c = 0
            for x in items:
                if isinstance(x, cls):
                    c += 1
            return c

        a, b = A(), B()
        for _ in range(1500):
            assert check_straight(b, A) is True
            assert check_straight(12, int) is True
            assert check_straight(1.5, float) is True
            assert check_loop([a, b, 1, "z"], (A, str)) == 3

        # Exercise dynamic 2-tuple, 3-tuple, non-object, and custom metaclass
        # on the straight-line compiled function.
        assert check_straight(a, (A, int)) is True
        assert check_straight(7, (A, int)) is True
        assert check_straight(3.5, (A, float)) is True
        assert check_straight("hi", (A, int)) is False
        assert check_straight("hi", (A, int, str)) is True
        assert check_straight(75, BigInt) is True
        assert check_straight(10, BigInt) is False
        assert check_loop([10, 60, 75, "x"], BigInt) == 2
        print("OK")
        """
        for mode in ("off", "on", "always"):
            r = _run_py(src, jit=mode)
            self.assertEqual(r.returncode, 0, msg=f"mode={mode}: {r.stderr}")
            self.assertEqual(r.stdout.strip(), "OK")

    def test_monomorphic_u8_dict_upgrade_to_u16_and_u32(self):
        """Non-loop dict ops warmed on small u8 dicts omit u16/u32 cold
        siblings yet handle large u16/u32 dicts cleanly via C fallback."""
        src = """
        def get_key(d, k):
            return d[k]

        def set_key(d, k, v):
            d[k] = v

        def has_key(d, k):
            return k in d

        small = {f"k{i}": i for i in range(16)}
        for _ in range(1500):
            assert get_key(small, "k5") == 5
            set_key(small, "k5", 5)
            assert has_key(small, "k5") is True

        # Upgrade to u16 (dk_log2_size >= 8, >= 256 table slots).
        med = {f"k{i}": i * 2 for i in range(600)}
        assert get_key(med, "k512") == 1024
        set_key(med, "k512", 777)
        assert get_key(med, "k512") == 777
        assert has_key(med, "k512") is True
        assert has_key(med, "missing") is False

        # Upgrade to u32 (dk_log2_size >= 16, >= 65536 table slots).
        big = {f"k{i}": i for i in range(50000)}
        assert get_key(big, "k49999") == 49999
        set_key(big, "k49999", -1)
        assert get_key(big, "k49999") == -1
        assert has_key(big, "k49999") is True
        assert has_key(big, "nope") is False
        print("OK")
        """
        for mode in ("off", "on", "always"):
            r = _run_py(src, jit=mode)
            self.assertEqual(r.returncode, 0, msg=f"mode={mode}: {r.stderr}")
            self.assertEqual(r.stdout.strip(), "OK")

    def test_alloc_freelist_exhaustion_and_fixed_map(self):
        """Non-loop list/tuple/dict allocations omit secondary mi_heap cold
        blocks while still succeeding under freelist exhaustion and loops."""
        src = """
        def make_containers(a, b, c):
            xs = [a, b, c]
            ts = (a, b, c)
            d1 = {"a": a, "b": b, "c": c}
            d2 = {"k0": a, "k1": b, "k2": c, "k3": 3, "k4": 4, "k5": 5, "k6": 6}
            return xs, ts, d1, d2

        def make_in_loop(n):
            out = []
            for i in range(n):
                out.append(([i, i + 1], (i, i + 2), {"x": i, "y": i + 1}))
            return out

        retained = []
        for i in range(1500):
            res = make_containers(i, i + 1, i + 2)
            if i % 50 == 0:
                retained.append(res)
        assert len(retained) == 30
        assert retained[-1][0] == [1450, 1451, 1452]
        assert retained[-1][3]["k6"] == 6

        loop_res = make_in_loop(200)
        assert len(loop_res) == 200
        assert loop_res[-1][2]["y"] == 200
        print("OK")
        """
        for mode in ("off", "on", "always"):
            r = _run_py(src, jit=mode)
            self.assertEqual(r.returncode, 0, msg=f"mode={mode}: {r.stderr}")
            self.assertEqual(r.stdout.strip(), "OK")

    def test_compact_profile_and_known_zero_honesty(self):
        """Exercise COMPACT compile profile (large straight-line method),
        cached MJ_AN_KNOWN_ZERO (temp-slot heavy method with zero forwarding),
        and _PyJitFactsScratch reuse across many blocks."""
        # Build a large straight-line function (>450 blocks) that triggers
        # COMPACT effort, plus a temp-slot-heavy multi-branch function that
        # exercises fwd_slots + sink_copies + snap + edge carries in FULL.
        lines = ["def big_compact(x):"]
        lines.append("    acc = x")
        for i in range(90):
            lines.append(f"    if (acc + {i}) & 1:")
            lines.append(f"        acc = acc + {i + 1}")
            lines.append("    else:")
            lines.append(f"        acc = acc + {i + 2}")
        lines.append("    return acc")
        lines.append("")
        lines.append("def kz_and_facts_stress(a, b, flag):")
        lines.append("    total = 0")
        lines.append("    for i in range(6):")
        lines.append("        t0 = a + i")
        lines.append("        t1 = b * 2")
        lines.append("        if flag:")
        lines.append("            t2 = (t0, t1, [t0, t1])")
        lines.append("            total += t2[0] + t2[1] + len(t2[2])")
        lines.append("        else:")
        lines.append("            t3 = {'x': t0, 'y': t1}")
        lines.append("            total += t3['x'] - t3['y']")
        lines.append("    return total")
        lines.append("")
        lines.append("out = []")
        lines.append("for i in range(1500):")
        lines.append("    r1 = big_compact(i)")
        lines.append("    r2 = kz_and_facts_stress(i, i + 1, i & 1)")
        lines.append("    if i in (0, 1, 7, 1499):")
        lines.append("        out.append((r1, r2))")
        lines.append("print(out)")
        src = "\n".join(lines)

        results = {}
        for mode in ("off", "on", "always"):
            r = _run_py(src, jit=mode)
            self.assertEqual(r.returncode, 0, msg=f"mode={mode}: {r.stderr}")
            results[mode] = r.stdout.strip()
        self.assertEqual(results["on"], results["off"])
        self.assertEqual(results["always"], results["off"])


if __name__ == "__main__":
    unittest.main()

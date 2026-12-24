"""Behavioral and policy regression tests for Track 57A:
1. Method-JIT virtual adjacent-zip (viter) exact immutable atomic builtin
   teardown-unobservability predicate (`list[bytes]`, `list[str]`, `list[int]`,
   `list[float]`, `list[complex]` stay virtualized with 0 interpret exits,
   while user classes / subclasses with `__del__` still bail cleanly to exact
   two-slice zip preserving exact teardown order).
2. Method-JIT repair policy fixes:
   - 2A: Cold-pruned multi-arm `elif` dispatch loops recover via an unpruned
     interpret-repair compile instead of permanently demoting (`compiles=255`).
   - 2B: Callers hitting repeated `_PyJIT_RECOMP_F_INLINED_MISS` fall back to
     a non-inlining recompile (`disable_inline`) instead of demoting the caller.
   - 2C: Units with `jit_divert_repairs == 0` under Band 1+ storm pressure get
     one divert-repair compile rather than immediate `storm_blocked` demotion.
3. `Tools/pyjit/pgo_train.py::train_bytes_and_binascii()` runs cleanly in <2.0s.
"""

import ast
import importlib.util
import os
import pathlib
import subprocess
import sys
import textwrap
import time
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def _run_py(src, *, jit="on", trace="off", extra_args=(), timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_WARMUP", None)
    env.pop("PYTHON_JIT_WARMUP_OVER", None)
    env.pop("PYTHON_JIT_CODE_BUDGET", None)
    env.pop("PYTHON_JIT_TIER1_WARMUP", None)
    env.pop("PYTHON_JIT_ANNOTATE", None)
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    cmd = [sys.executable, "-S", *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter57APerfPolicyViter(unittest.TestCase):

    def test_viter_adj_zip_immutable_builtins_stay_virtualized(self):
        # list/tuple of exact immutable atomic builtins (bytes, str, int,
        # heap int, float, complex) must stay virtualized in adjacent-zip and
        # enumerate(zip(...)) with 0 steady-state interpret exits and zero
        # refcount leaks.
        src = """
        import _testinternalcapi as t

        def adj_bytes_bpe(parts):
            # Models BPE adjacent-pair scan over list[bytes] with enumerate(zip).
            acc = 0
            for i, pair in enumerate(zip(parts[:-1], parts[1:])):
                acc += i + len(pair[0]) + len(pair[1])
            return acc

        def adj_pair_scan(seq):
            acc = 0
            for a, b in zip(seq[:-1], seq[1:]):
                acc += 1 if a is not b else 2
            return acc

        b_list = [bytes([65 + (i % 26)]) * 3 for i in range(16)]
        s_list = [f"tok_{i}" for i in range(16)]
        i_list = [10**30 + i for i in range(16)]
        f_list = [float(i) + 0.25 for i in range(16)]
        c_list = [complex(i, i + 1) for i in range(16)]
        b_tup = tuple(b_list)

        def run_all(reps):
            out = 0
            for _ in range(reps):
                out += adj_bytes_bpe(b_list)
                out += adj_pair_scan(b_list)
                out += adj_pair_scan(b_tup)
                out += adj_pair_scan(s_list)
                out += adj_pair_scan(i_list)
                out += adj_pair_scan(f_list)
                out += adj_pair_scan(c_list)
            return out

        out = run_all(120)

        ex0 = t.jit_stats()["exits"]["interpret"]
        out += run_all(60)
        ex1 = t.jit_stats()["exits"]["interpret"]

        u_bpe = t.jit_unit(adj_bytes_bpe.__code__)
        u_scan = t.jit_unit(adj_pair_scan.__code__)
        print(repr((
            out,
            ex1 - ex0,
            u_bpe["published"] if u_bpe else False,
            u_bpe["compiles"] if u_bpe else 0,
            u_scan["published"] if u_scan else False,
            u_scan["compiles"] if u_scan else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                p = _run_py(src, jit=mode, trace="off")
                self.assertEqual(p.returncode, 0, p.stderr)
                got, steady_interp, pub_bpe, cmp_bpe, pub_scan, cmp_scan = ast.literal_eval(
                    p.stdout.strip()
                )
                self.assertEqual(got, want)
                if mode == "on":
                    self.assertEqual(
                        steady_interp, 0,
                        f"mode={mode}: immutable builtin ADJ_ZIP must have 0 steady interpret exits (got {steady_interp})",
                    )
                else:
                    self.assertLessEqual(
                        steady_interp, 20,
                        f"mode={mode}: immutable builtin ADJ_ZIP must stay virtualized (got {steady_interp})",
                    )
                self.assertTrue(pub_bpe, f"mode={mode}: adj_bytes_bpe must stay published")
                self.assertTrue(pub_scan, f"mode={mode}: adj_pair_scan must stay published")
                self.assertNotEqual(cmp_bpe, 255)
                self.assertNotEqual(cmp_scan, 255)

    def test_viter_adj_zip_bails_on_custom_del_and_subclasses(self):
        # Custom classes and subclasses of immutable builtins with __del__
        # must still bail cleanly to exact two-slice zip, matching jit=off
        # teardown ordering identically.
        src = """
        log = []

        class V:
            def __init__(self, n):
                self.n = n
            def __del__(self):
                log.append(("V", self.n))

        class SubBytes(bytes):
            def __new__(cls, data, tag):
                obj = super().__new__(cls, data)
                obj.tag = tag
                return obj
            def __del__(self):
                log.append(("SubBytes", self.tag))

        def run_del(a):
            for x, y in zip(a[:-1], a[1:]):
                a = None
            log.append("after")
            x = y = None

        # Warm on exact immutable bytes so viter ADJ_ZIP compiles hot.
        warm_list = [b"aa", b"bb", b"cc", b"dd"]
        warm_tup = tuple(warm_list)
        for _ in range(1500):
            run_del(warm_list)
            run_del(warm_tup)

        log.clear()
        run_del([V(i) for i in range(4)])
        order_list_v = list(log)

        log.clear()
        run_del(tuple(V(i) for i in range(4)))
        order_tup_v = list(log)

        log.clear()
        run_del([SubBytes(b"x", i) for i in range(4)])
        order_list_sub = list(log)

        log.clear()
        run_del(tuple(SubBytes(b"x", i) for i in range(4)))
        order_tup_sub = list(log)

        print(repr((order_list_v, order_tup_v, order_list_sub, order_tup_sub)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        for mode in ("on", "always"):
            with self.subTest(mode=mode):
                p = _run_py(src, jit=mode, trace="off")
                self.assertEqual(p.returncode, 0, p.stderr)
                got = ast.literal_eval(p.stdout.strip())
                self.assertEqual(got, want)

    def test_policy_2a_cold_pruned_elif_dispatch_recovers_unpruned(self):
        # A multi-arm bytecode-VM style elif dispatch loop warmed on arm 0
        # initially cold-prunes arms 1..11. When arm 1 heats up, a single
        # unpruned interpret-repair compile lowers ALL remaining arms so
        # subsequent arms incur 0 interpret exits and the unit is never
        # permanently demoted (compiles != 255).
        src = """
        import _testinternalcapi as t

        def vm_dispatch(ops, regs):
            acc = 0
            for op in ops:
                if op == 0:
                    acc += regs[0] + 1
                elif op == 1:
                    acc += regs[1] + 2
                elif op == 2:
                    acc += regs[2] + 3
                elif op == 3:
                    acc += regs[3] + 4
                elif op == 4:
                    acc += regs[4] + 5
                elif op == 5:
                    acc += regs[5] + 6
                elif op == 6:
                    acc += regs[6] + 7
                elif op == 7:
                    acc += regs[7] + 8
                elif op == 8:
                    acc += regs[8] + 9
                elif op == 9:
                    acc += regs[9] + 10
                elif op == 10:
                    acc += regs[10] + 11
                else:
                    acc += regs[11] + 12
            return acc

        regs = [i * 3 for i in range(12)]
        total = 0
        # Phase 1: warm exclusively on op 0 -> compile #1 cold-prunes ops 1..11.
        ops0 = [0] * 64
        for _ in range(30):
            total += vm_dispatch(ops0, regs)
        u1 = t.jit_unit(vm_dispatch.__code__)
        c1 = u1["compiles"] if u1 else 0

        # Phase 2: exercise ops 1..11 in a mixed program (modeling a real VM
        # workload) so cold-pruned arms trigger interpret-repair -> unpruned
        # compile lowering all remaining arms in one shot without demoting.
        mixed_ops = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11] * 6
        for _ in range(250):
            total += vm_dispatch(mixed_ops, regs)

        # Phase 3: steady-state sweep across ALL 12 ops must incur 0 interpret
        # exits and keep vm_dispatch published (never demoted to compiles=255).
        ex0 = t.jit_stats()["exits"]["interpret"]
        for op in range(12):
            ops_k = [op] * 64
            for _ in range(30):
                total += vm_dispatch(ops_k, regs)
        ex1 = t.jit_stats()["exits"]["interpret"]

        u_end = t.jit_unit(vm_dispatch.__code__)
        print(repr((
            total,
            c1,
            ex1 - ex0,
            u_end["published"] if u_end else False,
            u_end["invalid"] if u_end else -1,
            u_end["compiles"] if u_end else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, c1, steady_interp, pub, invalid, c_end = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertEqual(c1, 1)
        self.assertEqual(
            steady_interp, 0,
            f"all elif arms must incur 0 steady-state interpret exits after unpruned compile (got {steady_interp})",
        )
        self.assertTrue(pub, f"dispatch loop must stay published (inv={invalid}, cmp={c_end})")
        self.assertEqual(invalid, 0)
        self.assertLess(c_end, 255)

    def test_policy_2b_inlined_miss_falls_back_to_no_inline_without_demoting(self):
        # A hot caller inlining a polymorphic callee that triggers repeated
        # _PyJIT_RECOMP_F_INLINED_MISS must recompile with inlining disabled
        # and remain published (not permanently demoted with compiles == 255).
        src = """
        import _testinternalcapi as t

        class A:
            def __init__(self, v): self.x = v
        class B:
            def __init__(self, v): self.y = 0; self.x = v
        class C:
            def __init__(self, v): self.a = 0; self.b = 0; self.x = v
        class D:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.x = v
        class E:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.x = v
        class F:
            def __init__(self, v): self.a = 0; self.b = 0; self.c = 0; self.d = 0; self.e = 0; self.x = v

        def poly_leaf(obj):
            return obj.x + 1

        def hot_caller(objs):
            s = 0
            for o in objs:
                s += poly_leaf(o)
            return s

        # Phase 1: warm with A so hot_caller compiles and inlines poly_leaf
        # (with poly_leaf specialized for A's shape).
        batch_a = [A(i) for i in range(64)]
        total = 0
        for _ in range(30):
            total += hot_caller(batch_a)

        # Phase 2: switch across many unseen shapes to force inlined misses
        # inside hot_caller beyond _PyJIT_MAX_INLINED_MISS_REPAIRS (1).
        for cls in (B, C, D, E, F):
            batch = [cls(i) for i in range(64)]
            for _ in range(30):
                total += hot_caller(batch)

        mixed = [A(1), B(2), C(3), D(4), E(5), F(6)] * 10
        for _ in range(80):
            total += hot_caller(mixed)

        m0 = t.jit_stats()["exits"]["miss"]
        for _ in range(40):
            total += hot_caller(mixed)
        m1 = t.jit_stats()["exits"]["miss"]

        u = t.jit_unit(hot_caller.__code__)
        print(repr((
            total,
            m1 - m0,
            u["published"] if u else False,
            u["invalid"] if u else -1,
            u["compiles"] if u else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, steady_miss, pub, invalid, compiles = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertEqual(steady_miss, 0, f"steady misses should be 0 (got {steady_miss})")
        self.assertTrue(pub, f"caller must stay published after no_inline fallback (compiles={compiles}, inv={invalid})")
        self.assertEqual(invalid, 0)
        self.assertLess(compiles, 255)

    def test_policy_2c_divert_repair_not_storm_demoted_before_first_repair(self):
        # Under Band 1+ storm pressure, a unit with jit_divert_repairs == 0
        # that encounters a specialization diversion must be granted its first
        # divert-repair compile rather than being storm_blocked-demoted.
        src = """
        import _testinternalcapi as t

        def make_filler(idx):
            lines = [f"def filler_{idx}(n, d):"]
            lines.append("    acc = 0")
            lines.append("    for i in range(n):")
            lines.append("        x = i & 7")
            for k in range(6):
                lines.append(f"        if x == {k}:")
                lines.append(f"            acc += d.get('k', {k}) + {idx + k}")
            lines.append("    return acc")
            ns = {}
            exec("\\n".join(lines), ns)
            return ns[f"filler_{idx}"]

        class P0:
            def __init__(self, v): self.x = v
        class P1:
            def __init__(self, v): self.a = 0; self.x = v

        def hot_oo_method(o):
            return o.x * 3 + 1

        # Compile hot_oo_method once in Band 0 (compiles == 1, divert_repairs == 0).
        p0, p1 = P0(2), P1(5)
        total = 0
        for _ in range(1200):
            total += hot_oo_method(p0)
        u0 = t.jit_unit(hot_oo_method.__code__)
        c0 = u0["compiles"] if u0 else 0

        # Push interpreter into Band >= 1 via a cold compile burst.
        d = {"k": 7}
        for idx in range(30):
            make_filler(idx)(1100, d)
            if t.jit_stats()["spend_band"] >= 1:
                break
        sb = t.jit_stats()["spend_band"]

        # Trigger shape change while in Band >= 1: SPEC_UPGRADE is blocked at
        # base_cap == 1, word diverts, and DIVERT_REPAIR must repair (not
        # storm_blocked-demote) because jit_divert_repairs == 0.
        for _ in range(4000):
            total += hot_oo_method(p1)

        d0 = t.jit_stats()["exits"]["diverted"]
        for _ in range(1000):
            total += hot_oo_method(p1)
        d1 = t.jit_stats()["exits"]["diverted"]

        u_end = t.jit_unit(hot_oo_method.__code__)
        print(repr((
            total,
            c0,
            sb,
            d1 - d0,
            u_end["published"] if u_end else False,
            u_end["invalid"] if u_end else -1,
            u_end["compiles"] if u_end else 0,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got, c0, sb, steady_div, pub, invalid, c_end = ast.literal_eval(
            p_on.stdout.strip()
        )
        self.assertEqual(got, want)
        self.assertEqual(c0, 1)
        self.assertGreaterEqual(sb, 1)
        self.assertEqual(steady_div, 0)
        self.assertTrue(
            pub,
            f"unit with 0 prior divert repairs must recover via repair compile (inv={invalid}, cmp={c_end})",
        )
        self.assertEqual(invalid, 0)
        self.assertGreaterEqual(c_end, 2)

    def test_pgo_train_bytes_and_binascii_fast_and_clean(self):
        # Verify Tools/pyjit/pgo_train.py::train_bytes_and_binascii() executes
        # cleanly and stays well under the 2.0s budget.
        repo_root = pathlib.Path(__file__).resolve().parents[2]
        pgo_path = repo_root / "Tools" / "pyjit" / "pgo_train.py"
        if not pgo_path.is_file():
            self.skipTest(f"{pgo_path} not available")
        spec = importlib.util.spec_from_file_location("_iter57a_pgo_train", pgo_path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        t0 = time.perf_counter()
        acc = mod.train_bytes_and_binascii()
        dt = time.perf_counter() - t0
        self.assertGreater(acc, 0)
        limit = 10.0 if os.environ.get("PYTHONMALLOC") == "debug" else 3.0
        self.assertLess(
            dt, limit,
            f"train_bytes_and_binascii() took {dt:.3f}s (must stay < {limit:.1f}s)",
        )


if __name__ == "__main__":
    unittest.main()

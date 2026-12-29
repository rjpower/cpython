"""Behavioral regression tests for Track 60D (Round-17 Method-JIT, ROP, and Trace fixes).

Covers:
1. SEV-0 MJMatChain.has_pub liveness in effects.c + verify.c pub_tpl def check
   + PEA OOM raise-cloning clearing has_pub.
2. PEA Unpack close-visibility soundness (no deferring counted old_a close past
   subsequent Unpack destination writes) while preserving use_lst2 PEA.
3. close_parked() per-entry draining on AttrWrite.Instance/Shape (no 3-way tier
   flip or weakref clearing before Old.__del__).
4. BuildText.Join pre-publish finalizer drain in text.rop and Trace-JIT
   _PyTraceExpand_SpanBuild (no publish-before-close, no leak past return).
5. Reverse local teardown in RetireFixed / retire_inline / inline_call aligning
   Call.Init with Call.Generic and upstream CPython ('P2', 'P1', 'old').
6. Trace _PyTraceExpand_PolyAttr using traceable ROP_HANDLER_GetAttr_GetSet and
   find_enumerate_step_values() list-identity hardening.
"""

import gc
import os
import subprocess
import sys
import textwrap
import unittest
import weakref

from test.support import script_helper

try:
    import _testinternalcapi
except ImportError:
    _testinternalcapi = None

AVAILABLE = sys._jit.is_available() and _testinternalcapi is not None


class TestIter60DMethodJit(unittest.TestCase):

    def test_r17_01_mode1_prepub_pub_tpl_not_pruned(self):
        seen = []

        class D:
            def __del__(self):
                seen.append(sys._getframe(1).f_locals.get("r"))

        def inner_list(box, val):
            r = "OLD"
            r = [val, box.pop()][0]
            return r

        def inner_tuple(box):
            r = "OLD"
            r = (987654, box.pop())[0]
            return r

        for _ in range(50):
            inner_list([0], "hello")
            inner_tuple([0])

        def outer(n):
            b1, b2 = [], []
            r1 = r2 = None
            for i in range(n):
                b1.append(D() if i == n - 1 else 0)
                b2.append(D() if i == n - 1 else 0)
                r1 = inner_list(b1, f"v{i}")
                r2 = inner_tuple(b2)
            return r1, r2

        r1, r2 = outer(4000)
        self.assertEqual((r1, r2), ("v3999", 987654))
        self.assertEqual(seen, ["OLD", "OLD"])

    def test_r17_02_pea_unpack_close_visibility(self):
        seen = []

        class Del:
            def __del__(self):
                seen.append(sys._getframe(1).f_locals.get("b", "<UNBOUND>"))

        def f(x, y, a, p):
            t = (x, y)
            b = 0
            a, b = p
            return a, b, t[0] + t[1]

        p = (10, 20)
        for i in range(4000):
            res = f(i, i + 1, Del() if i >= 3995 else 1, p)
            self.assertEqual(res, (10, 20, 2 * i + 1))
        self.assertEqual(seen, [0, 0, 0, 0, 0])

    def test_r17_02_pea_unpack_second_slot_unbound_not_skipped(self):
        seen = []

        class Del:
            def __del__(self):
                seen.append(sys._getframe(1).f_locals.get("b", "<UNBOUND>"))

        def f(x, y, a, p):
            t = (x, y)
            a, b = p
            return a, b, t[0] + t[1]

        p = (10, 20)
        for i in range(4000):
            res = f(i, i + 1, Del() if i >= 3995 else 1, p)
            self.assertEqual(res, (10, 20, 2 * i + 1))
        self.assertEqual(seen, ["<UNBOUND>"] * 5)

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_r17_02_pea_use_lst2_still_sinks(self):
        code = textwrap.dedent("""\
            def use_lst2(a, b):
                lst = [a, b]
                lst[0] = lst[0] + 1
                u, v = lst
                return u + v + len(lst)

            for i in range(25000):
                assert use_lst2(i, i + 1) == 2 * i + 4
            print("OK")
        """)
        res = script_helper.assert_python_ok(
            "-X", "method_dump=summary", "-c", code,
            PYTHON_JIT="on", PYTHON_TRACE="off", __isolated=False,
        )
        self.assertEqual(res.out.decode().strip(), "OK")
        err = res.err.decode()
        self.assertTrue(
            any("use_lst2 " in ln and "pea_tuples=1" in ln for ln in err.splitlines()),
            f"expected pea_tuples=1 on use_lst2:\n{err}",
        )


class TestIter60DCloseParkedAndRop(unittest.TestCase):

    def test_r17_04_attrwrite_close_parked_weakref_alive(self):
        log = []

        class Old:
            def __init__(self, wr):
                self.wr = wr

            def __del__(self):
                log.append(self.wr() is not None)

        class Box:
            def __init__(self):
                self.x = Old(weakref.ref(self))

        def f():
            Box().x = 1

        for _ in range(40):
            f()
        self.assertEqual(log, [True] * 40)

    def test_r17_06_buildtext_join_pre_publish_drain_and_no_escape(self):
        log = []

        class S(str):
            def __del__(self):
                fr = sys._getframe(1)
                log.append((
                    fr.f_code.co_name,
                    fr.f_locals.get("x", "-"),
                    fr.f_locals.get("step", "-"),
                ))

        class F:
            def __format__(self, spec):
                return S("v")

        def f_assign_and_log():
            x = 0
            x = f"a{F()}b"
            log.append("after-assign")
            return x

        def f_return_escape():
            x = 0
            x = f"a{F()}b"
            step = 1
            return step

        log.clear()
        self.assertEqual(f_assign_and_log(), "avb")
        self.assertEqual(log, [("f_assign_and_log", 0, "-"), "after-assign"])

        log.clear()
        self.assertEqual(f_return_escape(), 1)
        self.assertEqual(log, [("f_return_escape", 0, "-")])

    def test_r17_06_buildtext_join_hot_loop_trace_drain(self):
        log = []

        class S(str):
            def __del__(self):
                fr = sys._getframe(1)
                log.append(fr.f_locals.get("x", "-"))

        class FPlain:
            def __format__(self, spec):
                return "p"

        class FSub:
            def __format__(self, spec):
                return S("s")

        def run(items):
            x = 0
            for it in items:
                x = 0
                x = f"<{it}>"
            return x

        items = [FPlain()] * 3000 + [FSub()]
        self.assertEqual(run(items), "<s>")
        self.assertEqual(log, [0])

    def test_r17_10_call_init_no_spec_flip_reverse_arg_close_order(self):
        log = []

        class Old:
            def __del__(self):
                log.append("old")

        class A:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                log.append(self.tag)

        class Pt:
            def __init__(self, a, b):
                self.v = (a.tag, b.tag)

        def f():
            r = Old()
            r = Pt(A("P1"), A("P2"))
            return r.v

        seen = []
        for _ in range(100):
            log.clear()
            self.assertEqual(f(), ("P1", "P2"))
            t = tuple(log)
            if t not in seen:
                seen.append(t)
        self.assertEqual(seen, [("P2", "P1", "old")])


class TestIter60DTracePolyAttrAndEnumerate(unittest.TestCase):

    @unittest.skipUnless(AVAILABLE, "the JIT is not available")
    def test_r17_11_trace_polyattr_temp_receiver_compiles(self):
        code = textwrap.dedent("""\
            class A:
                def __init__(self, v): self.x = v
            class B:
                def __init__(self, v): self.y = 0; self.x = v
            xs = [A(1), B(2)] * 1500
            def f(xs):
                s = 0
                for i in range(len(xs)):
                    s += xs[i].x
                return s
            print("sum:", f(xs))
        """)
        env = os.environ.copy()
        env["PYTHON_JIT"] = "on"
        env["PYTHON_TRACE"] = "always"
        env["PYTHON_TRACE_DUMP"] = "summary"
        p = subprocess.run(
            [sys.executable, "-s", "-P", "-c", code],
            env=env, capture_output=True, text=True, check=True,
        )
        combined = p.stdout + "\n" + p.stderr
        self.assertIn("sum: 4500", combined)
        roots_lines = [ln for ln in combined.splitlines() if "roots_compiled=" in ln]
        self.assertTrue(roots_lines, f"missing summary in:\n{combined}")
        self.assertFalse(
            any("roots_compiled=0" in ln for ln in roots_lines),
            f"expected PolyAttr temp-receiver trace to compile:\n{combined}",
        )

    def test_r17_11_polyattr_temp_receiver_del_sees_old_dst(self):
        seen = []

        class A:
            def __init__(self, v):
                self.x = v

        class B:
            def __init__(self, v):
                self.y = 0
                self.x = v

        class BDel(B):
            def __del__(self):
                seen.append(sys._getframe(1).f_locals.get("r"))

        def make(flag):
            if flag == 0:
                return A(1)
            if flag == 1:
                return B(2)
            return BDel(3)

        def f(flags):
            r = "OLD"
            total = 0
            for fl in flags:
                r = "OLD"
                r = make(fl).x
                total += r
            return total

        flags = [0, 1] * 1500 + [2]
        self.assertEqual(f(flags), 4503)
        self.assertEqual(seen, ["OLD"])

    def test_enumerate_dual_list_identity_hardening(self):
        xs = list(range(3000))
        ys = [10000 + i for i in range(3000)]

        def run():
            it = enumerate(xs)
            total = 0
            for i, v in it:
                total += v + ys[i]
                if i == 2500:
                    break
            return total, it

        total, it = run()
        self.assertEqual(total, sum(range(2501)) + sum(10000 + i for i in range(2501)))
        refs = gc.get_referents(it)
        pairs = [r for r in refs if isinstance(r, tuple) and len(r) == 2]
        if pairs:
            self.assertEqual(pairs[0], (2500, 2500))


if __name__ == "__main__":
    unittest.main()

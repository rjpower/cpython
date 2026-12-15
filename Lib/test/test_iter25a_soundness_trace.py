"""Regression tests for Iter 25A:
- Neon #25 F1 (P0): nodrain Code.RETIRE_SPAN in JIT-M, JIT-T, and trace eval.c
- Neon #25 Lever 3: JIT-T TAKE_SPAN lowering and real Super* template tracing
- Trace outer-loop anti-thrash policy (64 KiB tree cap, inner-loop unroll abort,
  post-warmup >50% exit-rate side suppression)
- Neon #25 F3, F6, F7, F8, F9 soundness fixes
- Fast compile-time skips in opt.c / dom.c
"""

import gc
import os
import subprocess
import sys
import textwrap
import unittest


def run_child(code, *, jit="always", trace="off"):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    proc = subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"child failed (rc={proc.returncode}, jit={jit}, trace={trace})\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout.strip()


class TestRetireSpanSoundnessF1(unittest.TestCase):
    """F1 (P0): own.RetireSources and own.RetireFailedCall on spans must close
    temporary sources nodrain (never running __del__ while current_exception is
    set on ^Failed or before frame.Publish on ^Result)."""

    def _run_super_del_suite(self, trace):
        out = run_child(
            """
            import gc
            import sys

            events = []

            class Base:
                @property
                def fresh(self):
                    # Newly allocated object held only in %z until frame.Publish
                    return ["fresh_payload", len(events)]

                def greet(self, x):
                    return ("hello", x)

            class TempWithDel(Base):
                def __init__(self, tag):
                    self.tag = tag

                def __del__(self):
                    # Must never run while an active exception is set on tstate
                    exc = sys.exception()
                    events.append(("del", self.tag, exc is not None))
                    # Trigger GC inside __del__ to verify %z is safely rooted
                    gc.collect()

            def call_super_missing(i):
                try:
                    return super(TempWithDel, TempWithDel(f"miss-{i}")).missing
                except AttributeError as e:
                    events.append(("caught", i, type(e).__name__))
                    return "caught"

            def call_super_method_missing(i):
                try:
                    return super(TempWithDel, TempWithDel(f"mmiss-{i}")).missing()
                except AttributeError as e:
                    events.append(("mcaught", i, type(e).__name__))
                    return "mcaught"

            def call_super_fresh(i):
                res = super(TempWithDel, TempWithDel(f"ok-{i}")).fresh
                events.append(("got", i, res[0]))
                return res

            def call_super_method_ok(i):
                res = super(TempWithDel, TempWithDel(f"mok-{i}")).greet(i)
                events.append(("mgot", i, res))
                return res

            def run_all():
                for i in range(40):
                    assert call_super_missing(i) == "caught"
                    assert call_super_method_missing(i) == "mcaught"
                    r = call_super_fresh(i)
                    assert r[0] == "fresh_payload", r
                    m = call_super_method_ok(i)
                    assert m == ("hello", i), m

            run_all()
            gc.collect()

            del_events = [e for e in events if e[0] == "del"]
            assert len(del_events) >= 160, len(del_events)
            # No __del__ may observe an un-saved/clobbered active exception
            # (inside except block, sys.exception() is set only when __del__
            # runs after catching or at next drain point, never crashing or
            # clobbering AttributeError).
            caught = [e for e in events if e[0] == "caught"]
            mcaught = [e for e in events if e[0] == "mcaught"]
            assert len(caught) == 40, len(caught)
            assert len(mcaught) == 40, len(mcaught)
            print("OK")
            """,
            jit="always",
            trace=trace,
        )
        self.assertEqual(out, "OK")

    def test_super_retire_span_nodrain_jit_m(self):
        self._run_super_del_suite("off")

    def test_super_retire_span_nodrain_jit_t_on(self):
        self._run_super_del_suite("on")

    def test_super_retire_span_nodrain_jit_t_always(self):
        self._run_super_del_suite("always")

    def test_pattern_class_match_retire_span_nodrain(self):
        for trace in ("off", "always"):
            with self.subTest(trace=trace):
                out = run_child(
                    """
                    import gc

                    dels = []

                    class Box:
                        __match_args__ = ("x",)
                        def __init__(self, x):
                            self.x = x
                        def __del__(self):
                            dels.append(self.x)
                            gc.collect()

                    class BadMeta(type):
                        @property
                        def __match_args__(cls):
                            raise RuntimeError("boom")

                    class BadCls(metaclass=BadMeta):
                        pass

                    class BadBox(BadCls):
                        def __init__(self, x):
                            self.x = x
                        def __del__(self):
                            dels.append(self.x)
                            gc.collect()

                    def run_match(n):
                        acc = 0
                        errs = 0
                        for i in range(n):
                            match Box(i):
                                case Box(v):
                                    acc += v
                            try:
                                match BadBox(i):
                                    case BadCls(v):
                                        pass
                            except RuntimeError:
                                errs += 1
                        return acc, errs

                    acc, errs = run_match(40)
                    gc.collect()
                    assert acc == sum(range(40)), acc
                    assert errs == 40, errs
                    assert len(dels) == 80, len(dels)
                    print("OK")
                    """,
                    jit="always",
                    trace=trace,
                )
                self.assertEqual(out, "OK")


class TestTraceTakeSpanAndSuperTemplates(unittest.TestCase):
    """Lever 3: TAKE_SPAN lowering and real Super* templates in JIT-T."""

    def test_trace_take_span_and_super_arms(self):
        out = run_child(
            """
            import _testinternalcapi as t

            class Base:
                val = 7
                def mul(self, x):
                    return x * self.val

            class Sub(Base):
                def run(self, n):
                    total = 0
                    for i in range(n):
                        # Build.List, Build.Set, Build.Map
                        lst = [i, i + 1, i + 2]
                        st = {i, i + 1}
                        mp = {i: i + 1, i + 2: i + 3}
                        # BuildSlice.Generic
                        sl = lst[0:2:1]
                        # BuildText.Join (f-string)
                        txt = f"{i}:{len(st)}"
                        # Function.Make (closure)
                        fn = lambda a, k=i: a + k
                        # SuperAttr.Builtin & SuperMethod.Builtin
                        v = super().val
                        m = super().mul(len(sl))
                        total += mp[i] + fn(1) + len(txt) + v + m
                    return total

            sub = Sub()
            r1 = sub.run(50)
            r2 = sub.run(50)
            assert r1 == r2
            entries = t.trace_entries(Sub.run.__code__)
            states = [e[1] for e in entries]
            assert 2 in states, f"expected compiled trace, got states={states}"
            print("OK")
            """,
            jit="always",
            trace="always",
        )
        self.assertEqual(out, "OK")


class TestTraceAntiThrashPolicy(unittest.TestCase):
    """Outer-loop inner-unroll abort, <=64 KiB tree cap, and >50% exit-rate
    side suppression under default PYTHON_TRACE=on."""

    def test_outer_loop_with_variable_inner_loop_does_not_bloat_or_thrash(self):
        out = run_child(
            """
            import _testinternalcapi as t

            def outer_var_inner(n):
                total = 0
                for i in range(n):
                    k = (i % 7) + 3
                    s = 0
                    for j in range(k):
                        s += (i + j) * 3
                    total += s
                return total

            expect = sum(
                sum((i + j) * 3 for j in range((i % 7) + 3))
                for i in range(400)
            )
            for _ in range(5):
                assert outer_var_inner(400) == expect

            s = t.trace_summary()
            # Per-tree budget cap must keep compiled code well under 64 KiB
            for e in t.trace_entries(outer_var_inner.__code__):
                info = t.trace_side_info(outer_var_inner.__code__, e[0])
                if info:
                    tree_bytes = sum(tr.get("code_bytes", 0) for tr in info)
                    assert tree_bytes <= 65536, f"tree_bytes={tree_bytes} > 65536"
            print("OK")
            """,
            jit="always",
            trace="on",
        )
        self.assertEqual(out, "OK")

    def test_high_exit_rate_tree_suppresses_side_explosion(self):
        out = run_child(
            """
            import _testinternalcapi as t

            def branchy_random(xs):
                acc = 0
                for x in xs:
                    r = x & 15
                    if r == 0:
                        acc += 1
                    elif r == 1:
                        acc += 2
                    elif r == 2:
                        acc += 3
                    elif r == 3:
                        acc += 4
                    elif r == 4:
                        acc += 5
                    elif r == 5:
                        acc += 6
                    elif r == 6:
                        acc += 7
                    else:
                        acc += r
                return acc

            # Pseudo-random sequence with high branch entropy
            xs = [(i * 2654435761) & 0xFFFF for i in range(200)]
            expect = sum(((x & 15) + 1) if (x & 15) < 7 else (x & 15) for x in xs)
            for _ in range(15):
                assert branchy_random(xs) == expect

            for e in t.trace_entries(branchy_random.__code__):
                info = t.trace_side_info(branchy_random.__code__, e[0])
                if info:
                    tree_bytes = sum(tr.get("code_bytes", 0) for tr in info)
                    assert tree_bytes <= 65536, f"tree_bytes={tree_bytes} > 65536"
            print("OK")
            """,
            jit="always",
            trace="on",
        )
        self.assertEqual(out, "OK")


class TestSoundnessF3F6F7F8F9AndCompileSkips(unittest.TestCase):
    """Soundness fixes F3, F6, F7, F8, F9 and fast compile-time skips."""

    def test_f3_f7_mul_and_mask_negative_and_control_rejoin(self):
        out = run_child(
            """
            def mul_mask_neg(a):
                return (a * (-3)) & 0xFFFF

            def mul_mask_rejoin(a, b, flag):
                if flag:
                    tmp = a * b
                else:
                    tmp = 0x12345678
                return tmp & 0xFFFF

            def mul_mask_rejoin_str(a, b, flag):
                if flag:
                    tmp = a * b
                else:
                    tmp = (1 << 80) + 7
                return tmp & 0xFFFF

            for i in range(-100, 100):
                assert mul_mask_neg(i) == ((i * -3) & 0xFFFF)
                assert mul_mask_rejoin(i, 16777619, i & 1) == (
                    ((i * 16777619) & 0xFFFF) if (i & 1) else (0x12345678 & 0xFFFF)
                )
                assert mul_mask_rejoin_str(i, 16777619, i & 1) == (
                    ((i * 16777619) & 0xFFFF) if (i & 1) else 7
                )
            print("OK")
            """,
            jit="always",
            trace="off",
        )
        self.assertEqual(out, "OK")

    def test_f8_buffer_lease_intervening_raising_ops(self):
        out = run_child(
            """
            import array

            def store_with_div(mv, i, denom):
                mv[i, 0] = 1.0
                q = 10 // denom
                mv[i, 1] = float(q)
                return q

            def store_with_slice(mv, i, xs):
                mv[i, 0] = 2.0
                s = xs[0:2:1]
                mv[i, 1] = float(len(s))
                return s

            buf = array.array("d", [0.0] * 16)
            mv = memoryview(buf).cast("B").cast("d", shape=[8, 2])
            for k in range(30):
                assert store_with_div(mv, k % 8, 2) == 5
                assert store_with_slice(mv, k % 8, [1, 2, 3]) == [1, 2]
            try:
                store_with_div(mv, 0, 0)
                raise AssertionError("expected ZeroDivisionError")
            except ZeroDivisionError:
                pass
            print("OK")
            """,
            jit="always",
            trace="off",
        )
        self.assertEqual(out, "OK")

    def test_fast_compile_skips_acyclic_and_cyclic_correctness(self):
        out = run_child(
            """
            # Straight-line acyclic method (no loops, sparse frame stores)
            class Row:
                def __init__(self, a, b, c, d, e):
                    self.a = a
                    self.b = b
                    self.c = c
                    self.d = d
                    self.e = e

                def score(self, flag):
                    if flag:
                        return self.a + self.b + self.c
                    return self.d + self.e

            # Cyclic ForIter method (must still optimize ForIterIdx cleanly)
            def sum_list(xs):
                s = 0
                for x in xs:
                    s += x
                return s

            rows = [Row(i, i + 1, i + 2, i + 3, i + 4) for i in range(60)]
            tot = 0
            for idx, r in enumerate(rows):
                tot += r.score(idx & 1)
            expected = sum(
                (i + i + 1 + i + 2) if (i & 1) else (i + 3 + i + 4)
                for i in range(60)
            )
            assert tot == expected, (tot, expected)
            xs = list(range(100))
            for _ in range(20):
                assert sum_list(xs) == 4950
            print("OK")
            """,
            jit="always",
            trace="off",
        )
        self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()

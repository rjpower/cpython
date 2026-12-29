"""Iter 65B regression & contract tests for Round-22 Method-JIT fixes:

1. Nested Mode-1 Call.Init non-None return (Neon R22-01):
   - inl_emit_nested_owned_return() materializes both frames at ret_cw on a
     non-None __init__ return instead of closing inner vslots and fn_owned with
     batched NODRAIN before call.InitResultError.

2. PEA close-only stub element order & post-object drain (Neon R22-02):
   - mj_pea_emit_close_only_stub() closes all live elements + extra_tpl
     non-draining in exact tp_dealloc order (inst_retire_order for slotted and
     shaped instances; reverse index order for tuples/lists), then emits a
     single frame.DrainFinalizers after the virtual object finishes closing.

3. Compact unpack run mid-run monitoring / f_trace diversion (Neon R22-03):
   - mj_unpack_compact_run_impl() checks instrumentation / _PyObserver_FenceRequired
     / jit_entries after any unpack word that could execute Python and diverts
     cleanly at the next word boundary via MJ_TERM_EXIT_REDIRECT.

4. Mode-0 keyword call close order (Opus R22-06):
   - inl_commit_call_result() / inl_collect_mode0_retire_slots() retires Mode-0
     keyword call argument temporaries in reverse callee parameter slot order
     rather than reverse call-site operand order.
"""

import os
import re
import subprocess
import sys
import textwrap
import unittest

from test.test_jit._support import AVAILABLE, run


ALL_MODES = (
    ("jit=on", {"PYTHON_TRACE": "off"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "on"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
    ("jit=always", {"PYTHON_TRACE": "always"}),
    ("jit=always", {"PYTHON_TRACE": "deopt"}),
    ("jit=off", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=on", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
    ("jit=always", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
)


def _check_all_modes(testcase, source, expected=None, modes=ALL_MODES):
    base = run(source, "jit=off", env={"PYTHON_TRACE": "off"}).strip()
    if expected is not None:
        testcase.assertEqual(base, expected)
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env).strip()
            testcase.assertEqual(got, base)
    return base


def _run_ir_dump(source, jit_mode="on"):
    env = dict(os.environ)
    env["PYTHON_JIT"] = jit_mode
    env["PYTHON_TRACE"] = "off"
    env["PYTHON_METHOD_DUMP"] = "ir"
    proc = subprocess.run(
        [sys.executable, "-s", "-P", "-c", source],
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
        check=True,
    )
    return proc.stdout, proc.stderr


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR22NestedMode1InitBadReturn(unittest.TestCase):
    """Fix 1 (Neon R22-01): nested Mode-1 Call.Init non-None return drains
    inner locals in exact reverse order before raising TypeError."""

    def test_nested_mode1_init_bad_const_local_and_temp_returns(self):
        src = textwrap.dedent("""\
            import sys
            import weakref

            log = []
            frames = set()

            class A:
                pass

            class B:
                def __init__(self, ref):
                    self.ref = ref
                def __del__(self):
                    log.append(self.ref() is not None)
                    frames.add((
                        sys._getframe(1).f_code.co_name,
                        sys._getframe(2).f_code.co_name,
                    ))

            class BadConst:
                def __init__(self, flag, la, lb):
                    a = la.pop()
                    b = lb.pop()
                    if flag:
                        return 123

            class BadLocal:
                def __init__(self, flag, la, lb):
                    a = la.pop()
                    b = lb.pop()
                    bad = "bad"
                    if flag:
                        return bad

            class BadTemp:
                def __init__(self, flag, la, lb):
                    a = la.pop()
                    b = lb.pop()
                    if flag:
                        return [flag, 2]

            def outer_const(flag, la, lb):
                BadConst(flag, la, lb)
                return 1

            def outer_local(flag, la, lb):
                BadLocal(flag, la, lb)
                return 1

            def outer_temp(flag, la, lb):
                BadTemp(flag, la, lb)
                return 1

            def step(kind, flag, la, lb):
                if kind == 0:
                    return outer_const(flag, la, lb)
                elif kind == 1:
                    return outer_local(flag, la, lb)
                else:
                    return outer_temp(flag, la, lb)

            for kind in (0, 1, 2):
                for _ in range(3000):
                    step(kind, 0, [1], [2])

            log.clear()
            frames.clear()
            errs = 0
            for kind in (0, 1, 2):
                for _ in range(40):
                    a = A()
                    ra = weakref.ref(a)
                    b = B(ra)
                    la, lb = [a], [b]
                    del a, b
                    try:
                        step(kind, 1, la, lb)
                    except TypeError:
                        errs += 1

            print(errs, len(log), sum(log), sum(not x for x in log), sorted(frames))
        """)
        _check_all_modes(
            self,
            src,
            expected=(
                "120 120 120 0 "
                "[('outer_const', 'step'), "
                "('outer_local', 'step'), "
                "('outer_temp', 'step')]"
            ),
        )


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR22PeaCloseOnlyStubOrderAndDrain(unittest.TestCase):
    """Fix 2 (Neon R22-02): PEA close-only stubs match tp_dealloc element
    order and drain once after closing all elements of the virtual object."""

    INST_SRC = textwrap.dedent("""\
        import weakref

        log = []

        class A:
            pass

        class B:
            def __init__(self, r, tag):
                self.r = r
                self.tag = tag
            def __del__(self):
                log.append((self.tag, self.r() is not None))

        class Z:
            def __del__(self):
                log.append(("z", True))

        class Pt:
            __slots__ = ("x", "y")
            def __init__(self, x, y):
                self.x = x
                self.y = y

        def take(box, i):
            v = box[i]
            box[i] = None
            return v

        def f_pea_inst(box):
            if False:
                p = None
            z = box[2]
            box[2] = None
            p = Pt(take(box, 0), take(box, 1))
            return 1 if (p.x is not None and p.y is not None) else 0

        for _ in range(20000):
            f_pea_inst([1, 2, 0])

        log.clear()
        s = 0
        for _ in range(50):
            a = A()
            ra = weakref.ref(a)
            b = B(ra, "b")
            z = Z()
            box = [a, b, z]
            del a, b, z
            s += f_pea_inst(box)

        b_entries = [ok for tag, ok in log if tag == "b"]
        print(s, len(log), len(b_entries), sum(b_entries), sum(not x for x in b_entries))
    """)

    def test_pea_slotted_instance_no_mid_object_drain(self):
        _check_all_modes(self, self.INST_SRC, expected="50 100 50 0 50")

    def test_pea_slotted_and_tuple_finalizer_order(self):
        src = textwrap.dedent("""\
            import weakref

            log = []

            class A:
                pass

            class D:
                def __init__(self, name, ref=None):
                    self.name = name
                    self.ref = ref
                def __del__(self):
                    if self.ref is None:
                        log.append(self.name)
                    else:
                        log.append((self.name, self.ref() is not None))

            class Z:
                def __del__(self):
                    log.append("z")

            class Pt:
                __slots__ = ("x", "y")
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            class Base:
                __slots__ = ("a",)

            class Sub(Base):
                __slots__ = ("b",)
                def __init__(self, a, b):
                    self.a = a
                    self.b = b

            class Shaped:
                def __init__(self, x, y):
                    self.x = x
                    self.y = y

            def take(box, i):
                v = box[i]
                box[i] = None
                return v

            def f_slot(box):
                if False:
                    p = None
                z = box[2]; box[2] = None
                p = Pt(take(box, 0), take(box, 1))
                return 1 if (p.x is not None and p.y is not None) else 0

            def f_sub(box):
                if False:
                    p = None
                z = box[2]; box[2] = None
                p = Sub(take(box, 0), take(box, 1))
                return 1 if (p.a is not None and p.b is not None) else 0

            def f_shaped(box):
                if False:
                    p = None
                z = box[2]; box[2] = None
                p = Shaped(take(box, 0), take(box, 1))
                return 1 if (p.x is not None and p.y is not None) else 0

            def f_tuple(box):
                if False:
                    t = None
                z = box[2]; box[2] = None
                t = (take(box, 0), take(box, 1))
                return 1 if (t[0] is not None and t[1] is not None) else 0

            for fn in (f_slot, f_sub, f_shaped, f_tuple):
                for _ in range(3000):
                    fn([1, 2, 0])

            results = {}
            for name, fn in (
                ("slot", f_slot),
                ("sub", f_sub),
                ("shaped", f_shaped),
                ("tuple", f_tuple),
            ):
                log.clear()
                for _ in range(3):
                    fn([D("first"), D("second"), Z()])
                results[name] = list(log)

            # Virtual tuple: b closes before a, both NODRAIN, then drain once,
            # so b.__del__ observes a already dead (False).
            log.clear()
            for _ in range(10):
                a = A()
                ra = weakref.ref(a)
                b = D("tb", ra)
                box = [a, b, Z()]
                del a, b
                f_tuple(box)
            results["tuple_dead"] = [x for x in log if isinstance(x, tuple)]

            for k in ("slot", "sub", "shaped", "tuple"):
                print(k, results[k][:6])
            print("tuple_dead", len(results["tuple_dead"]),
                  sum(ok for _, ok in results["tuple_dead"]))
        """)
        _check_all_modes(
            self,
            src,
            expected="\n".join([
                "slot ['z', 'first', 'second', 'z', 'first', 'second']",
                "sub ['z', 'second', 'first', 'z', 'second', 'first']",
                "shaped ['z', 'first', 'second', 'z', 'first', 'second']",
                "tuple ['z', 'second', 'first', 'z', 'second', 'first']",
                "tuple_dead 10 0",
            ]),
        )

    def test_pea_close_only_stub_ir_nodrain_and_single_drain(self):
        stdout, stderr = _run_ir_dump(self.INST_SRC, jit_mode="on")
        self.assertEqual(stdout.strip(), "50 100 50 0 50")
        m = re.search(
            r"\[method-jit\] f_pea_inst [^\n]*(?:\n(?!\[method-jit\]).*)*",
            stderr,
        )
        self.assertIsNotNone(m, "f_pea_inst was not compiled by Method-JIT")
        ir_text = m.group(0)
        self.assertIn("pea_tuples=1", ir_text.splitlines()[0])

        # Verify every PEA close-only stub feeding a cold RetireFixed block
        # closes virtual fields NODRAIN and emits DrainFinalizers after them.
        blocks = {}
        cur_bid = None
        cur_hdr = None
        cur_lines = []
        for line in ir_text.splitlines():
            bm = re.match(r"^  (B\d+) (.*)$", line)
            if bm:
                if cur_bid is not None:
                    blocks[cur_bid] = (cur_hdr, cur_lines)
                cur_bid = bm.group(1)
                cur_hdr = bm.group(2)
                cur_lines = []
            elif cur_bid is not None:
                cur_lines.append(line)
        if cur_bid is not None:
            blocks[cur_bid] = (cur_hdr, cur_lines)

        retire_drain_tgts = {
            bid
            for bid, (hdr, lines) in blocks.items()
            if "[cold]" in hdr
            and "frame.DrainFinalizers" in "\n".join(lines)
            and "own.RetireFixed" in "\n".join(lines)
        }
        self.assertTrue(retire_drain_tgts, "expected cold DrainFinalizers+RetireFixed block")

        stubs = 0
        for bid, (hdr, lines) in blocks.items():
            jm = re.search(r"-> jump\((B\d+)\)", hdr)
            if "[cold]" in hdr and jm and jm.group(1) in retire_drain_tgts:
                stubs += 1
                drain_indices = [
                    i for i, ln in enumerate(lines) if "frame.DrainFinalizers" in ln
                ]
                close_indices = [
                    i for i, ln in enumerate(lines) if "own.Close" in ln
                ]
                self.assertGreaterEqual(len(drain_indices), 2, "\n".join(lines))
                self.assertTrue(close_indices, "\n".join(lines))
                self.assertGreater(
                    drain_indices[-1],
                    close_indices[-1],
                    f"stub {bid} must drain once after closing virtual fields:\n"
                    + "\n".join(lines),
                )
        self.assertGreaterEqual(stubs, 1, "expected at least one PEA close-only stub")


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR22UnpackCompactRunMonitoring(unittest.TestCase):
    """Fix 3 (Neon R22-03): coalesced compact Unpack runs check monitoring /
    f_trace / diversion between words and deliver every subsequent event."""

    def test_unpack_compact_run_monitoring_line_and_instruction(self):
        src = textwrap.dedent("""\
            import sys

            E = sys.monitoring.events
            tid = 2
            lines_seen = []

            def on_line(code, lineno):
                if code.co_name == "many_unpacks":
                    lines_seen.append(lineno)

            class MonIter:
                def __init__(self, vals):
                    self.vals = vals
                def __iter__(self):
                    sys.monitoring.set_events(tid, E.LINE)
                    return iter(self.vals)

            def many_unpacks(t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13):
                a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 = t0
                b0, b1, b2, b3, b4, b5, b6, b7, b8, b9 = t1
                c0, c1, c2, c3, c4, c5, c6, c7, c8, c9 = t2
                d0, d1, d2, d3, d4, d5, d6, d7, d8, d9 = t3
                e0, e1, e2, e3, e4, e5, e6, e7, e8, e9 = t4
                f0, f1, f2, f3, f4, f5, f6, f7, f8, f9 = t5
                g0, g1, g2, g3, g4, g5, g6, g7, g8, g9 = t6
                h0, h1, h2, h3, h4, h5, h6, h7, h8, h9 = t7
                i0, i1, i2, i3, i4, i5, i6, i7, i8, i9 = t8
                j0, j1, j2, j3, j4, j5, j6, j7, j8, j9 = t9
                k0, k1, k2, k3, k4, k5, k6, k7, k8, k9 = t10
                l0, l1, l2, l3, l4, l5, l6, l7, l8, l9 = t11
                m0, m1, m2, m3, m4, m5, m6, m7, m8, m9 = t12
                n0, n1, n2, n3, n4, n5, n6, n7, n8, n9 = t13
                return a0 + b0 + n0

            sys.monitoring.use_tool_id(tid, "r22_unpack_run_test")
            sys.monitoring.register_callback(tid, E.LINE, on_line)
            try:
                t = tuple(range(10))
                out = []
                for pos in (0, 5, 13):
                    sys.monitoring.set_events(tid, 0)
                    for _ in range(3000):
                        many_unpacks(t, t, t, t, t, t, t, t, t, t, t, t, t, t)
                    lines_seen.clear()
                    args = [t] * 14
                    args[pos] = MonIter(t)
                    res = many_unpacks(*args)
                    base_line = many_unpacks.__code__.co_firstlineno
                    rel = [ln - base_line for ln in lines_seen]
                    out.append((pos, res, len(rel), rel))
            finally:
                sys.monitoring.set_events(tid, 0)
                sys.monitoring.free_tool_id(tid)

            for row in out:
                print(row)
        """)
        _check_all_modes(
            self,
            src,
            expected="\n".join([
                "(0, 0, 14, [2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15])",
                "(5, 0, 9, [7, 8, 9, 10, 11, 12, 13, 14, 15])",
                "(13, 0, 1, [15])",
            ]),
        )

    def test_unpack_compact_run_f_trace_and_displaced_del(self):
        src = textwrap.dedent("""\
            import sys

            events = []

            def tracer(frame, event, arg):
                if frame.f_code.co_name == "many_unpacks":
                    events.append((event, frame.f_lineno - frame.f_code.co_firstlineno))
                return tracer

            class TraceIter:
                def __init__(self, vals):
                    self.vals = vals
                def __iter__(self):
                    sys._getframe(1).f_trace = tracer
                    sys.settrace(tracer)
                    return iter(self.vals)

            class ArmOnDel:
                def __del__(self):
                    sys._getframe(1).f_trace = tracer
                    sys.settrace(tracer)

            def many_unpacks(t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, init_a0):
                a0 = init_a0
                a0, a1, a2, a3, a4, a5, a6, a7, a8, a9 = t0
                b0, b1, b2, b3, b4, b5, b6, b7, b8, b9 = t1
                c0, c1, c2, c3, c4, c5, c6, c7, c8, c9 = t2
                d0, d1, d2, d3, d4, d5, d6, d7, d8, d9 = t3
                e0, e1, e2, e3, e4, e5, e6, e7, e8, e9 = t4
                f0, f1, f2, f3, f4, f5, f6, f7, f8, f9 = t5
                g0, g1, g2, g3, g4, g5, g6, g7, g8, g9 = t6
                h0, h1, h2, h3, h4, h5, h6, h7, h8, h9 = t7
                i0, i1, i2, i3, i4, i5, i6, i7, i8, i9 = t8
                j0, j1, j2, j3, j4, j5, j6, j7, j8, j9 = t9
                k0, k1, k2, k3, k4, k5, k6, k7, k8, k9 = t10
                l0, l1, l2, l3, l4, l5, l6, l7, l8, l9 = t11
                m0, m1, m2, m3, m4, m5, m6, m7, m8, m9 = t12
                n0, n1, n2, n3, n4, n5, n6, n7, n8, n9 = t13
                return a0 + b0 + n0

            t = tuple(range(10))
            for _ in range(3000):
                many_unpacks(t, t, t, t, t, t, t, t, t, t, t, t, t, t, 0)

            events.clear()
            try:
                many_unpacks(TraceIter(t), t, t, t, t, t, t, t, t, t, t, t, t, t, 0)
            finally:
                sys.settrace(None)
            iter_ev = list(events)

            for _ in range(3000):
                many_unpacks(t, t, t, t, t, t, t, t, t, t, t, t, t, t, 0)

            events.clear()
            try:
                many_unpacks(t, t, t, t, t, t, t, t, t, t, t, t, t, t, ArmOnDel())
            finally:
                sys.settrace(None)
            del_ev = list(events)

            print("iter:", len(iter_ev), iter_ev[:4], iter_ev[-2:])
            print("del:", len(del_ev), del_ev[:4], del_ev[-2:])
        """)
        _check_all_modes(self, src)


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR22Mode0KeywordCallCloseOrder(unittest.TestCase):
    """Fix 4 (Opus R22-06): Mode-0 keyword calls retire argument temporaries in
    reverse callee parameter order across functions, methods, staticmethods,
    kwonly, defaults, and nested Mode-0-in-Mode-1 calls."""

    def test_mode0_kw_call_close_order_all_shapes(self):
        src = textwrap.dedent("""\
            log = []

            class D:
                __slots__ = ("t",)
                def __init__(self, t):
                    self.t = t
                def __del__(self):
                    log.append(self.t)

            class K:
                __slots__ = ("t",)
                def __init__(self, t="k"):
                    self.t = t
                def __del__(self):
                    log.append(self.t)
                def m(self, a, b):
                    return 1
                def m_def(self, a, b=0, *, c=0, d=0):
                    return 1
                @staticmethod
                def s(a, b):
                    return 1

            def f2(a, b):
                return 1

            def f_kwonly(a, b=0, *, c=0, d=0):
                return 1

            def outer_mode1_caller(k, flag):
                # Force outer to be Mode-1 via attribute/list side effect while
                # inner keyword calls inline as Mode-0.
                x = [flag]
                r = f2(b=D("nb"), a=D("na"))
                r += f_kwonly(D("n_a"), d=D("n_d"), c=D("n_c"))
                return r + x[0]

            k = K("perm")
            bm = k.m

            def step():
                f2(b=D("b"), a=D("a"))
                log.append("|")
                k.m(b=D("mb"), a=D("ma"))
                log.append("|")
                K("tmp_k").m(b=D("tmb"), a=D("tma"))
                log.append("|")
                bm(b=D("bmb"), a=D("bma"))
                log.append("|")
                K.s(b=D("sb"), a=D("sa"))
                log.append("|")
                f_kwonly(D("ka"), d=D("kd"), c=D("kc"))
                log.append("|")
                k.m_def(D("mda"), d=D("mdd"), c=D("mdc"))
                log.append("|")
                outer_mode1_caller(k, 0)
                log.append("||")

            for _ in range(4000):
                log.clear()
                step()

            print(log)
        """)
        _check_all_modes(
            self,
            src,
            expected=(
                "['b', 'a', '|', "
                "'mb', 'ma', '|', "
                "'tmb', 'tma', 'tmp_k', '|', "
                "'bmb', 'bma', '|', "
                "'sb', 'sa', '|', "
                "'kd', 'kc', 'ka', '|', "
                "'mdd', 'mdc', 'mda', '|', "
                "'nb', 'na', 'n_d', 'n_c', 'n_a', '||']"
            ),
        )


if __name__ == "__main__":
    unittest.main()

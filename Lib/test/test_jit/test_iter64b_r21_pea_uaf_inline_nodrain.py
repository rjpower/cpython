"""Iter 64B regression & contract tests for Round-21 PEA UAF and Method-JIT
NODRAIN / close-order fixes:

1. CRITICAL Release-Only (-DNDEBUG) PEA UAF (Neon R21-01) & OOM Mat-Chain (Neon R21-06):
   - wc_expand_retire_fixed() and t2_emit_inline_retire() unconditionally clear
     moved return slots before any close/drain guard instead of relying on
     debug-only be_debug_clear_retiring_slot().
   - mj_pea_retire_tgt_drain_info() / mj_pea_emit_close_only_stub() skip any
     slot cleared before own.RetireFixed so no close-only stub ever loads or
     closes moved_ret_slot.
   - mj_pea_inst_make_mat_oom_tgt() clears MJ_MAT_F_DRAIN and clones MJMatChain
     with has_pub=0, npost_closes=0 via shared mj_pea_make_oom_mat_desc().

2. Nested Mode-1-in-Mode-1 Return Per-Close Drains (Opus R21-03 / Neon R21-02):
   - inl_emit_owned_return() / inl_emit_nested_owned_return() route nested
     Mode-1-in-Mode-1 returns through _PyMethodInline_CloseChainWithDrains()
     (or per-close drain-and-materialize guards for MJ_INL_INIT / wide frames)
     instead of batched NODRAIN closes.

3. Call.Init Per-Close Drains & PEA Preservation (Opus R21-04 / Neon R21-05):
   - Nested Mode-1 Call.Init drains between retiring __init__ locals while
     preserving PEA instance virtualization (pea_tuples=1), and Mode-0
     inl_commit_call_result() no longer excludes MJ_INL_INIT.

4. RetireFixed Drain Before f_funcobj Close (Neon R21-03) & retire_inline.c &
   t2_emit_inline_retire:
   - wc_expand_retire_fixed() emits a drain guard after discard and after
     lowest_live (before mj_emit_retire_funcobj_and_pop), retire_inline.c
     counts owned f_funcobj in its nmay_fin budget, and t2_emit_inline_retire()
     retires locals in reverse order with per-close drain guards.

5. Leaf-Call Consumed Temporary Close Order (Opus R21-05 / Opus R21-06):
   - mj_build_leaf_call_ok() collects consumed caller temporaries in reverse
     operand order (n-1..0) followed by fn_slot for both Call.Exact and
     Call.BoundExact.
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
    if jit_mode == "on":
        env["PYTHON_JIT_WARMUP"] = "512"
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
class TestR21PeaMovedRetNoUaf(unittest.TestCase):
    """Fix 1 (Neon R21-01): moved_ret_slot cleared unconditionally and skipped
    in PEA close-only stubs."""

    PEA_SRC = textwrap.dedent("""\
        class D:
            def __del__(self):
                pass

        def f_pea(x, y, box):
            if False:
                v = None     # reserves slot 3 (loc_idx = 3) without binding it
            r = box[0]       # slot 4: moved_ret_slot = 4 (fresh list, rc 1)
            box[0] = None
            z = box[1]       # slot 5: D() triggers drain guard (rem_hwm = 5)
            box[1] = None
            v = (x, y)       # slot 3: PEA-virtualized tuple (no heap mutation after alloc)
            t = v[0] + v[1]  # slot 6: int51
            return r

        for i in range(3000):
            f_pea(i, i + 1, [[i], 0])

        out = []
        for i in range(100):
            res = f_pea(i, i + 1, [[i, i + 1], D()])
            out.append(res[0] + res[1])

        print("ok:", len(out), out[-1])
    """)

    def test_pea_moved_ret_all_modes(self):
        _check_all_modes(self, self.PEA_SRC, expected="ok: 100 199")

    def test_pea_moved_ret_ir_never_closes_moved_slot_in_stub(self):
        stdout, stderr = _run_ir_dump(self.PEA_SRC, jit_mode="on")
        self.assertEqual(stdout.strip(), "ok: 100 199")

        m = re.search(
            r"\[method-jit\] f_pea [^\n]*(?:\n(?!\[method-jit\]).*)*",
            stderr,
        )
        self.assertIsNotNone(m, "f_pea was not compiled by Method-JIT")
        ir_text = m.group(0)
        self.assertIn("pea_tuples=1", ir_text.splitlines()[0])

        # Split into individual IR blocks.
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

        # Find all cold RetireFixed targets that drain finalizers and clear slot 4.
        retire_drain_tgts = set()
        for bid, (hdr, lines) in blocks.items():
            if "[cold]" not in hdr:
                continue
            body = "\n".join(lines)
            if "frame.DrainFinalizers" in body and "own.RetireFixed" in body:
                retire_drain_tgts.add(bid)
        self.assertTrue(retire_drain_tgts, "expected cold DrainFinalizers+RetireFixed blocks")

        # Every PEA close-only stub jumping to any cold retire-drain target must
        # NEVER load or close frame slot 4 (moved_ret_slot).
        stub_count = 0
        for bid, (hdr, lines) in blocks.items():
            jm = re.search(r"-> jump\((B\d+)\)", hdr)
            if "[cold]" in hdr and jm and jm.group(1) in retire_drain_tgts:
                stub_count += 1
                body = "\n".join(lines)
                self.assertNotIn(
                    "frame.LoadSlot[4]",
                    body,
                    f"close-only stub {bid} -> {jm.group(1)} must NOT load/close moved_ret_slot 4:\n{body}",
                )
        self.assertGreaterEqual(stub_count, 1, "expected at least one PEA close-only stub")

        # Hot Return.Empty block must unconditionally clear slot 4 before closing discard.
        ret_blocks = [
            (bid, lines)
            for bid, (hdr, lines) in blocks.items()
            if "[hot]" in hdr and "Return.Empty" in hdr
        ]
        self.assertTrue(ret_blocks, "expected hot Return.Empty block")
        for bid, lines in ret_blocks:
            body = "\n".join(lines)
            pos_clr4 = body.find("frame.WriteSlot[4]")
            pos_close = body.find("own.Close")
            self.assertGreater(pos_clr4, -1, f"{bid} missing unconditional clear of slot 4")
            if pos_close != -1:
                self.assertLess(
                    pos_clr4,
                    pos_close,
                    f"{bid} must clear moved_ret_slot 4 BEFORE first own.Close",
                )


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR21NestedMode1AndInitDrains(unittest.TestCase):
    """Fixes 2 & 3 (Opus R21-03 / Neon R21-02, Opus R21-04 / Neon R21-05):
    nested Mode-1-in-Mode-1 returns and Call.Init per-close draining."""

    def test_nested_mode1_return_drain_order(self):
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
                    frames.add(sys._getframe(1).f_code.co_name)

            def inner(la, lb):
                a = la.pop()
                b = lb.pop()
                return 1

            def outer(la, lb):
                x = inner(la, lb)
                return x + 1

            def step(la, lb):
                return outer(la, lb)

            for _ in range(3000):
                step([1], [2])

            log.clear()
            frames.clear()
            s = 0
            for _ in range(100):
                a = A()
                ref = weakref.ref(a)
                b = B(ref)
                la, lb = [a], [b]
                del a, b
                s += step(la, lb)

            print(s, sum(log), sum(not x for x in log), sorted(frames))
        """)
        _check_all_modes(self, src, expected="200 100 0 ['outer']")

    def test_nested_mode1_mutating_and_local_return(self):
        src = textwrap.dedent("""\
            import weakref

            seen = set()
            cur = [None]

            class O:
                pass

            class D:
                def __del__(self):
                    w = cur[0]
                    seen.add(w is not None and w() is not None)

            class Box:
                pass

            box = Box()

            def inner(a, b):
                box.v = 1
                r = [1, 2]
                return r if b is not None else [len(str(a))]

            def outer(xs, ys):
                box.w = 2
                res = inner(xs.pop(), ys.pop())
                return res[0] + res[1]

            def driver(n):
                acc = 0
                for _ in range(n):
                    o = O()
                    cur[0] = weakref.ref(o)
                    xs = [o]
                    del o
                    acc += outer(xs, [D()])
                return acc

            tot = 0
            for _ in range(5):
                tot += driver(400)
            print(tot, sorted(seen))
        """)
        _check_all_modes(self, src, expected="6000 [True]")

    def test_nested_mode1_init_drain_and_pea(self):
        src = textwrap.dedent("""\
            import weakref

            log = []

            class A:
                pass

            class B:
                def __init__(self, ref):
                    self.ref = ref
                def __del__(self):
                    log.append(self.ref() is not None)

            class Obj:
                __slots__ = ("v",)
                def __init__(self, a, b):
                    self.v = 1

            def outer_init(la, lb):
                x = Obj(la.pop(), lb.pop())
                return x.v

            def step(la, lb):
                return outer_init(la, lb)

            for _ in range(3000):
                step([1], [2])

            log.clear()
            s = 0
            for _ in range(100):
                a = A()
                ra = weakref.ref(a)
                b = B(ra)
                la, lb = [a], [b]
                del a, b
                s += step(la, lb)

            print(s, sum(log), sum(not x for x in log))
        """)
        _check_all_modes(self, src, expected="100 100 0")
        stdout, stderr = _run_ir_dump(src, jit_mode="on")
        self.assertEqual(stdout.strip(), "100 100 0")
        self.assertRegex(stderr, r"\[method-jit\] step .*pea_tuples=1")

    def test_call_init_root_nested_and_non_none_error(self):
        src = textwrap.dedent("""\
            import weakref

            seen = {}
            cur = [None]
            tag = [None]

            class O:
                pass

            class D:
                def __del__(self):
                    w = cur[0]
                    seen.setdefault(tag[0], set()).add(w is not None and w() is not None)

            class Box:
                pass

            box = Box()

            class C:
                def __init__(self, a, b):
                    self.k = 1

            class C2:
                def __init__(self, a, b):
                    self.k = b is not None

            class BadInit:
                def __init__(self, a, b, bad):
                    self.k = 1
                    if bad:
                        return 42

            def root_init(xs, ys):
                return C(xs.pop(), ys.pop())

            def outer_init(xs, ys):
                box.w = 2
                c = C2(xs.pop(), ys.pop())
                return c.k

            def outer_init_drop(xs, ys):
                box.w = 2
                C(xs.pop(), ys.pop())
                return 1

            def outer_bad(xs, ys, bad):
                box.w = 3
                return BadInit(xs.pop(), ys.pop(), bad)

            def driver(n):
                for _ in range(n):
                    for name, fn in (("root", root_init), ("nested", outer_init), ("nested_drop", outer_init_drop)):
                        tag[0] = name
                        o = O(); cur[0] = weakref.ref(o); xs = [o]; del o
                        fn(xs, [D()])

            for _ in range(5):
                driver(400)

            tag[0] = "bad_init"
            for _ in range(300):
                outer_bad([1], [2], False)
            err = None
            try:
                o = O(); cur[0] = weakref.ref(o); xs = [o]; del o
                outer_bad(xs, [D()], True)
            except TypeError as e:
                err = type(e).__name__

            print(sorted((k, sorted(v)) for k, v in seen.items()), err)
        """)
        _check_all_modes(
            self,
            src,
            expected="[('bad_init', [True]), ('nested', [True]), ('nested_drop', [True]), ('root', [True])] TypeError",
        )


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR21RetireFixedFuncobjAndT2(unittest.TestCase):
    """Fix 4 (Neon R21-03 + retire_inline.c + t2_emit_inline_retire):
    drain before f_funcobj close and reverse-order draining in tuple2 fast return."""

    def test_retire_fixed_lowest_live_before_funcobj(self):
        src = textwrap.dedent("""\
            import weakref

            log = []
            fref_box = [None]

            class D:
                def __del__(self):
                    r = fref_box[0]
                    if r is not None:
                        log.append(r() is not None)

            def make_closure(val):
                def f(d):
                    s = val
                    if s < 0:
                        raise ValueError()
                    return s

                fref_box[0] = weakref.ref(f)
                return f

            for i in range(3000):
                make_closure(i)(1)
            log.clear()
            s = 0
            for i in range(100):
                s += make_closure(i)(D())
            print(s, sum(log), sum(not x for x in log))
        """)
        _check_all_modes(self, src, expected="4950 100 0")

    def test_retire_fixed_discard_only_before_funcobj(self):
        src = textwrap.dedent("""\
            import weakref

            log = []
            fref_box = [None]

            class D:
                def __del__(self):
                    r = fref_box[0]
                    if r is not None:
                        log.append(r() is not None)

            def make_closure(val, make_d):
                def f():
                    if make_d:
                        D()
                    if val < 0:
                        raise ValueError()
                    return val

                fref_box[0] = weakref.ref(f)
                return f

            for i in range(3000):
                make_closure(i, False)()
            log.clear()
            s = 0
            for i in range(100):
                s += make_closure(i, True)()
            print(s, sum(log), sum(not x for x in log))
        """)
        _check_all_modes(self, src, expected="4950 100 0")

    def test_tuple2_fast_return_reverse_drain_order(self):
        src = textwrap.dedent("""\
            import weakref

            log = []

            class A:
                pass

            class B:
                def __init__(self, ref):
                    self.ref = ref
                def __del__(self):
                    log.append(self.ref() is not None)

            def ret2(la, lb, x, y):
                a = la.pop()
                b = lb.pop()
                if x is None:
                    raise ValueError()
                return (x, y)

            def run():
                acc = 0
                for i in range(3000):
                    u, v = ret2([1], [2], i, i + 1)
                    acc += u + v
                log.clear()
                out = []
                for i in range(100):
                    a = A()
                    ra = weakref.ref(a)
                    b = B(ra)
                    la, lb = [a], [b]
                    del a, b
                    u, v = ret2(la, lb, [i], [i + 1])
                    out.append(u[0] + v[0])
                return len(out), out[-1], sum(log), sum(not x for x in log)

            print(run())
        """)
        _check_all_modes(self, src, expected="(100, 199, 100, 0)")


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR21LeafCallArgCloseOrder(unittest.TestCase):
    """Fix 5 (Opus R21-05 / Opus R21-06): leaf_call consumed caller temp close
    order must be reverse operand order (n-1..0) then callable."""

    def test_module_osr_leaf_call_arg_close_order(self):
        src = textwrap.dedent("""\
            class D:
                def __init__(self, n):
                    self.n = n
                def __del__(self):
                    print("del", self.n)

            def f2(a, b):
                c = 5
                return

            def f3(a, b, c):
                d = 7
                return

            for i in range(3):
                f2(D(1), D(2))
                f3(D(10), D(20), D(30))
                print("--")
        """)
        expected = "\n".join(
            ["del 2", "del 1", "del 30", "del 20", "del 10", "--"] * 3
        )
        _check_all_modes(self, src, expected=expected)

    def test_leaf_call_exact_and_bound_reverse_drain(self):
        src = textwrap.dedent("""\
            import weakref

            log = []
            cur = [None]

            class O:
                pass

            class D:
                def __del__(self):
                    w = cur[0]
                    log.append(w is not None and w() is not None)

            def leaf_fn(x, y):
                return 1 if x is not None else 2

            class Holder:
                def leaf_meth(self, x, y):
                    return 3 if x is not None else 4

            def caller(h, la, lb, lc, flag):
                if flag == 99:
                    r = la.pop()
                elif flag == 100:
                    r = la.pop().get(lb.pop(), lc.pop())
                elif flag == 101:
                    r = la.pop().get(lb.pop(), lc.pop())
                elif flag == 102:
                    r = la.pop().get(lb.pop(), lc.pop())
                elif flag == 1:
                    r = h.leaf_meth(la.pop(), lb.pop())
                else:
                    r = leaf_fn(la.pop(), lb.pop())
                return r + 1

            h = Holder()
            for _ in range(400):
                caller(h, [1], [2], [0], 0)
                caller(h, [1], [2], [0], 1)

            for flag in (0, 1):
                for _ in range(30):
                    o = O(); cur[0] = weakref.ref(o)
                    la, lb = [o], [D()]; del o
                    caller(h, la, lb, [0], flag)

            print(len(log), sorted(set(log)))
        """)
        _check_all_modes(self, src, expected="60 [True]")


if __name__ == "__main__":
    unittest.main()

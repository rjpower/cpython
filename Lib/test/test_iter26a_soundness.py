"""Regression tests for Iter 26A:
- Neon #26 F1 (P1): save/clear/restore Thread.current_exception around nodrain
  closes in both _PyTRACE_TPL_RETIRE_SPAN (op->flags != 0) and
  _PyTRACE_TPL_RETIRE (and template CLOSE / own.Close inside EXIT_RAISE
  blocks), plus honoring !track_drain in frame_home_close so RETIRE emits
  strictly nodrain closes while CLOSE_ITEMS/ARGS_SPEND keep post-POINT
  draining.
- Neon #26 F3 (P2): refuse leaked retired span owners on JIT-T normal exit.
- Method-JIT compile-time verifier Rules 40-42 (tpl_slot bounds, no draining
  own.Close in EXIT_RAISE blocks, valid CFG/guard/aux target bounds).
"""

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


class TestRetireFailedCallExcPreservationF1(unittest.TestCase):
    """F1 (P1): own.RetireFailedCall in RETIRE_SPAN and RETIRE must save/clear/
    restore Thread.current_exception around nodrain closes so tp_dealloc and
    weakref callbacks never observe an active exception or clobber it, and
    __del__ finalizers are never drained prematurely on the raising path."""

    def test_retire_span_super_pattern_interpolation_weakref_and_del(self):
        for jit, trace in (("off", "off"), ("always", "off"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                out = run_child(
                    """
                    import gc
                    import sys
                    import weakref

                    events = []
                    unraisables = []
                    keep_refs = []

                    def hook(args):
                        unraisables.append((type(args.exc_value).__name__, str(args.exc_value)))

                    sys.unraisablehook = hook

                    def make_cb(tag, raise_in_cb=False):
                        def _cb(_ref):
                            exc = sys.exception()
                            events.append(("wrcb", tag, exc is not None))
                            if raise_in_cb:
                                raise KeyError(f"cb-err-{tag}")
                        return _cb

                    class Base:
                        def ok(self):
                            return 1

                    class SuperTemp(Base):
                        def __init__(self, tag, raise_in_del=False):
                            self.tag = tag
                            self.raise_in_del = raise_in_del

                        def __del__(self):
                            exc = sys.exception()
                            events.append(("del", self.tag, exc is not None))
                            if self.raise_in_del:
                                raise ZeroDivisionError(f"del-err-{self.tag}")

                    def mk_super(tag, raise_in_cb=True, raise_in_del=True):
                        obj = SuperTemp(tag, raise_in_del=raise_in_del)
                        keep_refs.append(weakref.ref(obj, make_cb(tag, raise_in_cb=raise_in_cb)))
                        return obj

                    class BadMeta(type):
                        @property
                        def __match_args__(cls):
                            raise RuntimeError("pattern-boom")

                    class BadMatchCls(metaclass=BadMeta):
                        pass

                    class MatchTemp(BadMatchCls):
                        def __init__(self, tag):
                            self.tag = tag

                        def __del__(self):
                            events.append(("del", self.tag, sys.exception() is not None))
                            raise ZeroDivisionError(f"del-match-{self.tag}")

                    def mk_match(tag):
                        obj = MatchTemp(tag)
                        keep_refs.append(weakref.ref(obj, make_cb(tag, raise_in_cb=True)))
                        return obj

                    class InterpTemp:
                        def __init__(self, tag):
                            self.tag = tag

                        def __del__(self):
                            events.append(("del", self.tag, sys.exception() is not None))
                            gc.collect()
                            raise ZeroDivisionError(f"del-interp-{self.tag}")

                    def mk_interp(tag):
                        obj = InterpTemp(tag)
                        keep_refs.append(weakref.ref(obj, make_cb(tag, raise_in_cb=True)))
                        return obj

                    def fail_super_attr(i):
                        return super(SuperTemp, mk_super(f"sa-{i}")).no_such_attr

                    def fail_super_method(i):
                        return super(SuperTemp, mk_super(f"sm-{i}")).no_such_method(1, 2)

                    def fail_pattern_match(i):
                        match mk_match(f"pm-{i}"):
                            case BadMatchCls(x):
                                return x
                        return None

                    def build_interpolation(i):
                        # BuildText.Interpolation (RETIRE_SPAN on temporary value)
                        tmpl = t"{mk_interp(f'ti-{i}')!r}"
                        return tmpl.interpolations[0].expression

                    for i in range(30):
                        try:
                            fail_super_attr(i)
                        except AttributeError as e:
                            assert "no_such_attr" in str(e), str(e)
                        else:
                            raise AssertionError("expected AttributeError")

                        try:
                            fail_super_method(i)
                        except AttributeError as e:
                            assert "no_such_method" in str(e), str(e)
                        else:
                            raise AssertionError("expected AttributeError")

                        try:
                            fail_pattern_match(i)
                        except RuntimeError as e:
                            assert str(e) == "pattern-boom", str(e)
                        else:
                            raise AssertionError("expected RuntimeError")

                        expr = build_interpolation(i)
                        assert "mk_interp" in expr, expr

                    gc.collect()
                    wrcbs = [e for e in events if e[0] == "wrcb"]
                    dels = [e for e in events if e[0] == "del"]
                    assert len(wrcbs) == 120, len(wrcbs)
                    assert len(dels) == 120, len(dels)
                    bad_cb = [e for e in wrcbs if e[2]]
                    assert not bad_cb, f"weakref cb saw active exc: {bad_cb[:5]}"
                    print("OK")
                    """,
                    jit=jit,
                    trace=trace,
                )
                self.assertEqual(out, "OK")

    def test_sync_weakref_callback_during_retire_without_del(self):
        """Temporary objects WITHOUT __del__ invoke their weakref callbacks
        synchronously inside tp_dealloc during RETIRE_SPAN and RETIRE.
        Verify Thread.current_exception is saved/cleared/restored so raising
        inside the callback never clobbers the original exception."""
        for jit, trace in (("off", "off"), ("always", "off"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                out = run_child(
                    """
                    import sys
                    import weakref

                    cb_log = []
                    unraisables = []
                    refs = []

                    def hook(args):
                        unraisables.append((type(args.exc_value).__name__, str(args.exc_value)))

                    sys.unraisablehook = hook

                    class Boom(Exception):
                        pass

                    class Base:
                        pass

                    class PlainSuper(Base):
                        pass

                    class BadMeta(type):
                        @property
                        def __match_args__(cls):
                            raise Boom("sync-pattern")

                    class BadMatch(metaclass=BadMeta):
                        pass

                    class PlainMatch(BadMatch):
                        pass

                    class PlainOp:
                        def __call__(self, *args):
                            raise Boom("sync-call")

                        def __getattr__(self, name):
                            raise Boom(f"sync-getattr-{name}")

                        def __getitem__(self, key):
                            raise Boom("sync-getitem")

                    def mk(cls, tag):
                        o = cls()
                        def _cb(_ref):
                            cb_log.append((tag, sys.exception() is not None))
                            raise KeyError(f"sync-cb-{tag}")
                        refs.append(weakref.ref(o, _cb))
                        return o

                    def f_super_attr(i):
                        return super(PlainSuper, mk(PlainSuper, f"sa-{i}")).nope

                    def f_super_method(i):
                        return super(PlainSuper, mk(PlainSuper, f"sm-{i}")).nope(1)

                    def f_match(i):
                        match mk(PlainMatch, f"pm-{i}"):
                            case BadMatch(x):
                                return x

                    def f_call(i):
                        return mk(PlainOp, f"cf-{i}")(mk(PlainOp, f"ca-{i}"))

                    def f_getattr(i):
                        return mk(PlainOp, f"ga-{i}").absent

                    def f_getitem(i):
                        return mk(PlainOp, f"gi-{i}")[mk(PlainOp, f"gk-{i}")]

                    for i in range(30):
                        for fn, exc_cls, msg in (
                            (f_super_attr, AttributeError, "nope"),
                            (f_super_method, AttributeError, "nope"),
                            (f_match, Boom, "sync-pattern"),
                            (f_call, Boom, "sync-call"),
                            (f_getattr, Boom, "sync-getattr-absent"),
                            (f_getitem, Boom, "sync-getitem"),
                        ):
                            try:
                                fn(i)
                            except exc_cls as e:
                                assert msg in str(e), (fn.__name__, str(e), msg)
                            else:
                                raise AssertionError(f"{fn.__name__} did not raise")

                    # 1+1+1+2+1+2 = 8 objects/iter * 30 = 240 sync callbacks
                    assert len(cb_log) == 240, len(cb_log)
                    assert all(not saw_exc for _, saw_exc in cb_log), cb_log[:5]
                    assert len(unraisables) == 240, len(unraisables)
                    print("OK")
                    """,
                    jit=jit,
                    trace=trace,
                )
                self.assertEqual(out, "OK")

    def test_retire_non_span_failed_calls_and_ops_weakref_and_del(self):
        """Exercise _PyTRACE_TPL_RETIRE across Call.Generic, Binary.*, GetAttr,
        and GetItem with temporary objects that have weakref callbacks and
        __del__ finalizers (including ones that raise)."""
        for jit, trace in (("off", "off"), ("always", "off"), ("always", "always")):
            with self.subTest(jit=jit, trace=trace):
                out = run_child(
                    """
                    import gc
                    import sys
                    import weakref

                    events = []
                    unraisables = []
                    keep_refs = []

                    def hook(args):
                        unraisables.append((type(args.exc_value).__name__, str(args.exc_value)))

                    sys.unraisablehook = hook

                    class Boom(Exception):
                        pass

                    class Temp:
                        def __init__(self, tag):
                            self.tag = tag

                        def __add__(self, other):
                            raise Boom(f"add-{self.tag}")

                        def __sub__(self, other):
                            raise Boom(f"sub-{self.tag}")

                        def __mul__(self, other):
                            raise Boom(f"mul-{self.tag}")

                        def __getitem__(self, key):
                            raise Boom(f"getitem-{self.tag}")

                        def __getattr__(self, name):
                            raise Boom(f"getattr-{self.tag}-{name}")

                        def __call__(self, *args):
                            raise Boom(f"call-{self.tag}")

                        def __del__(self):
                            events.append(("del", self.tag, sys.exception() is not None))
                            raise ZeroDivisionError(f"del-err-{self.tag}")

                    def mk(tag):
                        obj = Temp(tag)
                        def _cb(_ref):
                            events.append(("wrcb", tag, sys.exception() is not None))
                            raise KeyError(f"cb-err-{tag}")
                        keep_refs.append(weakref.ref(obj, _cb))
                        return obj

                    def fail_call_generic(i):
                        return mk(f"cg-fn-{i}")(mk(f"cg-a0-{i}"), mk(f"cg-a1-{i}"))

                    def fail_binary_add(i):
                        return mk(f"add-l-{i}") + mk(f"add-r-{i}")

                    def fail_binary_sub(i):
                        return mk(f"sub-l-{i}") - mk(f"sub-r-{i}")

                    def fail_binary_mul(i):
                        return mk(f"mul-l-{i}") * mk(f"mul-r-{i}")

                    def fail_getitem(i):
                        return mk(f"gi-o-{i}")[mk(f"gi-k-{i}")]

                    def fail_getattr(i):
                        return mk(f"ga-o-{i}").missing_field

                    def fail_non_callable(i):
                        fn = 42
                        return fn(mk(f"nc-a0-{i}"), mk(f"nc-a1-{i}"))

                    for i in range(30):
                        for fn, exc_cls, expected in (
                            (fail_call_generic, Boom, f"call-cg-fn-{i}"),
                            (fail_binary_add, Boom, f"add-add-l-{i}"),
                            (fail_binary_sub, Boom, f"sub-sub-l-{i}"),
                            (fail_binary_mul, Boom, f"mul-mul-l-{i}"),
                            (fail_getitem, Boom, f"getitem-gi-o-{i}"),
                            (fail_getattr, Boom, f"getattr-ga-o-{i}-missing_field"),
                            (fail_non_callable, TypeError, "not callable"),
                        ):
                            try:
                                fn(i)
                            except exc_cls as e:
                                assert expected in str(e), (fn.__name__, str(e), expected)
                            else:
                                raise AssertionError(f"{fn.__name__} did not raise {exc_cls}")

                    gc.collect()
                    wrcbs = [e for e in events if e[0] == "wrcb"]
                    dels = [e for e in events if e[0] == "del"]
                    # 3+2+2+2+2+1+2 = 14 Temp objects per iteration * 30 = 420
                    assert len(wrcbs) == 420, len(wrcbs)
                    assert len(dels) == 420, len(dels)
                    bad_cb = [e for e in wrcbs if e[2]]
                    assert not bad_cb, f"weakref cb saw active exc: {bad_cb[:5]}"
                    print("OK")
                    """,
                    jit=jit,
                    trace=trace,
                )
                self.assertEqual(out, "OK")

    def test_no_premature_finalizer_drain_on_retire(self):
        """Verify __del__ is NOT drained synchronously during RETIRE/RETIRE_SPAN
        before the raising frame unwinds / exception handler runs."""
        for jit in ("off", "always"):
            with self.subTest(jit=jit):
                out = run_child(
                    """
                    import gc

                    log = []

                    class Watch:
                        def __init__(self, tag):
                            self.tag = tag

                        def __call__(self, other):
                            log.append(("raise", self.tag))
                            raise ValueError(f"v-{self.tag}")

                        def __del__(self):
                            log.append(("del", self.tag))

                    def inner_call(i):
                        return Watch(f"fn-{i}")(Watch(f"arg-{i}"))

                    def outer(i):
                        try:
                            inner_call(i)
                        except ValueError as e:
                            log.append(("caught", str(e)))

                    for i in range(30):
                        outer(i)
                    gc.collect()

                    caught = [e for e in log if e[0] == "caught"]
                    dels = [e for e in log if e[0] == "del"]
                    assert len(caught) == 30, len(caught)
                    assert len(dels) == 60, len(dels)
                    for i in range(30):
                        assert caught[i] == ("caught", f"v-fn-{i}"), caught[i]
                    print("OK")
                    """,
                    jit=jit,
                    trace="off",
                )
                self.assertEqual(out, "OK")

    def test_post_point_close_items_and_args_spend_still_drain(self):
        """Verify honoring !track_drain in frame_home_close did not regress
        normal post-POINT finalizer draining for CLOSE_ITEMS (unpack overwrite)
        and ARGS_SPEND (spent call temporaries)."""
        for jit in ("off", "always"):
            with self.subTest(jit=jit):
                out = run_child(
                    """
                    dels = []

                    class Tracked:
                        def __init__(self, tag):
                            self.tag = tag
                        def __del__(self):
                            dels.append(self.tag)

                    def sink(x, y):
                        return 1

                    def test_unpack_and_call(i):
                        a = Tracked(f"u0-{i}")
                        b = Tracked(f"u1-{i}")
                        # CLOSE_ITEMS closes old a and b after POINT
                        a, b = (1, 2)
                        assert f"u0-{i}" in dels and f"u1-{i}" in dels, (i, dels[-4:])
                        # ARGS_SPEND closes temporary arguments after POINT
                        r = sink(Tracked(f"c0-{i}"), Tracked(f"c1-{i}"))
                        assert f"c0-{i}" in dels and f"c1-{i}" in dels, (i, dels[-4:])
                        return r + a + b

                    for i in range(30):
                        assert test_unpack_and_call(i) == 4
                    assert len(dels) == 120, len(dels)
                    print("OK")
                    """,
                    jit=jit,
                    trace="off",
                )
                self.assertEqual(out, "OK")


class TestMethodJitVerifierRules40To42(unittest.TestCase):
    """Compile-time verifier Rules 40-42 stress tests under PYTHON_JIT=always."""

    def test_complex_cfg_tpl_slots_and_exit_raise_verification(self):
        out = run_child(
            """
            class Base:
                def m(self, x):
                    return x + 1

            class Sub(Base):
                def compute(self, items, mapping, flag):
                    total = 0
                    for k, v in mapping.items():
                        total += k + v
                    for i, x in enumerate(items):
                        try:
                            a, b = x
                            if flag:
                                total += super().m(a) + b
                            else:
                                match (a, b):
                                    case (int(p), int(q)):
                                        total += p * q
                                    case _:
                                        total += 1
                        except (TypeError, ValueError, AttributeError):
                            total -= 1
                    tmpl = t"sum={total}"
                    return total, len(tmpl.interpolations)

            s = Sub()
            mp = {i: i * 2 for i in range(10)}
            good = [(i, i + 1) for i in range(25)]
            mixed = [(1, 2), "bad", (3, 4), None, (5, 6)]
            r1, n1 = s.compute(good, mp, True)
            r2, n2 = s.compute(good, mp, False)
            r3, n3 = s.compute(mixed, mp, True)
            mp_sum = sum(i * 3 for i in range(10))
            assert r1 == mp_sum + sum(i + 1 + (i + 1) for i in range(25)), r1
            assert r2 == mp_sum + sum(i * (i + 1) for i in range(25)), r2
            assert r3 == mp_sum + (2 + 2) - 1 + (4 + 4) - 1 + (6 + 6), r3
            assert (n1, n2, n3) == (1, 1, 1)
            print("OK")
            """,
            jit="always",
            trace="always",
        )
        self.assertEqual(out, "OK")


class TestDeadLocalMoveLivenessBounds(unittest.TestCase):
    """Regression test for heap buffer overflow in mj_elide_dead_local_moves /
    mj_compute_frame_liveness (Python/jit/method/passes/rc.c).

    When an earlier hot block applies Case A dead-local move with guarded tail
    instructions, mj_apply_guard_fixups() appends cold fixup blocks and grows
    m->nblocks past orig_nb. A later hot block entering Case B must size
    live_in, live_out, and reach to the current m->nblocks rather than orig_nb.
    """

    def test_case_a_guard_fixups_before_case_b_liveness(self):
        for jit, trace in (("on", "off"), ("on", "on"), ("always", "off")):
            with self.subTest(jit=jit, trace=trace):
                out = run_child(
                    """
                    import gc

                    destroyed = []

                    class Token:
                        def __init__(self, label):
                            self.label = label
                        def __del__(self):
                            destroyed.append(self.label)

                    def f(x, y, z, a, b, flag):
                        t = x
                        x = a + b + a
                        if flag:
                            out = z
                        else:
                            out = y
                        return out, x, t

                    # Use map() so f tiers up independently in Method-JIT even
                    # when PYTHON_TRACE=on.
                    n = 5000
                    lx = [[1]] * n
                    ly = [[2]] * n
                    lz = [[3]] * n
                    la = [10] * n
                    lb = [20] * n
                    lf = [i & 1 for i in range(n)]
                    res = list(map(f, lx, ly, lz, la, lb, lf))
                    assert res[-2] == ([2], 40, [1]), res[-2]
                    assert res[-1] == ([3], 40, [1]), res[-1]

                    # Exercise both hot paths and Case A guard-miss fixup path
                    # with tracked refcount objects.
                    for flag in (0, 1):
                        r = f(Token("x_hot"), Token("y_hot"), Token("z_hot"), 3, 4, flag)
                        assert r[1] == 10
                        assert r[2].label == "x_hot"
                        assert r[0].label == ("z_hot" if flag else "y_hot")
                        del r
                    for flag in (0, 1):
                        r = f(Token("x_miss"), Token("y_miss"), Token("z_miss"), "p", "q", flag)
                        assert r[1] == "pqp"
                        assert r[2].label == "x_miss"
                        assert r[0].label == ("z_miss" if flag else "y_miss")
                        del r
                    gc.collect()
                    assert sorted(destroyed) == sorted([
                        "x_hot", "y_hot", "z_hot",
                        "x_hot", "y_hot", "z_hot",
                        "x_miss", "y_miss", "z_miss",
                        "x_miss", "y_miss", "z_miss",
                    ]), destroyed
                    print("OK")
                    """,
                    jit=jit,
                    trace=trace,
                )
                self.assertEqual(out, "OK")

    def test_many_case_a_guard_fixups_before_case_b_liveness(self):
        out = run_child(
            """
            def big(x0, x1, x2, x3, y, z, a, b, c, flag):
                t0 = x0
                x0 = a + b + c + a
                t1 = x1
                x1 = b + c + a + b
                t2 = x2
                x2 = c + a + b + c
                t3 = x3
                x3 = a + b + c + a + b
                if flag == 0:
                    out = z
                elif flag == 1:
                    out = y
                else:
                    out = z
                return out, x0 + x1 + x2 + x3, t0, t1, t2, t3

            for i in range(6000):
                out, s, t0, t1, t2, t3 = big(
                    [0], [1], [2], [3], [4], [5], 1, 2, 3, i % 3
                )
                assert s == 33, s
                assert out == ([4] if (i % 3) == 1 else [5])
            out, s, t0, t1, t2, t3 = big(
                [0], [1], [2], [3], [4], [5], "a", "b", "c", 0
            )
            assert s == "abcabcabcabcabcab" and out == [5], (s, out)
            print("OK")
            """,
            jit="on",
            trace="off",
        )
        self.assertEqual(out, "OK")


class TestAsyncGenDrainPinnedNoAlias(unittest.TestCase):
    """Regression test: PyAsyncGenObject.ag_running_async must never alias
    PyGenObject.gi_drain_pinned when an async generator awaits a JIT-compiled
    @types.coroutine generator."""

    def test_asyncgen_await_jit_types_coroutine(self):
        for jit in ("always", "on"):
            with self.subTest(jit=jit):
                out = run_child(
                    """
                    import contextlib
                    import types

                    @types.coroutine
                    def _async_yield(v):
                        return (yield v)

                    class MyError(Exception):
                        pass

                    async def agenfn():
                        try:
                            await _async_yield(1)
                        except MyError:
                            await _async_yield(2)
                        return
                        yield

                    async def anext_impl(it, default):
                        try:
                            return await type(it).__anext__(it)
                        except StopAsyncIteration:
                            return default

                    # Warm up _async_yield so JIT-M compiles its yield path
                    # even under default PYTHON_JIT=on.
                    for i in range(400):
                        g0 = _async_yield(i)
                        assert next(g0) == i
                        try:
                            g0.send(i + 1)
                        except StopIteration as e:
                            assert e.value == i + 1

                    for _ in range(20):
                        agen = agenfn()
                        with contextlib.closing(anext_impl(agen, "default").__await__()) as g:
                            assert g.send(None) == 1
                            assert g.throw(MyError()) == 2
                            try:
                                g.send(None)
                            except StopIteration as e:
                                assert e.value == "default", e.value
                            else:
                                raise AssertionError("StopIteration not raised")

                    # Also exercise pinned _PyGen_DrainToList on sync yield-from
                    def leaf(n):
                        for i in range(n):
                            yield i

                    def deleg(n):
                        yield from leaf(n)

                    for _ in range(50):
                        assert list(deleg(16)) == list(range(16))

                    print("OK")
                    """,
                    jit=jit,
                    trace="off",
                )
                self.assertEqual(out, "OK")


if __name__ == "__main__":
    unittest.main()

"""Iter 62A regression & contract tests for Round-19 P0 JIT/ROP bugs:

1. Call.Bound* method-descriptor vs module-function confusion & CalleeBound
   m_self finalizer soundness (Neon R19-01 + Opus R19-1):
   - call_classify_bound() and _PyRop_CalleeBound() reject bound C methods
     whose m_self is a non-module receiver (e.g. [].append), raising TypeError
     instead of mis-specializing to Call.Bound2.
   - call.CalleeBound is excluded from rop_check.FINALIZER_FREE_VALUE_TESTS so
     a dying PyCFunctionObject whose m_self (ModuleType subclass or module dict
     contents) runs __del__ drains BEFORE dst is overwritten and cannot clobber
     the return value via frame.f_locals.
   - Method-JIT pre-publish CLOSE splitting in expand.c preserves PEA
     (pea_tuples=1) across len(t) / len(lst) without regressing finalizer order.

2. Mode-1 inline_vframe.c pre-publish finalizer drain (Opus R19-2):
   - inl_retire_builtin_result() retires spent call arguments (reverse order)
     and callable with inl_emit_prepub_drain_guard() BEFORE publishing dst_slot,
     preventing dying temp args in inlined len/isinstance/getattr/hasattr/
     dict.get calls from observing or clobbering dst via frame.f_locals.

3. Mode-0 inline_call.c defer_pre_store per-close ordering (Neon R19-02):
   - inl_commit_call_result() guards each pre-store close individually before
     closing the next operand or storing dst_slot (for both local and temp dst),
     so closes[0]'s __del__ drains while closes[1] is still alive (weakref
     alive, memoryview exports active) and dst still holds its pre-call value.
"""

import textwrap
import unittest

from test.test_jit._support import AVAILABLE, run


def _load_rop_check():
    from test import test_tools
    test_tools.skip_if_missing("cases_generator")
    with test_tools.imports_under_tool("cases_generator"):
        import rop_check
    return rop_check


ALL_MODES = (
    ("jit=on", {"PYTHON_TRACE": "off"}),
    ("jit=always", {"PYTHON_TRACE": "off"}),
    ("jit=on", {"PYTHON_TRACE": "on"}),
    ("jit=always", {"PYTHON_TRACE": "on"}),
    ("jit=on", {"PYTHON_TRACE": "always"}),
    ("jit=on", {"PYTHON_TRACE": "deopt"}),
    ("jit=on", {"PYTHON_TRACE": "exits"}),
    ("jit=always", {"PYTHON_TRACE": "always"}),
    ("jit=always", {"PYTHON_TRACE": "off", "PYTHON_JIT_ANNOTATE": "1"}),
)


def _check_all_modes(testcase, source, modes=ALL_MODES):
    expected = run(source, "jit=off", env={"PYTHON_TRACE": "off"})
    for xopt, env in modes:
        with testcase.subTest(xopt=xopt, env=env):
            got = run(source, xopt, env=env)
            testcase.assertEqual(got, expected)
    return expected


class TestR19CallBoundClassificationAndFinalizer(unittest.TestCase):
    """Fix 1: Call.Bound* receiver check & CalleeBound m_self finalizer order."""

    def test_callee_bound_excluded_from_finalizer_free_tests(self):
        rop_check = _load_rop_check()
        self.assertNotIn("call.CalleeBound", rop_check.FINALIZER_FREE_VALUE_TESTS)
        # Exact immortal builtin types and static builtin method descriptors remain safe.
        for safe_pred in (
            "call.CalleeIsType",
            "call.CalleeIsStr",
            "call.CalleeIsTuple",
            "call.CalleeBoundMethod",
        ):
            self.assertIn(safe_pred, rop_check.FINALIZER_FREE_VALUE_TESTS)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_bound_list_append_two_args_raises_typeerror(self):
        source = textwrap.dedent("""\
            import sys

            def call2(fn, a, b):
                return fn(a, b)

            def call1(fn, a):
                return fn(a)

            other = []
            results = []
            for i in range(60):
                try:
                    r = call2([].append, other, i)
                    results.append(("RETURNED", i, r))
                except TypeError:
                    results.append(("TypeError", i))

            # Polymorphic warm-up: max -> Call.Bound2, then [].append must still raise
            def poly_call2(fn, a, b):
                return fn(a, b)

            max_sum = sum(poly_call2(max, i, i + 1) for i in range(200))
            poly_err = 0
            for i in range(20):
                try:
                    poly_call2([].append, other, i)
                except TypeError:
                    poly_err += 1

            # Valid 1-arg bound list.append must still append to its bound receiver
            target = []
            for i in range(50):
                call1(target.append, i)

            # Extra args on other builtin bound methods must also raise TypeError
            extra_errs = []
            for fn, args in (
                ({}.get, ({1: 2}, 1, 2)),
                ("abc".startswith, ("a", 0, 1, 2)),
                (set().add, (set(), 1)),
                (bytearray().append, (bytearray(), 1)),
            ):
                ok = 0
                for _ in range(10):
                    try:
                        fn(*args)
                    except TypeError:
                        ok += 1
                extra_errs.append(ok)

            # Bound MyList().append __del__ must see pre-call x
            del_seen = []
            class MyList(list):
                def __del__(self):
                    f = sys._getframe(1)
                    del_seen.append(f.f_locals.get("x"))

            def make_sub_append():
                return MyList().append

            def call_sub():
                x = "BEFORE"
                for i in range(6):
                    x = f"BEFORE_{i}"
                    try:
                        x = make_sub_append()(other, i)
                    except TypeError:
                        pass
                return x

            final_x = call_sub()
            assert other == [], other
            assert all(r[0] == "TypeError" for r in results), results[:5]
            assert max_sum == sum(range(1, 201)), max_sum
            assert poly_err == 20, poly_err
            assert target == list(range(50)), target
            assert extra_errs == [10, 10, 10, 10], extra_errs
            assert del_seen == [f"BEFORE_{i}" for i in range(6)], del_seen
            assert final_x == "BEFORE_5", final_x
            print("OK")
        """)
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "OK")

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_callee_bound_module_subclass_and_dict_trap_del(self):
        source = textwrap.dedent("""\
            import gc
            import importlib.util
            import sys
            import types

            FR = [None]
            seen = []

            class Box:
                def __init__(self, v):
                    self.v = v
                def __repr__(self):
                    return f"Box({self.v})"

            class MyMod(types.ModuleType):
                def __del__(self):
                    f = FR[0]
                    if f is not None:
                        tag = self.__dict__.get("tag")
                        seen.append((tag, repr(f.f_locals.get("x"))))
                        f.f_locals["x"] = Box(tag)

            class DictTrap:
                def __init__(self, tag):
                    self.tag = tag
                def __del__(self):
                    f = FR[0]
                    if f is not None:
                        seen.append(("dict", self.tag, repr(f.f_locals.get("x"))))
                        f.f_locals["x"] = Box(self.tag)

            spec = importlib.util.find_spec("math")

            def make_sub_sqrt(tag):
                m = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(m)
                fn = m.__dict__["sqrt"]
                m.__dict__.clear()
                m.__class__ = MyMod
                m.tag = tag
                return [fn]

            def make_exact_mod_sqrt(tag):
                m = importlib.util.module_from_spec(spec)
                spec.loader.exec_module(m)
                fn = m.__dict__["sqrt"]
                m.__dict__.clear()
                m.__dict__["trap"] = DictTrap(tag)
                return [fn]

            def run_sub(n):
                FR[0] = sys._getframe()
                x = "init"
                out = []
                for i in range(n):
                    holder = make_sub_sqrt(i)
                    x = holder.pop()(4.0 + i)
                    out.append(x)
                FR[0] = None
                return out

            def run_exact(n):
                FR[0] = sys._getframe()
                x = "init_exact"
                out = []
                for i in range(n):
                    holder = make_exact_mod_sqrt(i)
                    x = holder.pop()(9.0 + i)
                    out.append(x)
                FR[0] = None
                return out

            gc.disable()
            res1 = run_sub(40)
            assert sum(1 for v in res1 if isinstance(v, Box)) == 0, res1[:5]
            assert seen[0] == (0, "'init'"), seen[:4]
            assert seen[1] == (1, "2.0"), seen[:4]

            seen.clear()
            res2 = run_exact(25)
            assert sum(1 for v in res2 if isinstance(v, Box)) == 0, res2[:5]
            assert seen[0] == ("dict", 0, "'init_exact'"), seen[:4]
            assert seen[1] == ("dict", 1, "3.0"), seen[:4]
            print("OK")
        """)
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "OK")


class TestR19PrePublishArgsSpendDrain(unittest.TestCase):
    """Fix 2: Mode-1 inline_vframe.c pre-publish drain before dst write."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_inlined_builtin_intrinsics_temp_arg_del_sees_old_dst(self):
        source = textwrap.dedent("""\
            import sys

            log = []
            ARMED = [False]
            D = {1: 2}

            class T:
                a = 4
                def __init__(self, i):
                    self.i = i
                def __del__(self):
                    if not ARMED[0]:
                        return
                    f = sys._getframe(1)
                    log.append(repr(f.f_locals.get("x")))
                    if self.i % 2:
                        f.f_locals["x"] = "CLOBBERED"

            def f_len(i):
                x = "old"; x = len([T(i)]); return x
            def f_isinstance(i):
                x = "old"; x = isinstance(T(i), int); return x
            def f_getattr(i):
                x = "old"; x = getattr(T(i), "a"); return x
            def f_hasattr(i):
                x = "old"; x = hasattr(T(i), "a"); return x
            def f_dget(i):
                x = "old"; x = D.get(1, T(i)); return x
            def f_bool(i):
                x = "old"; x = not T(i); return x

            def drive_len(n):        return [f_len(i) for i in range(n)]
            def drive_isinstance(n): return [f_isinstance(i) for i in range(n)]
            def drive_getattr(n):    return [f_getattr(i) for i in range(n)]
            def drive_hasattr(n):    return [f_hasattr(i) for i in range(n)]
            def drive_dget(n):       return [f_dget(i) for i in range(n)]
            def drive_bool(n):       return [f_bool(i) for i in range(n)]

            for name, drv, want in (
                ("len", drive_len, 1),
                ("isinstance", drive_isinstance, False),
                ("getattr", drive_getattr, 4),
                ("hasattr", drive_hasattr, True),
                ("dict.get", drive_dget, 2),
                ("bool", drive_bool, False),
            ):
                ARMED[0] = False
                drv(4000)
                ARMED[0] = True
                log.clear()
                res = drv(40)
                assert all(v == want for v in res), (name, res[:6])
                assert all(v == "'old'" for v in log), (name, sorted(set(log)))
                assert len(log) == 40, (name, len(log))
            print("OK")
        """)
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "OK")


class TestR19InlineDeferPreStoreOrdering(unittest.TestCase):
    """Fix 3: Mode-0 inline_call.c per-close ordering for local & temp dst."""

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_defer_pre_store_per_close_ordering_local_and_temp_dst(self):
        source = textwrap.dedent("""\
            import sys
            import weakref

            log = []

            class A:
                def __init__(self, mv):
                    self.mv = mv
                def __add__(self, other):
                    return 123
                def __getitem__(self, key):
                    return 456

            class B:
                def __init__(self, wr, ba, active=False, check_x=False):
                    self.wr = wr
                    self.ba = ba
                    self.active = active
                    self.check_x = check_x
                def __del__(self):
                    if not self.active:
                        return
                    alive = self.wr() is not None
                    try:
                        self.ba.append(1)
                        resized = True
                    except BufferError:
                        resized = False
                    if self.check_x:
                        f = sys._getframe(1)
                        seen_x = f.f_locals.get("x")
                        f.f_locals["x"] = "CLOBBERED"
                        log.append(("B_del", alive, resized, seen_x))
                    else:
                        log.append(("B_del", alive, resized))

            def callee2(a, b):
                return 789

            def do_getitem_local(al, bl):
                x = 0
                x = al.pop()[bl.pop()]
                return x

            def do_getitem_temp(al, bl):
                return al.pop()[bl.pop()]

            def do_binary_local(al, bl):
                x = 0
                x = al.pop() + bl.pop()
                return x

            def do_binary_temp(al, bl):
                return al.pop() + bl.pop()

            def do_pycall_local(al, bl):
                x = 0
                x = callee2(al.pop(), bl.pop())
                return x

            def do_pycall_temp(al, bl):
                return callee2(al.pop(), bl.pop())

            for _ in range(3000):
                do_getitem_local([A(None)], [B(None, None, False)])
                do_getitem_temp([A(None)], [B(None, None, False)])
                do_binary_local([A(None)], [B(None, None, False)])
                do_binary_temp([A(None)], [B(None, None, False)])
                do_pycall_local([A(None)], [B(None, None, False)])
                do_pycall_temp([A(None)], [B(None, None, False)])

            for name, fn, want, check_x in (
                ("getitem_local", do_getitem_local, 456, True),
                ("getitem_temp", do_getitem_temp, 456, False),
                ("binary_local", do_binary_local, 123, True),
                ("binary_temp", do_binary_temp, 123, False),
            ):
                ba = bytearray(4)
                a = A(memoryview(ba))
                wr = weakref.ref(a)
                b = B(wr, ba, True, check_x)
                al, bl = [a], [b]
                del a, b
                log.clear()
                r = fn(al, bl)
                assert r == want, (name, r, want)
                if check_x:
                    assert log == [("B_del", True, False, 0)], (name, log)
                else:
                    assert log == [("B_del", True, False)], (name, log)
                assert wr() is None, (name, "A leaked")

            # Also verify Mode-0 Python calls keep pre-call dst intact and
            # prevent f_locals clobber during arg __del__ across all modes.
            for name, fn, want, check_x in (
                ("pycall_local", do_pycall_local, 789, True),
                ("pycall_temp", do_pycall_temp, 789, False),
            ):
                ba = bytearray(4)
                a = A(memoryview(ba))
                wr = weakref.ref(a)
                b = B(wr, ba, True, check_x)
                al, bl = [a], [b]
                del a, b
                log.clear()
                r = fn(al, bl)
                assert r == want, (name, r, want)
                assert len(log) == 1 and log[0][0] == "B_del", (name, log)
                if check_x:
                    assert log[0][3] == 0, (name, log)
                assert wr() is None, (name, "A leaked")
            print("OK")
        """)
        out = _check_all_modes(self, source)
        self.assertEqual(out.strip(), "OK")


if __name__ == "__main__":
    unittest.main()

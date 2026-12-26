"""Regression tests for Iter 96 (Round-40 Opus & Neon JIT & runtime bug fixes).

Covers:
1. _PyRop_StageIterable non-GC-tracked staging buffer (R40-Opus #4):
   - UnpackIterable and UnpackStar never expose a half-built GC-tracked tuple
     with NULL slots to gc.get_referrers() during user __next__ execution,
     including both small (<= 16) and large (> 16) unpack counts.
2. Text conversion/formatting str-subclass parity (R40-Opus #5):
   - obj.ConvertValue, obj.FormatPlain, and obj.FormatValue do not falsely
     claim exact str when __format__/__str__/__repr__ return a str subclass,
     so downstream Add.Str guards are preserved and S.__add__ runs.
3. Temporary bound-method weakref heap-frame push & snap lifetime
   (R40-Opus #1, #2; R40-Neon #1):
   - Deep recursion through temporary bound methods with weakrefs (positional
     and keyword) pushes heap frames in-place without C-stack overflow.
   - Snapshot tuple is released before entering Python callees, so argument
     refcounts are not inflated and `del x` frees temporaries immediately
     inside the callee (both Call and CallKw).
4. CallEx *args iterable consumption & pre-commit drain
   (R40-Opus #3; R40-Neon #2, #3):
   - call.StarTuple consumes and drains a temporary non-exact-tuple *args
     iterable in the caller frame BEFORE CALL monitoring and BEFORE entering
     Python or native callees.
   - _PyRop_PushPythonEx releases and drains caller operands (including
     temporary **kwargs keys with __del__) in the caller frame BEFORE
     call_commit makes the child frame current.
   - Temporary bound methods with weakrefs in CallEx stay alive across callee
     execution and fire their weakref callbacks in the caller frame AFTER the
     callee returns (matching upstream CALL_FUNCTION_EX).
"""

import gc
import sys
import unittest
import weakref


class TestIter96Round40Fixes(unittest.TestCase):
    # ---- 1. _PyRop_StageIterable: no half-built NULL-slotted GC tuple ----

    def test_stage_iterable_no_null_tuple_exposed_to_gc(self):
        class Sentinel:
            pass

        class It:
            def __init__(self, total):
                self.total = total
                self.n = 0
                self.found = None

            def __iter__(self):
                return self

            def __next__(self):
                self.n += 1
                if self.n == 1:
                    s = Sentinel()
                    self.ident = id(s)
                    return s
                if self.n == 2:
                    s = next(
                        o
                        for o in gc.get_objects()
                        if type(o) is Sentinel and id(o) == self.ident
                    )
                    for r in gc.get_referrers(s):
                        if type(r) is tuple and len(r) == self.total:
                            self.found = r
                            return r[self.total - 1]
                if self.n > self.total:
                    raise StopIteration
                return self.n

        def unpack4(it):
            a, b, c, d = it
            return a, b, c, d

        def unpack_star(it):
            a, b, *mid, c = it
            return a, b, mid, c

        def unpack20(it):
            (
                v0, v1, v2, v3, v4, v5, v6, v7, v8, v9,
                v10, v11, v12, v13, v14, v15, v16, v17, v18, v19,
            ) = it
            return (v0, v1, v19)

        it4 = It(4)
        res4 = unpack4(it4)
        self.assertIsNone(it4.found)
        self.assertEqual(res4[1:], (2, 3, 4))

        it_star = It(5)
        res_star = unpack_star(it_star)
        self.assertIsNone(it_star.found)
        self.assertEqual(res_star[1:], (2, [3, 4], 5))

        it20 = It(20)
        res20 = unpack20(it20)
        self.assertIsNone(it20.found)
        self.assertEqual(res20[1:], (2, 20))

    # ---- 2. FormatPlain / FormatValue / ConvertValue str-subclass parity ----

    def test_format_and_convert_preserve_str_subclass_add(self):
        class S(str):
            def __add__(self, other):
                return "S.add"

            def __format__(self, spec):
                return S("f")

        class X:
            ret_sub = False

            def __format__(self, spec):
                return S("v") if self.ret_sub else "v"

            def __str__(self):
                return S("v") if self.ret_sub else "v"

            def __repr__(self):
                return S("v") if self.ret_sub else "v"

        def run_plain_add(x, n):
            last = None
            for i in range(n):
                if i == n - 10:
                    x.ret_sub = True
                s = f"{x}"
                last = s + "a"
            return last

        def run_spec_add(x, n):
            last = None
            for i in range(n):
                if i == n - 10:
                    x.ret_sub = True
                s = f"{x:>1}"
                last = s + "a"
            return last

        def run_conv_add(x, n):
            last = None
            for i in range(n):
                if i == n - 10:
                    x.ret_sub = True
                s = f"{x!r}"
                last = s + "a"
            return last

        def run_conv_str_add(x, n):
            last = None
            for i in range(n):
                if i == n - 10:
                    x.ret_sub = True
                s = f"{x!s}"
                last = s + "a"
            return last

        self.assertEqual(run_plain_add(X(), 600), "S.add")
        self.assertEqual(run_spec_add(X(), 600), "S.add")
        self.assertEqual(run_conv_add(X(), 600), "S.add")
        self.assertEqual(run_conv_str_add(X(), 600), "S.add")

    # ---- 3. Temporary bound method with weakref: heap recursion & snap lifetime ----

    def test_weak_bound_method_deep_recursion_pos_and_kw(self):
        old_limit = sys.getrecursionlimit()
        # Use a depth comfortably above typical C-stack limits (~1000-4000)
        # while staying fast across debug/assert/trace modes.
        depth = 8_000
        sys.setrecursionlimit(depth + 5_000)
        try:
            cb = [None]

            class PosRec:
                def go(self, n):
                    return 0 if n == 0 else 1 + cb[0](n - 1)

            class KwRec:
                def go(self, n):
                    return 0 if n == 0 else 1 + cb[0](n=n - 1)

            for cls in (PosRec, KwRec):
                cb[0] = cls().go
                self.assertEqual(cb[0](depth), depth)
                wr = weakref.ref(cb[0])
                self.assertEqual(cb[0](depth), depth)
                self.assertIsNotNone(wr())
        finally:
            sys.setrecursionlimit(old_limit)

    def test_weak_bound_method_snap_released_before_callee(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(f"del:{self.tag}")

        class C:
            def m_pos(self, x):
                rc = sys.getrefcount(x)
                r = weakref.ref(x)
                events.append(("enter_pos", rc))
                del x
                events.append(("after_del_pos", r() is None))
                return rc, r() is None

            def m_kw(self, *, x):
                rc = sys.getrefcount(x)
                r = weakref.ref(x)
                events.append(("enter_kw", rc))
                del x
                events.append(("after_del_kw", r() is None))
                return rc, r() is None

        c = C()
        # Control (no weakref on bound method)
        ctrl_pos_rc, ctrl_pos_dead = c.m_pos(Tracked("ctrl_pos"))
        ctrl_kw_rc, ctrl_kw_dead = c.m_kw(x=Tracked("ctrl_kw"))
        self.assertTrue(ctrl_pos_dead)
        self.assertTrue(ctrl_kw_dead)

        events.clear()
        refs = []

        def get_pos():
            bm = c.m_pos
            refs.append(weakref.ref(bm, lambda r: events.append("wr_pos")))
            return bm

        def get_kw():
            bm = c.m_kw
            refs.append(weakref.ref(bm, lambda r: events.append("wr_kw")))
            return bm

        wr_pos_rc, wr_pos_dead = get_pos()(Tracked("pos"))
        events.append("done_pos")
        wr_kw_rc, wr_kw_dead = get_kw()(x=Tracked("kw"))
        events.append("done_kw")

        self.assertEqual(wr_pos_rc, ctrl_pos_rc)
        self.assertEqual(wr_kw_rc, ctrl_kw_rc)
        self.assertTrue(wr_pos_dead)
        self.assertTrue(wr_kw_dead)
        self.assertEqual(
            events,
            [
                "wr_pos",
                ("enter_pos", ctrl_pos_rc),
                "del:pos",
                ("after_del_pos", True),
                "done_pos",
                "wr_kw",
                ("enter_kw", ctrl_kw_rc),
                "del:kw",
                ("after_del_kw", True),
                "done_kw",
            ],
        )

    # ---- 4. CallEx StarTuple drain, PushPythonEx pre-commit drain, & weak BM ----

    def test_callex_startuple_drains_temp_iterable_before_callee(self):
        # Python callee: __del__ must run in caller frame BEFORE callee enters
        py_events = []

        class PyIter:
            def __iter__(self):
                py_events.append("iter")
                return iter((42,))

            def __del__(self):
                fr = sys._getframe(1)
                py_events.append(("del_iter", fr.f_code.co_name))
                if "x" in fr.f_locals:
                    fr.f_locals["x"] = 555

        def target(x):
            py_events.append(("target", x))
            return x

        def caller_py():
            return target(*PyIter())

        for _ in range(10):
            py_events.clear()
            res = caller_py()
            self.assertEqual(res, 42)
            self.assertEqual(
                py_events,
                ["iter", ("del_iter", "caller_py"), ("target", 42)],
            )

        # Native callee: __del__ must run BEFORE native callee executes
        nat_events = []

        class Arg:
            def __repr__(self):
                nat_events.append("repr")
                return "A"

        class NatIter:
            def __iter__(self):
                nat_events.append("iter")
                return iter((Arg(),))

            def __del__(self):
                nat_events.append("del_iter")

        def caller_nat():
            return repr(*NatIter())

        for _ in range(10):
            nat_events.clear()
            self.assertEqual(caller_nat(), "A")
            self.assertEqual(nat_events, ["iter", "del_iter", "repr"])

        # Tuple subclass: also non-exact tuple, drained before callee
        sub_events = []

        class TupSub(tuple):
            def __del__(self):
                fr = sys._getframe(1)
                sub_events.append(("del_sub", fr.f_code.co_name))
                if "x" in fr.f_locals:
                    fr.f_locals["x"] = 777

        def target_sub(x):
            sub_events.append(("target_sub", x))
            return x

        def caller_sub():
            return target_sub(*TupSub((13,)))

        for _ in range(10):
            sub_events.clear()
            self.assertEqual(caller_sub(), 13)
            self.assertEqual(
                sub_events,
                [("del_sub", "caller_sub"), ("target_sub", 13)],
            )

    def test_callex_kwargs_key_finalizer_runs_in_caller_before_callee(self):
        events = []

        class Key(str):
            def __del__(self):
                fr = sys._getframe(1)
                events.append(("key_del", fr.f_code.co_name))
                if "x" in fr.f_locals:
                    fr.f_locals["x"] = 999

        def f(x):
            events.append(("in_f", x))
            return x

        def caller_kw():
            return f(**{Key("x"): 7})

        for _ in range(10):
            events.clear()
            self.assertEqual(caller_kw(), 7)
            self.assertEqual(events, [("key_del", "caller_kw"), ("in_f", 7)])

    def test_callex_temp_bound_method_weakref_runs_after_callee_in_caller(self):
        # Unmonitored CallEx with temporary bound method + weakref
        events = []
        refs = []

        class C:
            def m(self, x):
                events.append(("m", x))
                return x

        c = C()

        def get_m():
            bm = c.m

            def cb(r):
                fr = sys._getframe(1)
                events.append(("wr_cb", fr.f_code.co_name))
                if "x" in fr.f_locals:
                    fr.f_locals["x"] = 999

            refs.append(weakref.ref(bm, cb))
            return bm

        def caller():
            args = (42,)
            return get_m()(*args)

        for _ in range(10):
            events.clear()
            self.assertEqual(caller(), 42)
            self.assertEqual(events, [("m", 42), ("wr_cb", "caller")])

        # Monitored CallEx (PY_START) with temporary bound method + weakref + kwargs
        bm_log = []
        refs2 = []

        class Obj:
            def m_mon(self, x, y=1):
                bm_log.append(("in_m", x, y))
                return x + y

        def get_bm(o):
            bm = o.m_mon

            def cb(r):
                fr = sys._getframe(1)
                bm_log.append(("wr_cb", fr.f_code.co_name))
                if "x" in fr.f_locals:
                    fr.f_locals["x"] = 999

            refs2.append(weakref.ref(bm, cb))
            return bm

        def driver():
            return get_bm(Obj())(*(5,), y=2)

        tool_id = 3
        sys.monitoring.use_tool_id(tool_id, "test_iter96_callex")
        try:
            def on_start(code, off):
                if code.co_name == "m_mon":
                    bm_log.append(("PY_START", code.co_name))

            sys.monitoring.register_callback(
                tool_id, sys.monitoring.events.PY_START, on_start
            )
            sys.monitoring.set_events(tool_id, sys.monitoring.events.PY_START)
            res = driver()
        finally:
            sys.monitoring.set_events(tool_id, 0)
            sys.monitoring.free_tool_id(tool_id)

        self.assertEqual(res, 7)
        self.assertEqual(
            bm_log,
            [("PY_START", "m_mon"), ("in_m", 5, 2), ("wr_cb", "driver")],
        )


if __name__ == "__main__":
    unittest.main()

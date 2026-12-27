"""Regression tests for PyJIT Iter 101 Round-45 JIT, compiler, and ROP fixes."""

import array
import io
import math
import sys
import unittest
from functools import partial


class TestR45N01TryElideExcArgsAndMonitoring(unittest.TestCase):
    """R45-N01 / R45-O02: Method JIT try-elide must preserve genuine exc.args
    (and AttributeError.name/.obj) and must not emit spurious RAISE events when
    retiring scratch temporaries triggers __del__."""

    def test_elided_index_key_attr_preserve_real_exception_metadata(self):
        ns = {"box": []}
        exec(
            "class Rebind:\n"
            "    def __init__(self, name):\n"
            "        self.name = name\n"
            "    def __del__(self):\n"
            "        globals()[self.name] = ValueError\n"
            "\n"
            "def mk():\n"
            "    return box.pop()\n"
            "\n"
            "def f_idx(lst, i):\n"
            "    try:\n"
            "        x = (mk(), lst[i])\n"
            "    except IndexError:\n"
            "        return 'caught'\n"
            "    return x\n"
            "\n"
            "def f_key(d, k):\n"
            "    try:\n"
            "        x = (mk(), d[k])\n"
            "    except KeyError:\n"
            "        return 'caught'\n"
            "    return x\n"
            "\n"
            "class Obj:\n"
            "    pass\n"
            "\n"
            "def f_getattr(o):\n"
            "    try:\n"
            "        x = (mk(), getattr(o, 'missing_attr'))\n"
            "    except AttributeError:\n"
            "        return 'caught'\n"
            "    return x\n"
            "\n"
            "def f_dotattr(o):\n"
            "    try:\n"
            "        x = (mk(), o.missing_attr)\n"
            "    except AttributeError:\n"
            "        return 'caught'\n"
            "    return x\n",
            ns,
        )

        box = ns["box"]
        Rebind = ns["Rebind"]

        # 1. IndexError
        data = [1, 2, 3]
        for _ in range(5000):
            box.append(None)
            ns["f_idx"](data, 1)
        box.append(Rebind("IndexError"))
        with self.assertRaises(IndexError) as cm_idx:
            ns["f_idx"](data, 99)
        ns.pop("IndexError", None)
        self.assertEqual(cm_idx.exception.args, ("list index out of range",))

        # 2. KeyError
        d = {"a": 1}
        for _ in range(5000):
            box.append(None)
            ns["f_key"](d, "a")
        box.append(Rebind("KeyError"))
        with self.assertRaises(KeyError) as cm_key:
            ns["f_key"](d, "missing_key")
        ns.pop("KeyError", None)
        self.assertEqual(cm_key.exception.args, ("missing_key",))

        # 3. AttributeError via getattr()
        o1 = ns["Obj"]()
        o1.missing_attr = 1
        o2 = ns["Obj"]()
        for _ in range(5000):
            box.append(None)
            ns["f_getattr"](o1)
        box.append(Rebind("AttributeError"))
        with self.assertRaises(AttributeError) as cm_ga:
            ns["f_getattr"](o2)
        ns.pop("AttributeError", None)
        self.assertEqual(cm_ga.exception.name, "missing_attr")
        self.assertIs(cm_ga.exception.obj, o2)
        self.assertIn("missing_attr", cm_ga.exception.args[0])

        # 4. AttributeError via o.missing_attr
        for _ in range(5000):
            box.append(None)
            ns["f_dotattr"](o1)
        box.append(Rebind("AttributeError"))
        with self.assertRaises(AttributeError) as cm_da:
            ns["f_dotattr"](o2)
        ns.pop("AttributeError", None)
        self.assertEqual(cm_da.exception.name, "missing_attr")
        self.assertIs(cm_da.exception.obj, o2)
        self.assertIn("missing_attr", cm_da.exception.args[0])

    def test_elided_try_del_arming_raise_does_not_fire_spurious_raise(self):
        M = sys.monitoring
        tool = 3
        box = []
        events = []

        class Arm:
            def __del__(self):
                M.set_events(tool, M.events.RAISE | M.events.EXCEPTION_HANDLED)

        def mk():
            return box.pop()

        def f(lst, i):
            try:
                x = (mk(), lst[i])
            except IndexError:
                pass
            return 3

        def on_ev(tag):
            def cb(code, off, exc):
                if code is f.__code__:
                    events.append((tag, type(exc).__name__, exc.args))
            return cb

        M.use_tool_id(tool, "test_r45_n01b_no_spurious_raise")
        try:
            M.register_callback(tool, M.events.RAISE, on_ev("RAISE"))
            M.register_callback(
                tool, M.events.EXCEPTION_HANDLED, on_ev("HANDLED")
            )
            data = [1, 2, 3]
            for _ in range(5000):
                box.append(None)
                f(data, 1)
            box.append(Arm())
            self.assertEqual(f(data, 99), 3)
        finally:
            M.set_events(tool, 0)
            M.free_tool_id(tool)

        self.assertEqual(
            events,
            [("HANDLED", "IndexError", ("list index out of range",))],
        )

    def test_elided_try_aliased_counted_scratch_refcnt_rollback(self):
        """Two scratch slots holding the same object with refcnt == 2 must
        roll back cleanly and trigger __del__ via the normal raising path."""
        finalized = []

        class Track:
            def __del__(self):
                finalized.append("del")

        box = []

        def mk_pair():
            t = box.pop()
            return t

        def f(lst, i):
            # Two scratch temporaries hold references to the same Track object
            # when box holds a Track with refcnt == 1 prior to local clear.
            try:
                t = mk_pair()
                # Clear local `t` only via scratch aliasing: duplicate in tuple
                # expression while lst[i] raises.
                x = (t, t, lst[i])
            except IndexError:
                return "caught"
            return x

        data = [1, 2, 3]
        for _ in range(5000):
            box.append(None)
            self.assertEqual(f(data, 1)[2], 2)
        box.append(Track())
        self.assertEqual(f(data, 99), "caught")
        self.assertEqual(finalized, ["del"])


class TestR45N02ProcessErrorDrainBeforeMonitorHandled(unittest.TestCase):
    """R45-N02: _PyEval_ProcessError must drain finalizers from cleared scratch
    slots before calling monitor_handled()."""

    def test_del_arms_exception_handled_event(self):
        M = sys.monitoring
        tool = 3
        events = []

        class ArmHandled:
            def __del__(self):
                M.set_events(tool, M.events.EXCEPTION_HANDLED)

        def f():
            try:
                x = (ArmHandled(), 1 // 0)
            except ZeroDivisionError:
                return "caught"
            return x

        M.use_tool_id(tool, "test_r45_n02_handled")
        try:
            M.register_callback(
                tool,
                M.events.EXCEPTION_HANDLED,
                lambda code, off, exc: events.append(
                    (type(exc).__name__, exc.args)
                ),
            )
            self.assertEqual(f(), "caught")
        finally:
            M.set_events(tool, 0)
            M.free_tool_id(tool)

        self.assertEqual(events, [("ZeroDivisionError", ("division by zero",))])


class TestR45N03WideLazyUnpackControlFlow(unittest.TestCase):
    """R45-N03: Wide lazy unpack (>= 4096 targets) with control-flow jumps in
    target expressions must not eagerly materialize untouched sentinels."""

    def test_wide_unpack_with_ternary_target(self):
        targets = [f"d[{i}]" for i in range(4200)]
        targets[10] = "d[10 if flag else 9999]"
        targets[2000] = "d[2000 if not flag else 8888]"
        lhs = ", ".join(targets)
        src = (
            f"def f(seq, d, flag):\n"
            f"    {lhs} = seq\n"
            f"    return (len(d), d.get(10), d.get(9999), d.get(2000), d.get(8888))\n"
        )
        ns = {}
        exec(src, ns)
        self.assertEqual(
            ns["f"](list(range(4200)), {}, True),
            (4200, 10, None, None, 2000),
        )
        self.assertEqual(
            ns["f"](list(range(4200)), {}, False),
            (4200, None, 10, 2000, None),
        )

    def test_wide_unpack_with_short_circuit_and_chained_compare(self):
        targets = [f"d[{i}]" for i in range(4200)]
        targets[5] = "d[(flag and 5) or 7777]"
        targets[15] = "d[15 if 0 < x < 10 else 6666]"
        lhs = ", ".join(targets)
        src = (
            f"def f(seq, d, flag, x):\n"
            f"    {lhs} = seq\n"
            f"    return (len(d), d.get(5), d.get(7777), d.get(15), d.get(6666))\n"
        )
        ns = {}
        exec(src, ns)
        self.assertEqual(
            ns["f"](list(range(4200)), {}, True, 5),
            (4200, 5, None, 15, None),
        )
        self.assertEqual(
            ns["f"](list(range(4200)), {}, False, 20),
            (4200, None, 5, None, 15),
        )

    def test_wide_unpack_with_inlined_listcomp_backedge_in_target(self):
        targets = [f"d[{i}]" for i in range(4200)]
        targets[7] = "d[sum([k for k in range(4)])]"
        lhs = ", ".join(targets)
        src = (
            f"def f(seq, d):\n"
            f"    {lhs} = seq\n"
            f"    return (len(d), d[6])\n"
        )
        ns = {}
        exec(src, ns)
        self.assertEqual(ns["f"](list(range(4200)), {}), (4199, 7))

    def test_wide_unpack_with_raising_inlined_listcomp_restores_var(self):
        targets = [f"d[{i}]" for i in range(4200)]
        targets[7] = "d[sum([1 // (k - 2) for k in range(4)])]"
        lhs = ", ".join(targets)
        src = (
            f"def f(seq, d):\n"
            f"    k = 'outer'\n"
            f"    try:\n"
            f"        {lhs} = seq\n"
            f"    except ZeroDivisionError:\n"
            f"        return (k, len(d))\n"
            f"    return (k, -1)\n"
        )
        ns = {}
        exec(src, ns)
        self.assertEqual(ns["f"](list(range(4200)), {}), ("outer", 7))


class TestR45O05O06BackendLoops(unittest.TestCase):
    """R45-O05 / R45-O06: Exercise trace re-entry float phis and hoisted loop
    constants in floor-div/mod loops (guards both x86_64 and aarch64)."""

    def test_trace_reentry_float_phi(self):
        def f(n):
            x = 1.0
            y = 0.5
            for i in range(n):
                if i % 7 == 3:
                    y = y + 0.25
                else:
                    x = x + y * 0.001
            return x, y

        got = f(5000)
        self.assertFalse(math.isnan(got[0]))
        self.assertFalse(math.isnan(got[1]))
        self.assertGreater(got[0], 1.0)
        self.assertGreater(got[1], 0.5)

    def test_hoisted_const_floordiv_and_mod(self):
        def f(n):
            s = 0
            for i in range(1, n):
                a = (i + 7) // 7
                b = (i * 7 + 3) % 7
                c = (a + 7) // 7
                s += a + b + c
            return s

        expected = sum(
            (i + 7) // 7 + (i * 7 + 3) % 7 + ((i + 7) // 7 + 7) // 7
            for i in range(1, 5000)
        )
        self.assertEqual(f(5000), expected)


class TestR45O08SuperUNamesOverflow(unittest.TestCase):
    """R45-O08: 2-arg super(type_expr, obj_expr).m()/attr must fall back cleanly
    when argument expressions push u_names past the 12-bit LOAD_SUPER_ATTR limit."""

    def test_super_method_and_attr_with_4094_names_in_type_expr(self):
        n = 4094
        expr = " or ".join(f"g{i}" for i in range(n)) + " or C"
        src = (
            "class B:\n"
            "    val = 99\n"
            "    def m(self): return 42\n"
            "class C(B):\n"
            "    def f_meth(self):\n"
            f"        return super({expr}, self).m()\n"
            "    def f_attr(self):\n"
            f"        return super({expr}, self).val\n"
        )
        ns = {f"g{i}": 0 for i in range(n)}
        exec(src, ns)
        inst = ns["C"]()
        self.assertEqual(inst.f_meth(), 42)
        self.assertEqual(inst.f_attr(), 99)


class TestR45O10RecursionErrorNoSpuriousPyUnwind(unittest.TestCase):
    """R45-O10: py.Start.Failed on RecursionError must not emit PY_UNWIND for
    an unstarted frame that never emitted PY_START."""

    def test_py_start_and_py_unwind_counts_match_on_recursion_error(self):
        M = sys.monitoring
        E = M.events
        tool = 3
        buf = io.StringIO()

        def recurse():
            recurse()

        M.use_tool_id(tool, "test_r45_o10_rec_unwind")
        try:
            M.register_callback(tool, E.PY_START, partial(print, "S", file=buf))
            M.register_callback(tool, E.PY_UNWIND, partial(print, "U", file=buf))
            M.set_events(tool, E.PY_START | E.PY_UNWIND)
            with self.assertRaises(RecursionError):
                recurse()
        finally:
            M.set_events(tool, 0)
            M.free_tool_id(tool)

        lines = [l for l in buf.getvalue().splitlines() if "code object recurse " in l]
        n_start = sum(l.startswith("S") for l in lines)
        n_unwind = sum(l.startswith("U") for l in lines)
        self.assertGreater(n_start, 0)
        self.assertEqual(n_start, n_unwind)


class TestIter100TraceExpandSpansParity(unittest.TestCase):
    """Keep R44-O11 OOB-free while preserving EVENT_RETURN / EVENT_RESIDUAL
    float-use detection in expand_spans.c."""

    def test_two_callees_same_depth_different_nwords(self):
        def f(a):
            a[0] = 0

        chunk = "x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y;x+=y\n"
        src = (
            "def g(flag, y):\n"
            "    x = 0\n"
            "    if flag:\n"
            + ("        " + chunk) * 5000
            + "    return x\n"
        )
        ns = {}
        exec(src, ns)
        g = ns["g"]

        def main(a):
            s = 0
            for i in range(5000):
                f(a)
                s += g(False, i)
            return s

        self.assertEqual(main(array.array("d", [1.0])), 0)


if __name__ == "__main__":
    unittest.main()

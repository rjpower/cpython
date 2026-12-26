"""Tests for RegIR interpreter BOLT layout, unified GetAttrOrFrame, and hot per-op paths."""

import gc
import importlib.util
import pathlib
import sys
import unittest
from test import support


class TestUnifiedGetAttrOrFrame(unittest.TestCase):
    """Verify GetAttr.Generic single-lookup semantics across descriptors,
    properties, __getattribute__, __getattr__, exceptions, and finalizers."""

    def test_property_and_getattribute_and_getattr_polymorphic(self):
        class PropA:
            def __init__(self, x):
                self._x = x

            @property
            def val(self):
                return self._x * 2

        class PropB:
            def __init__(self, x):
                self._x = x

            @property
            def val(self):
                return self._x + 100

        class CustomGetAttr:
            def __init__(self, x):
                self._x = x

            def __getattr__(self, name):
                if name == "val":
                    return self._x + 1000
                raise AttributeError(name)

        class CustomGetAttribute:
            def __init__(self, x):
                object.__setattr__(self, "_x", x)

            def __getattribute__(self, name):
                if name == "val":
                    return object.__getattribute__(self, "_x") + 2000
                return object.__getattribute__(self, name)

        class Plain:
            def __init__(self, x):
                self.val = x

        class NonDataDescr:
            def __get__(self, obj, objtype=None):
                return 777 if obj is None else obj._x + 3000

        class WithNonData:
            val = NonDataDescr()

            def __init__(self, x):
                self._x = x

        class DataDescr:
            def __get__(self, obj, objtype=None):
                return obj._x + 4000

            def __set__(self, obj, v):
                obj._x = v

        class WithData:
            val = DataDescr()

            def __init__(self, x):
                self._x = x

        # Megamorphic site stays on GetAttr.Generic after poly overflows
        def read_val(obj):
            return obj.val

        objs = [
            PropA(3),
            PropB(4),
            CustomGetAttr(5),
            CustomGetAttribute(6),
            Plain(7),
            WithNonData(8),
            WithData(9),
        ]
        expected = [6, 104, 1005, 2006, 7, 3008, 4009]
        for _ in range(80):
            got = [read_val(o) for o in objs]
            self.assertEqual(got, expected)

    def test_property_with_getattr_fallback_and_exception_context(self):
        class PropRaisesAttrErrorWithFallback:
            @property
            def val(self):
                raise AttributeError("from property")

            def __getattr__(self, name):
                return f"fallback:{name}"

        class MissingPlain:
            pass

        class MissingWithProp:
            @property
            def other(self):
                return 1

        def read_val(o):
            return o.val

        o_fb = PropRaisesAttrErrorWithFallback()
        for _ in range(40):
            self.assertEqual(read_val(o_fb), "fallback:val")

        for obj in (MissingPlain(), MissingWithProp(), 42):
            with self.assertRaises(AttributeError) as cm:
                read_val(obj)
            self.assertEqual(cm.exception.name, "val")
            self.assertIs(cm.exception.obj, obj)

    def test_property_raises_non_attr_error_and_retires_temp_receiver(self):
        closed = []

        class Boom:
            @property
            def val(self):
                raise ValueError("boom")

            def __del__(self):
                closed.append("del")

        def make_boom():
            return Boom()

        def read_temp():
            return make_boom().val

        for _ in range(30):
            with self.assertRaisesRegex(ValueError, "boom"):
                read_temp()
        gc.collect()
        self.assertEqual(len(closed), 30)

    def test_getattribute_with_non_simple_signature_falls_back(self):
        class VarArgsGetAttribute:
            def __getattribute__(self, name, *extra):
                if name == "val":
                    return ("varargs", len(extra))
                return object.__getattribute__(self, name)

        class DefaultGetAttribute:
            def __getattribute__(self, name, flag=True):
                if name == "val":
                    return ("default", flag)
                return object.__getattribute__(self, name)

        class PropVarArgs:
            def _get(self, *args):
                return ("prop_varargs", len(args))
            val = property(_get)

        def read_val(o):
            return o.val

        objs = [VarArgsGetAttribute(), DefaultGetAttribute(), PropVarArgs()]
        for _ in range(40):
            self.assertEqual(read_val(objs[0]), ("varargs", 0))
            self.assertEqual(read_val(objs[1]), ("default", True))
            self.assertEqual(read_val(objs[2]), ("prop_varargs", 0))


class TestFastUnpackAndBuildTuple(unittest.TestCase):
    """Verify inline 2-/3-element Unpack.Tuple and Build.Tuple fast paths."""

    def test_unpack_2_and_3_temp_and_local_tuples(self):
        def make2(i):
            return (i, i + 1)

        def make3(i):
            return (i, i + 1, i + 2)

        def run(n):
            acc = 0
            for i in range(n):
                # Uniquely owned temporary 2- and 3-tuples
                a, b = make2(i)
                x, y, z = make3(i)
                # Local 2- and 3-tuples
                t2 = (a, b)
                t3 = (x, y, z)
                p, q = t2
                r, s, u = t3
                # Shared temporary tuples (from list)
                holder = [t2, t3]
                c, d = holder[0]
                e, f, g = holder[1]
                acc += a + b + x + y + z + p + q + r + s + u + c + d + e + f + g
            return acc

        expected = sum(
            (i + (i + 1) + i + (i + 1) + (i + 2)) * 3 for i in range(100)
        )
        self.assertEqual(run(100), expected)

    def test_unpack_aliasing_and_self_overwrite(self):
        def run():
            out = []
            for i in range(60):
                a = (i, i + 10)
                a, b = a
                out.append((a, b))

                x = (i, i + 1, i + 2)
                x, y, z = x
                out.append((x, y, z))

                p, p = (i, i + 100)
                out.append(p)

                q, q, q = (i, i + 1, i + 200)
                out.append(q)
            return out

        got = run()
        self.assertEqual(got[0], (0, 10))
        self.assertEqual(got[1], (0, 1, 2))
        self.assertEqual(got[2], 100)
        self.assertEqual(got[3], 200)

    def test_unpack_displaced_finalizer_order(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def make2():
            return (1, 2)

        def make3():
            return (10, 20, 30)

        def run():
            a = Tracked("old_a")
            b = Tracked("old_b")
            c = Tracked("old_c")
            a, b = make2()
            self.assertEqual((a, b), (1, 2))
            self.assertEqual(events, ["old_a", "old_b"])

            a = Tracked("old_a3")
            b = Tracked("old_b3")
            a, b, c = make3()
            self.assertEqual((a, b, c), (10, 20, 30))
            self.assertEqual(
                events, ["old_a", "old_b", "old_a3", "old_b3", "old_c"]
            )

        for _ in range(30):
            events.clear()
            run()

    def test_unpack_miss_and_wide_tuples(self):
        def unpack2(seq):
            a, b = seq
            return a, b

        def unpack3(seq):
            a, b, c = seq
            return a, b, c

        def unpack4(seq):
            a, b, c, d = seq
            return a, b, c, d

        for _ in range(40):
            self.assertEqual(unpack2((1, 2)), (1, 2))
            self.assertEqual(unpack2([3, 4]), (3, 4))
            self.assertEqual(unpack2(iter((5, 6))), (5, 6))
            self.assertEqual(unpack3((1, 2, 3)), (1, 2, 3))
            self.assertEqual(unpack3([4, 5, 6]), (4, 5, 6))
            self.assertEqual(unpack4((1, 2, 3, 4)), (1, 2, 3, 4))

        with self.assertRaises(ValueError):
            unpack2((1, 2, 3))
        with self.assertRaises(ValueError):
            unpack3((1, 2))

    def test_build_tuple_gc_tracking_2_and_3(self):
        def make_untracked2(a, b):
            return (a, b)

        def make_tracked2(a, b):
            return (a, [b])

        def make_untracked3(a, b, c):
            return (a, b, c)

        def make_tracked3(a, b, c):
            return (a, b, [c])

        for i in range(60):
            u2 = make_untracked2(i, "x")
            t2 = make_tracked2(i, i)
            u3 = make_untracked3(i, "x", None)
            t3 = make_tracked3(i, "x", i)
            self.assertEqual(u2, (i, "x"))
            self.assertEqual(t2, (i, [i]))
            self.assertEqual(u3, (i, "x", None))
            self.assertEqual(t3, (i, "x", [i]))
            self.assertFalse(gc.is_tracked(u2))
            self.assertTrue(gc.is_tracked(t2))
            self.assertFalse(gc.is_tracked(u3))
            self.assertTrue(gc.is_tracked(t3))


class TestFastCallBoundAndReturnEmpty(unittest.TestCase):
    """Verify inline SpendArgs in Call.Bound1/2 and slim Return.Empty."""

    def test_call_bound2_isinstance_temp_and_local_args(self):
        class Base:
            pass

        class Sub(Base):
            pass

        def make_sub():
            return Sub()

        def check_both(x, t):
            r1 = isinstance(make_sub(), Base)
            r2 = isinstance(x, t)
            r3 = isinstance(make_sub(), (int, Base))
            r4 = isinstance(x, (str, bytes))
            return (r1, r2, r3, r4)

        s = Sub()
        for _ in range(80):
            self.assertEqual(check_both(s, Base), (True, True, True, False))
            self.assertEqual(check_both("hi", str), (True, True, True, True))

    def test_call_bound2_retires_temp_args_before_dst_write(self):
        events = []

        class Arg:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def make_arg(tag):
            return Arg(tag)

        def run():
            dst = Arg("old_dst")
            dst = isinstance(make_arg("arg0"), Arg)
            self.assertTrue(dst)

        for _ in range(40):
            events.clear()
            run()
            self.assertEqual(events, ["arg0", "old_dst"])

    def test_return_empty_retires_locals_and_drains_finalizers(self):
        events = []

        class LocalObj:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def callee(n):
            a = LocalObj(f"a{n}")
            b = LocalObj(f"b{n}")
            c = LocalObj(f"c{n}")
            return n + 1

        def caller():
            res = LocalObj("caller_old")
            for i in range(40):
                res = callee(i)
            return res

        self.assertEqual(caller(), 40)
        # First call drains callee locals before replacing caller_old
        self.assertIn("caller_old", events)
        self.assertEqual(len(events), 1 + 40 * 3)
        self.assertLess(events.index("a0"), events.index("caller_old"))
        self.assertLess(events.index("b0"), events.index("caller_old"))
        self.assertLess(events.index("c0"), events.index("caller_old"))


class TestCheckBoltLayoutIrHandlers(unittest.TestCase):
    """Verify check_bolt_layout.py flags stranded core ir_tail_* handlers."""

    def _load_checker(self):
        repo_root = pathlib.Path(__file__).resolve().parents[2]
        mod_path = repo_root / "Tools" / "pyjit" / "check_bolt_layout.py"
        if not mod_path.exists():
            self.skipTest(f"{mod_path} not present")
        spec = importlib.util.spec_from_file_location("check_bolt_layout", mod_path)
        mod = importlib.util.module_from_spec(spec)
        sys.modules["check_bolt_layout"] = mod
        spec.loader.exec_module(mod)
        return mod

    def test_flags_stranded_core_ir_tail_handler(self):
        mod = self._load_checker()
        sections = {
            1: mod.ElfSection(1, ".text", 0x1000000, 0x200000),
            2: mod.ElfSection(2, ".bolt.org.text", 0x0600000, 0x400000),
        }
        externs = [
            mod.JitExternSpec("PyValue_FromObjectBorrow", ("val.From",), False),
        ]

        def make_sym(name, sec, bind="LOCAL"):
            addr = 0x1001000 if sec == ".text" else 0x0601000
            return mod.ElfFuncSymbol(name, name, addr, 128, bind, "DEFAULT", sec)

        # All in .text -> PASS
        syms_ok = {
            "PyValue_FromObjectBorrow": [
                make_sym("PyValue_FromObjectBorrow", ".text", "GLOBAL")
            ],
        }
        for h in mod.CORE_HOT_IR_HANDLERS:
            syms_ok[h] = [make_sym(h, ".text", "LOCAL")]

        res_ok = mod.audit_binary(
            pathlib.Path("fake-python"),
            externs,
            sections=sections,
            symbols=syms_ok,
        )
        self.assertTrue(res_ok.bolt_ok())
        self.assertEqual(res_ok.core_ir_in_org_text, [])

        # Stranding ir_tail_Return_Empty in .bolt.org.text -> FAIL
        syms_bad = dict(syms_ok)
        syms_bad["ir_tail_Return_Empty"] = [
            make_sym("ir_tail_Return_Empty", ".bolt.org.text", "LOCAL")
        ]
        res_bad = mod.audit_binary(
            pathlib.Path("fake-python"),
            externs,
            sections=sections,
            symbols=syms_bad,
        )
        self.assertFalse(res_bad.bolt_ok())
        self.assertEqual(
            [name for name, _ in res_bad.core_ir_in_org_text],
            ["ir_tail_Return_Empty"],
        )


if __name__ == "__main__":
    unittest.main()

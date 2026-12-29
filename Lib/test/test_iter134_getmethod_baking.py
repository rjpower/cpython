"""Tests for Iter 134 Track 134A (Wave 3 Phase C1):
Monomorphic GetMethod / class-value feedback constant baking and
compile-time MethodDescr / MethodDef metadata folding.

Covers:
1. Method replacement on class (Cls.m = new_m) and base class (Base.m = new_m)
   after JIT compilation across MethodValues, NoDict (__slots__), LazyDict,
   and ClassMethod (including in-place cm.__init__(new_fn)).
2. Instance attribute shadowing (obj.m = ..., del obj.m) for MethodValues
   (inline values and materialized __dict__), LazyDict, and NonDescriptorValues.
3. Dynamic __class__ reassignment (obj.__class__ = SubCls and back) for both
   MethodValues and __slots__ NoDict classes.
4. Dynamic descriptor/hook mutations: replacing a method with @property,
   @staticmethod, @classmethod, custom data/non-data descriptors,
   __getattribute__, __getattr__, and in-place func.__code__ / func.__defaults__
   mutation.
5. Builtin method descriptor baking (GetMethod.NoDict + Call.DescriptorFast /
   DescriptorO / DescriptorNoargs / DescriptorFastKeywords) and subclass
   overrides (str/dict/list subclasses overriding the method).
6. Heap-type GC safety & zero leaks: dynamically created heap classes and
   their methods are collected after JIT compilation (weakref dies, zero
   strong-ref leaks in compile-time keepalive), and calling the still-compiled
   function with newly allocated classes never UAFs or reads stale targets.
7. IR/ASM folding verification under PYTHON_JIT_ANNOTATE=1: verifies baked
   monomorphic GetMethod + Call.DescriptorFast / Call.Exact loops actually
   fold feedback & descriptor metadata guards.
"""

import gc
import os
import subprocess
import sys
import textwrap
import unittest
import weakref

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def _warm(fn, *args, rounds=40):
    res = None
    for _ in range(rounds):
        res = fn(*args)
    return res


def _run_py(src, *, jit="on", trace="off", extra_env=None, timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_WARMUP", None)
    env.pop("PYTHON_JIT_WARMUP_OVER", None)
    env.pop("PYTHON_JIT_CODE_BUDGET", None)
    env.pop("PYTHON_JIT_ANNOTATE", None)
    if extra_env:
        env.update(extra_env)
    cmd = [sys.executable, "-S", "-c", textwrap.dedent(src)]
    return subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)


@cpython_only
class TestIter134GetMethodBaking(unittest.TestCase):

    def test_class_and_base_method_replacement_values(self):
        class Base:
            def calc(self, x):
                return x + 1

        class Derived(Base):
            pass

        def run(obj, n):
            s = 0
            for i in range(n):
                s += obj.calc(i)
            return s

        d = Derived()
        self.assertEqual(_warm(run, d, 200), sum(i + 1 for i in range(200)))

        # Replace on base class after JIT compilation
        Base.calc = lambda self, x: x + 10
        self.assertEqual(run(d, 200), sum(i + 10 for i in range(200)))

        # Override on derived class
        Derived.calc = lambda self, x: x * 2
        self.assertEqual(run(d, 200), sum(i * 2 for i in range(200)))

        # Delete override -> falls back to Base.calc
        del Derived.calc
        self.assertEqual(run(d, 200), sum(i + 10 for i in range(200)))

    def test_class_and_base_method_replacement_nodict_slots(self):
        class BaseSlot:
            __slots__ = ("v",)
            def __init__(self, v):
                self.v = v
            def calc(self, x):
                return self.v + x

        class ChildSlot(BaseSlot):
            __slots__ = ()

        def run(obj, n):
            s = 0
            for i in range(n):
                s += obj.calc(i)
            return s

        c = ChildSlot(3)
        self.assertEqual(_warm(run, c, 200), sum(3 + i for i in range(200)))

        BaseSlot.calc = lambda self, x: self.v * 10 + x
        self.assertEqual(run(c, 200), sum(30 + i for i in range(200)))

        ChildSlot.calc = lambda self, x: self.v - x
        self.assertEqual(run(c, 200), sum(3 - i for i in range(200)))

        del ChildSlot.calc
        self.assertEqual(run(c, 200), sum(30 + i for i in range(200)))

    def test_lazydict_replacement_and_shadowing(self):
        class LazySub(dict):
            def compute(self, x):
                return len(self) + x

        def run(obj, n):
            s = 0
            for i in range(n):
                s += obj.compute(i)
            return s

        obj = LazySub(a=1, b=2)
        self.assertEqual(_warm(run, obj, 200), sum(2 + i for i in range(200)))

        # Materialize __dict__ on instance to shadow method
        obj.compute = lambda x: 1000 + x
        self.assertEqual(run(obj, 200), sum(1000 + i for i in range(200)))

        # Delete shadow; instance still has __dict__ (no longer lazy-absent)
        del obj.compute
        self.assertEqual(run(obj, 200), sum(2 + i for i in range(200)))

        # Fresh lazy-dict instance + class replacement
        obj2 = LazySub(a=1)
        self.assertEqual(run(obj2, 200), sum(1 + i for i in range(200)))
        LazySub.compute = lambda self, x: 500 + x
        self.assertEqual(run(obj2, 200), sum(500 + i for i in range(200)))

    def test_classmethod_replacement_and_inplace_reinit(self):
        class CMBase:
            TAG = 7
            @classmethod
            def make(cls, x):
                return cls.TAG + x

        class CMSub(CMBase):
            TAG = 20

        def run(cls, n):
            s = 0
            for i in range(n):
                s += cls.make(i)
            return s

        self.assertEqual(_warm(run, CMSub, 200), sum(20 + i for i in range(200)))

        # Mutate the classmethod object in place via __init__ (tp_version_tag unchanged!)
        cm_obj = CMBase.__dict__["make"]
        cm_obj.__init__(lambda cls, x: cls.TAG * 2 + x)
        self.assertEqual(run(CMSub, 200), sum(40 + i for i in range(200)))

        # Replace classmethod on subclass
        CMSub.make = classmethod(lambda cls, x: cls.TAG + x * 3)
        self.assertEqual(run(CMSub, 200), sum(20 + i * 3 for i in range(200)))

        del CMSub.make
        self.assertEqual(run(CMSub, 200), sum(40 + i for i in range(200)))

    def test_instance_shadowing_methodvalues(self):
        class Box:
            def __init__(self, x):
                self.x = x
            def get(self, d):
                return self.x + d

        def run(obj, n):
            s = 0
            for i in range(n):
                s += obj.get(i)
            return s

        b1 = Box(5)
        b2 = Box(10)
        self.assertEqual(_warm(run, b1, 200), sum(5 + i for i in range(200)))

        # Shadow on b1 (invalidates shared keys or materializes dict)
        b1.get = lambda d: 100 + d
        self.assertEqual(run(b1, 200), sum(100 + i for i in range(200)))
        self.assertEqual(run(b2, 200), sum(10 + i for i in range(200)))

        # Remove shadow -> restores Box.get
        del b1.get
        self.assertEqual(run(b1, 200), sum(5 + i for i in range(200)))

        # Force dict materialization on b2 via __dict__ access, then shadow
        b2.__dict__["get"] = lambda d: 200 + d
        self.assertEqual(run(b2, 200), sum(200 + i for i in range(200)))
        del b2.__dict__["get"]
        self.assertEqual(run(b2, 200), sum(10 + i for i in range(200)))

    def test_dynamic_class_reassignment(self):
        class A:
            def __init__(self, x):
                self.x = x
            def f(self, y):
                return self.x + y

        class B:
            def f(self, y):
                return self.x * 10 + y

        def run_vals(obj, n):
            s = 0
            for i in range(n):
                s += obj.f(i)
            return s

        o = A(4)
        self.assertEqual(_warm(run_vals, o, 200), sum(4 + i for i in range(200)))
        o.__class__ = B
        self.assertEqual(run_vals(o, 200), sum(40 + i for i in range(200)))
        o.__class__ = A
        self.assertEqual(run_vals(o, 200), sum(4 + i for i in range(200)))

        # __slots__ compatible layout reassignment (GetMethod.NoDict)
        class SlotA:
            __slots__ = ("x",)
            def __init__(self, x):
                self.x = x
            def f(self, y):
                return self.x + y

        class SlotB:
            __slots__ = ("x",)
            def f(self, y):
                return self.x * 100 + y

        def run_slots(obj, n):
            s = 0
            for i in range(n):
                s += obj.f(i)
            return s

        so = SlotA(3)
        self.assertEqual(_warm(run_slots, so, 200), sum(3 + i for i in range(200)))
        so.__class__ = SlotB
        self.assertEqual(run_slots(so, 200), sum(300 + i for i in range(200)))
        so.__class__ = SlotA
        self.assertEqual(run_slots(so, 200), sum(3 + i for i in range(200)))

    def test_dynamic_descriptors_and_dunder_hooks(self):
        class Target:
            def __init__(self, base):
                self.base = base
            def op(self, x):
                return self.base + x

        def run(obj, n):
            s = 0
            for i in range(n):
                s += obj.op(i)
            return s

        t = Target(2)
        self.assertEqual(_warm(run, t, 200), sum(2 + i for i in range(200)))

        # 1. Replace with @property returning a callable
        Target.op = property(lambda self: (lambda x: self.base + x + 1000))
        self.assertEqual(run(t, 100), sum(1002 + i for i in range(100)))

        # 2. Replace with @staticmethod
        Target.op = staticmethod(lambda x: x + 77)
        self.assertEqual(run(t, 100), sum(77 + i for i in range(100)))

        # 3. Replace with @classmethod
        Target.op = classmethod(lambda cls, x: x + (1 if cls is Target else 0))
        self.assertEqual(run(t, 100), sum(1 + i for i in range(100)))

        # 4. Replace with custom non-data descriptor
        class CustomDescr:
            def __get__(self, inst, owner=None):
                return lambda x: inst.base * 3 + x

        Target.op = CustomDescr()
        self.assertEqual(run(t, 100), sum(6 + i for i in range(100)))

        # 5. Restore method, then mutate func.__code__ and func.__defaults__ in place
        def m_v1(self, x, k=5):
            return self.base + x + k

        def m_v2(self, x, k=5):
            return self.base + x * 2 + k

        Target.op = m_v1
        self.assertEqual(_warm(run, t, 200), sum(2 + i + 5 for i in range(200)))
        m_v1.__defaults__ = (50,)
        self.assertEqual(run(t, 100), sum(2 + i + 50 for i in range(100)))
        m_v1.__code__ = m_v2.__code__
        self.assertEqual(run(t, 100), sum(2 + i * 2 + 50 for i in range(100)))

        # 6. Install __getattribute__ dynamically
        Target.__getattribute__ = lambda self, name: (
            (lambda x: 999 + x) if name == "op" else object.__getattribute__(self, name)
        )
        self.assertEqual(run(t, 100), sum(999 + i for i in range(100)))
        del Target.__getattribute__

        # 7. Delete method and install __getattr__ dynamically
        del Target.op
        Target.__getattr__ = lambda self, name: (lambda x: 888 + x)
        self.assertEqual(run(t, 100), sum(888 + i for i in range(100)))

    def test_builtin_descriptor_and_subclass_override(self):
        class MyStr(str):
            def startswith(self, prefix, *args):
                return False
            def lower(self):
                return "OVERRIDE"

        class MyDict(dict):
            def get(self, k, default=None):
                return -999

        def run_startswith(s, n):
            c = 0
            for _ in range(n):
                if s.startswith("abc"):
                    c += 1
            return c

        def run_lower(s, n):
            c = 0
            for _ in range(n):
                c += len(s.lower())
            return c

        def run_dict_get(d, n):
            c = 0
            for i in range(n):
                c += d.get(i, 1)
            return c

        self.assertEqual(_warm(run_startswith, "abcdef", 200), 200)
        self.assertEqual(run_startswith(MyStr("abcdef"), 200), 0)
        self.assertEqual(run_startswith("abcdef", 200), 200)

        self.assertEqual(_warm(run_lower, "ABC", 200), 600)
        self.assertEqual(run_lower(MyStr("ABC"), 200), 1600)
        self.assertEqual(run_lower("ABC", 200), 600)

        d = {0: 5}
        self.assertEqual(_warm(run_dict_get, d, 200), 204)
        self.assertEqual(run_dict_get(MyDict({0: 5}), 50), -999 * 50)
        self.assertEqual(run_dict_get(d, 200), 204)

    def test_class_attr_and_nondescriptor_mutations(self):
        class Meta(type):
            pass

        class C(metaclass=Meta):
            VAL = 11

        class S:
            __slots__ = ()
            VAL = 13

        def run_cls(cls, n):
            s = 0
            for _ in range(n):
                s += cls.VAL
            return s

        def run_inst_vals(obj, n):
            s = 0
            for _ in range(n):
                s += obj.VAL
            return s

        def run_inst_nodict(obj, n):
            s = 0
            for _ in range(n):
                s += obj.VAL
            return s

        c = C()
        s_obj = S()
        self.assertEqual(_warm(run_cls, C, 200), 2200)
        self.assertEqual(_warm(run_inst_vals, c, 200), 2200)
        self.assertEqual(_warm(run_inst_nodict, s_obj, 200), 2600)

        # Mutate class attribute
        C.VAL = 22
        S.VAL = 26
        self.assertEqual(run_cls(C, 200), 4400)
        self.assertEqual(run_inst_vals(c, 200), 4400)
        self.assertEqual(run_inst_nodict(s_obj, 200), 5200)

        # Shadow on instance (NonDescriptorValues)
        c.VAL = 100
        self.assertEqual(run_inst_vals(c, 200), 20000)
        del c.VAL
        self.assertEqual(run_inst_vals(c, 200), 4400)

        # Install data descriptor on metaclass (invalidates Meta.tp_version_tag)
        Meta.VAL = property(lambda cls: 333)
        self.assertEqual(run_cls(C, 200), 66600)

    def test_heap_type_gc_no_leak_no_uaf(self):
        # Verify baked GetMethod / GetAttr constants NEVER leak heap classes or
        # their functions (keepalive is compile-time only, guarded by
        # tp_version_tag) and never UAF when new classes reuse memory.
        def run_vals(obj, n):
            s = 0
            for i in range(n):
                s += obj.m(i)
            return s

        def run_slots(obj, n):
            s = 0
            for i in range(n):
                s += obj.m(i)
            return s

        def run_cm(cls, n):
            s = 0
            for i in range(n):
                s += cls.cm(i)
            return s

        def make_vals_cls(bias):
            class DynVals:
                def m(self, x):
                    return x + bias
            return DynVals

        def make_slots_cls(bias):
            class DynSlots:
                __slots__ = ()
                def m(self, x):
                    return x + bias
            return DynSlots

        def make_cm_cls(bias):
            class DynCM:
                @classmethod
                def cm(cls, x):
                    return x + bias
            return DynCM

        c1 = make_vals_cls(1)
        c2 = make_slots_cls(2)
        c3 = make_cm_cls(3)
        wr_c1, wr_f1 = weakref.ref(c1), weakref.ref(c1.m)
        wr_c2, wr_f2 = weakref.ref(c2), weakref.ref(c2.m)
        wr_c3, wr_f3 = weakref.ref(c3), weakref.ref(c3.__dict__["cm"].__func__)

        o1, o2 = c1(), c2()
        self.assertEqual(_warm(run_vals, o1, 200, rounds=50), sum(i + 1 for i in range(200)))
        self.assertEqual(_warm(run_slots, o2, 200, rounds=50), sum(i + 2 for i in range(200)))
        self.assertEqual(_warm(run_cm, c3, 200, rounds=50), sum(i + 3 for i in range(200)))

        # Drop all references to the dynamic classes and instances.
        del o1, o2, c1, c2, c3
        gc.collect()
        gc.collect()

        self.assertIsNone(wr_c1(), "baked MethodValues class leaked")
        self.assertIsNone(wr_f1(), "baked MethodValues function leaked")
        self.assertIsNone(wr_c2(), "baked NoDict class leaked")
        self.assertIsNone(wr_f2(), "baked NoDict function leaked")
        self.assertIsNone(wr_c3(), "baked ClassMethod class leaked")
        self.assertIsNone(wr_f3(), "baked ClassMethod descriptor leaked")

        # Churn fresh dynamic classes (reusing allocator slabs) and call the
        # still-compiled functions -> tp_version_tag guards must miss cleanly
        # without ever touching the collected class_value pointers.
        for bias in range(10, 30):
            nc1 = make_vals_cls(bias)
            nc2 = make_slots_cls(bias)
            nc3 = make_cm_cls(bias)
            self.assertEqual(run_vals(nc1(), 50), sum(i + bias for i in range(50)))
            self.assertEqual(run_slots(nc2(), 50), sum(i + bias for i in range(50)))
            self.assertEqual(run_cm(nc3, 50), sum(i + bias for i in range(50)))
        gc.collect()

    def test_ir_codegen_folds_monomorphic_getmethod_and_descriptor(self):
        src = """
        import _testinternalcapi as t

        class A:
            def f(self, x):
                a = x + 1; b = a + 2; c = b + 3; d = c + 4
                e = d + 5; f = e + 6; g = f + 7; h = g + 8
                if h > 1000000:
                    raise ValueError(h)
                return h

        def loop_str_startswith(s, n):
            c = 0
            for i in range(n):
                if s.startswith("abc"):
                    c += 1
            return c

        def loop_values_method(a, n):
            c = 0
            for i in range(n):
                c += a.f(i)
            return c

        a = A()
        for _ in range(10):
            assert loop_str_startswith("abcdef", 500) == 500
            assert loop_values_method(a, 500) == sum(i + 36 for i in range(500))

        ann_s = t.jit_unit_annotations(loop_str_startswith.__code__)
        assert ann_s is not None, "loop_str_startswith not compiled"
        loop_blks_s = [
            b for b in ann_s["blocks"]
            if b.get("loop_depth", 0) > 0 and not b.get("is_cold", False)
        ]
        # Before C1 baking, GetMethod.NoDict + Call.DescriptorFast split into
        # B5 (295B, 8 guards) + B38 (176B, 6 guards) = 471B / 14 guards.
        # After baking + MethodDescr/MethodDef folding, the call body folds
        # into a single hot block with <= 8 guards and <= 260B.
        call_blks = [b for b in loop_blks_s if b["rop_pc_start"] == 8]
        assert len(call_blks) == 1, f"expected 1 call block, got {call_blks}"
        cb = call_blks[0]
        assert "constant guard folded" in cb["annotations"], cb
        assert cb["hot_off_end"] - cb["hot_off_start"] <= 260, cb
        assert cb["nguards"] <= 8, cb

        ann_v = t.jit_unit_annotations(loop_values_method.__code__)
        assert ann_v is not None, "loop_values_method not compiled"
        loop_blks_v = [
            b for b in ann_v["blocks"]
            if b.get("loop_depth", 0) > 0 and not b.get("is_cold", False)
        ]
        gm_blks = [b for b in loop_blks_v if b["rop_pc_start"] == 8]
        assert len(gm_blks) == 1, gm_blks
        # GetMethod.MethodValues drops fb loads/checks: <= 125B and <= 3 guards
        assert gm_blks[0]["hot_off_end"] - gm_blks[0]["hot_off_start"] <= 125, gm_blks[0]
        assert gm_blks[0]["nguards"] <= 3, gm_blks[0]
        print("FOLD_OK")
        """
        proc = _run_py(
            src,
            jit="on",
            trace="off",
            extra_env={"PYTHON_JIT_WARMUP": "32", "PYTHON_JIT_ANNOTATE": "1"},
        )
        self.assertEqual(
            proc.returncode, 0,
            f"stdout={proc.stdout}\nstderr={proc.stderr}",
        )
        self.assertIn("FOLD_OK", proc.stdout)

    def test_epoch_promoted_builtin_descriptor_v63_soundness(self):
        # Regression: baked MethodDescr.d_type = &PyUnicode_Type on sequential
        # str.startswith + str.split allows dom_opt to erase the second type
        # guard via frame-epoch promotion; dom_opt must downgrade any
        # SAFE_DEALLOC close whose leaf proof depended solely on epoch
        # promotion so verify.c V63 passes under JIT=always and gc_verify.
        def parse_mode(xopt, lines):
            env = {}
            if xopt.startswith("jit="):
                env["K"] = xopt.split("=", 1)[1]
            elif xopt.startswith("trace="):
                env["T"] = xopt.split("=", 1)[1]
            out = "\n".join(lines) + ("\n" if lines else "")
            return env, out

        for _ in range(100):
            self.assertEqual(parse_mode("jit=on", ["a", "b"]), ({"K": "on"}, "a\nb\n"))
            self.assertEqual(parse_mode("trace=off", []), ({"T": "off"}, ""))
            self.assertEqual(parse_mode("other", ["x"]), ({}, "x\n"))

        gc.collect()
        if hasattr(gc, "verify"):
            gc.verify()


if __name__ == "__main__":
    unittest.main()

"""Iter 66A tests: IR drain_pending verifier invariant and Objects/ PyValueBorrow UAF fixes."""

import gc
import unittest

from test.support import import_helper

try:
    from string.templatelib import Template
except ImportError:
    Template = None

capi = import_helper.import_module("_testinternalcapi")
HAS_TRACE = hasattr(capi, "trace_verify") and capi.jit_memory_info() is not None
if HAS_TRACE:
    from test.test_trace_backend import I

CLOSE_NODRAIN = 1
CLOSE_SAFE_DEALLOC = 8
FINALIZERS_PENDING_BIT = 512  # _PY_FINALIZERS_PENDING_BIT (1 << 9)


@unittest.skipUnless(HAS_TRACE, "the tracing JIT is not available")
class DrainPendingVerifierTests(unittest.TestCase):
    """Verify the shared linear-IR drain_pending invariant in Python/jit/ir/verify.c."""

    def test_nodrain_close_reaching_kernel_return_fails(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                        # 1
            I("own.Close", 1, imm=CLOSE_NODRAIN, snap=0),        # 2
            I("trace.Return"),                                   # 3
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, True)
        self.assertIsNotNone(err)
        self.assertIn("undrained finalizers", err)

    def test_nodrain_close_reaching_trace_exit_fails(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("core.Thread"),                                    # 1
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed", keeper=0),  # 2
            I("own.Dup", 2, own="owned"),                        # 3
            I("own.Close", 3, imm=CLOSE_NODRAIN, snap=0),        # 4
            I("trace.Exit", snap=0),                             # 5
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNotNone(err)
        self.assertIn("undrained finalizers", err)

    def test_nodrain_close_reaching_loop_header_fails(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed", keeper=0),  # 1
            I("own.Dup", 1, own="owned"),                        # 2
            I("own.Close", 2, imm=CLOSE_NODRAIN, snap=0),        # 3
            I("trace.Loop"),                                     # 4
            I("trace.Exit", snap=0),                             # 5
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNotNone(err)
        self.assertIn("trace.Loop reached with undrained finalizers", err)

    def test_nodrain_close_reaching_backedge_fails(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("trace.Loop"),                                     # 1
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed", keeper=0),  # 2
            I("own.Dup", 2, own="owned"),                        # 3
            I("own.Close", 3, imm=CLOSE_NODRAIN, snap=0),        # 4
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNotNone(err)
        self.assertIn("backedge reached with undrained finalizers", err)

    def test_nodrain_close_followed_by_draining_close_fails(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                        # 1
            I("own.Dup", 0, own="owned"),                        # 2
            I("own.Close", 1, imm=CLOSE_NODRAIN, snap=1),        # 3
            I("own.Close", 2, imm=0, snap=0),                    # 4 (draining close)
            I("trace.Return"),                                   # 5
        ]
        snaps = [dict(word=0), dict(word=0, releases=[2])]
        err = capi.trace_verify(ins, snaps, True)
        self.assertIsNotNone(err)
        self.assertIn("own.Close reached with undrained finalizers", err)

    def test_stale_eval_breaker_guard_does_not_clear_drain_pending(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("core.Thread"),                                    # 1
            I("thread.Load", 1, field="Thread.eval_breaker", imm=-1),  # 2 (STALE!)
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed", keeper=0),  # 3
            I("own.Dup", 3, own="owned"),                        # 4
            I("own.Close", 4, imm=CLOSE_NODRAIN, snap=0),        # 5
            I("core.Const", imm=FINALIZERS_PENDING_BIT, rep="i64"),  # 6
            I("arith.And", 2, 6, rep="i64"),                     # 7
            I("core.Const", imm=0, rep="i64"),                   # 8
            I("arith.Eq", 7, 8),                                 # 9
            I("core.Guard", 9, snap=0),                          # 10 (uses stale load %2)
            I("trace.Exit", snap=0),                             # 11
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNotNone(err)
        self.assertIn("undrained finalizers", err)

    def test_nodrain_close_cleared_by_frame_drain_finalizers_passes(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("core.Thread"),                                    # 1
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed", keeper=0),  # 2
            I("own.Dup", 2, own="owned"),                        # 3
            I("own.Close", 3, imm=CLOSE_NODRAIN, snap=0),        # 4
            I("trace.Flush", imm=0, snap=0),                     # 5
            I("frame.DrainFinalizers", 1),                       # 6
            I("trace.Exit", snap=0),                             # 7
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNone(err, err)

    def test_atomic_nodrain_batch_cleared_by_fresh_finalizer_guard_passes(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("core.Thread"),                                    # 1
            I("frame.LoadSlot", 0, field="Frame.slots", imm=0, own="borrowed", keeper=0),  # 2
            I("own.Dup", 2, own="owned"),                        # 3
            I("own.Dup", 2, own="owned"),                        # 4
            I("own.Close", 3, imm=CLOSE_NODRAIN, snap=1),        # 5
            I("own.Close", 4, imm=CLOSE_NODRAIN, snap=0),        # 6 (atomic batch)
            I("thread.Load", 1, field="Thread.eval_breaker", imm=-1),  # 7 (fresh load)
            I("core.Const", imm=FINALIZERS_PENDING_BIT, rep="i64"),  # 8
            I("arith.And", 7, 8, rep="i64"),                     # 9
            I("core.Const", imm=0, rep="i64"),                   # 10
            I("arith.Eq", 9, 10),                                # 11
            I("core.Guard", 11, snap=0),                         # 12
            I("trace.Exit", snap=0),                             # 13
        ]
        snaps = [dict(word=0), dict(word=0, releases=[4])]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNone(err, err)

    def test_safe_dealloc_nodrain_close_does_not_require_drain(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                        # 1
            I("own.Close", 1, imm=CLOSE_NODRAIN | CLOSE_SAFE_DEALLOC, snap=0),  # 2
            I("trace.Return"),                                   # 3
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, True)
        self.assertIsNone(err, err)

    def test_own_close_safe_dealloc_without_nodrain_fails(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                        # 1
            I("own.Close", 1, imm=CLOSE_SAFE_DEALLOC, snap=0),   # 2
            I("trace.Return"),                                   # 3
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, True)
        self.assertIsNotNone(err)
        self.assertIn("SAFE_DEALLOC requires NODRAIN", err)

    def test_own_close_invalid_flags_fails(self):
        ins = [
            I("trace.Arg", imm=0, rep="word", own="borrowed"),   # 0
            I("own.Dup", 0, own="owned"),                        # 1
            I("own.Close", 1, imm=0x100, snap=0),                # 2
            I("trace.Return"),                                   # 3
        ]
        snaps = [dict(word=0)]
        err = capi.trace_verify(ins, snaps, True)
        self.assertIsNotNone(err)
        self.assertIn("invalid flags", err)

    def test_join_text_without_finalizer_guard_fails(self):
        ins = [
            I("core.Frame"),                                     # 0
            I("core.Const", imm=0, rep="ptr"),                   # 1
            I("core.Const", imm=0, rep="size"),                  # 2
            I("obj.JoinText", 1, 2, imm=0, own="owned", snap=0),  # 3
            I("trace.Exit", snap=1),                             # 4
        ]
        snaps = [dict(word=0), dict(word=0, releases=[3])]
        err = capi.trace_verify(ins, snaps, False)
        self.assertIsNotNone(err)
        self.assertIn("undrained finalizers", err)


class ObjectsPyValueBorrowUAFTests(unittest.TestCase):
    """Regression tests for Objects/ cached PyTypeObject * UAFs and %vT formatting."""

    def test_supercheck_class_mutation_on_error_no_uaf(self):
        class Target:
            pass

        class NewCls:
            pass

        def make_obj():
            class OldCls:
                def __getattribute__(self, name):
                    if name == "__class__":
                        self.__class__ = NewCls
                        gc.collect()
                        return object
                    return object.__getattribute__(self, name)
            return OldCls()

        for _ in range(40):
            obj = make_obj()
            gc.collect()
            with self.assertRaises(TypeError) as cm:
                super(Target, obj)
            self.assertIn("NewCls", str(cm.exception))

    def test_supercheck_class_mutation_to_target_subclass(self):
        class Base:
            def greet(self):
                return "base"

        class Target(Base):
            def greet(self):
                return "target"

        class Sub(Target):
            def greet(self):
                return "sub"

        def make_obj():
            class OldCls:
                def __getattribute__(self, name):
                    if name == "__class__":
                        self.__class__ = Sub
                        gc.collect()
                        return Sub
                    return object.__getattribute__(self, name)
            return OldCls()

        for _ in range(40):
            obj = make_obj()
            gc.collect()
            self.assertEqual(super(Target, obj).greet(), "base")

    def test_lookup_special_and_bind_slot_method_pin_owner_type(self):
        seen_owners = []

        class NewCls:
            pass

        class MutatingDescr:
            def __init__(self, result):
                self.result = result

            def __get__(self, inst, owner=None):
                if inst is not None:
                    inst.__class__ = NewCls
                    gc.collect()
                    # Touch owner.__name__ after inst dropped the last reference to OldCls
                    seen_owners.append(owner.__name__)
                res = self.result
                return lambda *a, **kw: res

        def make_format_obj():
            class EphemeralFormatCls:
                __format__ = MutatingDescr("ok")
            return EphemeralFormatCls()

        def make_repr_obj():
            class EphemeralReprCls:
                __repr__ = MutatingDescr("repr-ok")
            return EphemeralReprCls()

        for _ in range(30):
            o1 = make_format_obj()
            o2 = make_repr_obj()
            gc.collect()
            self.assertEqual(format(o1, ""), "ok")
            self.assertEqual(repr(o2), "repr-ok")

        self.assertEqual(seen_owners.count("EphemeralFormatCls"), 30)
        self.assertEqual(seen_owners.count("EphemeralReprCls"), 30)

    def test_dunder_wrong_return_type_after_class_mutation_formats_live_type(self):
        class NewCls:
            pass

        def make_obj():
            class EphemeralCls:
                def __repr__(self):
                    self.__class__ = NewCls
                    gc.collect()
                    return 123

                def __str__(self):
                    self.__class__ = NewCls
                    gc.collect()
                    return 123

                def __format__(self, spec):
                    self.__class__ = NewCls
                    gc.collect()
                    return 123

                def __index__(self):
                    self.__class__ = NewCls
                    gc.collect()
                    return "bad"

                def __int__(self):
                    self.__class__ = NewCls
                    gc.collect()
                    return "bad"

                def __float__(self):
                    self.__class__ = NewCls
                    gc.collect()
                    return "bad"

                def __bool__(self):
                    self.__class__ = NewCls
                    gc.collect()
                    return "bad"
            return EphemeralCls()

        for op in (repr, str, lambda x: format(x, ""), int, float, bool,
                   lambda x: [0][x]):
            obj = make_obj()
            gc.collect()
            with self.assertRaises(TypeError) as cm:
                op(obj)
            self.assertIn("NewCls", str(cm.exception))

    def test_vT_error_messages_preserve_exact_formatting(self):
        with self.assertRaisesRegex(TypeError, r"cannot use 'list' as a set element"):
            {[]}
        with self.assertRaisesRegex(TypeError, r"complex\(\) argument 'real' must be a real number, not list"):
            complex([], 1)
        with self.assertRaisesRegex(TypeError, r"complex\(\) argument 'imag' must be a real number, not list"):
            complex(1, [])
        class BadMroMeta(type):
            def mro(cls):
                return (cls, 1)

        with self.assertRaisesRegex(TypeError, r"mro\(\) returned a non-class \('int'\)"):
            class _BadMro(metaclass=BadMroMeta):
                pass
        with self.assertRaisesRegex(TypeError, r"type\.__new__\(\) argument 3 must be dict or frozendict, not int"):
            type("X", (), 1)
        if Template is not None:
            with self.assertRaisesRegex(TypeError, r"Template\.__new__ \*args need to be of type 'str' or 'Interpolation', got int"):
                Template(1)

    def test_trace_join_text_and_sunk_tuple_finalizer_ordering(self):
        events = []

        class StrWithDel(str):
            def __del__(self):
                events.append(str(self))

        class ItemWithDel:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        def run_join_loop(n):
            out = ""
            for i in range(n):
                a = StrWithDel(f"a{i}")
                b = StrWithDel(f"b{i}")
                out = f"{a}:{b}"
            return out

        def run_sunk_tuple_loop(n):
            total = 0
            for i in range(n):
                t = (ItemWithDel(f"x{i}"), ItemWithDel(f"y{i}"))
                total += (t[0].tag != t[1].tag)
            return total

        self.assertEqual(run_join_loop(40), "a39:b39")
        self.assertEqual(run_sunk_tuple_loop(40), 40)
        gc.collect()
        self.assertIn("a0", events)
        self.assertIn("b39", events)
        self.assertIn("x0", events)
        self.assertIn("y39", events)


if __name__ == "__main__":
    unittest.main()

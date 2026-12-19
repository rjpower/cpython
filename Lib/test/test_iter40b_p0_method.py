"""Behavioral regression tests for Method-JIT P0/P1 soundness fixes.

Covers:
- Snapshot-plan ownership reclaim across shape-append barriers in chained
  attribute/local assignments (`self.text = text = src.text`)
- Stale heap-class attribute/property/method feedback `class_value` pointers
  after class deletion and GC before caller compilation/inlining
- Closure cell and freevar refcount preservation across megamorphic/miss-copy
  calls, `*args`/`**kwargs` calls, keyword calls, and bound-method calls
- `frame->instr_ptr` / `f_lineno` accuracy on observed frame retirement
  (implicit and explicit return) and `tracemalloc` freelist allocations
- Binary operator temporary operand retirement order (RHS before LHS) and
  PEA-scalarized container reverse-order deferred-drain finalization
"""

import gc
import inspect
import itertools
import sys
import tracemalloc
import unittest
import weakref

try:
    import _testcapi
except ImportError:
    _testcapi = None


class MethodJitSoundnessTests(unittest.TestCase):
    # ---- Snapshot-plan ownership reclaim across chained assignment ----

    def test_chained_attr_local_assignment_ownership_reclaim(self):
        events = []

        class Tracked:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        class Source:
            def __init__(self, payload):
                self.text = payload
                self.indentwidth = 4
                self.tabwidth = 8
                self.context_use_ps1 = False

        class Parser:
            def __init__(self, src, index):
                self.src = src
                self.text = text = src.text
                self.indentwidth = src.indentwidth
                self.tabwidth = src.tabwidth
                self.context_use_ps1 = src.context_use_ps1
                self.stopatindex = index
                self.rawtext = str(text.tag)
                self.bracketing = [(0, 0), (len(self.rawtext), 0)]
                self.isopener = [False, False]

        # Warm up shape transitions, chained temp ownership transfer, and
        # subsequent temp-slot reuse across multiple fresh Parser instances.
        for i in range(600):
            payload = Tracked(i)
            wr = weakref.ref(payload)
            src = Source(payload)
            del payload
            p = Parser(src, f"{i}.0")
            self.assertIs(p.text, src.text)
            self.assertEqual(p.rawtext, str(i))
            del p, src
            self.assertIsNone(wr())

        self.assertEqual(len(events), 600)

    # ---- Stale feedback class_value after heap-class modification / GC ----

    def test_stale_class_attr_feedback_after_heap_class_gc(self):
        def read_attr(obj):
            return obj.val

        def read_prop(obj):
            return obj.prop

        def call_meth(obj, x):
            return obj.meth(x)

        def make_ephemeral_class(seed):
            class Ephemeral:
                val = f"ephemeral-attr-{seed}" * 4

                @property
                def prop(self):
                    return seed + 1

                def meth(self, x):
                    return x + seed

            return Ephemeral

        # Populate attribute, property, and method feedback with heap classes
        # whose class attributes/descriptors will be freed on GC.
        for seed in range(25):
            cls = make_ephemeral_class(seed)
            inst = cls()
            for _ in range(120):
                self.assertTrue(read_attr(inst).startswith("ephemeral-attr-"))
                self.assertEqual(read_prop(inst), seed + 1)
                self.assertEqual(call_meth(inst, 5), 5 + seed)
            del inst, cls
            gc.collect()

        # Now compile/warm callers that may inline the helpers whose feedback
        # still carries stale pointers from the collected heap classes.
        class Stable:
            val = "stable-value"

            @property
            def prop(self):
                return 99

            def meth(self, x):
                return x * 2

        def caller(obj, x):
            return (read_attr(obj), read_prop(obj), call_meth(obj, x))

        stable = Stable()
        for i in range(500):
            self.assertEqual(caller(stable, i), ("stable-value", 99, i * 2))

    # ---- Closure cell / freevar refcount preservation across call shapes ----

    def test_closure_cells_no_leak_across_call_paths(self):
        class Payload:
            pass

        def make_closure_a(val):
            return lambda x, y=1: (val, x, y)

        def make_closure_b(val):
            def inner(x, y=2):
                return (val, x, y)
            return inner

        def make_closure_c(val):
            def inner(x, y=3):
                return (val, x, y)
            return inner

        def make_closure_d(val):
            def inner(x, y=4):
                return (val, x, y)
            return inner

        def dispatch_direct(fns, arg):
            out = 0
            for fn in fns:
                _, x, y = fn(arg)
                out += x + y
            return out

        def dispatch_kw(fns, arg):
            out = 0
            for fn in fns:
                _, x, y = fn(x=arg, y=5)
                out += x + y
            return out

        def dispatch_ex(fns, args, kwargs):
            out = 0
            for fn in fns:
                _, x, y = fn(*args, **kwargs)
                out += x + y
            return out

        weakrefs = []
        for _ in range(30):
            objs = [Payload() for _ in range(4)]
            weakrefs.extend(weakref.ref(o) for o in objs)
            fns = [
                make_closure_a(objs[0]),
                make_closure_b(objs[1]),
                make_closure_c(objs[2]),
                make_closure_d(objs[3]),
            ]
            del objs
            for _ in range(25):
                self.assertEqual(dispatch_direct(fns, 10), 50)
                self.assertEqual(dispatch_kw(fns, 10), 60)
                self.assertEqual(dispatch_ex(fns, (10,), {"y": 7}), 68)
            del fns

        gc.collect()
        alive = [r for r in weakrefs if r() is not None]
        self.assertEqual(alive, [])

    def test_itertools_zip_mortal_items_release_promptly(self):
        events = []

        class Tracked:
            def __init__(self, idx):
                self.idx = idx

            def __del__(self):
                events.append(self.idx)

        def consume():
            def gen():
                for i in range(3):
                    yield Tracked(i)

            for item in zip(gen()):
                self.assertEqual(len(item), 1)
                del item

        for _ in range(20):
            events.clear()
            consume()
            self.assertEqual(events, [0, 1, 2])

    # ---- frame->instr_ptr / f_lineno on observed return & tracemalloc ----

    def test_observed_frame_lineno_after_implicit_and_explicit_return(self):
        captured = []

        def capture():
            captured.append(sys._getframe(1))

        def implicit_return(flag):
            capture()
            if flag:
                x = 1
                return x

        def explicit_return():
            capture()
            return 42

        implicit_lines, implicit_start = inspect.getsourcelines(implicit_return)
        implicit_end = implicit_start + len(implicit_lines) - 1
        explicit_lines, explicit_start = inspect.getsourcelines(explicit_return)
        explicit_ret_line = explicit_start + len(explicit_lines) - 1

        for _ in range(100):
            captured.clear()
            self.assertIsNone(implicit_return(False))
            self.assertEqual(len(captured), 1)
            # Implicit return must not stay stuck on the `capture()` line.
            self.assertEqual(captured[0].f_lineno, implicit_start + 2)
            captured.clear()
            self.assertEqual(explicit_return(), 42)
            self.assertEqual(captured[0].f_lineno, explicit_ret_line)
            # Explicit taken return must record the `return x` line.
            captured.clear()
            self.assertEqual(implicit_return(True), 1)
            self.assertEqual(captured[0].f_lineno, implicit_end)

    def test_tracemalloc_freelist_allocation_records_exact_line(self):
        def alloc_and_reuse_list():
            tmp = []
            tmp = None
            return []

        def alloc_and_reuse_dict():
            tmp = {}
            tmp = None
            return {}

        def alloc_and_reuse_set():
            tmp = set()
            tmp = None
            return set()

        # Warm up JIT compilation before enabling tracemalloc.
        for _ in range(400):
            x = alloc_and_reuse_list()
            y = alloc_and_reuse_dict()
            z = alloc_and_reuse_set()
            del x, y, z

        list_line = inspect.getsourcelines(alloc_and_reuse_list)[1] + 3
        dict_line = inspect.getsourcelines(alloc_and_reuse_dict)[1] + 3
        set_line = inspect.getsourcelines(alloc_and_reuse_set)[1] + 3

        was_tracing = tracemalloc.is_tracing()
        if not was_tracing:
            tracemalloc.start()
        try:
            # Clear pre-start freelist entries so each helper allocates a
            # traced block, returns it to the freelist, and reuses it on a
            # distinct line.
            gc.collect()
            for _ in range(20):
                lst = alloc_and_reuse_list()
                dct = alloc_and_reuse_dict()
                st = alloc_and_reuse_set()

                tb_lst = tracemalloc.get_object_traceback(lst)
                tb_dct = tracemalloc.get_object_traceback(dct)
                tb_st = tracemalloc.get_object_traceback(st)

                self.assertIsNotNone(tb_lst)
                self.assertEqual(tb_lst[0].lineno, list_line)
                self.assertIsNotNone(tb_dct)
                self.assertEqual(tb_dct[0].lineno, dict_line)
                self.assertIsNotNone(tb_st)
                self.assertEqual(tb_st[0].lineno, set_line)
        finally:
            if not was_tracing:
                tracemalloc.stop()

    # ---- Binary operand retirement & PEA container finalizer ordering ----

    def test_binary_temp_operands_retire_rhs_before_lhs(self):
        ledger = []

        class Operand:
            def __init__(self, name):
                self.name = name

            def __add__(self, other):
                ledger.append("add")
                return 123456

            def __sub__(self, other):
                ledger.append("sub")
                return 654321

            def __del__(self):
                ledger.append(self.name)

        def run_add():
            res = Operand("left") + Operand("right")
            ledger.append(("done", res))
            return res

        def run_sub():
            res = Operand("left") - Operand("right")
            ledger.append(("done", res))
            return res

        for _ in range(100):
            ledger.clear()
            self.assertEqual(run_add(), 123456)
            self.assertEqual(ledger, ["add", "right", "left", ("done", 123456)])

            ledger.clear()
            self.assertEqual(run_sub(), 654321)
            self.assertEqual(ledger, ["sub", "right", "left", ("done", 654321)])

    def test_pea_container_reverse_deferred_finalizer_order(self):
        events = []

        class First:
            def __del__(self):
                events.append("first")

        class Second:
            def __init__(self, first_wr):
                self.first_wr = first_wr

            def __del__(self):
                # Under container tp_dealloc, all elements are decref'd in
                # reverse order before queued finalizers drain, so `Second`
                # runs before `First`.
                events.append(("second", self.first_wr() is None))

        def retire_list():
            a = First()
            wr = weakref.ref(a)
            b = Second(wr)
            items = [a, b]
            del a, b
            del items

        def retire_tuple():
            a = First()
            wr = weakref.ref(a)
            b = Second(wr)
            items = (a, b)
            del a, b
            del items

        for _ in range(150):
            events.clear()
            retire_list()
            self.assertEqual(events, [("second", False), "first"])

            events.clear()
            retire_tuple()
            self.assertEqual(events, [("second", False), "first"])

        if _testcapi is not None and hasattr(_testcapi, "HeapCTypeWithDel"):
            legacy_events = []

            class Logged:
                def __del__(self):
                    legacy_events.append("logged")

            class Legacy(_testcapi.HeapCTypeWithDel):
                def _del_callback(self):
                    legacy_events.append("legacy")

            def retire_legacy_list():
                items = [Legacy(), Logged()]
                del items

            for _ in range(150):
                legacy_events.clear()
                retire_legacy_list()
                self.assertEqual(legacy_events, ["logged", "legacy"])


if __name__ == "__main__":
    unittest.main()

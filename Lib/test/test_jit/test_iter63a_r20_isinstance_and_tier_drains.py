"""Iter 63A regression & contract tests for Round-20 CRITICAL/P0 bugs:

1. CRITICAL UAF — isinstance() stale borrowed PyTypeObject* (Opus R20-01):
   - object_recursive_isinstance_value() reloads Py_TYPE(inst) on every
     tuple/union iteration after custom __instancecheck__ so reassigning
     inst.__class__ (and collecting the old heap class) neither reads stale
     type pointers nor dereferences freed memory.

2. Mode-1 inline_vframe.c per-close drain ordering (Opus R20-02 / Neon R20-1,
   Opus R20-03 / Neon R20-2, Opus R20-04):
   - _PyMethodInline_CloseChainWithDrains() emits a cold drain-and-materialize
     guard between every potentially-finalizing _PyJIT_CLOSE_NODRAIN close and
     any remaining closes or pending publish across inl_retire_builtin_result,
     iwc_expand_close_run, iwc_emit_owned_branch_arms, and
     inl_expand_attrwrite_slot.

3. Trace-JIT _PyTrace_Exit() drain-before-releases (Opus R20-03):
   - _PyTrace_Exit() drains pending finalizers BEFORE closing info->releases
     so Trace-JIT exits never batch earlier NODRAIN closes with release-list
     closes (fixing `lb.pop() == la.pop()`, `in`, `is`, `if is`).

4. Frame retirement per-local drain ordering (Neon R20-6):
   - _PyRop_RetireFixed_inline(), Method-JIT wc_expand_retire_fixed(),
     Mode-1 inl_emit_owned_return(), and Trace-JIT retire_virtual()/retire_level()
     drain between retiring locals so earlier local finalizers observe lower
     locals still alive across interpreter, Mode-0, Mode-1, Method-JIT, and
     Trace-JIT while preserving PEA (pea_tuples=1).

5. list.sort() key teardown mutation guard (Opus R20-05):
   - list_sort_impl() drains key finalizers via _PyValue_XCloseDraining() on
     both normal and error paths so a key __del__ mutating the list raises
     ValueError("list modified during sort").
"""

import gc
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


class TestR20IsinstanceStaleTypeReload(unittest.TestCase):
    """Fix 1 (Opus R20-01): reload Py_TYPE(inst) across tuple/union elements."""

    def test_isinstance_tuple_class_reassignment_in_instancecheck(self):
        class P1:
            pass

        class P2:
            pass

        class MC(type):
            def __instancecheck__(cls, inst):
                inst.__class__ = P2
                return False

        class C(metaclass=MC):
            pass

        x = P1()
        self.assertTrue(isinstance(x, (C, P2)))
        self.assertIs(type(x), P2)

        y = P1()
        self.assertFalse(isinstance(y, (C, P1)))
        self.assertIs(type(y), P2)

    def test_isinstance_union_class_reassignment_in_instancecheck(self):
        class P1:
            pass

        class P2:
            pass

        class MC(type):
            def __instancecheck__(cls, inst):
                inst.__class__ = P2
                return False

        class C(metaclass=MC):
            pass

        x = P1()
        self.assertTrue(isinstance(x, C | P2))
        self.assertIs(type(x), P2)

        y = P1()
        self.assertFalse(isinstance(y, C | P1))
        self.assertIs(type(y), P2)

    def test_isinstance_dynamic_heap_class_collected_during_instancecheck(self):
        class P2:
            pass

        class MC(type):
            def __instancecheck__(cls, inst):
                inst.__class__ = P2
                gc.collect()
                return False

        class C(metaclass=MC):
            pass

        for _ in range(30):
            P = type("EphemeralP", (), {})
            x = P()
            del P
            self.assertTrue(isinstance(x, (C, P2)))
            self.assertIs(type(x), P2)

            P_miss = type("EphemeralPMiss", (), {})
            y = P_miss()
            del P_miss
            self.assertFalse(isinstance(y, (C, int)))
            self.assertIs(type(y), P2)

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_isinstance_stale_type_all_modes(self):
        source = textwrap.dedent("""\
            import gc

            class P2:
                pass

            class MC(type):
                def __instancecheck__(cls, inst):
                    inst.__class__ = P2
                    gc.collect()
                    return False

            class C(metaclass=MC):
                pass

            def check_tuple(x, a, b):
                return isinstance(x, (a, b))

            def check_union(x, u):
                return isinstance(x, u)

            u_hit = C | P2
            u_miss = C | int
            results = []
            for i in range(60):
                P = type(f"DynP{i}", (), {})
                x = P()
                del P
                r1 = check_tuple(x, C, P2)

                Q = type(f"DynQ{i}", (), {})
                y = Q()
                del Q
                r2 = check_union(y, u_hit)

                R = type(f"DynR{i}", (), {})
                z = R()
                del R
                r3 = check_union(z, u_miss)
                results.append((r1, r2, r3))
            print(len(results), results[-1])
        """)
        _check_all_modes(self, source, expected="60 (True, True, False)")


@unittest.skipUnless(AVAILABLE, "JIT not available")
class TestR20Mode1AndTraceTierDrains(unittest.TestCase):
    """Fixes 2-4: Mode-1 inline_vframe/inline_call & Trace-JIT per-close drains."""

    def test_mode1_builtin_retire_per_close_drain_order(self):
        source = textwrap.dedent("""\
            import weakref

            seen_get = set()
            seen_getattr = set()
            cur = [None]

            class O:
                def __init__(self):
                    self.present_attr = 7

            class D:
                def __init__(self, label):
                    self.label = label
                def __del__(self):
                    w = cur[0]
                    alive = (w is not None and w() is not None)
                    if self.label == "get":
                        seen_get.add(alive)
                    else:
                        seen_getattr.add(alive)

            def inner_get(ld, lk, ldf):
                return ld.pop().get(lk.pop(), ldf.pop())

            def inner_getattr(lo, ldf):
                return getattr(lo.pop(), "present_attr", ldf.pop())

            for _ in range(400):
                inner_get([{1: 10}], [1], [0])
                inner_getattr([O()], [0])

            def caller_get(n):
                for _ in range(n):
                    o = O()
                    cur[0] = weakref.ref(o)
                    ld = [{1: 10, "hold": o}]
                    del o
                    inner_get(ld, [1], [D("get")])

            def caller_getattr(n):
                for _ in range(n):
                    o = O()
                    cur[0] = weakref.ref(o)
                    lo = [o]
                    del o
                    inner_getattr(lo, [D("getattr")])

            caller_get(800)
            caller_getattr(800)
            print(sorted(seen_get), sorted(seen_getattr))
        """)
        _check_all_modes(self, source, expected="[True] [True]")

    def test_multi_operand_cmp_contains_is_add_tier_parity(self):
        source = textwrap.dedent("""\
            import weakref

            seen = {}
            cur = [None]
            tag = [None]

            class O:
                pass

            class D:
                def __del__(self):
                    w = cur[0]
                    seen.setdefault(tag[0], set()).add(
                        w is not None and w() is not None
                    )

            class Box:
                def __init__(self, v):
                    self.v = v
                def __add__(self, other):
                    return 42

            def add_box(la, lb): return lb.pop() + la.pop()
            def eq_ba(la, lb): return lb.pop() == la.pop()
            def in_ba(la, lb): return lb.pop() in la.pop()
            def is_ba(la, lb): return lb.pop() is la.pop()
            def tb_is_ba(la, lb): return 1 if (lb.pop() is la.pop()) else 2

            def mode1_is(la, lb):
                return (lb.pop() is la.pop())

            def mode1_tb_is(la, lb):
                if lb.pop() is la.pop():
                    return 1
                return 2

            def caller_mode1(n):
                acc = 0
                for _ in range(n):
                    tag[0] = "mode1_is"
                    o = O(); cur[0] = weakref.ref(o); lb = [[o]]; del o
                    mode1_is([[D()]], lb)
                    tag[0] = "mode1_tb_is"
                    o = O(); cur[0] = weakref.ref(o); lb = [[o]]; del o
                    acc += mode1_tb_is([[D()]], lb)
                return acc

            FUNCS = [
                ("add_box", add_box),
                ("eq_ba", eq_ba),
                ("in_ba", in_ba),
                ("is_ba", is_ba),
                ("tb_is_ba", tb_is_ba),
            ]
            for name, f in FUNCS:
                for _ in range(300):
                    if name == "add_box":
                        f([Box(1)], [Box(2)])
                    else:
                        f([[1]], [[2]])
            for _ in range(300):
                mode1_is([[1]], [[2]])
                mode1_tb_is([[1]], [[2]])

            def run(n):
                for _ in range(n):
                    for name, f in FUNCS:
                        tag[0] = name
                        o = O()
                        cur[0] = weakref.ref(o)
                        if name == "add_box":
                            lb = [Box(o)]
                            del o
                            f([Box(D())], lb)
                        else:
                            lb = [[o]]
                            del o
                            f([[D()]], lb)

            run(800)
            caller_mode1(800)
            print([(k, sorted(v)) for k, v in sorted(seen.items())])
        """)
        _check_all_modes(
            self,
            source,
            expected=(
                "[('add_box', [True]), ('eq_ba', [True]), ('in_ba', [True]), "
                "('is_ba', [True]), ('mode1_is', [True]), "
                "('mode1_tb_is', [True]), ('tb_is_ba', [True])]"
            ),
        )

    def test_mode1_attrwrite_slot_per_close_drain_order(self):
        source = textwrap.dedent("""\
            import weakref

            seen = set()
            cur = [None]

            class O:
                pass

            class D:
                def __del__(self):
                    w = cur[0]
                    seen.add(w is not None and w() is not None)

            class S:
                __slots__ = ("x", "y")

            def inner(lo, v):
                lo.pop().x = v
                return 1

            for _ in range(400):
                s = S(); s.x = 0; s.y = 0
                inner([s], 1)

            def caller(n):
                total = 0
                for _ in range(n):
                    o = O()
                    cur[0] = weakref.ref(o)
                    s = S(); s.x = D(); s.y = o
                    lo = [s]
                    del o, s
                    total += inner(lo, 5)
                return total

            print(caller(1000), sorted(seen))
        """)
        _check_all_modes(self, source, expected="1000 [True]")

    def test_retire_fixed_and_inlined_return_per_local_drain_order(self):
        source = textwrap.dedent("""\
            import weakref

            seen = {}
            cur = [None]
            tag = [None]

            class O:
                pass

            class D:
                def __del__(self):
                    w = cur[0]
                    seen.setdefault(tag[0], set()).add(
                        w is not None and w() is not None
                    )

            def f_inline(a, b):
                return 0

            def f_mode1(a, b):
                c = b
                d = a
                return 0 if c is not None else len(str(d))

            def f_noinline(a, b):
                try:
                    return 0
                finally:
                    pass

            for _ in range(300):
                f_inline(1, 2)
                f_mode1(1, 2)
                f_noinline(1, 2)

            def driver(n):
                for _ in range(n):
                    for name, fn in (
                        ("inline", f_inline),
                        ("mode1", f_mode1),
                        ("noinline", f_noinline),
                    ):
                        tag[0] = name
                        o = O()
                        cur[0] = weakref.ref(o)
                        xs = [o]
                        del o
                        ys = [D()]
                        fn(xs.pop(), ys.pop())

            driver(800)
            print([(k, sorted(v)) for k, v in sorted(seen.items())])
        """)
        _check_all_modes(
            self,
            source,
            expected="[('inline', [True]), ('mode1', [True]), ('noinline', [True])]",
        )


class TestR20ListSortKeyDrainMutationCheck(unittest.TestCase):
    """Fix 5 (Opus R20-05): list.sort() drains key finalizers before unlock."""

    def test_list_sort_key_del_mutates_list_raises_value_error(self):
        for n in (2, 16, 64):
            with self.subTest(n=n):
                lst = list(range(n))

                class Key:
                    def __init__(self, v):
                        self.v = v

                    def __lt__(self, other):
                        return self.v < other.v

                    def __del__(self):
                        lst.append(999)

                with self.assertRaisesRegex(ValueError, "list modified during sort"):
                    lst.sort(key=Key)

    def test_list_sort_key_del_error_path_drains_while_locked(self):
        lst = [1, 2, 3]
        mutated = []

        class TrackKey:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                mutated.append(len(lst))
                lst.append(999)

        def failing_key(v):
            if v == 3:
                raise RuntimeError("boom")
            return TrackKey(v)

        with self.assertRaises(RuntimeError):
            lst.sort(key=failing_key)
        # Keys 1 and 2 drained during keyfunc_fail while the list was still
        # locked empty (len == 0) before the list was unlocked.
        self.assertEqual(mutated, [0, 1])

    @unittest.skipUnless(AVAILABLE, "JIT not available")
    def test_list_sort_key_del_all_modes(self):
        source = textwrap.dedent("""\
            def trigger():
                lst = [3, 1, 2]
                class Key:
                    def __init__(self, v):
                        self.v = v
                    def __lt__(self, other):
                        return self.v < other.v
                    def __del__(self):
                        lst.append(999)
                try:
                    lst.sort(key=Key)
                except ValueError as e:
                    return str(e)
                return f"NO_ERR:{len(lst)}"

            res = {trigger() for _ in range(300)}
            print(sorted(res))
        """)
        _check_all_modes(self, source, expected="['list modified during sort']")


if __name__ == "__main__":
    unittest.main()

"""Regression tests for Iter 128C:
1. Non-unpack virtualized adjacent-zip (`for pair in zip(seq[:-1], seq[1:]):`)
   with exact CPython `zip_next()` `lz->result` recycling, retention, unwind,
   and cold-materialization parity.
2. Custom-metaclass `isinstance()` fast path using `_Py_TPATTR_PLAIN_INSTANCECHECK`
   (including inside inlined callees, 2-tuple checks, dynamic `__instancecheck__`
   / `__bases__` mutation, custom `__class__` properties, and frame-visibility
   preservation).
3. Method-JIT >64-slot unpack pinning and PEA close-only stub retirement safety.
"""

import abc
import collections
import gc
import sys
import unittest


def _spy_zip_results():
    zs = []
    for o in gc.get_objects():
        if type(o) is zip:
            for r in gc.get_referents(o):
                if (isinstance(r, tuple) and len(r) == 2 and
                        isinstance(r[0], (int, str)) and
                        isinstance(r[1], (int, str))):
                    zs.append((r[0], r[1]))
    return zs


class TestIter128AdjZipNonUnpack(unittest.TestCase):
    def test_adj_zip_basic_and_edge_lengths(self):
        def collect_sums(seq):
            total = 0
            for pair in zip(seq[:-1], seq[1:]):
                total += pair[0] * 3 + pair[1]
            return total

        def collect_strs(seq):
            out = []
            for pair in zip(seq[:-1], seq[1:]):
                out.append(pair[0] + pair[1])
            return out

        for _ in range(40):
            for seq in (
                [],
                (),
                [7],
                (7,),
                [1, 2],
                (1, 2),
                [1, 2, 3],
                (1, 2, 3),
                list(range(25)),
                tuple(range(25)),
            ):
                expected = sum(seq[i] * 3 + seq[i + 1] for i in range(max(0, len(seq) - 1)))
                self.assertEqual(collect_sums(seq), expected)

            for sseq in (
                [],
                (),
                ["a"],
                ("a",),
                ["a", "b", "c", "d", "e"],
                ("a", "b", "c", "d", "e"),
            ):
                expected = [sseq[i] + sseq[i + 1] for i in range(max(0, len(sseq) - 1))]
                self.assertEqual(collect_strs(sseq), expected)

    def test_adj_zip_recycling_and_retention_identity_parity(self):
        # Unretained: even iterations recycle lz->result (same id as iter 0),
        # odd iterations allocate a fresh pair because `pair` still holds
        # lz->result during ForIter.
        def check_unretained(seq):
            first_id = None
            same_as_first = []
            for pair in zip(seq[:-1], seq[1:]):
                pid = id(pair)
                if first_id is None:
                    first_id = pid
                same_as_first.append(pid == first_id)
            return same_as_first

        # Retained: retaining iter 0 keeps lz->result refcnt >= 2 so it is
        # never mutated or reused while retained; once deleted, recycling resumes.
        def check_retained_then_released(seq):
            saved = None
            captured = False
            saved_id = None
            seen_ids = []
            saved_snap = None
            for pair in zip(seq[:-1], seq[1:]):
                if not captured:
                    saved = pair
                    saved_id = id(pair)
                    captured = True
                seen_ids.append((id(pair) == saved_id, pair[0], pair[1]))
                if pair[0] == 3:
                    saved_snap = (saved[0], saved[1])
                    saved = None
            return saved_snap, seen_ids

        for seq in (list(range(10)), tuple(range(10)), ["a", "b", "c", "d", "e", "f", "g", "h"]):
            for _ in range(40):
                flags = check_unretained(seq)
                self.assertEqual(
                    flags,
                    [(i % 2 == 0) for i in range(len(seq) - 1)],
                )

        seq_int = list(range(8))
        for _ in range(40):
            snap, info = check_retained_then_released(seq_int)
            self.assertEqual(snap, (0, 1))
            # Iter 0: saved_id; iters 1..4: fresh (saved held until end of iter 3,
            # and on iter 4? No: saved=None ran at end of iter 3 while pair was
            # fresh (3,4), so at start of iter 4 lz->result has refcnt == 1 and
            # IS recycled!).
            self.assertTrue(info[0][0])
            self.assertFalse(info[1][0])
            self.assertFalse(info[2][0])
            self.assertFalse(info[3][0])
            self.assertTrue(info[4][0])
            self.assertFalse(info[5][0])
            self.assertTrue(info[6][0])
            self.assertEqual([(a, b) for _, a, b in info], [(i, i + 1) for i in range(7)])

    def test_adj_zip_bpe_counter_pattern(self):
        def count_pairs(words):
            stats = collections.Counter()
            for piece in words:
                for pair in zip(piece[:-1], piece[1:]):
                    stats[pair] += 1
            return stats

        words = [
            [116, 104, 101, 32, 116, 104, 101],
            [104, 101, 114, 101],
            [42],
            [],
            [116, 104],
        ]
        expected = collections.Counter(
            (p[i], p[i + 1]) for p in words for i in range(max(0, len(p) - 1))
        )
        for _ in range(50):
            self.assertEqual(count_pairs(words), expected)

    def test_adj_zip_break_return_and_exception_unwind(self):
        def f_break(seq, stop_at):
            acc = []
            for pair in zip(seq[:-1], seq[1:]):
                if pair[0] == stop_at:
                    break
                acc.append(pair)
            return acc

        def f_return(seq, stop_at):
            for pair in zip(seq[:-1], seq[1:]):
                if pair[0] == stop_at:
                    return pair
            return None

        def f_raise(seq, fail_at):
            s = 0
            for pair in zip(seq[:-1], seq[1:]):
                if pair[0] == fail_at:
                    raise ValueError(pair)
                s += pair[0] + pair[1]
            return s

        seq = list(range(12))
        for _ in range(40):
            self.assertEqual(f_break(seq, 5), [(i, i + 1) for i in range(5)])
            self.assertEqual(f_return(seq, 4), (4, 5))
            self.assertEqual(f_return(seq, 5), (5, 6))
            self.assertIsNone(f_return(seq, 99))
            with self.assertRaises(ValueError) as cm:
                f_raise(seq, 6)
            self.assertEqual(cm.exception.args[0], (6, 7))

    def test_adj_zip_materialization_multistep_parity_int_and_str(self):
        seen = []

        class Spy:
            def __radd__(self, other):
                seen.append(_spy_zip_results())
                return other

        def f_int(xs, ys):
            s = 0
            for pair in zip(xs[:-1], xs[1:]):
                s = s + pair[0] + pair[1] + ys[pair[0]]
            return s

        def f_int_retained(xs, ys):
            s = 0
            saved = None
            for pair in zip(xs[:-1], xs[1:]):
                if saved is None:
                    saved = pair
                s = s + pair[0] + pair[1] + ys[pair[0]]
            return s

        def f_str(xs, ys):
            s = 0
            for pair in zip(xs[:-1], xs[1:]):
                idx = ord(pair[0]) - ord("a")
                s = s + len(pair[0]) + len(pair[1]) + ys[idx]
            return s

        for seq in (tuple(range(40)), list(range(40))):
            ys_warm = [1] * 40
            for _ in range(40):
                f_int(seq, ys_warm)
                f_int_retained(seq, ys_warm)

            # Even -> Odd -> Even multi-step continuation after materialization:
            # iter 20 (even): lz->result == (20, 21) (refcnt 2, shared with pair)
            # iter 21 (odd):  lz->result stays (20, 21) (refcnt 1 after pair replaced)
            # iter 22 (even): lz->result recycled to (22, 23) (refcnt 2)
            ys_multi = [1] * 20 + [Spy(), Spy(), Spy()] + [1] * 17
            seen.clear()
            f_int(seq, ys_multi)
            self.assertEqual(
                seen,
                [[(20, 21)], [(20, 21)], [(22, 23)]],
            )

            # Retained iter 0 across materialization + subsequent steps:
            # lz->result must stay (0, 1) on every subsequent step!
            seen.clear()
            f_int_retained(seq, ys_multi)
            self.assertEqual(
                seen,
                [[(0, 1)], [(0, 1)], [(0, 1)]],
            )

        # Object elements (str) exercising recycle_obj_bid (_PyRop_RefillPair):
        sseq = [chr(ord("a") + i) for i in range(26)]
        ys_warm_s = [1] * 26
        for _ in range(40):
            f_str(sseq, ys_warm_s)
        ys_multi_s = [1] * 10 + [Spy(), Spy(), Spy()] + [1] * 13
        seen.clear()
        f_str(sseq, ys_multi_s)
        self.assertEqual(
            seen,
            [[("k", "l")], [("k", "l")], [("m", "n")]],
        )

    def test_adj_zip_observable_teardown_bails_cleanly(self):
        events = []

        class Item:
            def __init__(self, v):
                self.v = v

            def __del__(self):
                events.append(self.v)

        def run(seq):
            tot = 0
            for pair in zip(seq[:-1], seq[1:]):
                tot += pair[0].v + pair[1].v
            return tot

        for _ in range(40):
            seq = [Item(i) for i in range(5)]
            self.assertEqual(run(seq), sum(i + i + 1 for i in range(4)))
            del seq
        gc.collect()
        self.assertEqual(len(events), 40 * 5)


class TestIter128CustomMetaclassIsInstance(unittest.TestCase):
    def test_plain_metaclass_inlined_and_tuple2(self):
        class ExprMeta(type):
            pass

        class Expr(metaclass=ExprMeta):
            pass

        class Select(Expr):
            pass

        class Column(Expr):
            pass

        class SubColumn(Column):
            pass

        class Other:
            pass

        def is_col(x):
            return isinstance(x, Column)

        def is_expr(x):
            return isinstance(x, Expr)

        def is_sel_or_col(x):
            return isinstance(x, (Select, Column))

        def caller(items):
            c1 = c2 = c3 = 0
            for x in items:
                if is_col(x):
                    c1 += 1
                if is_expr(x):
                    c2 += 1
                if is_sel_or_col(x):
                    c3 += 1
            return c1, c2, c3

        items = [Select(), Column(), SubColumn(), Expr(), Other(), 42, 3.14, None, "hi"]
        for _ in range(60):
            self.assertEqual(caller(items), (2, 4, 3))

    def test_dynamic_instancecheck_mutation_and_frame_visibility(self):
        class BaseMeta(type):
            pass

        class SubMeta(BaseMeta):
            pass

        class Base(metaclass=SubMeta):
            pass

        class Child(Base):
            pass

        class Unrelated:
            pass

        observed_frames = []

        def check_inlined(x):
            return isinstance(x, Base)

        def driver(items):
            out = []
            for x in items:
                out.append(check_inlined(x))
            return out

        items = [Base(), Child(), Unrelated(), 123, 1.5]
        for _ in range(60):
            self.assertEqual(driver(items), [True, True, False, False, False])

        # Dynamically install __instancecheck__ on SubMeta: must immediately
        # invalidate _Py_TPATTR_PLAIN_INSTANCECHECK and see inlined callee frame!
        def custom_sub(cls, inst):
            observed_frames.append(sys._getframe(1).f_code.co_name)
            return isinstance(inst, int)

        SubMeta.__instancecheck__ = custom_sub
        try:
            # Note: PyObject_IsInstance exact-type match (Base()) short-circuits
            # before __instancecheck__ in CPython, while Child/Unrelated/123/1.5
            # invoke SubMeta.__instancecheck__.
            self.assertEqual(driver(items), [True, False, False, True, False])
            self.assertIn("check_inlined", observed_frames)
        finally:
            del SubMeta.__instancecheck__

        # After deletion, plain semantics must be restored immediately.
        for _ in range(60):
            self.assertEqual(driver(items), [True, True, False, False, False])

        # Dynamically mutate BaseMeta (ancestor of SubMeta): must invalidate
        # SubMeta too!
        observed_frames.clear()

        def custom_base(cls, inst):
            observed_frames.append(sys._getframe(1).f_code.co_name)
            return isinstance(inst, float)

        BaseMeta.__instancecheck__ = custom_base
        try:
            self.assertEqual(driver(items), [True, False, False, False, True])
            self.assertIn("check_inlined", observed_frames)
        finally:
            del BaseMeta.__instancecheck__

        for _ in range(60):
            self.assertEqual(driver(items), [True, True, False, False, False])

    def test_dynamic_metaclass_bases_reassignment(self):
        class PlainMeta(type):
            pass

        class AlwaysTrueMeta(type):
            def __instancecheck__(cls, inst):
                return True

        class DynMeta(PlainMeta):
            pass

        class Target(metaclass=DynMeta):
            pass

        def check_one(x):
            return isinstance(x, Target)

        def check_two(x):
            return isinstance(x, (Target, int))

        def run(x):
            return check_one(x), check_two(x)

        for _ in range(60):
            self.assertEqual(run("abc"), (False, False))
            self.assertEqual(run(10), (False, True))

        DynMeta.__bases__ = (AlwaysTrueMeta,)
        try:
            self.assertEqual(run("abc"), (True, True))
        finally:
            DynMeta.__bases__ = (PlainMeta,)

        for _ in range(60):
            self.assertEqual(run("abc"), (False, False))

    def test_custom_class_property_and_abc_meta(self):
        class ExprMeta(type):
            pass

        class Expr(metaclass=ExprMeta):
            pass

        class FakeExpr:
            @property
            def __class__(self):
                return Expr

        class RaisingClass:
            @property
            def __class__(self):
                raise RuntimeError(sys._getframe(1).f_code.co_name)

        class MyABC(metaclass=abc.ABCMeta):
            pass

        class Virtual:
            pass

        MyABC.register(Virtual)

        def check_expr(x):
            return isinstance(x, Expr)

        def check_expr_tup(x):
            return isinstance(x, (Expr, int))

        def check_abc(x):
            return isinstance(x, MyABC)

        def run_all(x):
            return check_expr(x), check_expr_tup(x), check_abc(x)

        for _ in range(60):
            self.assertEqual(run_all(Expr()), (True, True, False))
            self.assertEqual(run_all(Virtual()), (False, False, True))
            self.assertEqual(run_all(FakeExpr()), (True, True, False))

        with self.assertRaises(RuntimeError) as cm:
            run_all(RaisingClass())
        self.assertEqual(cm.exception.args[0], "check_expr")

    def test_inlined_tuple_n_mi_and_deep_rescue_with_frame_visibility(self):
        class ExprMeta(type):
            pass

        class Expr(metaclass=ExprMeta):
            pass

        class Binary(Expr):
            pass

        class Condition(Expr):
            pass

        class Connector(Binary, Condition):
            pass

        class And(Connector):
            pass

        class Paren(Condition):
            pass

        # Depth > 8 single-inheritance chain.
        C = Expr
        for idx in range(10):
            C = type(f"Deep{idx}", (C,), {})
        DeepLeaf = C

        def ensure_list_like(v):
            if v is None:
                return []
            return v if isinstance(v, (list, tuple, set)) else [v]

        def check_1tup(v, ts):
            return isinstance(v, ts)

        def check_paren(v):
            return isinstance(v, Paren)

        def check_cond(v):
            return isinstance(v, Condition)

        def check_deep(v):
            return isinstance(v, DeepLeaf)

        def check_nested_or_bad(v, cls):
            return isinstance(v, cls)

        def driver(items):
            lens = []
            for x in items:
                lens.append(
                    (
                        len(ensure_list_like(x)),
                        check_1tup(x, (Condition,)),
                        check_1tup(x, ()),
                        check_paren(x),
                        check_cond(x),
                        check_deep(x),
                    )
                )
            return lens

        items = [None, [1, 2], (3, 4, 5), {6}, And(), Paren(), DeepLeaf(), 7, 2.5]
        expected = [
            (0, False, False, False, False, False),
            (2, False, False, False, False, False),
            (3, False, False, False, False, False),
            (1, False, False, False, False, False),
            (1, True, False, False, True, False),
            (1, True, False, True, True, False),
            (1, False, False, False, False, True),
            (1, False, False, False, False, False),
            (1, False, False, False, False, False),
        ]
        for _ in range(60):
            self.assertEqual(driver(items), expected)

        # Nested tuple & non-type element inside inlined callee must still
        # match CPython semantics and preserve inlined callee frame visibility.
        class BadClassProp:
            @property
            def __class__(self):
                raise ValueError(sys._getframe(1).f_code.co_name)

        for _ in range(40):
            self.assertTrue(check_nested_or_bad(And(), ((Binary, Paren), int)))
            self.assertFalse(check_nested_or_bad(And(), ((Paren, str), int)))

        with self.assertRaises(TypeError):
            check_nested_or_bad(And(), (Paren, 123))

        with self.assertRaises(ValueError) as cm:
            ensure_list_like(BadClassProp())
        self.assertEqual(cm.exception.args[0], "ensure_list_like")


class TestIter128JitHardening(unittest.TestCase):
    def test_unpack_and_pea_over_64_locals(self):
        # Generate a function with > 70 local slots where Unpack writes to
        # slots >= 64 and a virtualized PEA tuple coexists with returning a
        # local slot >= 64.
        n = 72
        assigns = "\n".join(f"    v{i} = base + {i}" for i in range(n))
        ns = {}
        src = f"""
def many_locals(base, pair):
{assigns}
    a, b = pair
    v68 = a + 10
    v69 = b + 20
    t = (v68, v69)
    if base < 0:
        return v68
    return t[0] + t[1] + v70 + v71
"""
        exec(src, ns)
        fn = ns["many_locals"]
        for i in range(60):
            self.assertEqual(fn(i, (3, 4)), (3 + 10) + (4 + 20) + (i + 70) + (i + 71))
        self.assertEqual(fn(-1, (3, 4)), 13)


if __name__ == "__main__":
    unittest.main()

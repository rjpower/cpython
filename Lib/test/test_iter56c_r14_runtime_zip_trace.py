import os
import sys
import unittest
import weakref

try:
    import _testinternalcapi as _capi
except ImportError:
    _capi = None

_HAS_TRACE_API = _capi is not None and hasattr(_capi, "trace_compile_last")
_HAS_TRACE_VERIFY = (
    _capi is not None
    and hasattr(_capi, "trace_verify")
    and hasattr(_capi, "jit_memory_info")
    and _capi.jit_memory_info() is not None
)


def _collide_tuple1_hash(target_hash):
    """Return an integer h such that hash((Obj(h),)) == target_hash on 64-bit CPython."""
    mask = (1 << 64) - 1
    p1 = 11400714785074694791
    p2 = 14029467366897019727
    p5 = 2870177450012600261
    inv_p1 = pow(p1, -1, 1 << 64)
    inv_p2 = pow(p2, -1, 1 << 64)
    acc = (target_hash & mask)
    acc = (acc - (1 ^ (p5 ^ 3527539))) & mask
    acc = (acc * inv_p1) & mask
    # Invert left-rotate by 31 -> right-rotate by 31 (left-rotate by 33)
    acc = ((acc >> 31) | ((acc << 33) & mask)) & mask
    lane = (((acc - p5) & mask) * inv_p2) & mask
    if lane >= (1 << 63):
        lane -= (1 << 64)
    if lane == -1:
        return None
    return lane


class UnequalTupleEqualityTests(unittest.TestCase):
    def test_unequal_length_tuple_eq_ne_side_effects_and_exception(self):
        events = []

        class Probe:
            def __hash__(self):
                return 42

            def __eq__(self, other):
                events.append("eq")
                return True

        class Explode:
            def __hash__(self):
                return 42

            def __eq__(self, other):
                events.append("explode")
                raise LookupError("prefix")

        def check():
            eq = (Probe(),) == (0, 1)
            ne = (Probe(),) != (0, 1)
            try:
                (Explode(),) == (0, 1)
                direct_exc = False
            except LookupError:
                direct_exc = True
            member = (0, 1) in [(Probe(),)]
            return (eq, ne, member, direct_exc, events.copy())

        for _ in range(200):
            events.clear()
            res = check()
        self.assertEqual(res, (False, True, False, True, ["eq", "eq", "explode", "eq"]))

    def test_empty_tuple_unequal_length_has_no_prefix_calls(self):
        events = []

        class Explode:
            def __eq__(self, other):
                events.append("explode")
                raise LookupError("should not run")

        for _ in range(200):
            self.assertFalse(() == (Explode(),))
            self.assertTrue(() != (Explode(),))
            self.assertFalse((Explode(),) == ())
            self.assertTrue((Explode(),) != ())
        self.assertEqual(events, [])

    def test_dict_colliding_unequal_length_tuple_keys(self):
        if sys.maxsize <= (1 << 32):
            self.skipTest("64-bit tuple xxHash collision helper")

        for target in ((1, 2), ("alpha", "beta"), (b"ab", b"cd"), (1, 2, 3), ("k", 7)):
            th = hash(target)
            lane = _collide_tuple1_hash(th)
            if lane is None:
                continue

            events = []

            class ExplodeKey:
                def __hash__(self):
                    return lane

                def __eq__(self, other):
                    events.append(("eq", other))
                    raise LookupError("colliding-prefix")

            k1 = (ExplodeKey(),)
            if hash(k1) != th:
                continue

            # Lookup colliding target in dict holding 1-tuple ExplodeKey
            d = {k1: "v1"}
            with self.assertRaises(LookupError):
                _ = d[target]
            self.assertEqual(events, [("eq", target[0])])

            # Reverse: insert target into dict holding k1 (exercises insertdict_tuple2_leaf)
            events.clear()
            with self.assertRaises(LookupError):
                d[target] = "v2"
            self.assertEqual(events, [("eq", target[0])])

            # Reverse lookup: lookup k1 in dict holding target
            events.clear()
            d2 = {target: "vtarget"}
            with self.assertRaises(LookupError):
                _ = d2[k1]
            self.assertEqual(events, [("eq", target[0])])


class ZipNextValueTests(unittest.TestCase):
    def test_zip_two_seq_displaced_col0_del_runs_before_col1_fetch(self):
        class Rewrite:
            def __init__(self, target, events):
                self.target = target
                self.events = events

            def __del__(self):
                self.events.append("del")
                self.target[1] = 99

        def check():
            events = []
            right = [10, 20]
            left = [Rewrite(right, events), 2]
            pairs = zip(left, right)
            first = next(pairs)
            left[0] = None
            del first
            second = next(pairs)
            return (list(second), right.copy(), events.copy())

        for _ in range(300):
            res = check()
        self.assertEqual(res, ([2, 99], [10, 99], ["del"]))

    def test_zip_two_seq_tuple_and_list_col0_del_mutates_col1(self):
        class Rewrite:
            def __init__(self, target, events):
                self.target = target
                self.events = events

            def __del__(self):
                self.events.append("del")
                self.target[1] = 77

        events = []
        right = [10, 20]
        pairs = zip((Rewrite(right, events), 2), right)
        first = next(pairs)
        # Keep pairs alive; first is uniquely held via pairs's result after del first
        del first
        # Tuple itself still holds Rewrite, so test list+list with strict=True too:
        self.assertEqual(next(pairs), (2, 20))
        self.assertEqual(events, [])

        right2 = [10, 20]
        left2 = [Rewrite(right2, events), 2]
        pairs2 = zip(left2, right2, strict=True)
        f2 = next(pairs2)
        left2[0] = None
        del f2
        self.assertEqual(next(pairs2), (2, 77))
        self.assertEqual(events, ["del"])

    def test_zip_shorter_second_retains_unmatched_first_in_result(self):
        events = []

        class Tok:
            __slots__ = ("name", "__weakref__")

            def __init__(self, name):
                self.name = name

            def __del__(self):
                events.append(self.name)

        # Uniquely referenced lz->result retains unmatched col-0 item until zip_dealloc
        left = [Tok("u")]
        ref = weakref.ref(left[0])
        it = zip(left, [])
        self.assertEqual(next(it, "end"), "end")
        left.clear()
        self.assertIsNotNone(ref())
        del it
        self.assertIsNone(ref())

        # Same with strict=True (ValueError raised, unmatched col-0 still retained until del it)
        left_s = [Tok("s")]
        ref_s = weakref.ref(left_s[0])
        it_s = zip(left_s, [], strict=True)
        with self.assertRaises(ValueError):
            next(it_s)
        left_s.clear()
        self.assertIsNotNone(ref_s())
        del it_s
        self.assertIsNone(ref_s())

        # Non-uniquely referenced lz->result (previous pair held): unmatched item drops immediately
        left_h = [Tok("h0"), Tok("h1")]
        ref_h1 = weakref.ref(left_h[1])
        it_h = zip(left_h, [10])
        held_pair = next(it_h)
        left_h[1] = None
        self.assertEqual(next(it_h, "end"), "end")
        self.assertIsNone(ref_h1())
        del held_pair, it_h

        # Exhaustion teardown order via manual zip iterator (non-viter):
        # ittuple releases left list ('a') BEFORE lz->result releases unmatched ('c').
        events.clear()
        xs = [Tok("a"), Tok("b"), Tok("c")]
        it2 = zip(xs, [10, 20])
        xs = None
        p0 = next(it2)
        del p0
        p1 = next(it2)
        del p1
        self.assertEqual(next(it2, "end"), "end")
        # 'b' is still held by lz->result[0] (replaced by 'c' -> 'b' dies during next!)
        # Actually 'a' is alive in left list, 'b' died when 'c' replaced slot 0, 'c' is in lz->result[0]
        del it2
        self.assertEqual(events, ["b", "a", "c"])


class TraceEnumerateEscapedPairTests(unittest.TestCase):
    def test_escaped_uncounted_pair_prevents_subsequent_recycle(self):
        state = [0]

        class Token:
            def __del__(self):
                state[0] += 100

        def hot(xs, stop):
            it = enumerate(xs)
            for pair in it:
                if pair[0] == stop:
                    break
                del pair
            return it, pair

        for _ in range(300):
            hot(list(range(96)), 80)

        xs = list(range(81)) + [Token(), 999]
        it, held = hot(xs, 80)
        second = next(it)
        xs[81] = None
        del second
        before = state[0]
        third = next(it)
        after = state[0]
        self.assertEqual((held, before, third, after), ((80, 80), 100, (82, 999), 100))

    def test_collected_pairs_then_counted_next(self):
        state = [0]

        class Token:
            def __del__(self):
                state[0] += 1

        def collect_prefix(xs, stop):
            it = enumerate(xs)
            out = []
            for pair in it:
                out.append(pair)
                if pair[0] == stop:
                    break
            return it, out

        for _ in range(250):
            collect_prefix(list(range(96)), 70)

        xs = list(range(71)) + [Token(), 123]
        it, out = collect_prefix(xs, 70)
        nxt = next(it)
        xs[71] = None
        del nxt
        self.assertEqual(state[0], 1)
        self.assertEqual(out[-1], (70, 70))
        self.assertEqual(next(it), (72, 123))


class ReturnEmptyDrainOrderTests(unittest.TestCase):
    def test_callee_arg_destructor_sees_old_caller_local_before_dst_close(self):
        events = []

        class Tok:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                while f and f.f_code.co_name not in ("caller", "caller_varargs"):
                    f = f.f_back
                v = f.f_locals.get("result")
                events.append((self.tag, v if isinstance(v, int) else "old"))

        def pure(x):
            return 73

        def pure_varargs(x, *extra):
            return 73

        def caller(old_q, arg_q):
            result = old_q.pop()
            result = pure(arg_q.pop())
            events.append(("after", result))
            return result

        def caller_varargs(old_q, arg_q):
            result = old_q.pop()
            result = pure_varargs(arg_q.pop())
            events.append(("after", result))
            return result

        # Single call matches repro_bug7 (Return.Empty); varargs loop exercises
        # Return.Empty under Method/Trace JIT without hitting Mode-0 inlining.
        r = caller([Tok("dst")], [Tok("arg")])
        self.assertEqual((r, events), (73, [("arg", "old"), ("dst", 73), ("after", 73)]))

        for _ in range(300):
            events.clear()
            r2 = caller_varargs([Tok("dst")], [Tok("arg")])
            self.assertEqual((r2, events), (73, [("arg", "old"), ("dst", 73), ("after", 73)]))

    def test_callee_local_destructor_sees_old_caller_local_return_empty(self):
        events = []

        class Watch:
            def __del__(self):
                caller = sys._getframe(1)
                events.append((caller.f_code.co_name, caller.f_locals.get("result")))

        # Varargs callee exercises Return.Empty directly (not Method-JIT fast_ret).
        def direct_varargs(value, *extra):
            watch = Watch()
            return value

        def check_varargs():
            result = -1
            result = direct_varargs(10)
            result = -2
            result = direct_varargs(20)
            return result

        for _ in range(400):
            events.clear()
            ans = check_varargs()
        self.assertEqual((ans, events), (20, [("check_varargs", -1), ("check_varargs", -2)]))

    def test_callee_local_destructor_inlined_trace_virtual_and_materialized(self):
        # Method-JIT fast_entry return bypasses Return.Empty's ^Deliver (sibling in
        # Python/jit/method/*); verify Interpreter + Trace JIT virtual & materialized.
        if os.environ.get("PYTHON_JIT") == "always":
            self.skipTest("Method-JIT fast_ret sibling is outside Return.Empty")

        events = []

        class Watch:
            def __del__(self):
                caller = sys._getframe(1)
                events.append((caller.f_code.co_name, caller.f_locals.get("result")))

        def direct_virtual(value):
            watch = Watch()
            return value

        def direct_materialized(value):
            watch = Watch()
            _ = divmod(value, 1)
            return value

        def check_virtual():
            result = -1
            result = direct_virtual(10)
            result = -2
            result = direct_virtual(20)
            return result

        def check_materialized():
            result = -1
            result = direct_materialized(10)
            result = -2
            result = direct_materialized(20)
            return result

        for _ in range(400):
            events.clear()
            ans = check_virtual()
        self.assertEqual((ans, events), (20, [("check_virtual", -1), ("check_virtual", -2)]))

        def direct_virtual_list_take(box):
            watch = box[0]
            box[0] = None
            return 10

        def check_virtual_list_take(boxes):
            result = -1
            for b in boxes:
                result = -1
                result = direct_virtual_list_take(b)
            return result

        for _ in range(400):
            events.clear()
            ans2 = check_materialized()
        self.assertEqual((ans2, events), (20, [("check_materialized", -1), ("check_materialized", -2)]))

        events.clear()
        boxes = [[Watch()] for _ in range(120)]
        ans3 = check_virtual_list_take(boxes)
        self.assertEqual(ans3, 10)
        self.assertEqual(events, [("check_virtual_list_take", -1)] * 120)


def _ins(op, *args, **kw):
    d = {"op": op, "args": list(args)}
    d.update(kw)
    return d


@unittest.skipUnless(_HAS_TRACE_API, "requires PyJIT trace internal API")
class TraceIRStaticHardeningTests(unittest.TestCase):
    def test_hot_unpacked_enumerate_still_sinks_tuple(self):
        def hot_sum(xs):
            total = 0
            for i, x in enumerate(xs):
                total += i * x
            return total

        xs = list(range(120))
        _capi.trace_configure(30)
        for _ in range(60):
            self.assertEqual(hot_sum(xs), sum(i * i for i in range(120)))
        last = _capi.trace_compile_last()
        if last is not None and last.get("trace"):
            trace = last["trace"]
            if "trace.Loop" in trace and "Enumerate.index" in trace:
                body = trace.split("trace.Loop", 1)[1]
                self.assertNotIn("obj.AllocTuple", body)
                self.assertNotIn("obj.PairIdle", body)

    @unittest.skipUnless(_HAS_TRACE_VERIFY, "requires tracing JIT verifier")
    def test_mem_load64_proves_present_only_for_aligned_list_tuple_items(self):
        snaps = [dict(word=0)]

        def build_load64_case(tp_obj, field, off):
            return [
                _ins("core.Frame"),
                _ins("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),
                _ins("val.Present", 1),
                _ins("core.Guard", 2, snap=0),
                _ins("val.IsObject", 1),
                _ins("core.Guard", 4, snap=0),
                _ins("val.AsObject", 1),
                _ins("obj.LoadField", 6, field="Object.type", imm=-1),
                _ins("core.Const", imm=id(tp_obj), rep="ptr"),
                _ins("arith.Eq", 7, 8),
                _ins("core.Guard", 9, snap=0),
                _ins("obj.LoadField", 6, field=field, imm=-1),
                _ins("mem.Load64", 11, imm=off, rep="word", own="borrowed", keeper=1),
                _ins("val.IsUncounted", 12),
                _ins("trace.Exit", snap=0),
            ]

        # mem.Load64 from non-list/non-tuple non-maybe field (Enumerate.result)
        # must NOT prove PRESENT for val.IsUncounted.
        msg = _capi.trace_verify(
            build_load64_case(enumerate, "Enumerate.result", 24), snaps, False
        )
        self.assertIsNotNone(msg)

        # Unaligned mem.Load64 from List.items must NOT prove PRESENT.
        msg2 = _capi.trace_verify(
            build_load64_case(list, "List.items", 4), snaps, False
        )
        self.assertIsNotNone(msg2)

        # Aligned non-negative mem.Load64 from List.items proves PRESENT.
        self.assertIsNone(
            _capi.trace_verify(build_load64_case(list, "List.items", 0), snaps, False)
        )

    @unittest.skipUnless(_HAS_TRACE_VERIFY, "requires tracing JIT verifier")
    def test_null_normalization_masked_none_and_raw_word_1_safety(self):
        snaps = [dict(word=0)]
        # Masked non-null normalization arith.Or(w, arith.And(arith.Sub(0, is_null), nonzero))
        # must prove PRESENT for val.IsUncounted.
        none_word = id(None) | 1
        good_masked = [
            _ins("core.Frame"),
            _ins("frame.LoadSlot", 0, imm=0, own="borrowed", keeper=0),
            _ins("val.Present", 1),
            _ins("core.Const", imm=0, rep="bool"),
            _ins("arith.Eq", 2, 3),
            _ins("core.Const", imm=0, rep="i64"),
            _ins("arith.Sub", 5, 4, rep="i64"),
            _ins("core.Const", imm=none_word, rep="i64"),
            _ins("arith.And", 6, 7, rep="i64"),
            _ins("arith.Or", 1, 8, rep="word"),
            _ins("val.IsUncounted", 9),
            _ins("trace.Exit", snap=0),
        ]
        self.assertIsNone(_capi.trace_verify(good_masked, snaps, False))

        # Defend-in-depth: raw word 1 (Py_TAG_REFCNT with NULL ptr) must not
        # crash word_facts_on() when passed to trace_verify.
        raw_one = [
            _ins("core.Const", imm=1, rep="word", own="uncounted"),
            _ins("trace.Return"),
        ]
        # Must not crash (whether accepted or rejected by verifier).
        _capi.trace_verify(raw_one, [], True)


if __name__ == "__main__":
    unittest.main()

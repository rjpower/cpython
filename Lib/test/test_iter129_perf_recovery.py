"""Regression tests for Iter 129 residual performance recovery fixes:

1. Call.Generic / CallKw.Generic 3-way target classification
   (_PyRop_ClassifyGenericTarget): native, Python function, and weakref'd
   bound-method dispatch parity across polymorphic sites, temp vs local callee
   slots, weakref callbacks, and keyword calls.
2. GetAttr.Generic compact frame-claim pre-filter (_PyAttr_MayClaimFrame):
   polymorphic/megamorphic property & __getattribute__ AttributeError(.name/.obj)
   preservation, __code__ swap invalidation, and non-object/non-descriptor
   fallbacks.
3. Virtualized non-unpack adjacent-zip (MJ_VITER_ADJ_ZIP) packed-tuple layout
   and inline recycling for bytes/str/float/int/mixed elements: exact hash-cache
   reset (dict/Counter insertion parity), identity recycling parity, list vs
   tuple iterator-type parity on cold materialization, and observable teardown
   bails.
4. Pre-lower cache invalidation via _Py_FUNC_META_PRELOWER_SEEN and
   DICTVALUES_PRELOWER_TRACKED_BIT: function __code__/__defaults__/__kwdefaults__
   mutation, inline-values attribute write (both C setattr and JIT AttrWrite),
   __dict__ materialization, attribute deletion, and instance deallocation under
   OOM (_testcapi.set_nomemory).
"""

import collections
import gc
import sys
import unittest
import weakref

try:
    import _testcapi
except ImportError:
    _testcapi = None


class TestCallGenericClassifyTarget(unittest.TestCase):
    def test_polymorphic_call_and_callkw_parity(self):
        class Helper:
            def __init__(self, base):
                self.base = base

            def add(self, x, y=1):
                return self.base + x + y

            def __call__(self, x, y=1):
                return self.base * 10 + x + y

        def py_fn(x, y=1):
            return x * 2 + y

        def gen_fn(x, y=1):
            yield x + y

        h1 = Helper(100)
        h2 = Helper(200)
        plain_bm = h1.add
        weak_bm = h2.add
        weak_events = []
        wr = weakref.ref(weak_bm, lambda r: weak_events.append("dead"))

        def c_fn(x, y=1):
            return abs(x) + y

        callables = [
            abs,
            py_fn,
            plain_bm,
            weak_bm,
            h1,
            gen_fn,
            c_fn,
        ]

        def call_pos(fns):
            out = []
            for fn in fns:
                r = fn(-5)
                if hasattr(r, "__next__"):
                    r = next(r)
                out.append(r)
            return out

        def call_kw(fns):
            out = []
            for fn in fns:
                r = fn(3, y=4)
                if hasattr(r, "__next__"):
                    r = next(r)
                out.append(r)
            return out

        kw_callables = [py_fn, plain_bm, weak_bm, h1, gen_fn, c_fn]

        for _ in range(50):
            self.assertEqual(
                call_pos(callables),
                [5, -9, 96, 196, 996, -4, 6],
            )
            self.assertEqual(
                call_kw(kw_callables),
                [10, 107, 207, 1007, 7, 7],
            )
        self.assertIsNotNone(wr())
        del weak_bm, callables, kw_callables
        gc.collect()
        self.assertEqual(weak_events, ["dead"])

    def test_temp_weak_bound_method_callback_runs_after_call(self):
        events = []

        class Box:
            def __init__(self, val):
                self.val = val

            def method(self, x, scale=1):
                events.append(("call", self.val, x, scale))
                return (self.val + x) * scale

        box = Box(7)

        wrs = []

        def make_weak_method():
            m = box.method
            wrs.append(weakref.ref(m, lambda _r: events.append(("dead", box.val))))
            return m

        def invoke_temp_pos():
            return make_weak_method()(5)

        def invoke_temp_kw():
            return make_weak_method()(5, scale=3)

        for _ in range(40):
            events.clear()
            wrs.clear()
            # CPython releases the temporary bound method before entering the
            # underlying function, so the weakref callback fires before the call.
            self.assertEqual(invoke_temp_pos(), 12)
            self.assertEqual(events, [("dead", 7), ("call", 7, 5, 1)])

            events.clear()
            wrs.clear()
            self.assertEqual(invoke_temp_kw(), 36)
            self.assertEqual(events, [("dead", 7), ("call", 7, 5, 3)])


class TestGetAttrGenericMayClaimFrame(unittest.TestCase):
    def test_polymorphic_property_and_getattribute_attribute_error_context(self):
        class WithProp:
            @property
            def x(self):
                return 11

            @property
            def boom(self):
                raise AttributeError("custom prop error")

        class WithGetAttrHook:
            def __getattribute__(self, name):
                if name == "x":
                    return 22
                if name == "boom":
                    raise AttributeError("custom getattribute error")
                return super().__getattribute__(name)

        class Plain:
            def __init__(self, v):
                self.x = v

        class Missing:
            pass

        objs = [WithProp(), WithGetAttrHook(), Plain(33), Plain(44), WithProp()]

        def read_x(seq):
            return [o.x for o in seq]

        def read_boom(o):
            return o.boom

        for _ in range(50):
            self.assertEqual(read_x(objs), [11, 22, 33, 44, 11])

        # Polymorphic AttributeError in GetAttr.Generic must route misses
        # through _PyValue_GetAttr so .name='boom' and .obj=target are always
        # populated (matching upstream generic LOAD_ATTR).
        m = Missing()
        p = WithProp()
        g = WithGetAttrHook()
        for _ in range(50):
            for target in (p, m, g):
                with self.assertRaises(AttributeError) as cm:
                    read_boom(target)
                self.assertEqual(cm.exception.name, "boom")
                self.assertIs(cm.exception.obj, target)

    def test_property_code_swap_invalidates_cached_func_version(self):
        def getter_v1(self):
            return self.val + 1

        def getter_v2(self):
            return self.val + 100

        class Box:
            def __init__(self, val):
                self.val = val

            p = property(getter_v1)

        class Other:
            def __init__(self, p):
                self.p = p

        def read_p(o):
            return o.p

        b = Box(5)
        o = Other(99)
        for _ in range(40):
            self.assertEqual(read_p(b), 6)
            self.assertEqual(read_p(o), 99)

        getter_v1.__code__ = getter_v2.__code__
        for _ in range(40):
            self.assertEqual(read_p(b), 105)
            self.assertEqual(read_p(o), 99)


class TestAdjZipPackedAndInlineRecycle(unittest.TestCase):
    def test_bytes_bpe_counter_and_hash_cache_reset(self):
        # Exercises inline recycling on counted PyBytesObject elements:
        # Counter[pair] caches ob_hash on the recycled tuple; if ob_hash were
        # not reset to -1 on recycle, subsequent Counter lookups would corrupt
        # counts or collide on stale hashes.
        def count_byte_pairs(words):
            stats = collections.Counter()
            for w in words:
                for pair in zip(w[:-1], w[1:]):
                    stats[pair] += 1
            return stats

        words_list = [
            [b"t", b"h", b"e", b" ", b"t", b"h", b"e", b"r", b"e"],
            [b"a", b"b", b"c", b"a", b"b", b"d", b"a", b"b"],
            [b"x"],
            [],
            [b"p", b"q"],
        ]
        words_tuple = [tuple(w) for w in words_list]
        expected = collections.Counter(
            (w[i], w[i + 1]) for w in words_list for i in range(max(0, len(w) - 1))
        )

        for _ in range(50):
            self.assertEqual(count_byte_pairs(words_list), expected)
            self.assertEqual(count_byte_pairs(words_tuple), expected)

    def test_bytes_float_mixed_recycling_identity_and_hash(self):
        def collect_ids_and_hashes(seq):
            first_id = None
            id_flags = []
            hashes = []
            for pair in zip(seq[:-1], seq[1:]):
                if first_id is None:
                    first_id = id(pair)
                id_flags.append(id(pair) == first_id)
                hashes.append(hash(pair))
            return id_flags, hashes

        seqs = [
            [b"k0", b"k1", b"k2", b"k3", b"k4", b"k5", b"k6"],
            (b"k0", b"k1", b"k2", b"k3", b"k4", b"k5", b"k6"),
            [1.5, 2.5, 3.5, 4.5, 5.5, 6.5],
            (1.5, 2.5, 3.5, 4.5, 5.5, 6.5),
            [b"a", "b", 3, 4.5, None, True, False, b"z"],
            (b"a", "b", 3, 4.5, None, True, False, b"z"),
        ]
        for seq in seqs:
            expected_flags = [(i % 2 == 0) for i in range(len(seq) - 1)]
            expected_hashes = [hash((seq[i], seq[i + 1])) for i in range(len(seq) - 1)]
            for _ in range(40):
                flags, hashes = collect_ids_and_hashes(seq)
                self.assertEqual(flags, expected_flags)
                self.assertEqual(hashes, expected_hashes)

    def test_materialization_preserves_list_vs_tuple_iterator_types(self):
        seen_iter_types = []

        def spy_zip_iter_types():
            found = []
            for o in gc.get_objects():
                if type(o) is zip:
                    for ref in gc.get_referents(o):
                        if isinstance(ref, tuple) and len(ref) == 2:
                            t0, t1 = type(ref[0]).__name__, type(ref[1]).__name__
                            if "iterator" in t0 and "iterator" in t1:
                                found.append((t0, t1))
            return found

        class Trigger:
            def __radd__(self, other):
                seen_iter_types.append(spy_zip_iter_types())
                return other

        def run(seq, hooks):
            total = 0
            idx = 0
            for pair in zip(seq[:-1], seq[1:]):
                total = total + len(pair[0]) + len(pair[1]) + hooks[idx]
                idx += 1
            return total

        list_seq = [bytes([65 + i]) for i in range(16)]
        tuple_seq = tuple(list_seq)
        warm_hooks = [0] * 16
        for _ in range(40):
            run(list_seq, warm_hooks)
            run(tuple_seq, warm_hooks)

        trig_hooks = [0] * 6 + [Trigger()] + [0] * 9
        seen_iter_types.clear()
        run(list_seq, trig_hooks)
        self.assertEqual(seen_iter_types, [[("list_iterator", "list_iterator")]])

        seen_iter_types.clear()
        run(tuple_seq, trig_hooks)
        self.assertEqual(seen_iter_types, [[("tuple_iterator", "tuple_iterator")]])


class TestPrelowerInvalidation(unittest.TestCase):
    @unittest.skipIf(
        _testcapi is None or not hasattr(_testcapi, "set_nomemory"),
        "requires _testcapi.set_nomemory",
    )
    def test_prelower_invalidation_on_func_and_inline_values_mutation(self):
        # Verify that mutating:
        #   (a) a visited function's __code__ / __defaults__ / __kwdefaults__,
        #   (b) a tracked inline-values instance's attribute via JIT AttrWrite
        #       or C setattr,
        #   (c) materializing __dict__ on a tracked inline-values instance,
        # all invalidate interp->prelower_cache so newly reachable un-lowered
        # helpers are pre-lowered before OOM!
        log = [None]

        def make_fresh_helper(tag):
            ns = {}
            exec(
                f"def fresh_{tag}(out):\n"
                f"    out[0] = {tag!r}\n",
                ns,
            )
            return ns[f"fresh_{tag}"]

        # Build plain module-level functions (closure == None) so prelower_cache
        # caches `cb` and tracks `holder` via DICTVALUES_PRELOWER_TRACKED_BIT
        # and `dispatch` / `with_default` via _Py_FUNC_META_PRELOWER_SEEN.
        ns = {"log": log, "init_fn": make_fresh_helper("init")}
        exec(
            "class Holder:\n"
            "    def __init__(self, fn):\n"
            "        self.fn = fn\n"
            "holder = Holder(init_fn)\n"
            "def dispatch(out):\n"
            "    holder.fn(out)\n"
            "def cb(_r):\n"
            "    dispatch(log)\n",
            ns,
        )
        Holder = ns["Holder"]
        holder = ns["holder"]
        cb = ns["cb"]

        class Target:
            pass

        def exercise_under_oom(callback, expected_tag):
            t = Target()
            # Trigger _PyCode_PrelowerCallableGraph(callback, None) while memory
            # is plentiful so the newly attached helper gets pre-lowered.
            r = weakref.ref(t, callback)
            log[0] = None
            _testcapi.set_nomemory(0)
            try:
                del t
            finally:
                _testcapi.remove_mem_hooks()
            self.assertIsNone(r())
            self.assertEqual(log[0], expected_tag)

        # Warm the prelower cache on `cb`.
        for _ in range(10):
            t = Target()
            r = weakref.ref(t, cb)
            del t, r
        exercise_under_oom(cb, "init")

        # (1) Mutate inline-values instance via hot JIT-compiled AttrWrite.
        # Pre-create the fresh helper BEFORE re-warming the cache so code_epoch
        # does not change on creation — only the AttrWrite invalidation can
        # expose it!
        f_jit = make_fresh_helper("jit_attr_write")
        f_c = make_fresh_helper("c_setattr")
        f_dict = make_fresh_helper("dict_mat")
        f_def1 = make_fresh_helper("def1")
        ns_code = {}
        exec("def target_fn(out):\n    out[0] = 'code1'\n", ns_code)

        def set_holder_fn(h, f):
            h.fn = f

        h_warm = Holder(make_fresh_helper("warm"))
        for _ in range(50):
            set_holder_fn(h_warm, h_warm.fn)

        # Re-warm cache after all fresh code objects exist.
        exercise_under_oom(cb, "init")

        # Write through JIT AttrWrite to the prelower-tracked `holder`.
        set_holder_fn(holder, f_jit)
        exercise_under_oom(cb, "jit_attr_write")

        # (2) Mutate inline-values instance via C setattr.
        setattr(holder, "fn", f_c)
        exercise_under_oom(cb, "c_setattr")

        # (3) Materialize __dict__ via vars(holder) and update via dict.
        d = vars(holder)
        d["fn"] = f_dict
        exercise_under_oom(cb, "dict_mat")

        # (4) Mutate visited function's __defaults__.
        ns_def = {"log": log, "def0": make_fresh_helper("def0")}
        exec(
            "def with_default(out, helper=def0):\n"
            "    helper(out)\n"
            "def cb_def(_r):\n"
            "    with_default(log)\n",
            ns_def,
        )
        with_default = ns_def["with_default"]
        cb_def = ns_def["cb_def"]
        for _ in range(10):
            t = Target()
            r = weakref.ref(t, cb_def)
            del t, r
        exercise_under_oom(cb_def, "def0")

        with_default.__defaults__ = (f_def1,)
        exercise_under_oom(cb_def, "def1")

        # (5) Mutate visited function's __code__.
        with_default.__code__ = ns_code["target_fn"].__code__
        with_default.__defaults__ = None
        exercise_under_oom(cb_def, "code1")

    def test_tracked_inline_values_delete_and_dealloc(self):
        # Ensure delattr and deallocation of prelower-tracked inline-values
        # instances cleanly clear/invalidate without assertions or leaks.
        class Box:
            def __init__(self, x, y):
                self.x = x
                self.y = y

        class Target:
            pass

        for _ in range(50):
            b = Box(1, 2)

            def cb(_r, box=b):
                return box.x

            t = Target()
            r = weakref.ref(t, cb)
            del b.y
            del t, r, cb, b
        gc.collect()


if __name__ == "__main__":
    unittest.main()

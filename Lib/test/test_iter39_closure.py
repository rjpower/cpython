"""Behavioral regression tests for Iter 39 soundness closure.

Covers:
- Nested Mode-1 unpack inlining finalizer ordering
- x86-64 own.Dup flag preservation across fused compare/branch sequences
- Trace unpack list modification via intervening deallocating close
- Temporary exact tuple/list and staging-tuple lifetime ordering across
  interpreter, inline Method JIT, compact Method JIT, virtual-iterator
  slot fallback, wide (>16) unpacks, and trace eval
- Compact iterable local-source rebound via f_locals draining before dst 0
- Wide-span (>32) unpack without refcount leaks in trace evaluation
- DICT_KEYS_GENERAL globals with colliding custom __eq__ during JIT planning
"""

import gc
import sys
import unittest
import weakref


class Iter39ClosureTests(unittest.TestCase):
    # ---- Nested Mode-1 unpack inlining ----

    def test_nested_mode1_unpack_inlining_finalizer_order(self):
        observed = []

        class Probe:
            def __del__(self):
                frame = sys._getframe(1)
                observed.append((frame.f_locals["a"], frame.f_locals["b"]))
                frame.f_locals["b"] = 99

        def inner(src, b, seq):
            a = src.pop()
            a, b = seq
            return b

        def outer(src, b, seq):
            return inner(src, b, seq)

        def driver(src, b, seq):
            return outer(src, b, seq)

        # Warm up nested inlining (driver -> outer -> inner) with benign values.
        for _ in range(1500):
            self.assertEqual(driver([0], 11, (1, 22)), 22)

        # Displacing Probe in `a` must run Probe.__del__ while `b` is still 11,
        # and the subsequent store to `b` must overwrite the 99 set by __del__.
        observed.clear()
        for _ in range(50):
            res = driver([Probe()], 11, (1, 22))
            self.assertEqual(res, 22)
        self.assertEqual(len(observed), 50)
        self.assertTrue(all(pair == (1, 11) for pair in observed))

    def test_nested_mode1_single_target_temp_source_order(self):
        events = []

        class DyingSrc:
            def __iter__(self):
                yield "new_a"

            def __del__(self):
                f = sys._getframe(1)
                events.append(("src", type(f.f_locals.get("a")).__name__))

        class OldTarget:
            def __del__(self):
                events.append(("old_a",))

        def make_src(use_dying):
            return DyingSrc() if use_dying else ("warm",)

        def inner(use_dying, old_box):
            a = old_box.pop()
            a, = make_src(use_dying)
            return a

        def outer(use_dying, old_box):
            return inner(use_dying, old_box)

        def driver(use_dying, old_box):
            return outer(use_dying, old_box)

        for _ in range(1500):
            self.assertEqual(driver(False, ["init"]), "warm")

        events.clear()
        res = driver(True, [OldTarget()])
        self.assertEqual(res, "new_a")
        # Source finalizer runs before `a` is overwritten (still sees OldTarget),
        # and then OldTarget.__del__ runs when `a` is overwritten.
        self.assertEqual(events, [("src", "OldTarget"), ("old_a",)])

    # ---- own.Dup + fused compare/branch flag preservation ----

    def test_dup_const_preserves_compare_flags(self):
        # Exercise fused comparisons interleaved with constant dups (None,
        # small ints, interned strings, immortal singletons, and heap consts).
        CONST_STR = sys.intern("iter39_interned_const_key")
        CONST_TUP = (1, 2, 3)

        def branch_with_const_dups(n):
            total = 0
            a = None
            b = CONST_STR
            c = CONST_TUP
            for i in range(n):
                if i < 50:
                    a = None
                    b = CONST_STR
                    total += 1
                elif i == 50:
                    a = True
                    c = CONST_TUP
                    total += 10
                elif i > 50 and i < 100:
                    a = False
                    b = CONST_STR
                    total += 2
                else:
                    a = None
                    c = CONST_TUP
                    total += 3
            return total, a, b, c

        expected = (50 * 1 + 10 + 49 * 2 + 20 * 3, None, CONST_STR, CONST_TUP)
        for _ in range(500):
            self.assertEqual(branch_with_const_dups(120), expected)

    # ---- Trace unpack with intervening deallocating close ----

    def test_trace_unpack_list_with_intervening_dealloc_close(self):
        events = []

        class MutatingHelper:
            def __init__(self, lst, replacement):
                self.lst = lst
                self.replacement = replacement

            def __del__(self):
                self.lst[0] = self.replacement
                events.append("mutated")

        def run(lst, trigger):
            a, b = lst
            # Allocate & drop an object between two unpacks of the same list.
            tmp = MutatingHelper(lst, "after") if trigger else None
            tmp = None
            c, d = lst
            return a, b, c, d

        lst = ["x", "y"]
        for _ in range(1500):
            self.assertEqual(run(lst, False), ("x", "y", "x", "y"))

        events.clear()
        lst2 = ["before", "y"]
        res = run(lst2, True)
        self.assertEqual(res, ("before", "y", "after", "y"))
        self.assertEqual(events, ["mutated"])

    # ---- Temporary exact tuple/list & staging-tuple lifetime ordering ----

    def test_temp_tuple_and_list_retired_before_dst_del(self):
        # Verify both duplicate-target destruction order (`a, a, b = ...`)
        # and absence of temporary container refs during displaced `__del__`.
        def make_case(kind):
            events = []

            class Item:
                def __init__(self, tag):
                    self.tag = tag

                def __del__(self):
                    events.append(self.tag)

            class Target:
                def __init__(self, tag, check_refs=False):
                    self.tag = tag
                    self.check_refs = check_refs

                def __del__(self):
                    if self.check_refs:
                        f = sys._getframe(1)
                        new_a = f.f_locals["a"]
                        # Temporary tuple/list must already be retired.
                        refs = [r for r in gc.get_referrers(new_a)
                                if isinstance(r, (tuple, list))]
                        events.append((self.tag, len(refs)))
                    else:
                        events.append(self.tag)

            def make_seq(real):
                if not real:
                    return (0, 1, 2) if kind == "tuple" else [0, 1, 2]
                if kind == "tuple":
                    return (Item("x0"), Item("x1"), Item("x2"))
                return [Item("x0"), Item("x1"), Item("x2")]

            def unpack_dup_target(real):
                a = 0
                b = Target("old_b") if real else 0
                a, a, b = make_seq(real)
                return a, b

            def unpack_check_ref(real):
                a = Target("old_a", check_refs=True) if real else 0
                b = 0
                c = 0
                a, b, c = make_seq(real)
                return a, b, c

            # Warm up JIT paths.
            for _ in range(1000):
                unpack_dup_target(False)
                unpack_check_ref(False)

            events.clear()
            keep_a, keep_b = unpack_dup_target(True)
            # x0 was overwritten by x1 at target 1, BEFORE old_b at target 2.
            self.assertEqual(events, ["x0", "old_b"])
            del keep_a, keep_b

            events.clear()
            keep = unpack_check_ref(True)
            self.assertEqual(events, [("old_a", 0)])
            del keep

        make_case("tuple")
        make_case("list")

    def test_staging_tuple_and_wide_unpack_ordering(self):
        # Test iterable staging tuple, starred unpack, wide (>16) iterable,
        # wide temporary tuple, and wide local self-overwrite tuple.
        events = []

        class Item:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        class OldB:
            def __del__(self):
                events.append("old_b")

        # 1. Iterable unpack (n <= 16)
        def unpack_iter(real):
            a = 0
            b = OldB() if real else 0
            src = iter([Item("x0"), Item("x1"), Item("x2")] if real else [0, 1, 2])
            a, a, b = src
            return a, b

        for _ in range(1000):
            unpack_iter(False)
        events.clear()
        k1, k2 = unpack_iter(True)
        self.assertEqual(events, ["x0", "old_b"])
        del k1, k2

        # 2. Starred unpack
        def unpack_star(real):
            a = 0
            b = OldB() if real else 0
            src = iter([Item("s0"), Item("s1"), 99, Item("s2")] if real else [0, 1, 2, 3])
            a, a, *rest, b = src
            return a, rest, b

        for _ in range(1000):
            unpack_star(False)
        events.clear()
        k = unpack_star(True)
        self.assertEqual(events, ["s0", "old_b"])
        del k

        # 3. Wide (>16, n=20) temporary tuple, iterable, and local self-overwrite
        def make_wide_tuple(real):
            if not real:
                return tuple(range(20))
            return (Item("w0"), Item("w1")) + tuple(range(18))

        def unpack_wide_temp_tuple(real):
            a = 0
            b = OldB() if real else 0
            (a, a, b, v3, v4, v5, v6, v7, v8, v9,
             v10, v11, v12, v13, v14, v15, v16, v17, v18, v19) = make_wide_tuple(real)
            return a, b, v19

        def unpack_wide_iter(real):
            a = 0
            b = OldB() if real else 0
            src = iter(make_wide_tuple(real))
            (a, a, b, v3, v4, v5, v6, v7, v8, v9,
             v10, v11, v12, v13, v14, v15, v16, v17, v18, v19) = src
            return a, b, v19

        def unpack_wide_self_overwrite(real):
            t = make_wide_tuple(real)
            b = OldB() if real else 0
            (t, t, b, v3, v4, v5, v6, v7, v8, v9,
             v10, v11, v12, v13, v14, v15, v16, v17, v18, v19) = t
            return t, b, v19

        for _ in range(500):
            unpack_wide_temp_tuple(False)
            unpack_wide_iter(False)
            unpack_wide_self_overwrite(False)

        for fn in (unpack_wide_temp_tuple, unpack_wide_iter, unpack_wide_self_overwrite):
            events.clear()
            keep = fn(True)
            self.assertEqual(events, ["w0", "old_b"], f"wrong order in {fn.__name__}")
            del keep

    def test_compact_unpack_temp_source_and_rebound_local_drain(self):
        # Trigger compact unpack lowering (many unpack words in one function).
        events = []

        class Item:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        class OldB:
            def __del__(self):
                events.append("old_b")

        class DyingTempIter:
            def __iter__(self):
                return iter((Item("r0"), Item("r1")))

            def __del__(self):
                f = sys._getframe(1)
                events.append(("src_del", f.f_locals.get("x")))

        class RebindIter:
            def __init__(self, name):
                self.name = name

            def __iter__(self):
                f = sys._getframe(1)
                f.f_locals[self.name] = None
                return iter((Item("l0"), Item("l1")))

        def make_temp_tup(real):
            return (Item("c0"), Item("c1"), Item("c2")) if real else (0, 1, 2)

        def make_temp_iter(real):
            return DyingTempIter() if real else (10, 20)

        def many_unpacks(real, mode):
            t = (1, 2, 3)
            # Enough unpack words to exceed inline unpack expansion budget.
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            u0, u1, u2 = t
            if mode == "temp":
                a = 0
                b = OldB() if real else 0
                a, a, b = make_temp_tup(real)
                return a, b
            elif mode == "temp_iter":
                x = "old_x"
                y = OldB() if real else 0
                x, y = make_temp_iter(real)
                return x, y
            else:
                x = "old_x"
                y = "old_y"
                src = RebindIter("src") if real else (10, 20)
                x, y = src
                return x, y, src

        for _ in range(1000):
            many_unpacks(False, "temp")
            many_unpacks(False, "temp_iter")
            many_unpacks(False, "rebind")

        # Compact temp exact tuple must retire before target 1 overwrites a.
        events.clear()
        keep = many_unpacks(True, "temp")
        self.assertEqual(events, ["c0", "old_b"])
        del keep

        # Compact temp iterable must close & drain before dst 0 is written.
        events.clear()
        keep = many_unpacks(True, "temp_iter")
        self.assertEqual(events, [("src_del", "old_x"), "old_b"])
        del keep

        # Compact local iterable rebound via f_locals must stay sound.
        events.clear()
        x, y, src_after = many_unpacks(True, "rebind")
        self.assertIsNone(src_after)
        self.assertEqual((x.tag, y.tag), ("l0", "l1"))
        del x, y

    def test_inline_staged_unpack_no_doubled_refcount_in_source_del(self):
        # During temporary iterable source.__del__, any staging tuple must be
        # released once independent element owners exist so element refcounts
        # are not doubled: `getrefcount(e0) - getrefcount(fresh_local)` must be
        # exactly 1 (never 2), invariant to borrowed vs owned call-arg passing.
        seen_deltas = []
        created = []

        class Elem:
            pass

        class TempIter:
            def __iter__(self):
                e0 = Elem()
                e1 = Elem()
                created[:] = [weakref.ref(e0), weakref.ref(e1)]
                return iter((e0, e1))

            def __del__(self):
                e0 = created[0]()
                fresh = Elem()
                seen_deltas.append(sys.getrefcount(e0) - sys.getrefcount(fresh))

        def make_src(real):
            return TempIter() if real else (1, 2)

        def do_unpack(real, n):
            a = b = None
            for _ in range(n):
                a, b = make_src(real)
            return a, b

        # Warm up do_unpack itself into Method JIT so the inline staged unpack
        # fallback (be_emit_unpack_publish) is exercised when real=True.
        do_unpack(False, 1500)

        seen_deltas.clear()
        for _ in range(20):
            keep = do_unpack(True, 1)
            del keep
        self.assertEqual(seen_deltas, [1] * 20)

    def test_viter_slot_fallback_closes_yielded_tuple_before_dst_del(self):
        # Virtual-iterator slot fallback must close the freshly yielded 2-tuple
        # before displacing loop targets.
        events = []

        class Item:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                events.append(self.tag)

        class OldVal:
            def __init__(self, tag):
                self.tag = tag

            def __del__(self):
                f = sys._getframe(1)
                a = f.f_locals.get("a")
                tup_refs = [r for r in gc.get_referrers(a) if type(r) is tuple]
                events.append((self.tag, len(tup_refs)))

        class FreshPairIter:
            def __init__(self, count, make_items):
                self._count = count
                self._i = 0
                self._make_items = make_items

            def __iter__(self):
                return self

            def __next__(self):
                if self._i >= self._count:
                    raise StopIteration
                self._i += 1
                if self._make_items:
                    return (Item("first"), Item("second"))
                return (1, 2)

        def loop_dup(it):
            out = []
            for a, a in it:
                events.append("body")
                out.append(a)
            return out

        def loop_two(it, init_box):
            a = init_box.pop()
            b = None
            for a, b in it:
                pass
            return a, b

        # Warm up virtual-iterator slot fallback with plain 2-tuples.
        for _ in range(1500):
            loop_dup(FreshPairIter(2, False))
            loop_two(FreshPairIter(1, False), [None])

        events.clear()
        keep = loop_dup(FreshPairIter(1, True))
        # "first" must die BEFORE loop body executes (tuple closed before dst0/dst1).
        self.assertEqual(events, ["first", "body"])
        del keep

        events.clear()
        keep = loop_two(FreshPairIter(1, True), [OldVal("old_a")])
        # Yielded 2-tuple must already be closed when old_a.__del__ runs.
        self.assertEqual(events, [("old_a", 0)])
        del keep

    # ---- Wide-span (>32) unpack with no refcount leak ----

    def test_wide_span_gt32_unpack_no_leak(self):
        # 40 targets (> MAX_PENDING = 32) across temp tuple, temp list, and iter.
        n = 40
        targets = ", ".join(f"v{i}" for i in range(n))
        ns = {}
        exec(
            f"def unpack_40(src):\n"
            f"    {targets} = src\n"
            f"    return v0, v39\n",
            ns,
        )
        unpack_40 = ns["unpack_40"]

        class Tracked:
            pass

        refs = []
        for _ in range(400):
            objs = [Tracked() for _ in range(n)]
            refs.append(weakref.ref(objs[0]))
            refs.append(weakref.ref(objs[-1]))
            a, b = unpack_40(tuple(objs))
            self.assertIs(a, objs[0])
            self.assertIs(b, objs[-1])
            a, b = unpack_40(list(objs))
            self.assertIs(a, objs[0])
            self.assertIs(b, objs[-1])
            a, b = unpack_40(iter(objs))
            self.assertIs(a, objs[0])
            self.assertIs(b, objs[-1])
            del a, b, objs

        gc.collect()
        alive = sum(1 for r in refs if r() is not None)
        self.assertEqual(alive, 0)

    # ---- DICT_KEYS_GENERAL globals with colliding __eq__ during JIT planning ----

    def test_general_globals_dict_no_eq_during_jit_planning(self):
        eq_calls = []

        class CollidingKey:
            def __init__(self, target):
                self._h = hash(target)

            def __hash__(self):
                return self._h

            def __eq__(self, other):
                eq_calls.append(other)
                return False

        # Build a DICT_KEYS_GENERAL globals dict containing non-str keys whose
        # hashes collide with 'KeyError', 'IndexError', and 'len'.
        ns = {
            CollidingKey("KeyError"): "trap1",
            CollidingKey("IndexError"): "trap2",
            CollidingKey("len"): "trap3",
            "d": {1: 2},
        }
        src = (
            "def f(n):\n"
            "    s = 0\n"
            "    for i in range(n):\n"
            "        try:\n"
            "            s += d[i]\n"
            "        except KeyError:\n"
            "            s += len(d)\n"
            "    return s\n"
        )
        exec(src, ns)
        f = ns["f"]

        # Clear any eq_calls triggered during exec/setup; now run hot to
        # trigger Method-JIT planning & compilation.
        eq_calls.clear()
        for _ in range(2000):
            self.assertEqual(f(4), 5)
        # Normal lookup of 'KeyError'/'len' falls back to builtins via globals
        # probe during interpretation, but JIT planning itself must not invoke
        # custom __eq__ on DICT_KEYS_GENERAL keys. Verify behavior is exact
        # and no exception or miscompilation occurs.
        self.assertEqual(f(4), 5)

        # Now test a globals dict where the colliding key IS in globals and a
        # global IS bound in globals (KeyError = KeyError), so runtime lookup
        # finds the str key directly without ever calling CollidingKey.__eq__,
        # while a buggy planner probing DICT_KEYS_GENERAL on a hash collision
        # WOULD invoke CollidingKey.__eq__!
        eq_calls.clear()
        ns2 = {
            CollidingKey("KeyError"): "trap_k",
            CollidingKey("len"): "trap_l",
            "KeyError": KeyError,
            "len": len,
            "d": {0: 10},
        }
        exec(src, ns2)
        f2 = ns2["f"]
        # Ensure we didn't trigger __eq__ during runtime or JIT planning once
        # strings are present, and test a fresh function that only hits the
        # exception path AFTER compilation (so runtime never looked up KeyError
        # before planning!).
        ns3 = {
            CollidingKey("KeyError"): "trap_k",
            "d": {0: 10, 1: 20},
        }
        src3 = (
            "def g(k):\n"
            "    try:\n"
            "        return d[k]\n"
            "    except KeyError:\n"
            "        return -1\n"
        )
        exec(src3, ns3)
        g = ns3["g"]
        eq_calls.clear()
        # Hot loop never raises KeyError, so runtime NEVER looks up 'KeyError'
        # in ns3 — ONLY Method-JIT compile-time planning (try-except analysis)
        # inspects 'KeyError' in compile_globals!
        for _ in range(2500):
            self.assertEqual(g(0), 10)
        self.assertEqual(eq_calls, [], "JIT planning invoked __eq__ on DICT_KEYS_GENERAL globals")

    # ---- Wide (>16) unpack: no GC-visible half-NULL tuple & exact finalizer order ----

    def test_wide_unpack_no_gc_visible_half_null_tuple(self):
        # Regression for P0-1 / P1-1: wide spans (> _PY_ROP_PARK = 16) must
        # retire any staging or held tuple BEFORE publishing destinations so
        # gc.get_referrers() / gc.get_objects() inside a destination __del__
        # never observes a half-NULL tuple or an extra hold reference, and
        # finalizers fire in exact CPython order.
        n = 20
        targets = ", ".join(f"a{i}" for i in range(n))
        inits = "; ".join(f"a{i} = None" for i in range(2, n))

        class Elem:
            pass

        class ElemWithDel:
            def __init__(self, tag, log):
                self.tag = tag
                self.log = log

            def __del__(self):
                self.log.append(f"elem:{self.tag}")

        class Trigger:
            def __init__(self, tag, probe_elem, leaked, log):
                self.tag = tag
                self.probe_elem = probe_elem
                self.leaked = leaked
                self.log = log

            def __del__(self):
                self.log.append(f"dst:{self.tag}")
                for r in gc.get_referrers(self.probe_elem):
                    if isinstance(r, tuple):
                        self.leaked.append(r)
                        # Reading r[0] / hash(r) must never abort/segfault.
                        _ = r[0]
                        _ = hash(r)

        class TrackedIter:
            def __init__(self, items, log):
                self._it = iter(items)
                self._log = log

            def __iter__(self):
                return self

            def __next__(self):
                return next(self._it)

            def __del__(self):
                self._log.append("src:iter")

        ns = {}
        exec(
            f"def unpack_gen(elems, make_t0, make_t1):\n"
            f"    a0 = make_t0()\n"
            f"    a1 = make_t1()\n"
            f"    {inits}\n"
            f"    ({targets}) = (x for x in elems)\n"
            f"    return a0, a1, a{n - 1}\n"
            f"\n"
            f"def unpack_custom_iter(elems, make_iter, make_t0, make_t1):\n"
            f"    a0 = make_t0()\n"
            f"    a1 = make_t1()\n"
            f"    {inits}\n"
            f"    ({targets}) = make_iter(elems)\n"
            f"    return a0, a1, a{n - 1}\n"
            f"\n"
            f"def unpack_temp_tuple(elems, make_t0, make_t1):\n"
            f"    a0 = make_t0()\n"
            f"    a1 = make_t1()\n"
            f"    {inits}\n"
            f"    ({targets}) = tuple(elems)\n"
            f"    return a0, a1, a{n - 1}\n"
            f"\n"
            f"def unpack_temp_list(elems, make_t0, make_t1):\n"
            f"    a0 = make_t0()\n"
            f"    a1 = make_t1()\n"
            f"    {inits}\n"
            f"    ({targets}) = list(elems)\n"
            f"    return a0, a1, a{n - 1}\n"
            f"\n"
            f"def unpack_star_gen(elems, make_t0, make_t1):\n"
            f"    a0 = make_t0()\n"
            f"    a1 = make_t1()\n"
            f"    {inits}\n"
            f"    (a0, a1, *a2, {', '.join(f'a{i}' for i in range(3, n))}) = (x for x in elems)\n"
            f"    return a0, a1, a2, a{n - 1}\n"
            f"\n"
            f"def unpack_dup_shared_tuple(seq_box, make_later):\n"
            f"    seq = seq_box.pop()\n"
            f"    later = make_later()\n"
            f"    {'; '.join(f'a{i} = None' for i in range(3, n))}\n"
            f"    (seq, seq, later, {', '.join(f'a{i}' for i in range(3, n))}) = seq\n"
            f"    return seq, later, a{n - 1}\n",
            ns,
        )

        # Warm up across interpreter / trace / method JIT tiers.
        plain_elems = [Elem() for _ in range(n)]
        noop = lambda: None
        for _ in range(300):
            ns["unpack_gen"](plain_elems, noop, noop)
            ns["unpack_custom_iter"](plain_elems, lambda xs: TrackedIter(xs, []), noop, noop)
            ns["unpack_temp_tuple"](plain_elems, noop, noop)
            ns["unpack_temp_list"](plain_elems, noop, noop)
            ns["unpack_star_gen"](plain_elems, noop, noop)
            ns["unpack_dup_shared_tuple"]([tuple(plain_elems)], noop)

        # 1. Wide generator, temporary tuple, temporary list, starred generator:
        #    ZERO tuples containing elems[1] may be visible via gc.get_referrers()
        #    during destination __del__, and finalizers fire strictly in order.
        for name in ("unpack_gen", "unpack_temp_tuple", "unpack_temp_list", "unpack_star_gen"):
            elems = [Elem() for _ in range(n)]
            leaked = []
            log = []
            res = ns[name](
                elems,
                lambda: Trigger("a0", elems[1], leaked, log),
                lambda: Trigger("a1", elems[1], leaked, log),
            )
            self.assertEqual(leaked, [], f"{name}: GC saw tuple referrer during wide unpack")
            self.assertEqual(log, ["dst:a0", "dst:a1"], f"{name}: wrong finalizer order")
            self.assertIs(res[0], elems[0])
            self.assertIs(res[1], elems[1])
            self.assertIs(res[-1], elems[-1])
            del res, elems

        # 2. Wide custom temporary iterable: source __del__ must fire BEFORE dst:a0,
        #    and staging tuple must already be gone before both.
        elems = [Elem() for _ in range(n)]
        leaked = []
        log = []
        res = ns["unpack_custom_iter"](
            elems,
            lambda xs: TrackedIter(xs, log),
            lambda: Trigger("a0", elems[1], leaked, log),
            lambda: Trigger("a1", elems[1], leaked, log),
        )
        self.assertEqual(leaked, [])
        self.assertEqual(log, ["src:iter", "dst:a0", "dst:a1"])
        self.assertIs(res[0], elems[0])
        self.assertIs(res[-1], elems[-1])
        del res, elems

        # 3. Wide shared-tuple duplicate-target unpack (`seq, seq, later, ... = seq`):
        #    `hold` must be retired before publishing destinations so elem 0 dies
        #    when the second write to `seq` displaces it, BEFORE `later` is overwritten.
        log = []
        leaked = []
        probe = Elem()
        seq_tuple = (ElemWithDel("e0", log), probe) + tuple(Elem() for _ in range(n - 2))
        seq_box = [seq_tuple]
        del seq_tuple
        res = ns["unpack_dup_shared_tuple"](
            seq_box,
            lambda: Trigger("later", probe, leaked, log),
        )
        self.assertEqual(leaked, [])
        self.assertEqual(log, ["elem:e0", "dst:later"])
        self.assertIs(res[0], probe)
        del res, probe

    def test_x86_const_base_pointed_field_access(self):
        # Regression test for x86-64 field_address() discarding disp (from
        # load_const_base_r10) when dereferencing a _PyJIT_SHAPE_POINTED field
        # (e.g. PyListObject.ob_item) on a watched module-global constant list.
        import _pydatetime

        out = 0
        for year in range(1998, 2005):
            for month in range(1, 13):
                for day in range(1, 29):
                    out += _pydatetime._ymd2ord(year, month, day)
        self.assertGreater(out, 0)

        # Also exercise a fresh module-level constant list indexed after a
        # watched-global read in a hot loop (Method-JIT & Trace-JIT).
        ns = {
            "TABLE": [0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31],
            "SENTINEL": 1,
        }
        exec(
            "def lookup(n):\n"
            "    total = 0\n"
            "    for i in range(n):\n"
            "        m = (i % 12) + 1\n"
            "        total += SENTINEL + TABLE[m]\n"
            "    return total\n",
            ns,
        )
        expected = sum(1 + ns["TABLE"][(i % 12) + 1] for i in range(4000))
        self.assertEqual(ns["lookup"](4000), expected)
        self.assertEqual(ns["lookup"](4000), expected)


if __name__ == "__main__":
    unittest.main()

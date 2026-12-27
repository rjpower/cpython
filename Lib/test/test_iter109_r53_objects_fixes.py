"""Regression tests for Iter 109 Track 109B (Round 53 Objects/** fixes).

Covers:
- R53-N03 (pure-Python Method JIT BaseSlot CHA soundness): Objects/typeobject.c
  (type_update_primary_supers) — require exact reverse-order match between
  tp_mro and the tp_base chain before setting tp_mro_in_primary = 1, so custom
  Meta.mro() order inversions cannot bypass @property/@property.setter via
  GetAttr.BaseSlot / StoreAttr.BaseSlot.
- R53-O05 (pure-Python Method JIT BaseSlot CHA rollback soundness):
  Objects/typeobject.c (type_set_bases_unlocked bail/success paths +
  type_set_module/doc/abstractmethods/annotate/annotations/type_params) —
  reconcile ancestor BaseSlot CHA shadow flags on both success and bail
  rollback paths (and across all tp_dict special-attribute setters).
- R53-O04 & R52-N05 (type_set_bases_unlocked watcher parity):
  Objects/typeobject.c (type_set_bases_unlocked, watched_type_list_drain) —
  restore post-update_all_slots _PyType_Modified_Unlocked(type) so Meta.mro()
  re-arming fires the second watcher notification (matching upstream), while
  clearing self-rearmed tags after a type's own watcher when no subclass is
  tagged (preserving single-notification semantics on self-rearm and the
  supertype non-zero tag invariant).
- R53-N02 (gc_verify holes on OOM tp_cache chain): Objects/typeobject.c
  (type_trace_traverse registered via _PyGC_RegisterTraceTraverse +
  unconditional tp_cache visit in _PyType_TraverseStatic) — mark the entire
  intrusive OOM overflow chain during gc_verify without exposing sibling edges
  in public type_traverse() / gc.get_referents().
- R53-N04 (arbitrary-depth nested OOM notification loss): Objects/typeobject.c
  (watched_type_list shared_inline[16] + 32 private _tp_tail_pad bits +
  7-bit saturating deep_count in _tp_slot_pad) — zero-allocation nested OOM
  re-notification at arbitrary depth with no bit collisions or lost events.
- R53-RACE-01 (own-GIL subinterpreter concurrency): Objects/typeobject.c
  (unconditional PyMutex watched_oom_mutex + per-thread thread_oom_prev chain)
  — eliminate data races and cross-interpreter stack-UAF on watched_oom_stack.
- PyValue_AsKnownObject audit fix: Objects/dictobject.c (dict_selection_matches)
  — guard DK_IS_UNICODE(keys) with PyValue_IsObject(key) before
  PyValue_AsKnownObjectBorrow(key) when a freed general keys table address is
  reused as a Unicode keys table during a dict.popitem() watcher callback.
"""

import gc
import sys
import threading
import unittest

from test.support import import_helper

_testcapi = import_helper.import_module("_testcapi")
_testinternalcapi = import_helper.import_module("_testinternalcapi")


class TestBaseSlotCHASoundnessR53(unittest.TestCase):
    def test_custom_mro_order_inversion_does_not_bypass_baseslot(self):
        # R53-N03 exact pure-Python repro: custom Meta.mro() returns the same
        # 4 classes as the tp_base chain in inverted order
        # [Sub, GrandParent, Base, object].
        setter_log = []

        class GrandParent:
            __slots__ = ()

            @property
            def a(self):
                return 999

            @property
            def b(self):
                return 888

            @b.setter
            def b(self, v):
                setter_log.append(v)

        class Base(GrandParent):
            __slots__ = ("a", "b")

            def __init__(self, a, b):
                self.a = a
                self.b = b

        subs = [type(f"S{i}", (Base,), {"__slots__": ()}) for i in range(5)]

        def read_a(o):
            return o.a

        def write_b(o, v):
            o.b = v

        warm = [subs[i](i + 1, i + 10) for i in range(5)]
        for i in range(5000):
            read_a(warm[i % 5])
            write_b(warm[i % 5], i)

        class Meta(type):
            def mro(cls):
                return [cls, GrandParent, Base, object]

        class Sub(Base, metaclass=Meta):
            __slots__ = ()
            c = 1

        s = Sub.__new__(Sub)
        Base.a.__set__(s, 111)
        Base.b.__set__(s, 222)
        _ = s.c
        self.assertEqual(read_a(s), 999)
        self.assertEqual(s.a, 999)
        write_b(s, 777)
        self.assertEqual(Base.b.__get__(s), 222)
        self.assertEqual(setter_log, [777])

    def test_failed_set_bases_rollback_reconciles_cha_baseslot(self):
        # R53-O05 exact pure-Python repro: Meta.mro() sets C.x = property(...)
        # while C->tp_base is temporarily New, then raises; bail rollback must
        # mark Old as shadowed so JIT BaseSlot fast paths cannot bypass C.x.
        def put(base, o, v):
            base.__dict__["x"].__set__(o, v)
            return o

        armed = False
        setter_calls = []

        class M(type):
            def mro(cls):
                if armed and cls.__name__ == "C":
                    cls.x = property(
                        lambda self: "prop",
                        lambda self, v: setter_calls.append(v),
                    )
                    raise RuntimeError("abort mro")
                return super().mro()

        class Old:
            __slots__ = ("x",)

        class New:
            __slots__ = ("x",)

        class C(Old, metaclass=M):
            __slots__ = ()
            z = 1

        subs = [type(f"S{i}", (Old,), {"__slots__": ()}) for i in range(5)]
        objs = [put(Old, k(), i + 1) for i, k in enumerate(subs)]
        c = put(Old, C(), "slot")

        def read_x(o):
            return o.x

        def write_x(o, v):
            o.x = v

        for i in range(5000):
            read_x(objs[i % 5])
            write_x(objs[i % 5], i)

        armed = True
        with self.assertRaisesRegex(RuntimeError, "abort mro"):
            C.__bases__ = (New,)

        _ = c.z
        write_x(c, 777)
        self.assertEqual(read_x(c), "prop")
        self.assertEqual(setter_calls, [777])
        self.assertEqual(Old.__dict__["x"].__get__(c), "slot")

    def test_failed_set_bases_rollback_with_subclass_mutation(self):
        # Same rollback hazard when a subclass Sub(C) gets a shadowing property
        # while C->tp_base is temporarily New, then Meta.mro() raises.
        def put(base, o, v):
            base.__dict__["x"].__set__(o, v)
            return o

        armed = False
        setter_calls = []
        sub_holder = []

        class M(type):
            def mro(cls):
                if armed and cls.__name__ == "C":
                    sub_holder[0].x = property(
                        lambda self: "sub_prop",
                        lambda self, v: setter_calls.append(v),
                    )
                    raise RuntimeError("abort sub mro")
                return super().mro()

        class Old:
            __slots__ = ("x",)

        class New:
            __slots__ = ("x",)

        class C(Old, metaclass=M):
            __slots__ = ()

        class Sub(C):
            __slots__ = ()
            z = 1

        sub_holder.append(Sub)
        subs = [type(f"S{i}", (Old,), {"__slots__": ()}) for i in range(5)]
        objs = [put(Old, k(), i + 1) for i, k in enumerate(subs)]
        s = put(Old, Sub(), "slot")

        def read_x(o):
            return o.x

        def write_x(o, v):
            o.x = v

        for i in range(5000):
            read_x(objs[i % 5])
            write_x(objs[i % 5], i)

        armed = True
        with self.assertRaisesRegex(RuntimeError, "abort sub mro"):
            C.__bases__ = (New,)

        _ = s.z
        write_x(s, 888)
        self.assertEqual(read_x(s), "sub_prop")
        self.assertEqual(setter_calls, [888])
        self.assertEqual(Old.__dict__["x"].__get__(s), "slot")

    def test_special_type_attr_setters_invalidate_baseslot_cha(self):
        # Setting Sub.__type_params__ writes to Sub.__dict__ directly via
        # type_set_type_params(); if Base defines __slots__ = ("__type_params__",),
        # BaseSlot CHA must be invalidated so JIT reads Sub.__type_params__
        # rather than Base's raw slot.
        class Base:
            __slots__ = ("__type_params__",)

        subs = [type(f"TP{i}", (Base,), {"__slots__": ()}) for i in range(5)]
        objs = []
        for i, k in enumerate(subs):
            o = k()
            Base.__dict__["__type_params__"].__set__(o, f"slot_{i}")
            objs.append(o)

        def read_tp(o):
            return o.__type_params__

        for i in range(5000):
            read_tp(objs[i % 5])

        class Sub(Base):
            __slots__ = ()
            z = 1

        s = Sub()
        Base.__dict__["__type_params__"].__set__(s, "raw_slot")
        Sub.__type_params__ = ("shadow_param",)
        _ = s.z
        self.assertEqual(read_tp(s), ("shadow_param",))


class TestTypeSetBasesWatcherParityR53(unittest.TestCase):
    def test_set_bases_meta_mro_rearm_fires_second_watcher(self):
        # R53-O04 exact repro: Meta.mro(D) re-arms C before update_all_slots(),
        # so C's type watcher must fire twice (matching upstream).
        class M(type):
            def mro(cls):
                if cls.__name__ == "D":
                    getattr(C, "foo", None)
                return super().mro()

        class P:
            pass

        class Q:
            pass

        class C(P):
            foo = 1

        class D(C, metaclass=M):
            pass

        w = _testcapi.add_type_watcher(0)
        try:
            _testcapi.watch_type(w, C)
            _ = C.foo
            _testcapi.get_type_modified_events()
            C.__bases__ = (Q,)
            cnt = _testcapi.get_type_modified_events().count(C)
        finally:
            _testcapi.clear_type_watcher(w)

        self.assertEqual(cnt, 2)

    def test_set_bases_self_watcher_rearm_fires_once(self):
        # R52-N05 regression guard: if Child's own watcher re-arms Child
        # during mro_internal(), Child's watcher must still fire only once.
        class Base:
            a = 1

        class Other:
            a = 2

        class Child(Other):
            a = 999

        wid1 = _testcapi.add_type_watcher(1)
        wid0 = _testcapi.add_type_watcher(0)
        old = sys.unraisablehook

        def hook(u):
            _ = Child.a

        try:
            _testcapi.watch_type(wid1, Child)
            _testcapi.watch_type(wid0, Child)
            _ = Child.a
            _testcapi.get_type_modified_events()
            sys.unraisablehook = hook
            Child.__bases__ = (Base,)
            evs = [t.__name__ for t in _testcapi.get_type_modified_events()]
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid1)
            _testcapi.clear_type_watcher(wid0)

        self.assertEqual(evs, ["Child"])

    def test_setattr_watcher_rearm_subclass_no_stale_cache(self):
        # R52-O04 Case A + supertype invariant: when C's watcher re-arms
        # subclass D, both D.y = 2 notifies D AND subsequent C.x = 2 updates
        # D.x without serving a stale cached value.
        class C:
            x = 0

        class D(C):
            pass

        events = []

        def hook(u):
            msg = u.err_msg or ""
            if repr(D) in msg:
                events.append("D")
            elif repr(C) in msg:
                events.append("C")
                _ = D.x

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            _testcapi.watch_type(wid, C)
            _testcapi.watch_type(wid, D)
            _ = D.x
            C.x = 1
            D.y = 2
            C.x = 2
            self.assertEqual(D.x, 2)
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertEqual(events[:3], ["D", "C", "D"])


class TestWatchedOomStackR53(unittest.TestCase):
    def test_oom_tp_cache_gc_verify_no_holes_and_no_referent_leak(self):
        # R53-N02 exact repro + stronger variant dropping refs during both
        # inline-item drain and overflow-chain drain.
        if not hasattr(_testinternalcapi, "gc_verify"):
            self.skipTest("gc_verify not available")

        class Root:
            x = 0

        kids = [type(f"K{i}", (Root,), {}) for i in range(40)]
        kid_set = set(kids)
        done = [False]
        holes_seen = []
        leaked_edges = []

        def hook(u):
            _testcapi.remove_mem_hooks()
            msg = u.err_msg or ""
            # Check gc.get_referents() never leaks sibling edges via tp_cache.
            for k in kids:
                refs = [
                    r for r in gc.get_referents(k)
                    if isinstance(r, type) and r in kid_set and r is not k
                ]
                if refs:
                    leaked_edges.append((k.__name__, [r.__name__ for r in refs]))
            if ("'K16'" in msg or ".K16'" in msg) and not done[0]:
                done[0] = True
                # Drop Python strong references to K17..K39 while they remain
                # solely owned by watched_oom_stack's intrusive tp_cache chain.
                kids[17:] = []
                holes_seen.append(len(_testinternalcapi.gc_verify()))

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for c in kids:
                _testcapi.watch_type(wid, c)
            for n in range(8):
                if done[0]:
                    break
                for c in kids:
                    _ = c.x
                del c
                _testcapi.set_nomemory(n, 2)
                try:
                    Root.x = n + 1
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertTrue(done[0])
        self.assertEqual(holes_seen, [0])
        self.assertEqual(leaked_edges, [])

    def test_oom_tp_cache_gc_verify_head_dropped_during_inline_drain(self):
        # Drop ALL Python references to overflow_head (K16) AND K17..K39 while
        # draining inline_buf (K0); gc_verify must still mark the entire chain
        # from C-stack overflow_cur via type_trace_traverse.
        if not hasattr(_testinternalcapi, "gc_verify"):
            self.skipTest("gc_verify not available")

        class Root:
            x = 0

        kids = [type(f"H{i}", (Root,), {}) for i in range(36)]
        done = [False]
        holes_seen = []

        def hook(u):
            _testcapi.remove_mem_hooks()
            msg = u.err_msg or ""
            if ("'H0'" in msg or ".H0'" in msg) and not done[0]:
                done[0] = True
                kids[16:] = []
                holes_seen.append(len(_testinternalcapi.gc_verify()))

        wid = _testcapi.add_type_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for c in kids:
                _testcapi.watch_type(wid, c)
            for c in kids:
                _ = c.x
            del c
            _testcapi.set_nomemory(0, 1)
            try:
                Root.x = 1
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
        finally:
            sys.unraisablehook = old
            _testcapi.clear_type_watcher(wid)

        self.assertTrue(done[0])
        self.assertEqual(holes_seen, [0])

    def _run_nested_oom_depth(self, depth, shared_per_level):
        # Build an outer Root with 18 padding subclasses + `shared_per_level`
        # shared subclasses that inherit from all `depth` inner roots H[0..depth-1].
        # Each level overflows inline_buf[16] under OOM and touches all shared
        # subclasses (already pending in Root's overflow chain).
        class Root:
            x = 0

        root_pad = [type(f"R{i}", (Root,), {}) for i in range(18)]
        H = [type(f"H{k}", (), {"v": 0}) for k in range(depth)]
        H_pads = []
        for k, hk in enumerate(H):
            H_pads.extend([type(f"HP{k}_{i}", (hk,), {}) for i in range(18)])

        # Shared classes inheriting from Root and all H[0..depth-1]
        bases_all = (Root,) + tuple(H)
        shared_cls = [
            type(f"SH{j}", bases_all, {}) for j in range(shared_per_level)
        ]

        all_types = root_pad + shared_cls + H_pads
        shared_names = {c.__name__ for c in shared_cls}

        def run_case(use_oom):
            counts = {name: 0 for name in shared_names}
            stage = [0]

            def prime_tree(c):
                getattr(c, "_p", None)
                for sc in c.__subclasses__():
                    prime_tree(sc)

            def trigger(root_cls, attr, val):
                prime_tree(root_cls)
                if use_oom:
                    _testcapi.set_nomemory(0, 1)
                try:
                    setattr(root_cls, attr, val)
                except MemoryError:
                    pass
                finally:
                    if use_oom:
                        _testcapi.remove_mem_hooks()

            def hook(u):
                if use_oom:
                    _testcapi.remove_mem_hooks()
                msg = u.err_msg or ""
                if "'R16'" in msg or ".R16'" in msg:
                    if stage[0] == 0:
                        stage[0] = 1
                        trigger(H[0], "v", 2)
                    return
                for name in shared_names:
                    if f"'{name}'" in msg or f".{name}'" in msg:
                        counts[name] += 1
                        if name == "SH0" and 1 <= stage[0] < depth:
                            lvl = stage[0]
                            stage[0] = lvl + 1
                            trigger(H[lvl], "v", 2)
                        break

            wid = _testcapi.add_type_watcher(1)
            old, sys.unraisablehook = sys.unraisablehook, hook
            try:
                for c in all_types:
                    _testcapi.watch_type(wid, c)
                prime_tree(Root)
                if use_oom:
                    _testcapi.set_nomemory(0, 1)
                try:
                    Root.x = 2
                except MemoryError:
                    pass
                finally:
                    _testcapi.remove_mem_hooks()
            finally:
                sys.unraisablehook = old
                _testcapi.clear_type_watcher(wid)

            return stage[0], sum(counts.values()), counts

        return run_case(False), run_case(True)

    def test_oom_nested_depth_8_no_lost_notify(self):
        # R53-N04 exact repro scenario (depth 8, 2 shared types).
        (s0, tot0, c0), (s1, tot1, c1) = self._run_nested_oom_depth(8, 2)
        self.assertEqual(s0, 8)
        self.assertEqual(s1, 8)
        self.assertEqual(tot1, tot0)
        self.assertEqual(c1, c0)

    def test_oom_nested_depth_20_shared_inline_no_lost_notify(self):
        # Exercises shared_inline[] at depth 20 (zero bit collisions).
        (s0, tot0, c0), (s1, tot1, c1) = self._run_nested_oom_depth(20, 4)
        self.assertEqual(s0, 20)
        self.assertEqual(s1, 20)
        self.assertEqual(tot1, tot0)
        self.assertEqual(c1, c0)

    def test_oom_nested_overflow_shared_inline_private_bits(self):
        # 20 shared types per level overflows shared_inline[16] and exercises
        # the 32 per-frame private bits in PyTypeObject._tp_tail_pad.
        (s0, tot0, c0), (s1, tot1, c1) = self._run_nested_oom_depth(10, 20)
        self.assertEqual(s0, 10)
        self.assertEqual(s1, 10)
        self.assertEqual(tot1, tot0)
        self.assertEqual(c1, c0)

    def test_oom_nested_overflow_all_32_private_bits_deep_count(self):
        # Depth 35 with 20 shared types per level overflows shared_inline[16]
        # AND all 32 private bits in _tp_tail_pad, exercising the 7-bit
        # saturating deep_count fallback in _tp_slot_pad without losing any
        # notifications.
        (s0, tot0, c0), (s1, tot1, c1) = self._run_nested_oom_depth(35, 20)
        self.assertEqual(s0, 35)
        self.assertEqual(s1, 35)
        self.assertEqual(tot1, tot0)
        self.assertEqual(c1, c0)

    def test_own_gil_subinterpreters_concurrent_watched_types(self):
        # R53-RACE-01: exercise watched type modification across concurrent
        # PEP 684 own-GIL subinterpreters, plus OOM watched_oom_stack drains
        # inside a subinterpreter lifecycle (kept sequential with set_nomemory
        # since _testcapi.set_nomemory mutates process-global allocator hooks).
        _interpreters = import_helper.import_module("_interpreters")

        concurrent_script = """
import sys
import _testcapi as t

class Root:
    x = 0

kids = [type(f"Sub{i}", (Root,), {}) for i in range(28)]
seen = [0]

def hook(u):
    seen[0] += 1

wid = t.add_type_watcher(1)
old, sys.unraisablehook = sys.unraisablehook, hook
try:
    for c in kids:
        t.watch_type(wid, c)
    for n in range(15):
        for c in kids:
            _ = c.x
        Root.x = n + 1
finally:
    sys.unraisablehook = old
    t.clear_type_watcher(wid)

assert seen[0] == 15 * 28, f"expected {15 * 28}, got {seen[0]}"
"""

        oom_subinterp_script = """
import sys
import _testcapi as t

class Root:
    x = 0

kids = [type(f"OomSub{i}", (Root,), {}) for i in range(28)]
seen = [0]

def hook(u):
    t.remove_mem_hooks()
    seen[0] += 1

wid = t.add_type_watcher(1)
old, sys.unraisablehook = sys.unraisablehook, hook
try:
    for c in kids:
        t.watch_type(wid, c)
    for n in range(8):
        for c in kids:
            _ = c.x
        t.set_nomemory(0, 1)
        try:
            Root.x = n + 1
        except MemoryError:
            pass
        finally:
            t.remove_mem_hooks()
finally:
    sys.unraisablehook = old
    t.clear_type_watcher(wid)

assert seen[0] == 8 * 28, f"expected {8 * 28}, got {seen[0]}"
"""

        errors = []

        def worker():
            interp = _interpreters.create()
            try:
                _interpreters.run_string(interp, concurrent_script)
            except BaseException as exc:
                errors.append(exc)
            finally:
                _interpreters.destroy(interp)

        threads = [threading.Thread(target=worker) for _ in range(2)]
        for th in threads:
            th.start()
        for th in threads:
            th.join()

        self.assertEqual(errors, [])

        # Also exercise OOM watched_oom_stack drains inside a fresh own-GIL
        # subinterpreter and verify clean teardown.
        interp = _interpreters.create()
        try:
            _interpreters.run_string(interp, oom_subinterp_script)
        finally:
            _interpreters.destroy(interp)


class TestDictSelectionMatchesInlineKeyReuse(unittest.TestCase):
    def test_dict_popitem_watcher_reuses_keys_as_unicode_for_inline_int_key(self):
        # Audit finding in Objects/dictobject.c:dict_selection_matches():
        # when a dict watcher clears a general dict holding an inline int key
        # and inserts a Unicode key (reusing the freed PyDictKeysObject address
        # with dk_kind == DICT_KEYS_UNICODE), dict_selection_matches() must
        # check PyValue_IsObject(key) before PyValue_AsKnownObjectBorrow(key).
        active = [None]
        triggered = [0]

        def hook(u):
            d = active[0]
            if d is not None:
                active[0] = None
                triggered[0] += 1
                d.clear()
                # Insert enough string keys to reuse common general-table
                # allocation sizes with a Unicode keys table.
                for j in range(6):
                    d[f"u{j}"] = "v"

        wid = _testcapi.add_dict_watcher(1)
        old, sys.unraisablehook = sys.unraisablehook, hook
        try:
            for _ in range(50):
                d = {1: "v", 2: "v", 3: "v", 4: "v", 5: "v"}
                _testcapi.watch_dict(wid, d)
                active[0] = d
                k, v = d.popitem()
                self.assertEqual((k, v), ("u5", "v"))
                _testcapi.unwatch_dict(wid, d)
        finally:
            active[0] = None
            sys.unraisablehook = old
            _testcapi.clear_dict_watcher(wid)

        self.assertEqual(triggered[0], 50)


if __name__ == "__main__":
    unittest.main()

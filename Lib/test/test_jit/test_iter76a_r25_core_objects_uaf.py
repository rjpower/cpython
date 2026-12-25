"""Iter 76A regression & contract tests for Round-25 core runtime, Objects/, and .rop bugs:

- Opus R25-01: _Py_NO_GC_HEAD trashcan _Py_OBJ_IN_TRASHCAN flag prevents _Py_TryIncref()
               and _is_dead() from reviving dead parked objects across weakref callbacks,
               weakref.ref() reuse, target dereference, and asyncio.all_tasks().
- Opus R25-02: clear_managed_weakrefs() zero-alloc 2-pass intrusive callback queue
               eliminates OOM flush UAF when a dying weakref owns sibling weakrefs.
- Opus R25-03: _PyValue_IterStep() pins borrowed iterators across pending finalizer
               drains and dispatch so re-entrant __del__ cannot free the iterator under it.
- Neon R25-06: _PyEval_ProcessError() preserves tstate->current_exception across
               error_apply_recipe / error_clear_slots / _PyEval_clear_error_frame so
               deque_dealloc -> deque_clear OOM PyErr_Clear() cannot wipe live exceptions.
- Opus R25-08 / Neon R25-04: Classify* and _PySpec_PrepareFunctionExec externs declare
               allocates(absorbed) so OOM during code lowering passes _PyHonesty_Check.
- Opus R25-09: framelocalsproxy_hasval() inspects cell PyValue directly without boxing,
               preventing swallowed MemoryError in len(proxy) / proxy.keys() / contains.
- Opus R25-12: OrderedDict.pop() / popitem() pop PyValue without boxing so OOM never
               desyncs the order list from the underlying hash table.
"""

import collections
import functools
import gc
import itertools
import json
import sys
import threading
import unittest
import warnings
import weakref

from test.support import import_helper


class TestIter76AR25CoreObjects(unittest.TestCase):
    # ------------------------------------------------------------------
    # Opus R25-01a: Trashcan-parked weakref must not be revived for callbacks
    # ------------------------------------------------------------------
    def test_r25_01a_trashcan_weakref_callback_no_revive(self):
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            class C:
                pass

            hits = 0

            def cb(r):
                nonlocal hits
                hits += 1

            def run():
                chain = None
                for _ in range(100_000):
                    o = C()
                    chain = [chain, o, weakref.ref(o, cb)]
                    del o
                chain = None

            old_size = threading.stack_size(1 << 20)
            try:
                t = threading.Thread(target=run)
                t.start()
                t.join()
            finally:
                threading.stack_size(old_size)
            self.assertEqual(hits, 0)
        finally:
            if was_enabled:
                gc.enable()

    # ------------------------------------------------------------------
    # Opus R25-01b: Trashcan-parked weakref must not be reused by weakref.ref()
    #               and a parked target must appear dead to weakref deref / is_dead
    # ------------------------------------------------------------------
    def test_r25_01b_trashcan_weakref_reuse_and_target_dead(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        left = _testinternalcapi.get_c_recursion_remaining
        old_limit = sys.getrecursionlimit()
        sys.setrecursionlimit(max(old_limit, 10**6))
        try:
            def at_edge(fn):
                out = []

                def down(_):
                    if left() == 0:
                        out.append(fn())
                        return 0
                    return max((0,), key=down)

                down(0)
                return out[0]

            class C:
                pass

            o = C()
            filler = [[[]]]
            box = [weakref.ref(o)]
            old_id = id(box[0])

            def edge_reuse():
                filler.clear()
                box.clear()  # last ref dropped: weakref parked in trashcan
                n = weakref.getweakrefcount(o)
                live_refs = weakref.getweakrefs(o)
                dunder = o.__weakref__
                fresh = weakref.ref(o)
                return n, len(live_refs), dunder is None, id(fresh)

            n, n_live, dunder_is_none, fresh_id = at_edge(edge_reuse)
            self.assertEqual(n, 1)
            self.assertEqual(n_live, 0)
            self.assertTrue(dunder_is_none)
            self.assertNotEqual(fresh_id, old_id)

            # Also verify weakref dereference of a trashcan-parked target sees None.
            target_box = [C()]
            target_ref = weakref.ref(target_box[0])
            filler2 = [[[]]]

            def edge_target():
                filler2.clear()
                target_box.clear()  # target parked in trashcan
                return target_ref()

            self.assertIsNone(at_edge(edge_target))
        finally:
            sys.setrecursionlimit(old_limit)

    # ------------------------------------------------------------------
    # Opus R25-01c: asyncio.all_tasks() must not revive a trashcan-parked Task
    # ------------------------------------------------------------------
    def test_r25_01c_trashcan_asyncio_all_tasks_no_dead_task(self):
        _testinternalcapi = import_helper.import_module("_testinternalcapi")
        _asyncio = import_helper.import_module("_asyncio")
        left = _testinternalcapi.get_c_recursion_remaining
        old_limit = sys.getrecursionlimit()
        sys.setrecursionlimit(max(old_limit, 10**6))
        try:
            def at_edge(fn):
                out = []

                def down(_):
                    if left() == 0:
                        out.append(fn())
                        return 0
                    return max((0,), key=down)

                down(0)
                return out[0]

            class Loop:
                def get_debug(self):
                    return False

                def call_soon(self, cb, *a, context=None):
                    return None

                def call_exception_handler(self, ctx):
                    pass

            async def coro():
                pass

            loop = Loop()
            prev_loop = _asyncio._get_running_loop()
            _asyncio._set_running_loop(loop)
            try:
                with warnings.catch_warnings():
                    warnings.simplefilter("ignore")
                    filler = [[[]]]
                    box = [_asyncio.Task(coro(), loop=loop)]
                    self.assertEqual(len(_asyncio.all_tasks(loop)), 1)

                    def edge():
                        filler.clear()
                        box.clear()
                        return len(_asyncio.all_tasks(loop))

                    n = at_edge(edge)
                    self.assertEqual(n, 0)
            finally:
                _asyncio._set_running_loop(prev_loop)
        finally:
            sys.setrecursionlimit(old_limit)

    # ------------------------------------------------------------------
    # Opus R25-02: clear_managed_weakrefs OOM must not walk freed weakrefs
    # ------------------------------------------------------------------
    def test_r25_02_clear_managed_weakrefs_oom(self):
        _testcapi = import_helper.import_module("_testcapi")
        was_enabled = gc.isenabled()
        gc.disable()
        try:
            class X:
                pass

            class Ref(weakref.ref):
                pass

            class CB:
                def __call__(self, r):
                    pass

            def noop(r):
                pass

            for k in range(12):
                x = X()
                cb = CB()
                cb.refs = [weakref.ref(x, noop) for _ in range(40)]
                r = Ref(x, cb)
                r.obj = x
                del x, cb
                _testcapi.set_nomemory(k, k + 1)
                try:
                    del r
                finally:
                    _testcapi.remove_mem_hooks()
        finally:
            if was_enabled:
                gc.enable()

    # ------------------------------------------------------------------
    # Opus R25-03: _PyValue_IterStep pins borrowed iterator across finalizer drain
    # ------------------------------------------------------------------
    def test_r25_03_iterstep_borrowed_iterator_no_uaf(self):
        # pairwise
        keep, nums = [], [10, 20, 30]

        class DPairwise:
            def __del__(self):
                for _ in pw:
                    pass
                keep.append(map(str, nums))

        d = {"a": DPairwise(), "b": 1, "c": 2}
        pw = itertools.pairwise(map(d.__delitem__, ["a", "b", "c"]))
        self.assertEqual(next(pw, "stop"), "stop")

        # cycle
        class KCycle(str):
            def __del__(self):
                for _ in range(3):
                    next(cyc)

        cyc = itertools.cycle(map(int, ["1"]))
        dc = {KCycle("k"): cyc}
        mc = map(itertools.cycle.__next__, iter(functools.partial(dc.pop, "k"), None))
        self.assertEqual(next(mc), 1)

        # islice
        class KIslice(str):
            def __del__(self):
                for _ in range(3):
                    next(isl, None)

        isl = itertools.islice(map(int, ["1"]), None)
        di = {KIslice("k"): isl}
        mi = map(itertools.islice.__next__, iter(functools.partial(di.pop, "k"), None))
        self.assertEqual(next(mi, "stop"), "stop")

        # chain.from_iterable (must never return 'STOLEN' via UAF)
        keep_ch, victim = [], ("STOLEN",)

        class DChain:
            def __del__(self):
                for _ in ch:
                    pass
                keep_ch.append(iter(victim))

        dch = {"a": DChain(), "b": 1, "c": 2}
        src = itertools.batched(map(dch.__delitem__, ["a", "b", "c"]), 1)
        ch = itertools.chain.from_iterable(src)
        r = next(ch, "stop")
        self.assertNotEqual(r, "STOLEN")

    # ------------------------------------------------------------------
    # Neon R25-06: _PyEval_ProcessError preserves exception across deque_dealloc OOM
    # ------------------------------------------------------------------
    def test_r25_06_process_error_deque_oom_preserves_exception(self):
        _testcapi = import_helper.import_module("_testcapi")

        def unwind_unhandled():
            d = collections.deque([1, 2])
            _testcapi.set_nomemory(0, 0)
            raise ValueError("boom")

        caught = None
        try:
            unwind_unhandled()
        except (MemoryError, ValueError) as exc:
            _testcapi.remove_mem_hooks()
            caught = type(exc)
        finally:
            _testcapi.remove_mem_hooks()
        self.assertIn(caught, (MemoryError, ValueError))

        def unwind_handled():
            d = collections.deque([1, 2])
            try:
                _testcapi.set_nomemory(0, 0)
                raise ValueError("boom")
            except (MemoryError, ValueError) as exc:
                _testcapi.remove_mem_hooks()
                return type(exc)
            finally:
                _testcapi.remove_mem_hooks()
            return None

        self.assertIn(unwind_handled(), (MemoryError, ValueError))

    # ------------------------------------------------------------------
    # Opus R25-08 / Neon R25-04: Classify* & PrepareFunctionExec honesty under OOM
    # ------------------------------------------------------------------
    def test_r25_08_classify_honesty_oom(self):
        _testcapi = import_helper.import_module("_testcapi")

        # call.ClassifyKw via functools.lru_cache
        for k in range(12):
            _testcapi.set_nomemory(k, k + 1)
            try:
                functools.lru_cache(maxsize=4)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

        # call.ClassifyKw via json.dumps
        hold = [(i,) for i in range(500)]
        payload = ["hello_world_long_string_" * 10]
        for k in range(25):
            hold.extend((i,) for i in range(20))
            _testcapi.set_nomemory(k, 0)
            try:
                json.dumps(payload)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

        # fb.ClassifyGetattr / ClassifyGetmethod / ClassifyGetitem / ClassifySetattr /
        # obj.ValidateGenMethod / fb.FindPyMethod on freshly created unlowered functions
        for k in range(8):
            class Box:
                def __init__(self, v):
                    self.v = v

                @property
                def prop(self):
                    return self.v

                def meth(self):
                    return self.v

                def __getitem__(self, idx):
                    return self.v + idx

                def __add__(self, other):
                    return self.v + other

                def __iter__(self):
                    yield self.v

            b = Box(1)

            def probe(obj):
                x = obj.prop
                y = obj.meth()
                z = obj[1]
                w = obj + 2
                obj.v = 3
                s = 0
                for item in obj:
                    s += item
                return x + y + z + w + s

            # Warm up to trigger specialization on fresh unlowered methods
            _testcapi.set_nomemory(k, k + 1)
            try:
                for _ in range(10):
                    probe(b)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

    # ------------------------------------------------------------------
    # Opus R25-09: framelocalsproxy_hasval must not swallow cell-boxing OOM
    # ------------------------------------------------------------------
    def test_r25_09_framelocalsproxy_hasval_cell_oom(self):
        _testcapi = import_helper.import_module("_testcapi")

        def target():
            x = 1 << 40  # inline int inside a cell
            def inner():
                return x
            return sys._getframe(), inner

        frame, _inner = target()
        proxy = frame.f_locals
        for k in range(10):
            _testcapi.set_nomemory(k, k + 1)
            try:
                n = len(proxy)
                self.assertEqual(n, 2)
                keys = proxy.keys()
                self.assertIn("x", keys)
                self.assertTrue("x" in proxy)
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()

    # ------------------------------------------------------------------
    # Opus R25-12: OrderedDict.pop() / popitem() must stay consistent under OOM
    # ------------------------------------------------------------------
    def test_r25_12_odict_pop_and_popitem_oom_consistent(self):
        _testcapi = import_helper.import_module("_testcapi")
        big = 1 << 40  # inline int in PyJIT; heap box allocates 2 digits

        def do_pop(od):
            return od.pop("a")

        def do_pop_default(od):
            return od.pop("a", big)

        def do_popitem(od):
            return od.popitem()

        for fn in (do_pop, do_pop_default, do_popitem):
            fn(collections.OrderedDict(a=big))
            for k in range(12):
                od = collections.OrderedDict(a=big)
                _testcapi.set_nomemory(k, k + 1)
                try:
                    res = fn(od)
                except MemoryError:
                    res = None
                finally:
                    _testcapi.remove_mem_hooks()
                self.assertEqual(len(od), len(list(od)),
                                 f"{fn.__name__} k={k}: len={len(od)} list={list(od)}")
                if len(od) == 1:
                    self.assertIn("a", od)
                    self.assertEqual(od.pop("a"), big)
                else:
                    self.assertNotIn("a", od)
                    if res is not None:
                        if fn is do_popitem:
                            self.assertEqual(res, ("a", big))
                        else:
                            self.assertEqual(res, big)

        # Verify default fallback when missing (inline int default)
        od_empty = collections.OrderedDict()
        self.assertEqual(od_empty.pop("missing", big), big)
        with self.assertRaises(KeyError):
            od_empty.pop("missing")


if __name__ == "__main__":
    unittest.main()

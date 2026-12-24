"""Regression tests for PyJIT Iter 61 Track 61B:
1. Universal C-API iterator & tuple-recycling finalizer drain architecture
   (R18-Neon #3, #4, #5, #6):
   - Objects/abstract.c: _PyValue_IterStep drains pending finalizers before
     advancing any iterator (covering PyIter_Next, PyIter_NextItem,
     _PyValue_IterNext, and direct _PyValue_IterStep loops across stdlib
     Modules/* and third-party C extensions).
   - Objects/tupleobject.c: PyTuple_SetValue and _PyTuple_ReplaceTakeValue
     drain displaced slots synchronously on the cold rc == 0 path.
   - Objects/odictobject.c: OrderedDict.items() recycles its result pair
     before draining old_key then old_val (keeping old_val alive while
     old_key.__del__ runs).
   - Modules/_functoolsmodule.c (reduce), Modules/_collectionsmodule.c
     (deque.extend/extendleft/consume/richcompare, Counter), Modules/mathmodule.c
     (prod, fsum, sumprod cached tp_iternext), Modules/arraymodule.c
     (array.init, array.extend), Modules/_io/iobase.c (writelines), plus
     universal PyIter_Next consumers (BytesIO.writelines, csv.writer, bytes).
2. sys.monitoring.DISABLE across multi-word register-IR E.INSTRUCTION offsets
   (R18-Opus #2):
   - Returning DISABLE clears the tool across ALL register-IR words sharing
     the same bytecode offset (and immediately across opt_instr_mask reps on
     pinned FAST code), matching upstream PEP 669 semantics and restart_events().
"""

import array
import collections
import csv
import functools
import gc
import io
import math
import operator
import sys
import unittest
import weakref


class TestOrderedDictItemsRecycleDrain(unittest.TestCase):

    def test_odict_items_recycle_preserves_val_weakref_during_key_del(self):
        """R18-03: old_value must stay alive while old_key.__del__ runs."""
        log = []
        w_val = None
        od = None
        k1_ref = None
        armed = False

        class Key:
            def __init__(self, tag):
                self.tag = tag

            def __hash__(self):
                nonlocal armed, k1_ref
                if armed and self.tag == "k2":
                    armed = False
                    del od[k1_ref]
                    k1_ref = None
                return hash(self.tag)

            def __eq__(self, other):
                return isinstance(other, Key) and self.tag == other.tag

            def __del__(self):
                if self.tag == "k1":
                    log.append(("k1_del", "v1_alive", w_val() is not None))

        class Val:
            def __init__(self, tag):
                self.tag = tag

        od = collections.OrderedDict()
        k1, v1 = Key("k1"), Val("v1")
        k2, v2 = Key("k2"), Val("v2")
        w_val = weakref.ref(v1, lambda r: log.append("v1_wr"))
        k1_ref = k1
        od[k1] = v1
        od[k2] = v2
        del k1, v1, k2, v2
        it = iter(od.items())
        p1 = next(it)
        del p1
        armed = True
        p2 = next(it)
        del p2, it, od
        self.assertEqual(log, [("k1_del", "v1_alive", True), "v1_wr"])

    def test_odict_items_reentrant_next_in_key_del(self):
        """Re-entrant next(it) inside old_key.__del__ must not corrupt recycled pair."""
        log = []
        od = None
        it = None
        k1_ref = None
        armed = False

        class Key:
            def __init__(self, tag):
                self.tag = tag

            def __hash__(self):
                nonlocal armed, k1_ref
                if armed and self.tag == "k2":
                    armed = False
                    del od[k1_ref]
                    k1_ref = None
                return hash(self.tag)

            def __eq__(self, other):
                return isinstance(other, Key) and self.tag == other.tag

            def __del__(self):
                if self.tag == "k1":
                    gc.collect()
                    try:
                        next(it)
                    except RuntimeError as exc:
                        log.append(("reentrant_err", type(exc).__name__))

        od = collections.OrderedDict()
        k1, k2, k3 = Key("k1"), Key("k2"), Key("k3")
        k1_ref = k1
        od[k1] = 10
        od[k2] = 20
        od[k3] = 30
        del k1, k2, k3
        it = iter(od.items())
        p1 = next(it)
        del p1
        armed = True
        p2 = next(it)
        self.assertEqual((p2[0].tag, p2[1]), ("k2", 20))
        self.assertEqual(log, [("reentrant_err", "RuntimeError")])
        del p2, it, od


class TestFunctoolsReduceDrain(unittest.TestCase):

    def test_reduce_c_callable_and_weakref_order(self):
        """R18-04: PyTuple_SetValue drains args[0] before replacing args[1]."""
        log1 = []
        src1 = [1, 2, 3, 4]

        class N(int):
            def __del__(self):
                v = int(self)
                log1.append(v)
                if v == 1:
                    src1.clear()

        res1 = functools.reduce(operator.add, map(N, src1))
        self.assertEqual(int(res1), 6)
        self.assertEqual(log1, [1, 2, 3])

        log2 = []
        w_b = None

        class A:
            def __del__(self):
                log2.append(("A_del", "B_alive", w_b() is not None))

        class B:
            pass

        def gen():
            nonlocal w_b
            a, b = A(), B()
            w_b = weakref.ref(b, lambda r: log2.append("B_wr"))
            lst = [a, b, 3]
            del a, b
            while lst:
                yield lst.pop(0)

        functools.reduce(lambda x, y: 0, gen())
        self.assertEqual(log2, [("A_del", "B_alive", True), "B_wr"])


class TestCollectionsDrain(unittest.TestCase):

    def test_deque_extend_extendleft_and_maxlen_zero(self):
        """R18-05: deque.extend / extendleft / maxlen=0 drain per iteration."""
        def run_deque(left):
            log = []
            src = [1, 2, 3, 4]

            class N(int):
                def __del__(self):
                    v = int(self)
                    log.append(v)
                    if v == 1:
                        src.clear()

            dq = collections.deque(maxlen=1)
            (dq.extendleft if left else dq.extend)(map(N, src))
            vals = [int(x) for x in dq]
            log_live = list(log)
            del dq
            return vals, log_live, log

        for left in (False, True):
            with self.subTest(left=left):
                vals, log_live, log_after = run_deque(left)
                self.assertEqual(vals, [2])
                self.assertEqual(log_live, [1])
                self.assertEqual(log_after, [1, 2])

        # maxlen == 0 (consume_iterator path)
        log0 = []
        src0 = [1, 2, 3, 4]

        class N0(int):
            def __del__(self):
                v = int(self)
                log0.append(v)
                if v == 1:
                    src0.clear()

        dq0 = collections.deque(maxlen=0)
        dq0.extend(map(N0, src0))
        self.assertEqual(list(dq0), [])
        self.assertEqual(log0, [1])

    def test_counter_fast_and_slow_and_list_paths(self):
        """R18-05: Counter _count_elements drains duplicate keys per iteration."""
        log = []
        src = [1, 1, 2, 3]

        class N(int):
            def __del__(self):
                v = int(self)
                log.append(v)
                if v == 1:
                    src.clear()

        c = collections.Counter(map(N, src))
        self.assertEqual(sorted((int(k), v) for k, v in c.items()), [(1, 2)])
        self.assertEqual(log, [1])
        del c
        self.assertEqual(log, [1, 1])

        # Slow mapping path (overridden __setitem__)
        log_slow = []
        src_slow = [1, 1, 2, 3]

        class NSlow(int):
            def __del__(self):
                v = int(self)
                log_slow.append(v)
                if v == 1:
                    src_slow.clear()

        class SlowCounter(collections.Counter):
            def __setitem__(self, k, v):
                super().__setitem__(k, v)

        cs = SlowCounter(map(NSlow, src_slow))
        self.assertEqual(sorted((int(k), v) for k, v in cs.items()), [(1, 2)])
        self.assertEqual(log_slow, [1])
        del cs
        self.assertEqual(log_slow, [1, 1])


class TestMathArrayIoAndUniversalCDrain(unittest.TestCase):

    def _run_c_consumer(self, fn):
        log = []
        src = [1, 2, 3, 4]

        class N(int):
            def __del__(self):
                v = int(self)
                log.append(v)
                if v == 1:
                    src.clear()

        try:
            res = ("ok", fn(N, src))
        except Exception as e:
            res = ("err", type(e).__name__, str(e))
        return res, log

    def test_math_prod_fsum_sumprod(self):
        """R18-06: math.prod, math.fsum, math.sumprod drain per iteration."""
        self.assertEqual(
            self._run_c_consumer(lambda N, s: math.prod(map(N, s))),
            (("ok", 1), [1]),
        )
        self.assertEqual(
            self._run_c_consumer(lambda N, s: math.fsum(map(N, s))),
            (("ok", 1.0), [1]),
        )
        self.assertEqual(
            self._run_c_consumer(
                lambda N, s: math.sumprod(map(N, s), [1, 1, 1, 1])
            ),
            (("err", "ValueError", "Inputs are not the same length"), [1]),
        )

    def test_math_prod_and_sumprod_weakref_release_order(self):
        """Old accumulator drains before input item is closed in math.prod."""
        log = []
        w_item = None

        class Acc:
            def __init__(self, tag):
                self.tag = tag

            def __mul__(self, other):
                return Acc(f"{self.tag}*{other.tag}")

            def __del__(self):
                if self.tag == "start*x":
                    log.append(("acc_del", "y_alive", w_item() is not None))

        class Item:
            def __init__(self, tag):
                self.tag = tag

        def gen():
            nonlocal w_item
            yield Item("x")
            y = Item("y")
            w_item = weakref.ref(y, lambda r: log.append("y_wr"))
            yield y

        res = math.prod(gen(), start=Acc("start"))
        self.assertEqual(res.tag, "start*x*y")
        self.assertEqual(log, [("acc_del", "y_alive", True), "y_wr"])

    def test_array_init_and_extend(self):
        """R18-06: array.array(tc, iter) and array.extend drain per iteration."""
        self.assertEqual(
            self._run_c_consumer(lambda N, s: list(array.array("i", map(N, s)))),
            (("ok", [1]), [1]),
        )

        def do_extend(N, s):
            a = array.array("i")
            a.extend(map(N, s))
            return list(a)

        self.assertEqual(
            self._run_c_consumer(do_extend),
            (("ok", [1]), [1]),
        )

    def test_io_writelines_bytesio_csv_and_bytes(self):
        """R18-06 + universal PyIter_Next / _PyValue_IterStep consumers."""
        # StringIO.writelines (iobase_writelines)
        log = []
        src = ["a", "b", "c"]

        class S(str):
            def __del__(self):
                log.append(str(self))
                if str(self) == "a":
                    src.clear()

        sio = io.StringIO()
        sio.writelines(map(S, src))
        self.assertEqual(sio.getvalue(), "a")
        self.assertEqual(log, ["a"])

        # BytesIO.writelines (PyIter_Next loop in Modules/_io/bytesio.c)
        log_b = []
        src_b = [b"a", b"b", b"c"]

        class B(bytes):
            def __del__(self):
                log_b.append(bytes(self))
                if bytes(self) == b"a":
                    src_b.clear()

        bio = io.BytesIO()
        bio.writelines(map(B, src_b))
        self.assertEqual(bio.getvalue(), b"a")
        self.assertEqual(log_b, [b"a"])

        # csv.writer.writerow (PyIter_Next loop in Modules/_csv.c)
        log_c = []
        src_c = ["a", "b", "c"]

        class CS(str):
            def __del__(self):
                log_c.append(str(self))
                if str(self) == "a":
                    src_c.clear()

        out = io.StringIO()
        csv.writer(out).writerow(map(CS, src_c))
        self.assertEqual(out.getvalue(), "a\r\n")
        self.assertEqual(log_c, ["a"])

        # bytes(map(N, src)) (_PyValue_IterNext in Objects/bytesobject.c)
        self.assertEqual(
            self._run_c_consumer(lambda N, s: bytes(map(N, s))),
            (("ok", b"\x01"), [1]),
        )

        # bytearray(map(N, src)) (bytearray_iter_next_saved in Objects/bytearrayobject.c)
        self.assertEqual(
            self._run_c_consumer(lambda N, s: bytearray(map(N, s))),
            (("ok", bytearray(b"\x01")), [1]),
        )


class TestMonitoringInstructionDisableMultiword(unittest.TestCase):

    def _run_disable_check(self, fn, args, pin_fast=False):
        mon = sys.monitoring
        E = mon.events
        tool = 3
        if pin_fast:
            fn(*args)
        cnt = {}

        def cb(code, off):
            if code is not fn.__code__:
                return None
            cnt[off] = cnt.get(off, 0) + 1
            if cnt[off] == 1:
                return mon.DISABLE
            return None

        mon.use_tool_id(tool, "iter61b_r18_02")
        try:
            mon.register_callback(tool, E.INSTRUCTION, cb)
            mon.set_local_events(tool, fn.__code__, E.INSTRUCTION)
            for _ in range(4):
                fn(*args)
            gt1_first = [(o, n) for o, n in sorted(cnt.items()) if n > 1]
            # Verify restart_events re-enables all offsets cleanly and
            # returning DISABLE disables every offset again immediately.
            cnt.clear()
            mon.restart_events()
            for _ in range(4):
                fn(*args)
            gt1_after_restart = [(o, n) for o, n in sorted(cnt.items()) if n > 1]
        finally:
            mon.set_local_events(tool, fn.__code__, 0)
            mon.register_callback(tool, E.INSTRUCTION, None)
            mon.free_tool_id(tool)
        return gt1_first, gt1_after_restart, len(cnt)

    def test_multiword_instruction_disable_opt_and_pinned_fast(self):
        """R18-Opus #2: DISABLE on multi-word IR offsets fires at most once."""
        def swap_pair(a, b):
            a, b = b, a
            return a, b

        def aug_sub(d, k, s):
            d[k] = s
            d[k] += s
            return d

        def swap_pair_fast(a, b):
            sys._getframe()
            a, b = b, a
            return a, b

        def aug_sub_fast(d, k, s):
            sys._getframe()
            d[k] = s
            d[k] += s
            return d

        for name, fn, args, pin_fast in [
            ("swap_pair", swap_pair, (1, 2), False),
            ("aug_sub", aug_sub, ({}, 1, "a"), False),
            ("swap_pair_fast", swap_pair_fast, (1, 2), True),
            ("aug_sub_fast", aug_sub_fast, ({}, 1, "a"), True),
        ]:
            with self.subTest(case=name):
                gt1_first, gt1_restart, seen_offsets = self._run_disable_check(
                    fn, args, pin_fast=pin_fast
                )
                self.assertGreater(seen_offsets, 0)
                self.assertEqual(gt1_first, [])
                self.assertEqual(gt1_restart, [])

    def test_multiword_disable_isolates_tools(self):
        """Disabling tool A on a multi-word offset must not suppress tool B."""
        mon = sys.monitoring
        E = mon.events
        tool_a = 3
        tool_b = 4

        def swap_and_aug(a, b, d):
            sys._getframe()
            a, b = b, a
            d[0] = a
            d[0] += b
            return d[0]

        swap_and_aug(1, 2, {})  # pin FAST

        cnt_a = {}
        cnt_b = {}

        def cb_a(code, off):
            if code is swap_and_aug.__code__:
                cnt_a[off] = cnt_a.get(off, 0) + 1
                return mon.DISABLE
            return None

        def cb_b(code, off):
            if code is swap_and_aug.__code__:
                cnt_b[off] = cnt_b.get(off, 0) + 1
            return None

        mon.use_tool_id(tool_a, "iter61b_a")
        mon.use_tool_id(tool_b, "iter61b_b")
        try:
            mon.register_callback(tool_a, E.INSTRUCTION, cb_a)
            mon.register_callback(tool_b, E.INSTRUCTION, cb_b)
            mon.set_local_events(tool_a, swap_and_aug.__code__, E.INSTRUCTION)
            mon.set_local_events(tool_b, swap_and_aug.__code__, E.INSTRUCTION)
            for _ in range(3):
                swap_and_aug(1, 2, {})
        finally:
            mon.set_local_events(tool_a, swap_and_aug.__code__, 0)
            mon.set_local_events(tool_b, swap_and_aug.__code__, 0)
            mon.register_callback(tool_a, E.INSTRUCTION, None)
            mon.register_callback(tool_b, E.INSTRUCTION, None)
            mon.free_tool_id(tool_a)
            mon.free_tool_id(tool_b)

        self.assertGreater(len(cnt_a), 0)
        self.assertEqual(
            [(o, n) for o, n in sorted(cnt_a.items()) if n > 1], []
        )
        # Tool B stayed active across all 3 calls on every offset
        self.assertEqual(set(cnt_b.keys()), set(cnt_a.keys()))
        for off, n in cnt_b.items():
            self.assertGreaterEqual(n, 3, f"tool B missed offset {off}: {n}")


if __name__ == "__main__":
    unittest.main()

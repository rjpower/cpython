"""Regression tests for Round-46 Modules/ bug fixes (Iter 102, Track 102B):
- Modules/_interpchannelsmodule.c: channelid_richcompare() properly checks OOM
  and closes the PyValue returned by PyValue_FromInt64(cidobj->cid), eliminating
  the boxed PyLongObject leak for cids outside inline int51 range (R46-O05).
- Modules/_functoolsmodule.c & Modules/_operator.c: forwarding non-str **kwargs
  through wrapper callables (partial(operator.call, ...), non-flattened partial
  with __dict__, partial subclasses, operator.methodcaller("call", ...), bound
  MethodType, and GenericAlias) matches upstream CPython (R46-O02).
- Modules/_sqlite/module.c: sqlite3.register_adapter() accepts non-type hashable
  keys (such as list[int], typing.NewType, str, int) identically to upstream
  CPython (R46-O04).
"""

import _interpchannels as ch
import functools
import operator
import sqlite3
import sys
import types
import unittest
from typing import NewType


class TestInterpChannelsChannelIDRichCompareRefLeak(unittest.TestCase):
    def test_large_cid_float_compare_no_refleak(self):
        cid = ch._channel_id(2**62, force=True)
        other = float(2**62)
        self.assertTrue(cid == other)
        self.assertFalse(cid != other)
        self.assertFalse(cid == float(2**62 + 2048))
        self.assertTrue(cid != float(2**62 + 2048))

        # Warm up caches/freelists
        for _ in range(200):
            _ = (cid == other)
            _ = (cid != other)

        before = sys.getallocatedblocks()
        for _ in range(50000):
            _ = (cid == other)
        delta = sys.getallocatedblocks() - before
        self.assertLess(delta, 1000, f"leaked {delta} blocks in 50000 comparisons")

    def test_cid_comparison_edge_cases(self):
        small = ch._channel_id(42, force=True)
        large = ch._channel_id(2**62, force=True)
        self.assertEqual(small, 42)
        self.assertEqual(small, 42.0)
        self.assertEqual(large, 2**62)
        self.assertEqual(large, float(2**62))
        self.assertNotEqual(large, 42.0)
        self.assertNotEqual(large, "not-a-number")
        with self.assertRaises(TypeError):
            _ = large < 1


class TestWrapperCallablesNonStrKwargsForwarding(unittest.TestCase):
    def test_partial_operator_call_forwarding(self):
        p1 = functools.partial(operator.call, dict, **{1: 2})
        self.assertEqual(p1(), {1: 2})
        self.assertEqual(p1(a=3), {1: 2, "a": 3})
        self.assertEqual(p1({"x": 9}), {"x": 9, 1: 2})

        # Chained operator.call
        p_chain = functools.partial(operator.call, operator.call, dict, **{1: 2})
        self.assertEqual(p_chain(), {1: 2})

        # operator.call -> frozendict and str.format
        pf = functools.partial(operator.call, frozendict, **{1: 2})
        self.assertEqual(pf(), frozendict({1: 2}))
        pfmt = functools.partial(operator.call, str.format, "{}", 1, **{1: 2})
        self.assertEqual(pfmt(), "1")

        # operator.call -> lru_cache(tp_call)
        lc_fmt = functools.lru_cache(None)("{}" .format)
        self.assertEqual(
            functools.partial(operator.call, lc_fmt, 1, **{1: 2})(), "1"
        )

        # Hot loop to exercise Method & Trace JIT
        for _ in range(60):
            self.assertEqual(p1(), {1: 2})
            self.assertEqual(p_chain(), {1: 2})

    def test_non_flattened_partial_forwarding(self):
        inner = functools.partial(dict, a=1)
        inner.tag = 1  # prevents partial_new flattening
        p2 = functools.partial(inner, **{1: 2})
        self.assertEqual(p2(), {"a": 1, 1: 2})
        self.assertEqual(p2(a=9, b=3), {"a": 9, 1: 2, "b": 3})

        # Multi-level non-flattened partials
        p0 = functools.partial(dict, x=0)
        p0.tag = 0
        p1 = functools.partial(p0, y=1)
        p1.tag = 1
        p_deep = functools.partial(p1, **{1: 2})
        self.assertEqual(p_deep(z=3), {"x": 0, "y": 1, 1: 2, "z": 3})

        # Non-flattened partial with Placeholder
        ip = functools.partial(
            operator.call, functools.Placeholder, [("k", 0)], a=1
        )
        ip.tag = 1
        self.assertEqual(
            functools.partial(ip, dict, **{1: 2})(),
            {"k": 0, "a": 1, 1: 2},
        )
        self.assertEqual(
            functools.partial(ip, **{1: 2})(dict),
            {"k": 0, "a": 1, 1: 2},
        )

        # Subclass of partial without __call__ override
        class MyPartial(functools.partial):
            pass

        mp = MyPartial(dict, a=1)
        mp.tag = 1
        self.assertEqual(functools.partial(mp, **{1: 2})(), {"a": 1, 1: 2})
        self.assertEqual(MyPartial(operator.call, dict, **{1: 2})(), {1: 2})

        # Subclass of partial WITH __call__ override (tagged to avoid flattening)
        class CustomPartial(functools.partial):
            def __call__(self, *args, **kwargs):
                return ("custom", args, kwargs)

        cp = CustomPartial(dict, a=1)
        cp.tag = 1
        with self.assertRaises(TypeError):
            functools.partial(cp, **{1: 2})()

        for _ in range(60):
            self.assertEqual(p2(), {"a": 1, 1: 2})

    def test_methodcaller_forwarding(self):
        mc = operator.methodcaller("call", dict, **{1: 2})
        self.assertEqual(mc(operator), {1: 2})

        inner = functools.partial(dict, a=1)
        inner.tag = 1
        mc_inner = operator.methodcaller("call", inner, **{1: 2})
        self.assertEqual(mc_inner(operator), {"a": 1, 1: 2})

        # methodcaller -> operator.call -> non-flattened partial with Placeholder
        ip = functools.partial(
            operator.call, functools.Placeholder, [("k", 0)], a=1
        )
        ip.tag = 1
        mc_ph = operator.methodcaller("call", ip, dict, **{1: 2})
        self.assertEqual(mc_ph(operator), {"k": 0, "a": 1, 1: 2})

        # methodcaller -> staticmethod(partial) and staticmethod(operator.call)
        class Holder:
            p = staticmethod(inner)
            oc = staticmethod(operator.call)
            bound_p = functools.partial(dict, a=1)

        h = Holder()
        self.assertEqual(
            operator.methodcaller("p", **{1: 2})(h), {"a": 1, 1: 2}
        )
        self.assertEqual(
            operator.methodcaller("oc", dict, **{1: 2})(h), {1: 2}
        )
        # Bound partial passes self (Holder) as positional arg 0 to dict -> TypeError
        with self.assertRaises(TypeError):
            operator.methodcaller("bound_p", **{1: 2})(h)

        for _ in range(60):
            self.assertEqual(mc(operator), {1: 2})
            self.assertEqual(mc_inner(operator), {"a": 1, 1: 2})

    def test_bound_method_and_generic_alias_forwarding(self):
        self.assertEqual(
            functools.partial(dict[int, int], **{1: 2})(), {1: 2}
        )
        self.assertEqual(
            functools.partial(frozendict[int, int], **{1: 2})(),
            frozendict({1: 2}),
        )
        bm = types.MethodType(operator.call, dict)
        self.assertEqual(functools.partial(bm, **{1: 2})(), {1: 2})

        class Holder:
            alias = dict[int, int]
            bm_call = staticmethod(bm)

        h = Holder()
        self.assertEqual(
            operator.methodcaller("alias", **{1: 2})(h), {1: 2}
        )
        self.assertEqual(
            operator.methodcaller("bm_call", **{1: 2})(h), {1: 2}
        )

    def test_error_parity_with_upstream(self):
        # Direct operator.call with non-str **kwargs still rejects
        with self.assertRaises(TypeError):
            operator.call(dict, **{1: 2})

        # Missing target arg in operator.call
        with self.assertRaises(TypeError) as cm:
            functools.partial(operator.call, **{1: 2})()
        self.assertIn("at least 1 argument", str(cm.exception))

        # Non-callable inline int target in operator.call
        with self.assertRaises(TypeError) as cm:
            functools.partial(operator.call, 42, **{1: 2})()
        self.assertIn("not callable", str(cm.exception))

        # Missing target arg via methodcaller
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("call", **{1: 2})(operator)
        self.assertIn("at least 1 argument", str(cm.exception))

        # Non-callable target via methodcaller
        with self.assertRaises(TypeError) as cm:
            operator.methodcaller("call", 42, **{1: 2})(operator)
        self.assertIn("not callable", str(cm.exception))

        # Unbound method descriptor with 0 args raises descriptor error, not kwargs error
        with self.assertRaises(TypeError) as cm:
            functools.partial(str.format, **{1: 2})()
        self.assertNotIn("keywords must be strings", str(cm.exception))

        # Dict subclass still rejects non-str kwargs
        class MyDict(dict):
            pass

        with self.assertRaises(TypeError):
            functools.partial(operator.call, MyDict, **{1: 2})()

        # Non-flattened partial called directly with non-str **kwargs still rejects
        inner = functools.partial(dict, a=1)
        inner.tag = 1
        with self.assertRaises(TypeError):
            inner(**{1: 2})


class TestSqliteRegisterAdapterNonTypeKeys(unittest.TestCase):
    def test_register_adapter_accepts_non_type_hashable_keys(self):
        UserId = NewType("UserId", int)
        keys = (list[int], UserId, "not-a-type", 1, 2**62, (1, "a"))
        adapter = lambda v: str(v)

        saved = {}
        try:
            for key in keys:
                pair = (key, sqlite3.PrepareProtocol)
                if pair in sqlite3.adapters:
                    saved[pair] = sqlite3.adapters[pair]
                res = sqlite3.register_adapter(key, adapter)
                self.assertIsNone(res)
                self.assertIs(sqlite3.adapters[pair], adapter)
        finally:
            for key in keys:
                pair = (key, sqlite3.PrepareProtocol)
                if pair in saved:
                    sqlite3.adapters[pair] = saved[pair]
                else:
                    sqlite3.adapters.pop(pair, None)

    def test_register_adapter_unhashable_key_raises_typeerror(self):
        with self.assertRaises(TypeError):
            sqlite3.register_adapter([], lambda v: str(v))


if __name__ == "__main__":
    unittest.main()

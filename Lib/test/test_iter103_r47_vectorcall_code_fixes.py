"""Regression tests for Iter 103 Track 103B (Round 47 vectorcall & code fixes).

Covers:
- Direct upstream-matching vectorcall kwnames forwarding in functools.partial
  and operator.methodcaller (fixing R47-O01..O06 and R47-N01..N04):
  * Cyclic wrapper chains raise RecursionError instead of hanging
  * methodcaller.kwds is never mutated by callees (e.g. xml.etree.ElementTree.Element)
  * functools.partial subclasses with overridden .func/.args/.keywords properties
  * sys.modules['_functools'] removed, None, or replaced
  * contextvars.Context.run forwarding non-str kwargs
  * types.GenericAlias and subclasses (including overridden __origin__ property)
  * Built-in tp_new_wrapper (__new__) via partial/methodcaller vs direct **kwargs
  * Inline PyValue keys (int, float, None, bool) and heap keys via dict/frozendict
  * dict.update non-str rejection (no partial keyword mutation) & str subclasses
  * Preserved direct **kwargs string-key enforcement
- _PyCode_GetCode zeroing inline cache bytes (R47-O09) via code.replace() and
  types.CodeType().
"""

import collections
import contextvars
import dis
import functools
import operator
import sys
import types
import unittest
import xml.etree.ElementTree as ET


class StrSub(str):
    def __hash__(self):
        return super().__hash__()


class KeyObj:
    def __init__(self, value):
        self.value = value

    def __hash__(self):
        return hash(self.value)

    def __eq__(self, other):
        return isinstance(other, KeyObj) and self.value == other.value


class CustomInit:
    def __init__(self, *args, **kwargs):
        pass


class TestVectorcallNonStrKwargsForwarding(unittest.TestCase):
    def test_cyclic_partial_and_methodcaller_raise_recursion_error(self):
        # R47-O01 & R47-N01: cyclic partial through operator.call must raise
        # RecursionError instead of hanging in an iterative unwrapping loop.
        p = functools.partial(operator.call)
        p.__setstate__((operator.call, (p,), {1: 2}, {}))
        with self.assertRaises(RecursionError):
            p()

        holder = types.SimpleNamespace(m=p)
        mc = operator.methodcaller("m", **{1: "a"})
        with self.assertRaises(RecursionError):
            mc(holder)

    def test_methodcaller_does_not_mutate_stored_kwds(self):
        # R47-O02: ET.Element pops 'attrib' from its kwargs dict; repeated
        # methodcaller invocations must each receive a fresh dict.
        mc = operator.methodcaller("Element", "t", **{1: 2, "attrib": {"a": "b"}})
        e1 = mc(ET)
        e2 = mc(ET)
        expected = [("1", "2"), ("a", "b")]
        self.assertEqual(sorted((str(k), str(v)) for k, v in e1.attrib.items()), expected)
        self.assertEqual(sorted((str(k), str(v)) for k, v in e2.attrib.items()), expected)

    def test_methodcaller_partial_subclass_does_not_run_properties(self):
        # R47-O03 & R47-N02: calling a functools.partial subclass through
        # methodcaller must read C struct fields directly, not Python properties.
        class SubPartialPropKw(functools.partial):
            @property
            def keywords(self):
                return {999: "wrong"}

        class SubPartialPropFunc(functools.partial):
            @property
            def func(self):
                return lambda *a, **kw: ("wrong", a, kw)

        class SubPartialPropArgs(functools.partial):
            @property
            def args(self):
                return (999,)

        mc = operator.methodcaller("m", **{1: "outer"})
        for cls in (SubPartialPropKw, SubPartialPropFunc, SubPartialPropArgs):
            ns = types.SimpleNamespace(m=cls(dict, **{2: "inner"}))
            self.assertEqual(mc(ns), {2: "inner", 1: "outer"})

    def test_methodcaller_independent_of_sys_modules_functools(self):
        # R47-O06 & R47-N02: methodcaller must not touch sys.modules['_functools'].
        orig = sys.modules.get("_functools")
        mc = operator.methodcaller("m", **{1: 2})
        ns_dict = types.SimpleNamespace(m=dict)
        ns_partial = types.SimpleNamespace(m=functools.partial(dict, **{3: 4}))
        try:
            sys.modules["_functools"] = None
            self.assertEqual(mc(ns_dict), {1: 2})
            self.assertEqual(mc(ns_partial), {3: 4, 1: 2})

            sys.modules["_functools"] = types.SimpleNamespace()
            self.assertEqual(mc(ns_dict), {1: 2})
            self.assertEqual(mc(ns_partial), {3: 4, 1: 2})

            del sys.modules["_functools"]
            self.assertEqual(mc(ns_dict), {1: 2})
            self.assertEqual(mc(ns_partial), {3: 4, 1: 2})
        finally:
            if orig is not None:
                sys.modules["_functools"] = orig
            else:
                sys.modules.pop("_functools", None)

    def test_context_run_forwards_nonstr_kwargs(self):
        # R47-O04: contextvars.Context.run forwards kwnames through vectorcall.
        ctx = contextvars.copy_context()
        self.assertEqual(functools.partial(ctx.run, dict, **{1: 2})(), {1: 2})
        self.assertEqual(operator.methodcaller("run", dict, **{1: 2})(ctx), {1: 2})

    def test_genericalias_and_subclasses_forward_nonstr_kwargs(self):
        # R47-O05 & R47-N03: GenericAlias and its subclasses forward kwnames
        # directly to alias->origin without invoking overridden __origin__.
        class SubGA(types.GenericAlias):
            pass

        class SubGAPropOrigin(types.GenericAlias):
            @property
            def __origin__(self):
                return list

        for cls in (types.GenericAlias, SubGA, SubGAPropOrigin):
            ga_d = cls(dict, (int, int))
            ga_fd = cls(frozendict, (int, int))

            self.assertEqual(functools.partial(ga_d, **{1: "v"})(), {1: "v"})
            self.assertEqual(
                operator.methodcaller("m", **{1: "v"})(types.SimpleNamespace(m=ga_d)),
                {1: "v"},
            )
            self.assertEqual(
                functools.partial(ga_fd, **{1: "v"})(),
                frozendict({1: "v"}),
            )
            self.assertEqual(
                operator.methodcaller("m", **{1: "v"})(types.SimpleNamespace(m=ga_fd)),
                frozendict({1: "v"}),
            )

    def test_tp_new_wrapper_nonstr_kwargs(self):
        # R47-N04: tp_new_wrapper via partial and methodcaller accepts non-str
        # kwargs and forwards them to tp_new, while direct **kwargs still raises.
        for cls in (
            dict,
            list,
            set,
            bytearray,
            collections.OrderedDict,
            collections.deque,
            Exception,
            CustomInit,
        ):
            r1 = functools.partial(cls.__new__, cls, **{1: "x"})()
            self.assertIs(type(r1), cls)
            r2 = operator.methodcaller("__new__", cls, **{1: "x"})(cls)
            self.assertIs(type(r2), cls)
            with self.assertRaises(TypeError):
                cls.__new__(cls, **{1: "x"})

        # int.__new__ / float.__new__ still reject non-str kwargs.
        with self.assertRaises(TypeError):
            functools.partial(int.__new__, int, **{1: "x"})()
        with self.assertRaises(TypeError):
            functools.partial(float.__new__, float, **{1: "x"})()

    def test_inline_and_heap_keys_in_kwnames(self):
        # Exercise inline PyValue keys (int, negative int, float, None, bool)
        # and heap keys (big int, tuple, str subclass, custom object).
        kw_all = {
            1: "i",
            -5: "neg",
            10**30: "big",
            1.5: "f",
            None: "n",
            False: "b",
            (1, 2): "tup",
            StrSub("ss"): "sub",
            KeyObj(7): "ko",
        }
        self.assertEqual(functools.partial(dict, **kw_all)(), kw_all)
        self.assertEqual(functools.partial(frozendict, **kw_all)(), frozendict(kw_all))

        ns_d = types.SimpleNamespace(m=dict)
        ns_fd = types.SimpleNamespace(m=frozendict)
        kw_inline = {1: "i", -5: "neg", 1.5: "f", None: "n", False: "b"}
        kw_heap = {10**30: "big", (1, 2): "tup", StrSub("ss"): "sub", KeyObj(7): "ko"}
        for kw_part in (kw_inline, kw_heap):
            self.assertEqual(operator.methodcaller("m", **kw_part)(ns_d), kw_part)
            self.assertEqual(
                operator.methodcaller("m", **kw_part)(ns_fd),
                frozendict(kw_part),
            )

    def test_dict_update_rejects_nonstr_kwargs_atomically(self):
        # dict.update must validate all keyword keys are str before inserting
        # any keyword (matching upstream dict_update_common), while allowing
        # str subclasses and applying positional args first.
        d = {"keep": 0}
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            functools.partial(d.update, **{"a": 1, 2: 3})()
        self.assertEqual(d, {"keep": 0})

        d2 = {"keep": 0}
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            operator.methodcaller("update", **{"a": 1, 2: 3})(d2)
        self.assertEqual(d2, {"keep": 0})

        d3 = {}
        with self.assertRaisesRegex(TypeError, "keywords must be strings"):
            functools.partial(d3.update, [("pos", 1)], **{2: 3})()
        self.assertEqual(d3, {"pos": 1})

        d4 = {}
        functools.partial(d4.update, **{StrSub("k"): 42})()
        self.assertEqual(d4, {"k": 42})

    def test_deep_nested_wrappers_and_overrides(self):
        class SubGA(types.GenericAlias):
            @property
            def __origin__(self):
                return list

        class SubP(functools.partial):
            @property
            def keywords(self):
                return {}

        ctx1 = contextvars.copy_context()
        ctx2 = contextvars.copy_context()
        ga = SubGA(dict, (int, int))
        inner = SubP(operator.call, ga, **{1: "inner", "k": "v1"})
        outer = functools.partial(ctx1.run, inner, **{2: "outer", "k": "v2"})
        mc = operator.methodcaller("run", outer, **{3: "mc"})
        self.assertEqual(mc(ctx2), {1: "inner", 2: "outer", 3: "mc", "k": "v2"})

        # Non-flattened partial overriding non-str keys
        inner_nf = functools.partial(dict, **{1: "old", 2: "keep"})
        inner_nf.tag = 1
        outer_nf = functools.partial(inner_nf, **{1: "new", 3: "add"})
        self.assertEqual(outer_nf(), {1: "new", 2: "keep", 3: "add"})

        # Placeholder + non-str kwargs
        p_ph = functools.partial(
            operator.call, functools.Placeholder, [("a", 1)], **{1: "ph"}
        )
        self.assertEqual(p_ph(dict), {"a": 1, 1: "ph"})

        # Large positional arg count (>8) in methodcaller with non-str kwargs
        mc_big = operator.methodcaller(
            "format", 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, **{1: "x", 2: "y"}
        )
        self.assertEqual(mc_big("{0}-{9}"), "0-9")

    def test_direct_kwargs_unpacking_still_requires_strings(self):
        ctx = contextvars.copy_context()
        for fn in (
            lambda: dict(**{1: 2}),
            lambda: frozendict(**{1: 2}),
            lambda: operator.call(dict, **{1: 2}),
            lambda: ctx.run(dict, **{1: 2}),
            lambda: functools.partial(dict, a=1)(**{1: 2}),
            lambda: (lambda **kw: kw)(**{1: 2}),
            lambda: functools.partial(lambda **kw: kw, **{1: 2})(),
        ):
            with self.assertRaises(TypeError):
                fn()

    def test_sqlite3_connect_non_str_kwnames_via_partial(self):
        try:
            import sqlite3
        except ImportError:
            self.skipTest("sqlite3 not available")
        for key in (1, 1 << 100, (1,)):
            p = functools.partial(sqlite3.connect, ":memory:", **{key: 2})
            with self.assertRaises(TypeError):
                p()


class TestCodeGetCodeZerosInlineCaches(unittest.TestCase):
    def test_code_replace_zeros_inline_cache_bytes(self):
        # R47-O09: _PyCode_GetCode must zero inline cache bytes matching
        # upstream deopt_code().
        def sample(x):
            return len(x.real) + x

        cs = sample.__code__
        buf = bytearray(cs.co_code)
        cache_offsets = []
        for ins in dis.get_instructions(cs):
            if ins.cache_info:
                nbytes = sum(sz * 2 for _, sz, _ in ins.cache_info)
                for off in range(ins.cache_offset, ins.cache_offset + nbytes):
                    buf[off] = 0x5A
                    cache_offsets.append(off)
        self.assertTrue(cache_offsets)

        c2 = cs.replace(co_code=bytes(buf))
        co_code = c2.co_code
        for off in cache_offsets:
            self.assertEqual(co_code[off], 0)
        # Cached second access matches
        self.assertEqual(c2.co_code, co_code)
        self.assertEqual(c2, cs)
        self.assertEqual(hash(c2), hash(cs))

    def test_codetype_constructor_zeros_inline_cache_bytes(self):
        def g():
            return len

        cg = g.__code__
        ins = next(i for i in dis.get_instructions(cg) if i.opname == "LOAD_GLOBAL")
        buf = bytearray(cg.co_code)
        buf[ins.cache_offset] = 1
        c2 = types.CodeType(
            cg.co_argcount,
            cg.co_posonlyargcount,
            cg.co_kwonlyargcount,
            cg.co_nlocals,
            cg.co_stacksize,
            cg.co_flags,
            bytes(buf),
            cg.co_consts,
            cg.co_names,
            cg.co_varnames,
            cg.co_filename,
            cg.co_name,
            cg.co_qualname,
            cg.co_firstlineno,
            cg.co_linetable,
            cg.co_exceptiontable,
            cg.co_freevars,
            cg.co_cellvars,
        )
        self.assertEqual(c2.co_code[ins.cache_offset], 0)
        self.assertEqual(c2, cg)
        self.assertEqual(eval(c2), len)


if __name__ == "__main__":
    unittest.main()

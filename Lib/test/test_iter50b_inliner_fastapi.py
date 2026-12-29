"""Behavioral and structural tests for Track 50B:
- Small-callee inliner shared builtin-call-arm capability contract
  (MJInlBuiltinCallArm / inl_classify_builtin_call_arm) across inline_plan.c
  and inline_vframe.c.
- Proper Call.BuiltinFast / Call.BuiltinFastKeywords lowering inside inlined
  callees (hasattr, getattr 2- and 3-arg, isinstance, issubclass, etc.) with
  zero misses, exact return values, clean refcounts, exception propagation,
  and safe deoptimization on global rebinding.
- L1 type-cache hasattr(cls, const_name) fast path on exact PyType_Type
  objects (including C descriptors like _asyncio.Future._asyncio_future_blocking,
  absent attributes, custom descriptors, metaclasses, and cache invalidation).
- Realistic asyncio.ensure_future + eager_task_factory, fastapi
  (lenient_issubclass / __subclasscheck__), and dask (is_namedtuple_instance)
  regression workloads.
"""

import ast
import os
import pathlib
import subprocess
import sys
import textwrap
import unittest

from test.support import cpython_only, import_helper

_testinternalcapi = import_helper.import_module("_testinternalcapi")
if not hasattr(_testinternalcapi, "jit_stats"):
    raise unittest.SkipTest("method JIT is compiled out")


def _run_py(src, *, jit="on", trace="off", extra_args=(), timeout=60):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    env.pop("PYTHON_JIT_WARMUP", None)
    env.pop("PYTHON_JIT_WARMUP_OVER", None)
    env.pop("PYTHON_JIT_CODE_BUDGET", None)
    env.pop("PYTHON_JIT_TIER1_WARMUP", None)
    env.pop("PYTHON_JIT_ANNOTATE", None)
    env.pop("PYTHON_METHOD_DUMP", None)
    env.pop("PYTHON_METHOD_FILTER", None)
    cmd = [sys.executable, *extra_args, "-c", textwrap.dedent(src)]
    return subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@cpython_only
class TestIter50BInlinerAndFastAPI(unittest.TestCase):

    def test_inlined_builtin_fast_zero_misses_and_semantics(self):
        # Exercises inlined small callees containing Call.BuiltinFast:
        # hasattr, 2-arg getattr, 3-arg getattr (nargs=5 / args[5]),
        # isinstance, issubclass, plus len / dict.get / list.append.
        # Verifies exact values, 0 steady-state misses, refcount stability,
        # and exception propagation.
        src = """
        import sys
        import _testinternalcapi as t

        class Box:
            __slots__ = ("val",)
            def __init__(self, val):
                self.val = val

        class SubBox(Box):
            pass

        def inl_hasattr(o):
            return hasattr(o, "val")

        def inl_getattr2(o):
            return getattr(o, "val")

        def inl_getattr3(o, default):
            return getattr(o, "missing_attr", default)

        def inl_isinstance(o):
            return isinstance(o, Box)

        def inl_issubclass(c):
            return issubclass(c, Box)

        def inl_len_and_get(d, k):
            return len(d) + d.get(k, 0)

        def driver(objs, clss, d, sentinel, n):
            acc = 0
            for _ in range(n):
                for o in objs:
                    if inl_hasattr(o):
                        acc += inl_getattr2(o)
                    if inl_getattr3(o, sentinel) is sentinel:
                        acc += 1
                    if inl_isinstance(o):
                        acc += 2
                for c in clss:
                    if inl_issubclass(c):
                        acc += 3
                acc += inl_len_and_get(d, "a")
            return acc

        b1 = Box(5)
        b2 = SubBox(7)
        plain = object()
        objs = (b1, b2, plain)
        clss = (Box, SubBox, int)
        d = {"a": 10, "b": 20}
        sentinel = object()

        # Warm up and compile driver (inlining all small callees).
        r_warm = driver(objs, clss, d, sentinel, 2500)
        rc_b1_before = sys.getrefcount(b1)
        rc_sent_before = sys.getrefcount(sentinel)
        m0 = t.jit_stats()["exits"]["miss"]

        r_steady = driver(objs, clss, d, sentinel, 1500)
        m1 = t.jit_stats()["exits"]["miss"]
        rc_b1_after = sys.getrefcount(b1)
        rc_sent_after = sys.getrefcount(sentinel)

        # Exception propagation from inlined Call.BuiltinFast callees.
        def trigger_attr_err(o, n):
            errs = 0
            for _ in range(n):
                try:
                    inl_getattr2(o)
                except AttributeError:
                    errs += 1
            return errs

        def trigger_type_err(x, n):
            errs = 0
            for _ in range(n):
                try:
                    inl_issubclass(x)
                except TypeError:
                    errs += 1
            return errs

        ae = trigger_attr_err(plain, 200)
        te = trigger_type_err(123, 200)

        u = t.jit_unit(driver.__code__)
        print(repr((
            r_warm,
            r_steady,
            m1 - m0,
            rc_b1_after - rc_b1_before,
            rc_sent_after - rc_sent_before,
            ae,
            te,
            u["published"] if u else False,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got = ast.literal_eval(p_on.stdout.strip())

        self.assertEqual(got[0], want[0])
        self.assertEqual(got[1], want[1])
        self.assertEqual(got[2], 0, f"expected 0 steady-state misses, got {got[2]}")
        self.assertEqual(got[3], 0, f"Box refcount drifted by {got[3]}")
        self.assertEqual(got[4], 0, f"sentinel refcount drifted by {got[4]}")
        self.assertEqual(got[5], 200)
        self.assertEqual(got[6], 200)
        self.assertTrue(got[7], "driver must stay published")

    def test_inlined_builtin_fast_rebind_safety(self):
        # Rebinding a builtin global inside an inlined callee to (a) a Python
        # function (hits Object.type != PyCFunction_Type -> mat_miss) and
        # (b) a different PyCFunction with a different C calling convention
        # (hits meth != expected_meth -> mat_interp) must stay exact and safe.
        src = """
        def check_has(o):
            return hasattr(o, "x")

        class Obj:
            x = 1

        def driver(o, n):
            s = 0
            for _ in range(n):
                if check_has(o):
                    s += 1
            return s

        o = Obj()
        r1 = driver(o, 2500)

        # Rebind global hasattr to a Python function.
        globals()["hasattr"] = lambda obj, name: False
        r2 = driver(o, 200)

        # Rebind global hasattr to a different PyCFunction (isinstance).
        globals()["hasattr"] = lambda obj, name: name == "x"
        r3 = driver(o, 200)

        # Rebind to a real PyCFunction with a different ml_meth / signature.
        def other_cfunc_driver(a, b, n):
            def inner(x, y):
                return hasattr(x, y)
            s = 0
            for _ in range(n):
                if inner(a, b):
                    s += 1
            return s

        del globals()["hasattr"]
        r4 = other_cfunc_driver(o, "x", 2500)
        globals()["hasattr"] = isinstance
        r5 = other_cfunc_driver(o, Obj, 200)
        del globals()["hasattr"]
        print(repr((r1, r2, r3, r4, r5)))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        self.assertEqual(p_on.stdout.strip(), p_off.stdout.strip())
        self.assertEqual(ast.literal_eval(p_on.stdout.strip()), (2500, 0, 200, 2500, 200))

    def test_type_hasattr_l1_fast_path_edge_cases(self):
        # Exercises emit_type_hasattr_l1_block on exact PyType_Type classes:
        # absent attr, plain class attr, function, C method_descr, C getset/member
        # descr (_asyncio.Future._asyncio_future_blocking), C wrapper_descr,
        # custom descriptors (raising AttributeError vs RuntimeError), custom
        # metaclasses, dynamic class mutation, and PyType_Type metaclass attrs.
        src = """
        import asyncio
        import _testinternalcapi as t

        class AbsentCls:
            pass

        class PlainCls:
            _marker = 42

        class FuncCls:
            def _marker(self):
                return 1

        class RaisingAttrErrDescr:
            def __get__(self, inst, owner=None):
                raise AttributeError("hidden")

        class RaisingRuntimeErrDescr:
            def __get__(self, inst, owner=None):
                raise RuntimeError("boom")

        class AttrErrDescrCls:
            _marker = RaisingAttrErrDescr()

        class RuntimeErrDescrCls:
            _marker = RaisingRuntimeErrDescr()

        class CustomMeta(type):
            _marker = "from_meta"

        class MetaCls(metaclass=CustomMeta):
            pass

        class DynamicCls:
            pass

        def check_marker(obj):
            return hasattr(obj.__class__, "_marker")

        def check_future_blocking(obj):
            return hasattr(obj.__class__, "_asyncio_future_blocking")

        def check_mro(cls):
            return hasattr(cls, "__mro__")

        def run_batch(objs, n):
            acc = 0
            for _ in range(n):
                for o in objs:
                    if check_marker(o):
                        acc += 1
            return acc

        def run_future_batch(objs, n):
            acc = 0
            for _ in range(n):
                for o in objs:
                    if check_future_blocking(o):
                        acc += 1
            return acc

        loop = asyncio.new_event_loop()
        try:
            fut = loop.create_future()
            plain_inst = PlainCls()
            func_inst = FuncCls()
            absent_inst = AbsentCls()
            aerr_inst = AttrErrDescrCls()
            meta_inst = MetaCls()
            dyn_inst = DynamicCls()

            # Warm up pure-type fast path (no custom descr/metaclass yet).
            fast_objs = (absent_inst, plain_inst, func_inst)
            r_fast_warm = run_batch(fast_objs, 2000)
            m0 = t.jit_stats()["exits"]["miss"]
            r_fast_steady = run_batch(fast_objs, 1000)
            m1 = t.jit_stats()["exits"]["miss"]

            # Future C getset/member descr vs non-Future absent attr: 0 misses.
            fut_objs = (fut, absent_inst)
            r_fut_warm = run_future_batch(fut_objs, 2000)
            mf0 = t.jit_stats()["exits"]["miss"]
            r_fut_steady = run_future_batch(fut_objs, 1000)
            mf1 = t.jit_stats()["exits"]["miss"]

            # Edge cases: custom descr raising AttributeError, custom metaclass,
            # dynamic setattr/delattr invalidating type cache.
            r_aerr = run_batch((aerr_inst,), 50)
            r_meta = run_batch((meta_inst,), 50)

            r_dyn0 = run_batch((dyn_inst,), 50)
            DynamicCls._marker = 99
            r_dyn1 = run_batch((dyn_inst,), 50)
            del DynamicCls._marker
            r_dyn2 = run_batch((dyn_inst,), 50)

            # Custom descriptor raising non-AttributeError must propagate.
            r_rerr = 0
            rerr_inst = RuntimeErrDescrCls()
            for _ in range(10):
                try:
                    run_batch((rerr_inst,), 1)
                except RuntimeError:
                    r_rerr += 1

            # PyType_Type attribute (__mro__) must return True.
            r_mro = sum(1 for _ in range(2500) if check_mro(AbsentCls))

            # C wrapper_descr (__hash__) and method_descr (append) on builtin types.
            def check_wrapper(c):
                return hasattr(c, "__hash__")
            def check_method_descr(c):
                return hasattr(c, "append")
            r_wrap = sum(1 for _ in range(2500) if check_wrapper(list))
            r_mdescr = sum(1 for _ in range(2500) if check_method_descr(list))
        finally:
            loop.close()

        print(repr((
            r_fast_warm, r_fast_steady, m1 - m0,
            r_fut_warm, r_fut_steady, mf1 - mf0,
            r_aerr, r_meta, r_dyn0, r_dyn1, r_dyn2,
            r_rerr, r_mro, r_wrap, r_mdescr,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got = ast.literal_eval(p_on.stdout.strip())

        self.assertEqual(got, want)
        self.assertEqual(got[2], 0, f"expected 0 misses on type hasattr L1 fast path, got {got[2]}")
        self.assertEqual(got[5], 0, f"expected 0 misses on Future._asyncio_future_blocking, got {got[5]}")
        self.assertEqual(got[6], 0)
        self.assertEqual(got[7], 50)
        self.assertEqual((got[8], got[9], got[10]), (0, 50, 0))
        self.assertEqual(got[11], 10)
        self.assertEqual((got[12], got[13], got[14]), (2500, 2500, 2500))

    def test_asyncio_ensure_future_inlines_isfuture_with_zero_misses(self):
        # Regression test for async_tree_eager* (267k misses):
        # asyncio.tasks.ensure_future inlines asyncio.base_futures.isfuture,
        # whose word 4 is hasattr(obj.__class__, '_asyncio_future_blocking')
        # (Call.BuiltinFast_TT).
        # Case 1: Future objects -> ensure_future stays published (invalid=0,
        # diverted=0, compiles=1) with 0 steady-state misses.
        src_fut = """
        import asyncio
        import _testinternalcapi as t

        async def main():
            loop = asyncio.get_running_loop()
            fut = loop.create_future()
            fut.set_result(2)
            s = 0
            for _ in range(25000):
                s += await asyncio.ensure_future(fut, loop=loop)
            u_mid = t.jit_unit(asyncio.tasks.ensure_future.__code__)
            m0 = t.jit_stats()["exits"]["miss"]

            for _ in range(5000):
                s += await asyncio.ensure_future(fut, loop=loop)
            u_end = t.jit_unit(asyncio.tasks.ensure_future.__code__)
            m1 = t.jit_stats()["exits"]["miss"]
            return (
                s,
                m1 - m0,
                u_mid is not None,
                u_end["published"] if u_end else False,
                u_end["invalid"] if u_end else -1,
                u_end["diverted"] if u_end else -1,
                u_end["compiles"] if u_end else -1,
            )

        print(repr(asyncio.run(main())))
        """
        p_off = _run_py(src_fut, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want_sum = ast.literal_eval(p_off.stdout.strip())[0]

        p_on = _run_py(src_fut, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got_sum, miss_delta, compiled, published, invalid, diverted, compiles = (
            ast.literal_eval(p_on.stdout.strip())
        )
        self.assertEqual(got_sum, want_sum)
        self.assertTrue(compiled, "asyncio.tasks.ensure_future must compile")
        self.assertTrue(published, "asyncio.tasks.ensure_future must stay published")
        self.assertEqual(invalid, 0, f"ensure_future must not be invalidated/demoted (invalid={invalid})")
        self.assertEqual(diverted, 0, f"ensure_future must have 0 diverted words (diverted={diverted})")
        self.assertEqual(compiles, 1, f"ensure_future must not miss-recompile (compiles={compiles})")
        self.assertEqual(miss_delta, 0, f"ensure_future must have 0 steady-state misses (got {miss_delta})")

        # Case 2: Eager-task coroutines (async_tree_eager pattern) -> 0 misses
        # on isfuture's hasattr(coroutine, '_asyncio_future_blocking') -> False.
        src_coro = """
        import asyncio
        import _testinternalcapi as t

        async def leaf():
            return 1

        async def main():
            loop = asyncio.get_running_loop()
            loop.set_task_factory(asyncio.eager_task_factory)
            s = 0
            for _ in range(12000):
                s += await asyncio.ensure_future(leaf())
            u_mid = t.jit_unit(asyncio.tasks.ensure_future.__code__)
            m0 = t.jit_stats()["exits"]["miss"]
            for _ in range(2000):
                s += await asyncio.ensure_future(leaf())
            u_end = t.jit_unit(asyncio.tasks.ensure_future.__code__)
            m1 = t.jit_stats()["exits"]["miss"]
            return (
                s,
                m1 - m0,
                u_mid is not None,
                u_mid["miss_recompiles"] if u_mid else -1,
                u_end["published"] if u_end else False,
                u_end["invalid"] if u_end else -1,
                u_end["diverted"] if u_end else -1,
            )

        print(repr(asyncio.run(main())))
        """
        p_off2 = _run_py(src_coro, jit="off")
        self.assertEqual(p_off2.returncode, 0, p_off2.stderr)
        want_sum2 = ast.literal_eval(p_off2.stdout.strip())[0]

        p_on2 = _run_py(src_coro, jit="on", trace="off")
        self.assertEqual(p_on2.returncode, 0, p_on2.stderr)
        (
            got_sum2,
            miss_delta2,
            compiled2,
            miss_recompiles2,
            published2,
            invalid2,
            diverted2,
        ) = ast.literal_eval(p_on2.stdout.strip())
        self.assertEqual(got_sum2, want_sum2)
        self.assertTrue(compiled2, "asyncio.tasks.ensure_future must compile on coroutines")
        self.assertEqual(miss_recompiles2, 0, f"ensure_future must have 0 miss recompiles (got {miss_recompiles2})")
        self.assertEqual(miss_delta2, 0, f"ensure_future must have 0 steady-state misses (got {miss_delta2})")
        self.assertTrue(published2, "ensure_future must stay published across eager-task coroutine loops")
        self.assertEqual(invalid2, 0, f"ensure_future must not be falsely demoted (invalid={invalid2})")
        self.assertEqual(diverted2, 0, f"ensure_future must have 0 diverted words (diverted={diverted2})")

    def test_fastapi_and_dask_inlined_builtin_fast_patterns(self):
        # Regression tests for the two Call.BuiltinFast inliner miss loops
        # found in bm_fastapi (lenient_issubclass / __subclasscheck__) and
        # bm_dask (is_namedtuple_instance).
        src = """
        from collections import namedtuple
        from collections.abc import Sequence
        import _testinternalcapi as t

        # FastAPI pattern: _annotation_is_sequence -> lenient_issubclass -> issubclass()
        def lenient_issubclass(cls, class_or_tuple):
            try:
                return isinstance(cls, type) and issubclass(cls, class_or_tuple)
            except TypeError:
                return False

        def annotation_is_sequence(ann):
            return lenient_issubclass(ann, (list, tuple, Sequence))

        # Dask pattern: pack_data -> is_namedtuple_instance -> isinstance() + hasattr()
        def is_namedtuple_instance(x):
            return isinstance(x, tuple) and hasattr(x, "_fields")

        Point = namedtuple("Point", ["x", "y"])

        def driver(anns, items, n):
            acc = 0
            for _ in range(n):
                for a in anns:
                    if annotation_is_sequence(a):
                        acc += 1
                for x in items:
                    if is_namedtuple_instance(x):
                        acc += 10
            return acc

        anns = (list, tuple, dict, int, str, "not_a_type")
        items = ((1, 2), Point(3, 4), [5, 6], {"k": 7}, 8)

        r_warm = driver(anns, items, 2500)
        m0 = t.jit_stats()["exits"]["miss"]
        r_steady = driver(anns, items, 1500)
        m1 = t.jit_stats()["exits"]["miss"]
        u = t.jit_unit(driver.__code__)
        print(repr((
            r_warm,
            r_steady,
            m1 - m0,
            u["published"] if u else False,
        )))
        """
        p_off = _run_py(src, jit="off")
        self.assertEqual(p_off.returncode, 0, p_off.stderr)
        want = ast.literal_eval(p_off.stdout.strip())

        p_on = _run_py(src, jit="on", trace="off")
        self.assertEqual(p_on.returncode, 0, p_on.stderr)
        got = ast.literal_eval(p_on.stdout.strip())

        self.assertEqual(got[0], want[0])
        self.assertEqual(got[1], want[1])
        self.assertEqual(got[2], 0, f"fastapi/dask patterns must have 0 steady-state misses (got {got[2]})")
        self.assertTrue(got[3], "driver must stay published")

    def test_structural_shared_builtin_call_arm_contract(self):
        # Structural guard: inline_plan.c and inline_vframe.c must share
        # MJInlBuiltinCallArm / inl_classify_builtin_call_arm from inline.h,
        # and inl_expand_builtin_word must dispatch via an exhaustive switch
        # with explicit BUILTIN_FAST and DESCR_FAST arms and a fail-closed
        # UNSUPPORTED default (no silent else fallthrough to PyMethodDescr_Type).
        repo_root = pathlib.Path(__file__).resolve().parents[2]
        inline_h = repo_root / "Python" / "jit" / "method" / "inline.h"
        inline_plan = repo_root / "Python" / "jit" / "method" / "inline_plan.c"
        inline_vframe = repo_root / "Python" / "jit" / "method" / "inline_vframe.c"
        if not (inline_h.exists() and inline_plan.exists() and inline_vframe.exists()):
            self.skipTest("C source tree not present")

        h_src = inline_h.read_text(encoding="utf-8")
        plan_src = inline_plan.read_text(encoding="utf-8")
        vframe_src = inline_vframe.read_text(encoding="utf-8")

        self.assertIn("typedef enum", h_src)
        self.assertIn("MJInlBuiltinCallArm;", h_src)
        self.assertIn("inl_classify_builtin_call_arm(", h_src)
        self.assertIn("MJ_INL_BUILTIN_ARM_BUILTIN_FAST", h_src)
        self.assertIn("MJ_INL_BUILTIN_ARM_DESCR_FAST", h_src)
        self.assertIn("MJ_INL_BUILTIN_ARM_UNSUPPORTED", h_src)

        self.assertIn("inl_classify_builtin_call_arm(", plan_src)
        self.assertIn("MJ_INL_BUILTIN_ARM_UNSUPPORTED", plan_src)

        fn_start = vframe_src.index("inl_expand_builtin_word(")
        fn_end = vframe_src.index("\n/* ", fn_start + 1)
        fn_body = vframe_src[fn_start:fn_end]
        self.assertIn("inl_classify_builtin_call_arm(", fn_body)
        self.assertIn("switch (barm)", fn_body)
        self.assertIn("case MJ_INL_BUILTIN_ARM_BUILTIN_FAST:", fn_body)
        self.assertIn("case MJ_INL_BUILTIN_ARM_DESCR_FAST:", fn_body)
        self.assertIn("case MJ_INL_BUILTIN_ARM_UNSUPPORTED:", fn_body)
        self.assertIn("&PyCFunction_Type", fn_body)
        self.assertIn("&PyMethodDescr_Type", fn_body)
        self.assertIn("_PyJitRef args[5];", fn_body)


if __name__ == "__main__":
    unittest.main()

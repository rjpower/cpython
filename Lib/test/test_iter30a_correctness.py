"""Behavioral regression tests for Track 30A:
- C01: PyCell_SET zero-refcount-adjustment raw setter contract
- C02: Interpreter-local cyclic GC scratch vectors (concurrent own-GIL GC)
- C03/C04: High-pressure checked multiplication & large-frame indexed stores
- C05/C08/C09: Direct _PyDict_CallEx snapshot, tuple-subclass, str-subclass hash
- C07: Loop-invariant borrowed RC across GIL-releasing NODRAIN close (mmap)
- C10: _PyDict_BorrowNext / PyDict_Next OOM cursor & output consistency
- C11/C12/C13: Interpreter-local JIT policy gen, exact warmup cache key, import heat
- Pre-Wheel #1: Inline unboxed extension-safe scalar extraction + 7-case C/C++
  header include-order compile matrix
"""

import concurrent.interpreters as interpreters
import gc
import importlib
import math
import mmap
import os
import shutil
import subprocess
import sys
import sysconfig
import tempfile
import textwrap
import threading
import unittest

import _testcapi
import _testinternalcapi


def run_child(code, *, jit="always", trace="off", malloc_debug=False):
    env = os.environ.copy()
    env["PYTHON_JIT"] = jit
    env["PYTHON_TRACE"] = trace
    if malloc_debug:
        env["PYTHONMALLOC"] = "debug"
    proc = subprocess.run(
        [sys.executable, "-c", textwrap.dedent(code)],
        capture_output=True,
        text=True,
        env=env,
        timeout=60,
    )
    if proc.returncode != 0:
        raise AssertionError(
            f"child failed (rc={proc.returncode}, jit={jit}, trace={trace})\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc.stdout.strip()


class TestC01CellSetContract(unittest.TestCase):
    def test_pycell_set_ownership_transfer_and_refcounts(self):
        self.assertTrue(_testcapi.iter30a_test_cell_set_ownership())


class TestC10DictBorrowNext(unittest.TestCase):
    def test_normal_iteration_inline_scalars_and_objects(self):
        d = {
            "a": 1,
            1000000: 3.5,
            2.25: -42,
            (1, 2): [10, 20],
            -999999999999: -0.0,
        }
        got = _testcapi.iter30a_dict_borrow_next_all(d)
        self.assertEqual(got, list(d.items()))

    def test_oom_on_key_and_value_boxing_preserves_cursor_and_outputs(self):
        # Both key and value are large inline ints (outside small-int cache and
        # not served by the float freelist), so both key and value boxing hit
        # PYMEM_DOMAIN_OBJ inside _PyDict_BorrowNext.
        d = {1000000: 2000000, 3000000: 4000000}
        # Fail on 1st object allocation (key boxing):
        rc1, pos1, k_ok1, v_ok1, oom1, failed1 = _testcapi.iter30a_dict_borrow_next_oom(d, 1)
        self.assertEqual(rc1, 0)
        self.assertEqual(pos1, 0)
        self.assertEqual(k_ok1, 1)
        self.assertEqual(v_ok1, 1)
        self.assertEqual(oom1, 1)
        self.assertEqual(failed1, 1)

        # Fail on 2nd object allocation (value boxing after key succeeded):
        # cursor must stay at 0 and *pkey must NOT be partially published!
        rc2, pos2, k_ok2, v_ok2, oom2, failed2 = _testcapi.iter30a_dict_borrow_next_oom(d, 2)
        self.assertEqual(rc2, 0)
        self.assertEqual(pos2, 0)
        self.assertEqual(k_ok2, 1)
        self.assertEqual(v_ok2, 1)
        self.assertEqual(oom2, 1)
        self.assertEqual(failed2, 1)


class TestPreWheelUnboxedScalarCAPI(unittest.TestCase):
    def test_zero_boxing_on_inline_int_and_float_sequences(self):
        int_list = [0, 1, -1, 42, -999999, 1 << 49, -(1 << 49), (1 << 50) - 1]
        int_tuple = tuple(int_list)
        flt_list = [0.0, -0.0, 1.5, -2.25, 1e-308, 1e100, -1e100, 3.141592653589793]
        flt_tuple = tuple(flt_list)

        res = _testcapi.iter30a_scalar_zero_box_check(
            int_list, int_tuple, flt_list, flt_tuple
        )
        (inline_ok, sum_il, sum_it, sum_fl, sum_ft,
         sum_il_dir, sum_it_dir, sum_fl_dir, sum_ft_dir, allocs) = res

        self.assertEqual(inline_ok, 1)
        self.assertEqual(allocs, 0)
        expected_i = sum(int_list)
        # Match left-to-right IEEE-754 addition (Python's sum() uses compensated summation).
        expected_f = 0.0
        for x in flt_list:
            expected_f += x
        self.assertEqual(sum_il, expected_i)
        self.assertEqual(sum_it, expected_i)
        self.assertEqual(sum_il_dir, expected_i)
        self.assertEqual(sum_it_dir, expected_i)
        self.assertEqual(sum_fl, expected_f)
        self.assertEqual(sum_ft, expected_f)
        self.assertEqual(sum_fl_dir, expected_f)
        self.assertEqual(sum_ft_dir, expected_f)

    def test_fallback_big_ints_overflow_nan_subclasses_and_mutation(self):
        class IntSub(int):
            pass

        class FloatSub(float):
            pass

        mut_list = []

        class MutatingIndex:
            def __index__(self):
                mut_list.clear()
                return 777

        class MutatingFloat:
            def __float__(self):
                mut_list.clear()
                return 12.5

        big_pos = (1 << 62) + 5
        big_neg = -(1 << 63)
        too_big = 1 << 63

        lst = [big_pos, big_neg, too_big, True, IntSub(99), "bad", float("nan"), FloatSub(4.5), 123]
        tup = tuple(lst)

        self.assertEqual(_testcapi.iter30a_list_get_int64(lst, 0), big_pos)
        self.assertEqual(_testcapi.iter30a_list_get_int64(lst, 1), big_neg)
        self.assertEqual(_testcapi.iter30a_tuple_get_int64(tup, 0), big_pos)
        self.assertEqual(_testcapi.iter30a_tuple_get_int64(tup, 1), big_neg)
        self.assertEqual(_testcapi.iter30a_list_get_int64(lst, 3), 1)
        self.assertEqual(_testcapi.iter30a_list_get_int64(lst, 4), 99)

        with self.assertRaises(OverflowError):
            _testcapi.iter30a_list_get_int64(lst, 2)
        with self.assertRaises(OverflowError):
            _testcapi.iter30a_tuple_get_int64(tup, 2)
        with self.assertRaises(TypeError):
            _testcapi.iter30a_list_get_int64(lst, 5)
        with self.assertRaises(TypeError):
            _testcapi.iter30a_list_get_double(lst, 5)
        with self.assertRaises(IndexError):
            _testcapi.iter30a_list_get_int64(lst, -1)
        with self.assertRaises(IndexError):
            _testcapi.iter30a_list_get_double(lst, len(lst))
        with self.assertRaises(IndexError):
            _testcapi.iter30a_tuple_get_int64(tup, -1)
        with self.assertRaises(IndexError):
            _testcapi.iter30a_tuple_get_double(tup, len(tup))

        self.assertTrue(math.isnan(_testcapi.iter30a_list_get_double(lst, 6)))
        self.assertTrue(math.isnan(_testcapi.iter30a_tuple_get_double(tup, 6)))
        self.assertEqual(_testcapi.iter30a_list_get_double(lst, 7), 4.5)
        self.assertEqual(_testcapi.iter30a_tuple_get_double(tup, 7), 4.5)
        # Inline int extracted as double:
        self.assertEqual(_testcapi.iter30a_list_get_double(lst, 8), 123.0)
        self.assertEqual(_testcapi.iter30a_tuple_get_double(tup, 8), 123.0)

        # Container mutation during __index__ / __float__ must remain safe:
        mut_list[:] = [MutatingIndex()]
        self.assertEqual(_testcapi.iter30a_list_get_int64(mut_list, 0), 777)
        self.assertEqual(mut_list, [])

        mut_list[:] = [MutatingFloat()]
        self.assertEqual(_testcapi.iter30a_list_get_double(mut_list, 0), 12.5)
        self.assertEqual(mut_list, [])

    def test_1m_element_zero_boxing_microbench(self):
        n = 1_000_000
        flist = [float(i % 17) * 0.25 for i in range(n)]
        ftup = tuple(flist)
        ilist = [i % 97 - 48 for i in range(n)]
        itup = tuple(ilist)

        fsum_l, allocs_fl = _testcapi.iter30a_bench_scalar_sum(flist, "list_float")
        fsum_t, allocs_ft = _testcapi.iter30a_bench_scalar_sum(ftup, "tuple_float")
        isum_l, allocs_il = _testcapi.iter30a_bench_scalar_sum(ilist, "list_int")
        isum_t, allocs_it = _testcapi.iter30a_bench_scalar_sum(itup, "tuple_int")

        self.assertEqual(allocs_fl, 0)
        self.assertEqual(allocs_ft, 0)
        self.assertEqual(allocs_il, 0)
        self.assertEqual(allocs_it, 0)
        self.assertAlmostEqual(fsum_l, fsum_t, places=6)
        self.assertEqual(isum_l, sum(ilist))
        self.assertEqual(isum_t, sum(ilist))

    def test_7_case_c_and_cpp_header_include_matrix(self):
        clang = shutil.which("clang-21")
        clangxx = shutil.which("clang++-21")
        if not clang or not clangxx:
            self.skipTest("clang-21 / clang++-21 not available")

        inc_main = sysconfig.get_path("include")
        inc_plat = sysconfig.get_path("platinclude")
        srcdir = sysconfig.get_config_var("abs_srcdir")
        inc_internal = os.path.join(srcdir, "Include", "internal") if srcdir else None
        if not inc_internal or not os.path.isdir(inc_internal):
            self.skipTest("internal headers directory not found")

        cases = [
            ("case1_c_python_h", clang, "c", [], """
                #include <Python.h>
                int f(PyObject *o) { return PyList_Check(o); }
            """),
            ("case2_c_borrow_compat", clang, "c", ["-DPy_VALUE_BORROW_COMPAT"], """
                #include <Python.h>
                double f(PyObject *lst, PyObject *tup, PyObject *cell) {
                    int64_t x = 0;
                    (void)PyList_GetInt64(lst, 0, &x);
                    (void)PyTuple_GetInt64(tup, 0, &x);
                    PyValue v = PyList_GetValue(lst, 0);
                    double d = PyValue_IsInlineFloat(v) ? PyValue_AsDouble(v) : PyTuple_GetDouble(tup, 0);
                    PyValue_Close(v);
                    PyObject *old = PyCell_GET(cell);
                    PyCell_SET(cell, old);
                    return d + (double)x;
                }
            """),
            ("case3_cpp_borrow_compat", clangxx, "c++", ["-DPy_VALUE_BORROW_COMPAT"], """
                #include <Python.h>
                double f(PyObject *lst, PyObject *tup, PyObject *cell) {
                    int64_t x = 0;
                    (void)PyList_GET_INT64(lst, 0, &x);
                    (void)PyTuple_GET_INT64(tup, 0, &x);
                    PyValue v = PyTuple_GET_VALUE(tup, 0);
                    double d = PyValue_IsInlineInt(v) ? (double)x : PyList_GET_DOUBLE(lst, 0);
                    PyValue_Close(v);
                    PyCell_SET(cell, nullptr);
                    return d;
                }
            """),
            ("case4_c_cython_build_core_after_python_h", clang, "c",
             ["-DPy_VALUE_BORROW_COMPAT", f"-I{inc_internal}"], """
                #include <Python.h>
                #define Py_BUILD_CORE 1
                #include "internal/pycore_frame.h"
                #include "internal/pycore_list.h"
                #include "internal/pycore_tuple.h"
                #include "internal/pycore_value_api.h"
                int f(PyObject *lst, PyObject *tup) {
                    PyValueBorrow a = PyList_GET_VALUE(lst, 0);
                    PyValueBorrow b = PyTuple_GET_VALUE(tup, 0);
                    return PyValue_IsNull(a) || PyValue_IsObject(b) ||
                           PyValue_IsInlineInt(a) || PyValue_IsInlineFloat(b);
                }
            """),
            ("case5_cpp_cython_build_core_after_python_h", clangxx, "c++",
             ["-DPy_VALUE_BORROW_COMPAT", f"-I{inc_internal}"], """
                #include <Python.h>
                #define Py_BUILD_CORE 1
                #include "internal/pycore_frame.h"
                #include "internal/pycore_list.h"
                #include "internal/pycore_tuple.h"
                #include "internal/pycore_value_api.h"
                int f(PyObject *lst, PyObject *tup) {
                    PyValueBorrow a = PyList_GET_VALUE(lst, 0);
                    PyValueBorrow b = PyTuple_GET_VALUE(tup, 0);
                    return PyValue_IsNull(a) || PyValue_IsObject(b) ||
                           PyValue_IsInlineInt(a) || PyValue_IsInlineFloat(b);
                }
            """),
            ("case6_c_ssize_clean_no_borrow_macros", clang, "c",
             ["-DPY_SSIZE_T_CLEAN", "-DPy_VALUE_NO_BORROW_MACROS"], """
                #include <Python.h>
                #include <cpython/pyvalue_borrow_compat.h>
                double f(PyObject *lst) {
                    return PyList_GetDouble(lst, 0);
                }
            """),
            ("case7_c_limited_api_excludes_compat", clang, "c",
             ["-DPy_LIMITED_API=0x030c0000", "-DPy_VALUE_BORROW_COMPAT"], """
                #include <Python.h>
                #ifdef Py_CPYTHON_PYVALUE_BORROW_COMPAT_H
                #  error "pyvalue_borrow_compat.h must not be included under Py_LIMITED_API"
                #endif
                int f(PyObject *o) { return PyList_Check(o); }
            """),
        ]

        with tempfile.TemporaryDirectory() as tmpdir:
            for name, compiler, lang, extra_flags, src in cases:
                ext = ".cc" if lang == "c++" else ".c"
                path = os.path.join(tmpdir, name + ext)
                with open(path, "w") as fp:
                    fp.write(textwrap.dedent(src))
                cmd = [
                    compiler, "-fsyntax-only", "-Wall", "-Werror",
                    f"-I{inc_main}", f"-I{inc_plat}",
                    *extra_flags, path,
                ]
                proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
                self.assertEqual(
                    proc.returncode, 0,
                    f"Header matrix case {name} failed:\nCMD: {' '.join(cmd)}\nSTDERR:\n{proc.stderr}"
                )


class TestC02ConcurrentOwnGilGC(unittest.TestCase):
    def test_concurrent_subinterpreter_cyclic_gc(self):
        # Exercise interpreter-local GC scratch vectors across concurrent
        # own-GIL subinterpreters + main interpreter simultaneously running
        # heavy cyclic collections and thread-level heap mutations.
        worker_src = textwrap.dedent("""
            import gc
            import threading

            stop = threading.Event()
            errors = []

            def mutator():
                try:
                    ring = []
                    while not stop.is_set():
                        a = []
                        b = [a]
                        a.append(b)
                        ring.append(a)
                        if len(ring) > 32:
                            ring.clear()
                except Exception as exc:
                    errors.append(exc)

            t = threading.Thread(target=mutator)
            t.start()
            try:
                for round_i in range(40):
                    nodes = []
                    for _ in range(400):
                        x = []
                        y = [x]
                        x.append(y)
                        nodes.append(x)
                    del nodes
                    gc.collect(round_i % 3)
            finally:
                stop.set()
                t.join()
            assert not errors, errors
        """)

        def run_sub():
            interp = interpreters.create()
            try:
                interp.exec(worker_src)
            finally:
                interp.close()

        threads = [threading.Thread(target=run_sub) for _ in range(4)]
        for t in threads:
            t.start()
        # Main interpreter simultaneously runs cyclic GC.
        for r in range(40):
            cycles = []
            for _ in range(400):
                a = []
                b = [a]
                a.append(b)
                cycles.append(a)
            del cycles
            gc.collect(r % 3)
        for t in threads:
            t.join()


class TestC05C08C09DirectDictCallEx(unittest.TestCase):
    def test_c05_mutating_iter_cannot_inject_non_string_or_mutated_kwargs(self):
        kw = {"x": 1}

        class PairsInjectNonStr:
            def __iter__(self):
                kw.clear()
                kw[42] = 9
                return iter([("a", 10)])

        res = _testcapi.iter30a_call_dict((PairsInjectNonStr(),), kw)
        self.assertEqual(res, {"a": 10, "x": 1})
        self.assertNotIn(42, res)

        kw2 = {"x": 1}

        class PairsMutateVal:
            def __iter__(self):
                kw2["x"] = 999
                kw2["y"] = 2
                return iter(())

        res2 = _testcapi.iter30a_call_dict((PairsMutateVal(),), kw2)
        self.assertEqual(res2, {"x": 1})

        # Also test arg0 being a dict whose key __eq__ mutates kw during merge:
        kw3 = {"x": 1, "y": 2}

        class EvilKey(str):
            def __eq__(self, other):
                kw3.clear()
                kw3["z"] = 99
                return False

            def __hash__(self):
                return hash("x")

        arg0 = {EvilKey("x"): 0}
        res3 = _testcapi.iter30a_call_dict((arg0,), kw3)
        self.assertEqual(res3["x"], 1)
        self.assertEqual(res3["y"], 2)
        self.assertNotIn("z", res3)

    def test_c08_tuple_subclass_args_no_assertion(self):
        class TupleSub(tuple):
            pass

        self.assertEqual(_testcapi.iter30a_call_dict(TupleSub(), {"x": 1}), {"x": 1})
        self.assertEqual(
            _testcapi.iter30a_call_dict(TupleSub([{"a": 1}]), {"x": 2}),
            {"a": 1, "x": 2},
        )

    def test_c09_str_subclass_hash_invoked_identically_to_cpython(self):
        class Key(str):
            armed = False
            calls = 0

            def __hash__(self):
                Key.calls += 1
                if Key.armed:
                    raise RuntimeError("rehash-triggered")
                return super().__hash__()

        k = Key("x")
        kw = {k: 1}
        Key.calls = 0
        res = _testcapi.iter30a_call_dict((), kw)
        self.assertEqual(res, {"x": 1})
        self.assertGreater(Key.calls, 0)

        Key.armed = True
        try:
            with self.assertRaisesRegex(RuntimeError, "rehash-triggered"):
                _testcapi.iter30a_call_dict((), kw)
        finally:
            Key.armed = False


class TestC07LoopInvariantRematSlotAcrossNoDrain(unittest.TestCase):
    def test_borrowed_local_not_stale_across_mmap_dealloc_gil_release(self):
        code = """
        import mmap
        import sys
        import threading

        def hot_loop(n, holder):
            r = 7
            # Expose frame locals proxy to mutator thread
            holder[0] = sys._getframe().f_locals
            acc = 0
            for i in range(n):
                m = mmap.mmap(-1, 4096)
                # Drop m (triggers NODRAIN close -> mmap_object_dealloc -> releases GIL)
                # while r is live across the release boundary.
                m = None
                acc += r
            return acc

        # Warm up Method-JIT with a dummy holder
        dummy = [None]
        for _ in range(50):
            assert hot_loop(10, dummy) == 70

        holder = [None]
        stop = threading.Event()
        mutated = [0]

        def mutator():
            while not stop.is_set():
                proxy = holder[0]
                if proxy is not None:
                    try:
                        proxy["r"] = 42
                        mutated[0] += 1
                    except Exception:
                        pass

        t = threading.Thread(target=mutator)
        t.start()
        try:
            res = hot_loop(2000, holder)
        finally:
            stop.set()
            t.join()

        # Result must be in [7*2000, 42*2000] and never crash or corrupt r.
        assert 7 * 2000 <= res <= 42 * 2000, res
        print("OK")
        """
        out = run_child(code, jit="always", trace="off", malloc_debug=True)
        self.assertEqual(out, "OK")


class TestC11C12C13PolicyGenWarmupCacheImportHeat(unittest.TestCase):
    def test_c11_subinterpreter_does_not_alter_main_policy_gen(self):
        gen_before = _testinternalcapi.jit_policy_state(None)[0]

        def spawn_sub():
            interp = interpreters.create()
            try:
                interp.exec("x = sum(range(100))")
            finally:
                interp.close()

        threads = [threading.Thread(target=spawn_sub) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

        gen_after = _testinternalcapi.jit_policy_state(None)[0]
        self.assertEqual(gen_before, gen_after)

    def test_c12_adjacent_even_odd_warmup_immediately_invalidates_cache(self):
        code = """
        import _testinternalcapi

        # Build an optimized loop-free function with > 192 IR words so default
        # warmup=1024 scales its eff_warmup to 2048, whereas warmup=1025
        # disables default pressure scaling and sets eff_warmup=1025.
        lines = ["def big_loopfree(x):"]
        lines.append("    a = x")
        for i in range(120):
            lines.append(f"    a = a + {i + 1}")
        lines.append("    return a")
        ns = {}
        exec("\\n".join(lines), ns)
        fn = ns["big_loopfree"]

        old = _testinternalcapi.set_jit_warmup(1024)
        try:
            # Cold loop-free CO_OPTIMIZED functions lazily compute their linear
            # payback threshold once heat reaches _PyJIT_WARMUP_MIN (1024),
            # exposing eff_warmup >= 2048 before compiling.
            for _ in range(1050):
                fn(1)
            gen1, heat1, eff1, exec_gen1 = _testinternalcapi.jit_policy_state(fn.__code__)
            assert eff1 >= 2048, (gen1, heat1, eff1, exec_gen1)
            assert exec_gen1 == gen1

            # Adjacent odd value 1025 previously collided under `| 1u`.
            _testinternalcapi.set_jit_warmup(1025)
            gen2, _, _, _ = _testinternalcapi.jit_policy_state(fn.__code__)
            assert gen2 != gen1, (gen1, gen2)

            # Since heat1 (1050) already exceeds 1025, immediate cache
            # invalidation compiles fn on the very next call instead of keeping
            # the stale eff1 >= 2048 threshold.
            fn(1)
            assert _testinternalcapi.jit_unit(fn.__code__) is not None
        finally:
            _testinternalcapi.set_jit_warmup(old)
        print("OK")
        """
        out = run_child(code, jit="on", trace="off")
        self.assertEqual(out, "OK")

    def test_c13_cached_fast_path_respects_import_time_heat_exclusion(self):
        code = """
        import importlib
        import os
        import sys
        import tempfile
        import _testinternalcapi

        def helper(x):
            return x * 2 + 1

        # Call helper() outside import to populate its cached policy_gen/eff_warmup.
        helper(10)
        gen0, heat0, eff0, exec_gen0 = _testinternalcapi.jit_policy_state(helper.__code__)
        assert heat0 == 1 and exec_gen0 == gen0 and eff0 > 50, (gen0, heat0, eff0, exec_gen0)

        # Expose helper to a dynamically imported module that calls it 40 times.
        sys._iter30a_helper = helper
        with tempfile.TemporaryDirectory() as d:
            modpath = os.path.join(d, "_iter30a_import_mod.py")
            with open(modpath, "w") as fp:
                fp.write(
                    "import sys\\n"
                    "total = 0\\n"
                    "for i in range(40):\\n"
                    "    total += sys._iter30a_helper(i)\\n"
                )
            sys.path.insert(0, d)
            try:
                importlib.invalidate_caches()
                mod = __import__("_iter30a_import_mod")
                assert mod.total == sum(i * 2 + 1 for i in range(40))
            finally:
                sys.path.remove(d)
                sys.modules.pop("_iter30a_import_mod", None)
                del sys._iter30a_helper

        gen1, heat1, eff1, exec_gen1 = _testinternalcapi.jit_policy_state(helper.__code__)
        assert heat1 == heat0, f"import accumulated heat: before={heat0}, after={heat1}"

        # Calling helper() again after import resumes normal heat counting.
        helper(20)
        _, heat2, _, _ = _testinternalcapi.jit_policy_state(helper.__code__)
        assert heat2 == heat0 + 1, (heat0, heat2)
        print("OK")
        """
        out = run_child(code, jit="on", trace="off")
        self.assertEqual(out, "OK")


class TestC03C04BackendStress(unittest.TestCase):
    def test_spilled_checked_mul_and_indexed_list_replace(self):
        # Exercises heavy register pressure with many live checked multiplications
        # and indexed list element replacements returning displaced values.
        code = """
        def kernel(xs, a, b):
            n = len(xs)
            total = 0
            for i in range(n):
                p0 = (a + i) * (b + 1)
                p1 = (a + i + 1) * (b + 2)
                p2 = (a + i + 2) * (b + 3)
                p3 = (a + i + 3) * (b + 4)
                p4 = (a + i + 4) * (b + 5)
                p5 = (a + i + 5) * (b + 6)
                p6 = (a + i + 6) * (b + 7)
                p7 = (a + i + 7) * (b + 8)
                p8 = (a + i + 8) * (b + 9)
                p9 = (a + i + 9) * (b + 10)
                p10 = (a + i + 10) * (b + 11)
                p11 = (a + i + 11) * (b + 12)
                p12 = (a + i + 12) * (b + 13)
                p13 = (a + i + 13) * (b + 14)
                p14 = (a + i + 14) * (b + 15)
                p15 = (a + i + 15) * (b + 16)
                old = xs[i]
                xs[i] = p0 + p1 + p2 + p3
                total += (old + p0 + p1 + p2 + p3 + p4 + p5 + p6 + p7 +
                          p8 + p9 + p10 + p11 + p12 + p13 + p14 + p15)
            return total

        xs1 = list(range(50))
        got = kernel(xs1, 3, 2)
        print(got, xs1[0], xs1[-1])
        """
        want = run_child(code, jit="off", trace="off")
        got = run_child(code, jit="always", trace="always")
        self.assertEqual(got, want)


if __name__ == "__main__":
    unittest.main()

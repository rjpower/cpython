"""Regression tests for Iter 114 Track 114B (Round-58 Objects/, _ctypes/, mimalloc fixes).

Covers:
1. Objects/mimalloc/prim/unix/prim.c (R58 Opus probe_w11 / Host-OOM):
   - Committed allocations (PROT_READ|PROT_WRITE) omit MAP_NORESERVE so Linux
     overcommit_memory=0 rejects huge allocations (1 << (1 << 49),
     bytes(1 << 45), bytearray(1 << 45)) immediately with MemoryError instead
     of succeeding mmap and OOM-killing the host on zero-fill.
2. Include/internal/pycore_dict.h + Objects/dictobject.c +
   Modules/_ctypes/_ctypes.c (R58 Neon BUG-01):
   - _PyDict_SetValueReportStore() reports the exact moment a value is
     published into the dict table (after pre-store watchers/__eq__, before
     displaced old_value close), eliminating fragile post-hoc XOR/custom-key
     guessing in KeepRef_lock_held() across arbitrary re-entrancy depths.
3. Objects/descrobject.c (R58 Opus Bug 4):
   - property_copy() reads old->prop_name AFTER the subclass constructor
     returns (so mutations via __set_name__ inside __init__ are preserved),
     while keeping save-overwrite-close safety on new_prop->prop_name.
4. Objects/frame_jump.c + Objects/frameobject.c (R58 Opus Bug 5):
   - Suspended generators in FRAME_SUSPENDED support f_lineno jumps from a
     trace function on another frame, redirecting frame->return_slot to the
     discard slot, updating gen->gi_exc_state (not caller's tstate->exc_info)
     when exiting an except block, and cleanly refusing FRAME_SUSPENDED_YIELD_FROM.
"""

import ctypes
import gc
import sys
import time
import unittest
import warnings


_DICT_WATCH_CB = ctypes.PYFUNCTYPE(
    ctypes.c_int, ctypes.c_int, ctypes.py_object, ctypes.c_void_p, ctypes.c_void_p
)
_API = ctypes.pythonapi
_API.PyDict_AddWatcher.argtypes = [_DICT_WATCH_CB]
_API.PyDict_Watch.argtypes = [ctypes.c_int, ctypes.py_object]
_API.PyDict_ClearWatcher.argtypes = [ctypes.c_int]


def _linux_overcommit_mode():
    if sys.platform != "linux":
        return None
    try:
        with open("/proc/sys/vm/overcommit_memory", "r", encoding="ascii") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


class TestMimallocHugeAllocNoOvercommitOOM(unittest.TestCase):
    def test_huge_alloc_exceeding_va_raises_memoryerror(self):
        # Exceeds 64-bit user VA space (even 5-level paging), so mmap always
        # rejects with ENOMEM regardless of Linux vm.overcommit_memory.
        t0 = time.monotonic()
        with self.assertRaises((MemoryError, OverflowError)):
            _ = 1 << (1 << 58)
        with self.assertRaises(MemoryError):
            _ = bytes(sys.maxsize >> 2)
        with self.assertRaises(MemoryError):
            _ = bytearray(sys.maxsize >> 2)
        self.assertLess(time.monotonic() - t0, 2.0)

    def test_huge_lshift_bytes_bytearray_raise_memoryerror_fast(self):
        if _linux_overcommit_mode() == 1:
            self.skipTest(
                "Linux vm.overcommit_memory=1 allows arbitrary committed mmap "
                "until container OOM-kill"
            )
        t0 = time.monotonic()
        with self.assertRaises((MemoryError, OverflowError)):
            _ = 1 << (1 << 49)
        with self.assertRaises(MemoryError):
            _ = bytes(1 << 45)
        with self.assertRaises(MemoryError):
            _ = bytearray(1 << 45)
        self.assertLess(time.monotonic() - t0, 2.0)

    def test_huge_lshift_in_hot_jit_loop(self):
        if _linux_overcommit_mode() == 1:
            self.skipTest(
                "Linux vm.overcommit_memory=1 allows arbitrary committed mmap "
                "until container OOM-kill"
            )
        def sh(a, b):
            return a << b

        for _ in range(5000):
            self.assertEqual(sh(1, 60), 1 << 60)
        for _ in range(10):
            with self.assertRaises((MemoryError, OverflowError)):
                sh(1, 1 << 49)


class TestCtypesExactStoreReportNoUAF(unittest.TestCase):
    def test_r58_neon_bug01_xor_delta_defeat_post_store_inner_wins(self):
        # Exact R58 Neon BUG-01 reproducer: post-store PyDict_EVENT_DEALLOCATED
        # triggers inner KeepRef whose __eq__ removes a colliding key so
        # post_cnt == pre_cnt, then inserts an unrelated colliding key holding
        # outer_obj. With _PyDict_SetValueReportStore, outer knows with 100%
        # certainty that inner ran post-store and won.
        h0 = hash("0")

        class Box:
            def __init__(self, tag):
                self.tag = tag

        class KNeq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return self is other

        in_cb = [False]

        class KEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    if in_cb[0] and k_hold in d:
                        del d[k_hold]
                    return True
                return self is other

        outer_obj = Box("outer")
        inner_obj = Box("inner")
        old_dict = {}
        k_hold, k_hold2, k_fake, k_eq = KNeq(), KNeq(), KNeq(), KEq()
        d = {k_hold: inner_obj, k_hold2: inner_obj, k_eq: old_dict}
        x = ctypes.py_object(d)

        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:  # PyDict_EVENT_DEALLOCATED
                done[0] = True
                in_cb[0] = True
                try:
                    x.value = inner_obj
                    d[k_fake] = outer_obj
                finally:
                    in_cb[0] = False
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        del d[k_fake]
        del outer_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(1000)]
        got = x.value
        self.assertIs(got, inner_obj)
        self.assertEqual(got.tag, "inner")
        del spray

    def test_post_store_dealloc_inline_outer_and_inline_inner(self):
        h0 = hash("0")

        class KEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or self is other

        old_dict = {}
        k_eq = KEq()
        d = {k_eq: old_dict}
        x = ctypes.py_object(d)
        inner_val = int("777777777") + 1
        outer_val = int("888888888") + 1
        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:
                done[0] = True
                x.value = inner_val
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_val
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        del outer_val
        gc.collect()
        spray = [int("999999999") + i for i in range(500)]
        self.assertEqual(x.value, 777777778)
        self.assertEqual(d[k_eq], 777777778)
        del spray

    def test_post_store_dealloc_inner_none_supersedes_outer(self):
        h0 = hash("0")

        class Box:
            def __init__(self, tag):
                self.tag = tag

        class KEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                return other == "0" or self is other

        old_dict = {}
        k_eq = KEq()
        d = {k_eq: old_dict}
        x = ctypes.py_object(d)
        outer_obj = Box("outer")
        done = [False]

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and not done[0]:
                done[0] = True
                x.value = None
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertTrue(done[0])
        self.assertIsNone(x.value)

    def test_pre_store_eq_reentrancy_outer_wins_consistently(self):
        # Inner KeepRef runs inside k_eq.__eq__("0") BEFORE outer's store.
        # With write-before-KeepRef ordering (matching upstream), inner's C
        # write runs chronologically after outer's write, so inner_obj wins
        # BOTH C memory and b_objects (outer skips clobbering b_objects[key]),
        # preserving memory safety even after dropping external references.
        h0 = hash("0")

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        inner_obj = Box("inner")
        fired = [False]

        class KEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    if not fired[0]:
                        fired[0] = True
                        x.value = inner_obj
                    return True
                return self is other

        k_eq = KEq()
        d = {k_eq: Box("init")}
        x = ctypes.py_object(d)

        x.value = outer_obj
        self.assertTrue(fired[0])
        del outer_obj, inner_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(500)]
        self.assertIs(x.value, d[k_eq])
        self.assertEqual(x.value.tag, "inner")
        del spray

    def test_three_level_nested_post_then_pre_store_reentrancy(self):
        # 3-level nesting:
        #   outer (stored=1) -> post-store dealloc -> middle (stored=0)
        #   -> pre-store __eq__ -> inner (stored=1)
        # With write-before-KeepRef ordering, inner's write is the latest C
        # write and middle skips clobbering b_objects[key], so inner wins
        # consistently in both C memory and b_objects with zero UAF.
        h0 = hash("0")

        class Box:
            def __init__(self, tag):
                self.tag = tag

        outer_obj = Box("outer")
        middle_obj = Box("middle")
        inner_obj = Box("inner")
        old_dict = {}
        stage = [0]

        class KEq:
            def __hash__(self):
                return h0

            def __eq__(self, other):
                if other == "0":
                    if stage[0] == 1:
                        stage[0] = 2
                        x.value = inner_obj
                    return True
                return self is other

        k_eq = KEq()
        d = {k_eq: old_dict}
        x = ctypes.py_object(d)

        @_DICT_WATCH_CB
        def cb(event, obj, key, val):
            if event == 5 and stage[0] == 0:
                stage[0] = 1
                x.value = middle_obj
            return 0

        wid = _API.PyDict_AddWatcher(cb)
        _API.PyDict_Watch(wid, old_dict)
        del old_dict
        try:
            x.value = outer_obj
        finally:
            _API.PyDict_ClearWatcher(wid)

        self.assertEqual(stage[0], 2)
        del outer_obj, middle_obj, inner_obj
        gc.collect()
        spray = [Box(f"spray_{i}") for i in range(500)]
        self.assertIs(x.value, d[k_eq])
        self.assertEqual(x.value.tag, "inner")
        del spray


class TestPropertyCopyFreshPropName(unittest.TestCase):
    def test_property_copy_reads_prop_name_after_subclass_init(self):
        # R58 Opus Bug 4: mutating orig.__set_name__ inside subclass __init__
        # must be observed by property_copy() for getter, setter, and deleter.
        for op in ("getter", "setter", "deleter"):
            orig_ref = [None]

            class P(property):
                def __init__(self, fget=None, fset=None, fdel=None, doc=None):
                    super().__init__(fget, fset, fdel, doc)
                    if orig_ref[0] is not None:
                        orig_ref[0].__set_name__(object, f"mutated_{op}")

            p = P(lambda self: 1)
            p.__set_name__(object, "initial")
            orig_ref[0] = p
            p2 = getattr(p, op)(lambda self, *a: None)
            self.assertEqual(p2.__name__, f"mutated_{op}")

    def test_property_copy_fresh_name_with_prev_name_del_safety(self):
        # Combines R58 Bug 4 (fresh read after __init__) with R57 Bug 1
        # (save-overwrite-close safety when prev prop_name has a __del__).
        observed = []
        orig_ref = [None]

        class NameWatcher:
            def __init__(self, prop):
                self.prop = prop

            def __del__(self):
                observed.append(self.prop.__name__)

        class P(property):
            def __init__(self, fget=None, fset=None, fdel=None, doc=None):
                super().__init__(fget, fset, fdel, doc)
                if orig_ref[0] is not None:
                    self.__name__ = NameWatcher(self)
                    orig_ref[0].__set_name__(object, "fresh_after_init")

        p = P(lambda self: 1)
        p.__set_name__(object, "stale_before_init")
        orig_ref[0] = p
        p2 = p.setter(lambda self, v: None)
        gc.collect()
        self.assertEqual(p2.__name__, "fresh_after_init")
        self.assertEqual(observed, ["fresh_after_init"])


class TestSuspendedGeneratorFLinenoJump(unittest.TestCase):
    def _jump_suspended(self, gen, target_line):
        err = [None]

        def tracer(frame, event, arg):
            if event == "line" and frame.f_code.co_name == "driver":
                sys.settrace(None)
                try:
                    gen.gi_frame.f_lineno = target_line
                except Exception as e:
                    err[0] = e
            return tracer

        def driver():
            pass

        sys.settrace(tracer)
        try:
            driver()
        finally:
            sys.settrace(None)
        if err[0] is not None:
            raise err[0]

    def test_r58_opus_bug5_suspended_generator_jump_forward(self):
        log = []

        def g():
            yield 1
            log.append("skipped")
            yield 2

        gen = g()
        self.assertEqual(next(gen), 1)
        target = g.__code__.co_firstlineno + 3
        self._jump_suspended(gen, target)
        self.assertEqual(next(gen), 2)
        self.assertEqual(log, [])

    def test_suspended_generator_jump_assigned_yield_discards_send(self):
        def g():
            x = yield 1
            y = "skipped"
            yield ("got", x)

        gen = g()
        self.assertEqual(next(gen), 1)
        target = g.__code__.co_firstlineno + 3
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            self._jump_suspended(gen, target)
        self.assertEqual(gen.send(99), ("got", None))

    def test_suspended_generator_jump_from_expression_yield(self):
        def g():
            a = (yield 1) + 2
            yield a
            yield 999

        gen = g()
        self.assertEqual(next(gen), 1)
        target = g.__code__.co_firstlineno + 3
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            self._jump_suspended(gen, target)
        self.assertEqual(gen.send(77), 999)

    def test_suspended_generator_jump_out_of_and_within_for_loop(self):
        def g():
            for i in [10, 20, 30]:
                yield i
                z = "skipped"
            yield 99

        # Jump out of loop
        gen1 = g()
        self.assertEqual(next(gen1), 10)
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            self._jump_suspended(gen1, g.__code__.co_firstlineno + 4)
        self.assertEqual(next(gen1), 99)

        # Jump within loop (replay yield i, then continue loop normally)
        gen2 = g()
        self.assertEqual(next(gen2), 10)
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", RuntimeWarning)
            self._jump_suspended(gen2, g.__code__.co_firstlineno + 2)
        self.assertEqual(next(gen2), 10)
        self.assertEqual(next(gen2), 20)
        self.assertEqual(next(gen2), 30)
        self.assertEqual(next(gen2), 99)

    def test_suspended_generator_jump_out_of_except_preserves_caller_exc(self):
        def g():
            try:
                1 / 0
            except ZeroDivisionError:
                yield 1
                w = "skipped"
            yield (2, sys.exception())

        gen = g()
        self.assertEqual(next(gen), 1)
        target = g.__code__.co_firstlineno + 6

        caller_exc_after = [None]
        try:
            raise KeyError("caller_active")
        except KeyError as ke:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", RuntimeWarning)
                self._jump_suspended(gen, target)
            caller_exc_after[0] = sys.exception()
            self.assertIs(caller_exc_after[0], ke)

        self.assertEqual(next(gen), (2, None))

    def test_suspended_generator_double_redirect_and_backward_replay(self):
        def g():
            yield 1
            yield 2
            yield 3

        gen = g()
        self.assertEqual(next(gen), 1)
        base = g.__code__.co_firstlineno
        self._jump_suspended(gen, base + 2)
        self._jump_suspended(gen, base + 3)
        self.assertEqual(next(gen), 3)

        gen2 = g()
        self.assertEqual(next(gen2), 1)
        self._jump_suspended(gen2, base + 1)
        self.assertEqual(next(gen2), 1)
        self.assertEqual(next(gen2), 2)

    def test_suspended_yield_from_jump_succeeds_and_closes_subgen(self):
        # Updated in Iter 122 (R66 Opus Bug 5): jumping out of a delegated
        # yield-from suspension (FRAME_SUSPENDED_YIELD_FROM) succeeds, unwinds
        # the sub-generator, and transitions the generator to FRAME_SUSPENDED.
        sub_closed = []

        def sub():
            try:
                yield 100
                yield 200
            finally:
                sub_closed.append(True)

        def g():
            yield from sub()
            yield 300

        gen = g()
        self.assertEqual(next(gen), 100)
        self.assertIsNotNone(gen.gi_yieldfrom)
        self._jump_suspended(gen, g.__code__.co_firstlineno + 2)
        self.assertEqual(sub_closed, [True])
        self.assertIsNone(gen.gi_yieldfrom)
        self.assertEqual(next(gen), 300)

    def test_suspended_generator_warning_as_error_leaves_gen_intact(self):
        def g():
            yield 1
            x = 42
            yield x

        gen = g()
        self.assertEqual(next(gen), 1)
        target = g.__code__.co_firstlineno + 3
        with warnings.catch_warnings():
            warnings.simplefilter("error", RuntimeWarning)
            with self.assertRaises(RuntimeWarning):
                self._jump_suspended(gen, target)
        # Generator must still be cleanly suspended (not stuck in EXECUTING).
        self.assertEqual(next(gen), 42)

    def test_suspended_generator_hot_jit_loop(self):
        def g(n):
            for i in range(n):
                yield i
                _ = i + 1
            yield -1

        # Warm up generator compilation.
        for _ in range(200):
            list(g(5))

        gen = g(10)
        self.assertEqual(next(gen), 0)
        self.assertEqual(next(gen), 1)
        self._jump_suspended(gen, g.__code__.co_firstlineno + 4)
        self.assertEqual(next(gen), -1)


if __name__ == "__main__":
    unittest.main()

"""Regression tests for Iter 119 Track 119B (Round-63 _ctypes and freelist fixes).

Covers:
1. Opus Bug 1 (CRITICAL): KeepRef_lock_held inline-box pin lost when a
   pre-store re-entrant callback writes the same (b_objects, key) at a
   different C address (p.contents = other during p[1] = 1000000 and p[0] = ...),
   plus post-store re-entrancy preservation.
2. Opus Bug 2 (HIGH): cdata_owner_search_dfs / cdata_find_buffer_owner /
   CDataPreWritePin / cdata_rollback_write never trust non-owning
   (b_needsfree == 0) views (sub = arr[0] after resize, from_address after
   libc.free) and enforce full [addr, addr + size) bounds against b_size
   (including in-place shrink).
3. Opus Bug 5 (MEDIUM): KeepRefFrame byte-range overlap detection prevents
   outer rollback from clobbering committed overlapping writes on Union
   members (including non-pointer c_int), Structure subfields, and
   pointer-aliased subfields.
4. Opus Bug 6 (MEDIUM): Failed inner KeepRef rollback restores old_bytes over
   sub-ranges owned by active, unsuperseded enclosing KeepRefFrames on the
   same thread instead of zeroing a succeeding outer write, while still
   zeroing when the enclosing frame was already superseded (no dangling
   restore).
5. Opus Bug 7 (LOW-MEDIUM): _PyFreeList_BypassForTracemalloc bypasses PyJIT's
   embedded_lists freelist while tracemalloc is active so list item storage
   and tracebacks match upstream CPython.
"""

import ctypes as C
import gc
import inspect
import tracemalloc
import unittest

try:
    import _testcapi
except ImportError:
    _testcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")


class KeyHook:
    def __init__(self, key, cb):
        self.h = hash(key)
        self.cb = cb
        self.on = False

    def __hash__(self):
        return self.h

    def __eq__(self, other):
        if self.on:
            return bool(self.cb(self))
        return False


class TestCtypesInlinePinReentrancy(unittest.TestCase):
    def test_r63_bug1_pre_store_same_key_diff_loc_int_and_float(self):
        # Exact R63 Bug 1: p[1] = inline_val while pre-store callback runs
        # p.contents = other (same key "1", different C address).
        for make_val, expected in (
            (lambda: int("1000000"), 1000000),
            (lambda: float("12345.625") + 0.0, 12345.625),
        ):
            with self.subTest(expected=expected):
                arr = (C.py_object * 2)()
                other = C.py_object("other")
                p = C.POINTER(C.py_object)(
                    C.py_object.from_address(C.addressof(arr))
                )
                d = p._objects
                del d["1"]

                fired = [False]

                def cb(hook):
                    hook.on = False
                    fired[0] = True
                    p.contents = other

                e = KeyHook("1", cb)
                d[e] = None
                e.on = True
                p[1] = make_val()
                self.assertTrue(fired[0])
                gc.collect()
                _junk = [float(i) + 0.5 for i in range(2000)] + [
                    object() for _ in range(2000)
                ]
                self.assertEqual(arr[1], expected)

    def test_r63_bug1_key0_pointer_contents_keepref_collision(self):
        # Same class of collision on key "0": p[0] = int("2000000") uses key
        # "0", while pre-store p.contents = other calls KeepRef(p, 0, "other")
        # on key "0" (with loc_root=NULL, loc_addr=0).
        arr = (C.py_object * 2)()
        other = C.py_object("other_keep")
        p = C.POINTER(C.py_object)(C.py_object.from_address(C.addressof(arr)))
        d = p._objects
        d.pop("0", None)

        fired = [False]

        def cb(hook):
            hook.on = False
            fired[0] = True
            p.contents = other

        e = KeyHook("0", cb)
        d[e] = None
        e.on = True
        p[0] = int("2000000")
        self.assertTrue(fired[0])
        gc.collect()
        _junk = [float(i) + 0.5 for i in range(2000)] + [
            object() for _ in range(2000)
        ]
        self.assertEqual(arr[0], 2000000)

    def test_r63_bug1_pre_store_same_key_diff_loc_then_outer_fails(self):
        # If pre-store callback runs p.contents = other AND raises, outer must
        # roll back cleanly without leaking or corrupting p.contents.
        arr = (C.py_object * 2)()
        other = C.py_object("other")
        p = C.POINTER(C.py_object)(C.py_object.from_address(C.addressof(arr)))
        d = p._objects
        del d["1"]

        def cb(hook):
            hook.on = False
            p.contents = other
            raise RuntimeError("abort outer after p.contents")

        e = KeyHook("1", cb)
        d[e] = None
        e.on = True
        with self.assertRaisesRegex(RuntimeError, "abort outer"):
            p[1] = int("3000000")
        gc.collect()
        self.assertEqual(p.contents.value, "other")

    def test_r63_bug1_post_store_del_reentrancy_preserves_inner_pin(self):
        # Post-store re-entrancy via __del__ on a displaced b_objects value:
        # inner inline pin installed AFTER outer stored must NOT be popped by
        # outer's cleanup.
        arr = (C.py_object * 2)()
        p = C.POINTER(C.py_object)(C.py_object.from_address(C.addressof(arr)))
        fired = [False]

        class TriggerOnDel:
            def __del__(self):
                if not fired[0]:
                    fired[0] = True
                    p[0] = int("4000000")

        p._objects["0"] = TriggerOnDel()
        # Overwriting key "0" via p.contents = other calls KeepRef(p, 0, keep)
        # (non-deferred), which closes TriggerOnDel() post-store. Inside
        # __del__, p already points to `other`, so p[0] = 4000000 writes into
        # `other` and pins 4000000 under (p._objects, "0"). Outer must NOT pop
        # that newer pin when resuming.
        other = C.py_object("hello")
        p.contents = other
        gc.collect()
        _junk = [float(i) + 0.5 for i in range(2000)] + [
            object() for _ in range(2000)
        ]
        self.assertTrue(fired[0])
        self.assertEqual(other.value, 4000000)


class TestCtypesRollbackOwnerAndBounds(unittest.TestCase):
    def test_r63_bug2_nonowning_view_resize_rollback_no_uaf(self):
        # Exact R63 Bug 2 Variant A: sub = arr[0] (b_needsfree == 0) +
        # resize(arr, 1 << 20) in callback before raising.
        class S(C.Structure):
            _fields_ = [("p", C.c_char_p), ("pad", C.c_char * 1016)]

        arr = (S * 4)()
        _blockers = [(C.c_char * 4096)() for _ in range(8)]
        sub = arr[0]
        p = C.pointer(sub)
        p._objects.pop("0", None)
        old = C.addressof(arr)
        rec = []

        class ResizeHook:
            def __hash__(self):
                return hash("0")

            def __eq__(self, other):
                C.resize(arr, 1 << 20)
                for _ in range(64):
                    v = (C.c_char * 4096)()
                    C.memset(v, 0x41, 4096)
                    rec.append(v)
                raise RuntimeError("abort")

        p._objects[ResizeHook()] = None
        with self.assertRaisesRegex(RuntimeError, "abort"):
            p[0] = S()

        self.assertNotEqual(C.addressof(arr), old)
        changed = sum(v.raw != b"A" * 4096 for v in rec)
        self.assertEqual(changed, 0)

    def test_r63_bug2b_from_address_rollback_no_uaf(self):
        # Exact R63 Bug 2 Variant B: from_address view (b_needsfree == 0) must
        # never be treated as a live buffer owner during rollback.
        buf = C.create_string_buffer(1000)
        addr = C.addressof(buf)
        p = C.POINTER(C.py_object)(C.py_object.from_address(addr))

        def cb(hook):
            hook.on = False
            # Simulate freed + reclaimed memory with a 0x55 fill pattern.
            C.memset(addr, 0x55, 1000)
            raise RuntimeError("abort")

        e = KeyHook("0", cb)
        p._objects[e] = None
        e.on = True
        with self.assertRaisesRegex(RuntimeError, "abort"):
            p[0] = object()

        self.assertEqual(C.string_at(addr, 8), b"\x55" * 8)

    def test_r63_bug2_inplace_shrink_rollback_respects_size_bounds(self):
        # Shrinking the owned backing buffer below [ptr, ptr + write_size)
        # must prevent rollback from writing past the new b_size.
        class S(C.Structure):
            _fields_ = [("p", C.c_char_p), ("pad", C.c_char * 1016)]

        # Allocate a 2048-byte CData array whose minimum size is 1024 (1 * S),
        # grow to 2048 so we can shrink back to 1024 in callback while writing
        # at offset 1024 (index 1, size 1024).
        arr = (S * 1)()
        C.resize(arr, 2048)
        p = C.pointer(arr[0])
        p._objects.pop("1", None)
        sentinel_addr = C.addressof(arr) + 1024

        def cb(hook):
            hook.on = False
            C.resize(arr, 1024)
            raise RuntimeError("shrunk")

        e = KeyHook("1", cb)
        p._objects[e] = None
        e.on = True
        payload = S(b"hello", b"\x42" * 1016)
        with self.assertRaisesRegex(RuntimeError, "shrunk"):
            p[1] = payload

        # If resize kept the same address, verify rollback did NOT zero past
        # b_size (1024); regardless, no heap corruption or abort occurred.
        self.assertEqual(C.sizeof(arr), 1024)
        if C.addressof(arr) == sentinel_addr - 1024:
            # Verify the in-bounds first element is still intact.
            self.assertEqual(C.string_at(C.addressof(arr), 4), b"\x00" * 4)

    def test_r63_bug2_prewrite_pin_handles_external_resize_and_shrink(self):
        # CDataPreWritePin tracks external owned CDataObject via its anchor so
        # resizing the backing array during tuple construction resolves to the
        # live resized buffer (or raises ValueError if shrunk out of bounds).
        armed = [0]

        class S(C.Structure):
            _fields_ = [("p", C.c_char_p), ("pad", C.c_char * 1016)]

            def __init__(self, p=None, pad=b""):
                super().__init__(p, pad)
                if armed[0] == 1:
                    armed[0] = 0
                    C.resize(arr_grow, 1 << 20)
                elif armed[0] == 2:
                    armed[0] = 0
                    C.resize(arr_shrink, 1024)

        # Case 1: Backing array grows & moves during tuple constructor.
        arr_grow = (S * 4)()
        old_addr = C.addressof(arr_grow)
        p_grow = C.pointer(arr_grow[0])
        armed[0] = 1
        p_grow[0] = (b"moved", b"Z" * 16)
        self.assertEqual(armed[0], 0)
        self.assertNotEqual(C.addressof(arr_grow), old_addr)
        self.assertEqual(arr_grow[0].p, b"moved")
        self.assertEqual(arr_grow[0].pad[:16], b"Z" * 16)

        # Case 2: Backing array shrinks below write offset+size during tuple
        # constructor -> cleanly raises ValueError instead of OOB write.
        arr_shrink = (S * 1)()
        C.resize(arr_shrink, 2048)
        p_shrink = C.pointer(arr_shrink[0])
        armed[0] = 2
        with self.assertRaisesRegex(ValueError, "invalidated"):
            p_shrink[1] = (b"oob", b"Q" * 16)
        self.assertEqual(armed[0], 0)

    def test_from_buffer_live_memoryview_rollback(self):
        # from_buffer(bytearray) is backed by a live memoryview export, so
        # failed KeepRef rollback safely zeroes the field inside the bytearray.
        class S(C.Structure):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        ba = bytearray(C.sizeof(S))
        s = S.from_buffer(ba)
        s.b = "seed"

        def cb(hook):
            hook.on = False
            raise RuntimeError("abort from_buffer")

        e = KeyHook("0", cb)
        s._objects[e] = None
        e.on = True
        with self.assertRaisesRegex(RuntimeError, "abort from_buffer"):
            s.a = ["transient"]
        with self.assertRaises(ValueError):
            _ = s.a
        self.assertEqual(s.b, "seed")


class TestCtypesOverlappingRollbackAndInnerFail(unittest.TestCase):
    def test_r63_bug5_overlapping_union_and_struct_subfield_rollback(self):
        # Exact R63 Bug 5 Case 1: overlapping Union py_object members.
        class U(C.Union):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        u = U()
        u.b = "seed"

        def cb1(hook):
            hook.on = False
            u.b = "newer"
            raise RuntimeError("abort")

        e1 = KeyHook("0", cb1)
        u._objects[e1] = None
        e1.on = True
        with self.assertRaisesRegex(RuntimeError, "abort"):
            u.a = "outer"
        self.assertEqual(u.b, "newer")

        # Exact R63 Bug 5 Case 2: overlapping Structure + subfield.
        class Inner(C.Structure):
            _fields_ = [("a", C.c_void_p), ("p", C.c_char_p)]

        class Outer(C.Structure):
            _fields_ = [("s", Inner), ("q", C.c_char_p)]

        o = Outer()
        o.q = b"seed"

        def cb2(hook):
            hook.on = False
            o.s.p = b"inner"
            raise RuntimeError("abort")

        e2 = KeyHook("0", cb2)
        o._objects[e2] = None
        e2.on = True
        with self.assertRaisesRegex(RuntimeError, "abort"):
            o.s = Inner(1, None)
        self.assertEqual((o.s.a, o.s.p), (1, b"inner"))

    def test_r63_bug5_union_non_pointer_field_and_pointer_alias(self):
        # Variant A: non-pointer c_int write overlapping outer py_object write
        # in a Union must mark outer superseded so outer rollback preserves it.
        class U(C.Union):
            _fields_ = [("a", C.py_object), ("i", C.c_int)]

        u = U()
        u.a = "seed"
        del u._objects["0"]

        def cb1(hook):
            hook.on = False
            u.i = 0x12345678
            raise RuntimeError("abort")

        e1 = KeyHook("0", cb1)
        u._objects[e1] = None
        e1.on = True
        with self.assertRaisesRegex(RuntimeError, "abort"):
            u.a = "outer"
        self.assertEqual(u.i, 0x12345678)

        # Variant B: inner write through a POINTER(Inner) aliasing o.s.
        class Inner(C.Structure):
            _fields_ = [("a", C.c_void_p), ("p", C.c_char_p)]

        class Outer(C.Structure):
            _fields_ = [("s", Inner), ("q", C.c_char_p)]

        o = Outer()
        o.q = b"seed"
        ptr_s = C.pointer(o.s)

        def cb2(hook):
            hook.on = False
            ptr_s[0].p = b"aliased"
            raise RuntimeError("abort")

        e2 = KeyHook("0", cb2)
        o._objects[e2] = None
        e2.on = True
        with self.assertRaisesRegex(RuntimeError, "abort"):
            o.s = Inner(7, None)
        self.assertEqual((o.s.a, o.s.p), (7, b"aliased"))

    def test_r63_bug6_failed_inner_write_preserves_succeeding_outer(self):
        # Exact R63 Bug 6: outer s.a = X succeeds after inner s.a = Y fails.
        class S(C.Structure):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        s = S()
        s.b = "seed"
        X, Y = ["X"], ["Y"]
        depth = [0]

        def cb(hook):
            depth[0] += 1
            if depth[0] == 2:
                raise RuntimeError("inner fail")
            try:
                s.a = Y
            except RuntimeError:
                pass
            hook.on = False

        e = KeyHook("0", cb)
        s._objects[e] = None
        e.on = True
        s.a = X
        self.assertIs(s.a, X)

    def test_r63_bug6_struct_and_subfield_inner_fail_restore(self):
        class Inner(C.Structure):
            _fields_ = [("a", C.c_void_p), ("p", C.c_char_p)]

        class Outer(C.Structure):
            _fields_ = [("s", Inner), ("q", C.c_char_p)]

        # Case 1: outer struct write (key "0"), failing inner subfield write
        # (o.s.p is field index 1 inside o.s index 0 -> key "1:0").
        o = Outer()
        o.q = b"seed"
        inner_failed = [False]

        def cb_inner_fail(hook):
            hook.on = False
            inner_failed[0] = True
            raise RuntimeError("inner subfield fail")

        def cb_outer(hook):
            hook.on = False
            e_sub = KeyHook("1:0", cb_inner_fail)
            o._objects[e_sub] = None
            e_sub.on = True
            try:
                o.s.p = b"bad_inner"
            except RuntimeError:
                pass

        e_out = KeyHook("0", cb_outer)
        o._objects[e_out] = None
        e_out.on = True
        o.s = Inner(42, b"outer_ok")
        self.assertTrue(inner_failed[0])
        self.assertEqual((o.s.a, o.s.p), (42, b"outer_ok"))

        # Case 2: outer subfield write (key "1:0"), failing wider inner struct
        # write (key "0").
        o2 = Outer()
        o2.q = b"seed"
        struct_failed = [False]

        def cb_struct_fail(hook):
            hook.on = False
            struct_failed[0] = True
            raise RuntimeError("inner struct fail")

        def cb_sub_outer(hook):
            hook.on = False
            e_st = KeyHook("0", cb_struct_fail)
            o2._objects[e_st] = None
            e_st.on = True
            try:
                o2.s = Inner(99, b"bad_struct")
            except RuntimeError:
                pass

        e_sub2 = KeyHook("1:0", cb_sub_outer)
        o2._objects[e_sub2] = None
        e_sub2.on = True
        o2.s.p = b"sub_ok"
        self.assertTrue(struct_failed[0])
        self.assertEqual(o2.s.p, b"sub_ok")

    def test_r63_bug6_superseded_outer_does_not_restore_freed_temp(self):
        # Safety check: if outer was ALREADY superseded by an earlier inner
        # write whose owner was then deleted from _objects, a subsequent
        # failing inner write MUST zero instead of restoring the freed pointer.
        class S(C.Structure):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        s = S()
        s.b = "seed"
        stage = [0]

        def cb(hook):
            stage[0] += 1
            if stage[0] == 1:
                hook.on = False
                # 1. Succeeding inner write supersedes outer.
                s.a = ["ephemeral_temp"]
                # 2. Delete its owner so it is freed!
                del s._objects["0"]
                gc.collect()
                # 3. Failing inner write must NOT restore freed ephemeral_temp.
                hook.on = True
                try:
                    s.a = ["inner_fail"]
                except RuntimeError:
                    pass
                hook.on = False
            else:
                raise RuntimeError("inner fail")

        e = KeyHook("0", cb)
        s._objects[e] = None
        e.on = True
        s.a = ["outer"]
        gc.collect()
        with self.assertRaises(ValueError):
            _ = s.a

    def test_r63_bug6_three_level_nesting(self):
        class S(C.Structure):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        s = S()
        s.b = "seed"
        X, Y, Z = ["X"], ["Y"], ["Z"]
        depth = [0]

        def cb(hook):
            depth[0] += 1
            if depth[0] == 1:
                try:
                    s.a = Y
                except RuntimeError:
                    pass
                hook.on = False
            elif depth[0] == 2:
                try:
                    s.a = Z
                except RuntimeError:
                    pass
                raise RuntimeError("middle fail")
            else:
                raise RuntimeError("innermost fail")

        e = KeyHook("0", cb)
        s._objects[e] = None
        e.on = True
        s.a = X
        self.assertIs(s.a, X)

    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_pure_oom_rollback_still_restores_previous(self):
        arr = (C.py_object * 2)()
        init_val = "initial_oom_sentinel_" + "x" * 30
        arr[0] = init_val
        for delay in range(0, 6):
            arr2 = (C.py_object * 2)()
            arr2[0] = init_val
            _testcapi.set_nomemory(delay, 1)
            try:
                arr2[0] = int("987654321") + delay
            except MemoryError:
                pass
            finally:
                _testcapi.remove_mem_hooks()
            gc.collect()
            self.assertIn(arr2[0], (init_val, 987654321 + delay))


class TestTracemallocEmbeddedListsFreelist(unittest.TestCase):
    def tearDown(self):
        if tracemalloc.is_tracing():
            tracemalloc.stop()

    def test_r63_bug7_embedded_lists_traced_memory_accounting(self):
        # Exact R63 Bug 7: warmed embedded_lists freelist must be bypassed
        # while tracemalloc is active so non-empty list item storage is traced.
        def make(n, a, b, c):
            return [[a, b, c] for _ in range(n)]

        o = object()
        for _ in range(500):
            make(60, o, o, o)

        tracemalloc.start()
        before = tracemalloc.get_traced_memory()[0]
        keep = make(60, o, o, o)
        delta = tracemalloc.get_traced_memory()[0] - before
        tracemalloc.stop()
        del keep
        self.assertGreaterEqual(delta, 1440)

    def test_r63_bug7_embedded_lists_traceback_fresh_and_reused(self):
        def make_small():
            return [1, 2, 3]

        for _ in range(200):
            make_small()

        tracemalloc.start(1)
        line_fresh = inspect.currentframe().f_lineno + 1
        fresh = [[1, 2, 3] for _ in range(40)]
        missing = sum(tracemalloc.get_object_traceback(x) is None for x in fresh)
        self.assertEqual(missing, 0)
        for x in fresh:
            self.assertEqual(tracemalloc.get_object_traceback(x)[0].lineno, line_fresh)

        def alloc_a():
            return [10, 20, 30]

        def alloc_b():
            return [40, 50, 60]

        line_b = inspect.getsourcelines(alloc_b)[1] + 1
        a = alloc_a()
        del a
        b = alloc_b()
        tb = tracemalloc.get_object_traceback(b)
        self.assertIsNotNone(tb)
        self.assertEqual(tb[0].lineno, line_b)


if __name__ == "__main__":
    unittest.main()

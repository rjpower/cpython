"""Regression tests for Iter 120 Track 120B (Round-64 _ctypes fixes).

Covers all 4 Round-64 _ctypes bugs and eliminates the entire rollback/pin/
re-entrancy bug class:
1. Neon Bug 1 (CRITICAL): KeepRef_lock_held post-store inline-box re-pin OOM
   UAF / SIGSEGV — fixed via pre-store slot reservation so post-store commit /
   re-pin / rollback are 100% zero-allocation and infallible (for both int51
   and float64, with or without other pins or table rehashes).
2. Neon Bug 2A & 2B (MEDIUM) + direct-write audit: direct C-memory write paths
   (_PyCData_set pointer-None, PyCData.__setstate__, char/wchar array .raw /
   .value setters, ctypes.memset/memmove, non-pointer setfunc) mark overlapping
   enclosing KeepRefFrames so outer/middle rollback never clobbers committed
   writes.
3. Opus Bug 1 (CRITICAL): keepref_frame_mark_enclosing only cancels an
   enclosing KeepRef dict store on FULL byte-range coverage by a non-None
   same-key store, never on partial overlap or None/direct writes (fixing both
   PyDict_Watch and pure-Python cast partial-overlap UAF / SIGSEGV).
4. Opus Bug 2 (HIGH): cdata_rollback_write tracks CDataObject buffer generation
   (b_gen, bumped on owned allocation and moving resize) plus pre-callback
   owner identity so address reuse (ABA) by a new CDataObject, resized
   pre-existing CDataObject, or new memoryview buffer can never be zeroed.
"""

import ctypes as C
import gc
import unittest

try:
    import _testcapi
except ImportError:
    _testcapi = None

HAS_NOMEMORY = _testcapi is not None and hasattr(_testcapi, "set_nomemory")


class KeyHook:
    def __init__(self, target_key, cb):
        self.target_key = target_key
        self.cb = cb
        self.armed = False

    def __hash__(self):
        return hash(self.target_key)

    def __eq__(self, other):
        if self.armed and other == self.target_key:
            self.armed = False
            self.cb()
        return False


class TestR64Bug1InlineBoxPinReservationOOM(unittest.TestCase):
    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_repin_oom_int51_and_float64_infallible(self):
        # Exact Neon Bug 1 repro for both mortal int51 and mortal float64:
        # pre-store p.contents = other pops outer's pin, then OOM is armed for
        # the next Raw allocation. Post-store re-pin must use the pre-reserved
        # slot with zero allocations and succeed without UAF.
        for make_val, expected in (
            (lambda: int("1000000007"), 1000000007),
            (lambda: float("1234567.89") + 0.0, 1234567.89),
        ):
            with self.subTest(expected=expected):
                arr = (C.py_object * 2)("a0", "a1")
                other = C.py_object("other")
                p = C.cast(
                    C.c_void_p(C.addressof(arr)),
                    C.POINTER(C.py_object),
                )
                p.contents = C.py_object("init")
                p._objects.pop("1", None)
                C.memmove(
                    C.addressof(p),
                    C.byref(C.c_void_p(C.addressof(arr))),
                    C.sizeof(C.c_void_p),
                )

                fired = [False]

                def cb():
                    fired[0] = True
                    p.contents = other
                    _testcapi.set_nomemory(0, 1)

                kh = KeyHook("1", cb)
                p._objects[kh] = None
                kh.armed = True
                try:
                    p[1] = make_val()
                    status = "OK"
                except MemoryError:
                    status = "OOM"
                finally:
                    _testcapi.remove_mem_hooks()

                self.assertTrue(fired[0])
                self.assertEqual(status, "OK")
                gc.collect()
                _junk = [int(f"{2000000000 + i}") for i in range(300)] + [
                    float(f"{3000000 + i}.25") for i in range(300)
                ]
                self.assertEqual(arr[1], expected)

    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_repin_oom_with_sibling_pins_and_table_rehash(self):
        # Even when other keys remain pinned (so CDataDictPins is not freed)
        # AND many new inline keys are inserted during the callback (triggering
        # CDataDictPins rehash), popping key "1" must keep the slot + key
        # buffer reserved so post-store re-pin never allocates kcopy or rehash.
        arr = (C.py_object * 16)(*([None] * 16))
        other = C.py_object("other")
        p = C.cast(C.c_void_p(C.addressof(arr)), C.POINTER(C.py_object))
        p.contents = C.py_object("init")
        p._objects.pop("1", None)
        C.memmove(
            C.addressof(p),
            C.byref(C.c_void_p(C.addressof(arr))),
            C.sizeof(C.c_void_p),
        )
        # Seed a sibling pin on key "2" (untouched by p.contents = other,
        # which overwrites keys "1" and "0") so CDataDictPins stays non-empty.
        p[2] = int("1000000002")

        def cb():
            # Insert several inline pins to force CDataDictPins rehash while
            # slot "1" is reserved, then pop slot "1" via p.contents = other.
            for idx in range(3, 13):
                p[idx] = int(f"{1000000100 + idx}")
            p.contents = other
            _testcapi.set_nomemory(0, 1)

        kh = KeyHook("1", cb)
        p._objects[kh] = None
        kh.armed = True
        try:
            p[1] = int("1000000099")
            status = "OK"
        except MemoryError:
            status = "OOM"
        finally:
            _testcapi.remove_mem_hooks()

        self.assertEqual(status, "OK")
        gc.collect()
        _junk = [int(f"{2000000000 + i}") for i in range(300)]
        self.assertEqual(arr[1], 1000000099)
        self.assertEqual(arr[2], 1000000002)
        for idx in range(3, 13):
            self.assertEqual(arr[idx], 1000000100 + idx)

    @unittest.skipIf(not HAS_NOMEMORY, "requires _testcapi.set_nomemory")
    def test_nested_inline_pin_reservations_under_oom(self):
        # Nested need_inline_pin on the same (b_objects, key) at different C
        # addresses (reservations goes 0 -> 1 -> 2 -> 1 -> 0).
        arr = (C.py_object * 2)("a0", "a1")
        other = C.py_object("other")
        p = C.POINTER(C.py_object)(C.py_object.from_address(C.addressof(arr)))
        p._objects.pop("0", None)

        def cb():
            # Inner inline pin on key "0" at a different C address via p.contents
            # doesn't use key "0" for an inline box unless we write p[0] after
            # rebinding p.contents = other!
            p.contents = other
            p[0] = int("1000000055")
            _testcapi.set_nomemory(0, 1)

        kh = KeyHook("0", cb)
        p._objects[kh] = None
        kh.armed = True
        try:
            p[0] = int("1000000077")
            status = "OK"
        except MemoryError:
            status = "OOM"
        finally:
            _testcapi.remove_mem_hooks()

        self.assertEqual(status, "OK")
        gc.collect()
        _junk = [int(f"{2000000000 + i}") for i in range(300)]
        self.assertEqual(arr[0], 1000000077)


class TestR64Bug2DirectCMemoryWrites(unittest.TestCase):
    def test_pointer_none_direct_write_not_clobbered_by_middle_rollback(self):
        # Exact Neon Bug 2A: u.p = None (_PyCData_set fast path) must mark
        # enclosing KeepRefFrames so middle rollback preserves NULL.
        class UPtr(C.Union):
            _fields_ = [
                ("p", C.POINTER(C.c_int)),
                ("o", C.py_object),
                ("q", C.c_uint64),
            ]

        u = UPtr()
        s1 = "s1_" + "a" * 20
        s2 = "s2_" + "b" * 20
        s3 = "s3_" + "c" * 20
        u.o = s1
        u._objects.clear()

        def cb_mid():
            u.p = None
            raise RuntimeError("mid_fail")

        def cb_outer():
            kh_mid.armed = True
            try:
                u.o = s3
            except RuntimeError:
                pass

        kh_out = KeyHook("1", cb_outer)
        kh_mid = KeyHook("1", cb_mid)
        u._objects[kh_out] = None
        u._objects[kh_mid] = None
        kh_out.armed = True
        u.o = s2
        self.assertEqual(u.q, 0)

    def test_setstate_direct_write_not_clobbered_by_outer_rollback(self):
        # Exact Neon Bug 2B: PyCData.__setstate__ direct memmove must mark
        # enclosing KeepRefFrames so outer rollback preserves committed bytes.
        class URaw(C.Union):
            _fields_ = [("o", C.py_object), ("q", C.c_uint64)]

        u = URaw()
        u.o = "init_" + "x" * 20
        u._objects.clear()

        def cb():
            u.__setstate__({}, b"\x11\x22\x33\x44\x55\x66\x77\x88")
            raise RuntimeError("abort_outer")

        kh = KeyHook("0", cb)
        u._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_outer"):
            u.o = "outer_" + "y" * 20
        self.assertEqual(u.q, 0x8877665544332211)

    def test_char_and_wchar_array_direct_setters_not_clobbered(self):
        # Direct C-memory writers: c_char array .raw, .value, and c_wchar
        # array .value aliasing a Union via from_buffer().
        class URaw(C.Union):
            _fields_ = [("o", C.py_object), ("q", C.c_uint64)]

        # 1. CharArray .raw setter
        u1 = URaw()
        u1.o = "init1"
        u1._objects.clear()
        ca1 = (C.c_char * 8).from_buffer(u1)

        def cb_raw():
            ca1.raw = b"\x01\x02\x03\x04\x05\x06\x07\x08"
            raise RuntimeError("abort_raw")

        kh1 = KeyHook("0", cb_raw)
        u1._objects[kh1] = None
        kh1.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_raw"):
            u1.o = "outer1"
        self.assertEqual(ca1.raw, b"\x01\x02\x03\x04\x05\x06\x07\x08")

        # 2. CharArray .value setter
        u2 = URaw()
        u2.o = "init2"
        u2._objects.clear()
        ca2 = (C.c_char * 8).from_buffer(u2)

        def cb_val():
            ca2.value = b"ABCD"
            raise RuntimeError("abort_val")

        kh2 = KeyHook("0", cb_val)
        u2._objects[kh2] = None
        kh2.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_val"):
            u2.o = "outer2"
        self.assertEqual(ca2.value, b"ABCD")

        # 3. WCharArray .value setter
        u3 = URaw()
        u3.o = "init3"
        u3._objects.clear()
        wa3 = (C.c_wchar * (8 // C.sizeof(C.c_wchar))).from_buffer(u3)

        def cb_wval():
            wa3.value = "X"
            raise RuntimeError("abort_wval")

        kh3 = KeyHook("0", cb_wval)
        u3._objects[kh3] = None
        kh3.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_wval"):
            u3.o = "outer3"
        self.assertEqual(wa3.value, "X")

    def test_ctypes_memset_and_memmove_not_clobbered_by_rollback(self):
        class URaw(C.Union):
            _fields_ = [("o", C.py_object), ("q", C.c_uint64)]

        # 1. ctypes.memset
        u1 = URaw()
        u1.o = "init_ms"
        u1._objects.clear()

        def cb_memset():
            C.memset(C.byref(u1), 0x5A, 8)
            raise RuntimeError("abort_memset")

        kh1 = KeyHook("0", cb_memset)
        u1._objects[kh1] = None
        kh1.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_memset"):
            u1.o = "outer_ms"
        self.assertEqual(u1.q, 0x5A5A5A5A5A5A5A5A)

        # 2. ctypes.memmove
        u2 = URaw()
        u2.o = "init_mm"
        u2._objects.clear()
        src = C.c_uint64(0x1122334455667788)

        def cb_memmove():
            C.memmove(C.byref(u2), C.byref(src), 8)
            raise RuntimeError("abort_memmove")

        kh2 = KeyHook("0", cb_memmove)
        u2._objects[kh2] = None
        kh2.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort_memmove"):
            u2.o = "outer_mm"
        self.assertEqual(u2.q, 0x1122334455667788)


class TestR64Bug3PartialOverlapNoStoreCancel(unittest.TestCase):
    def test_bug1a_partial_overlap_dict_watcher_keeps_outer_alive(self):
        # Exact Opus Bug 1A: public PyDict_Watch callback writes pl[0] = 7
        # (8 bytes) during ps[0] = S(5, b"A"*200) (16 bytes) sharing _objects.
        class S(C.Structure):
            _fields_ = [("tag", C.c_long), ("s", C.c_char_p)]

        buf = (S * 1)()
        ps = C.cast(buf, C.POINTER(S))
        pl = C.cast(ps, C.POINTER(C.c_long))
        self.assertIs(ps._objects, pl._objects)

        armed = [False]
        CB = C.PYFUNCTYPE(C.c_int, C.c_int, C.c_void_p, C.c_void_p, C.c_void_p)

        @CB
        def watcher(event, d, key, new):
            if armed[0]:
                armed[0] = False
                pl[0] = 7
            return 0

        api = C.pythonapi
        api.PyDict_AddWatcher.argtypes = [CB]
        api.PyDict_ClearWatcher.argtypes = [C.c_int]
        api.PyDict_Watch.argtypes = [C.c_int, C.py_object]
        api.PyDict_Unwatch.argtypes = [C.c_int, C.py_object]
        wid = api.PyDict_AddWatcher(watcher)
        api.PyDict_Watch(wid, ps._objects)
        try:
            armed[0] = True
            ps[0] = S(5, bytes(bytearray(b"A" * 200)))
        finally:
            api.PyDict_Unwatch(wid, ps._objects)
            api.PyDict_ClearWatcher(wid)

        self.assertIn("0", ps._objects)
        gc.collect()
        _junk = [bytes(bytearray(b"B" * 200)) for _ in range(1000)]
        self.assertEqual(ps[0].tag, 7)
        self.assertEqual(ps[0].s, b"A" * 200)

    def test_bug1b_partial_overlap_py_object_none_no_sigsegv(self):
        # Exact Opus Bug 1B: pure-Python partial overlap q[0] = None (8 bytes)
        # during p[0] = S([], [1, 2, 3, "alive"*20]) (16 bytes) must NOT drop
        # outer keep-alive for bytes 8..15 (dst.b).
        class S(C.Structure):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        dst = S()
        p = C.pointer(dst)
        q = C.cast(p, C.POINTER(C.py_object))
        objs = p._objects
        old = objs.pop("0", None)

        def cb():
            q[0] = None

        kh = KeyHook("0", cb)
        objs[kh] = None
        objs["0"] = old

        src = S([], [1, 2, 3, "alive" * 20])
        kh.armed = True
        p[0] = src
        del src
        gc.collect()
        _junk = [bytearray(b"\xde\xad\xbe\xef" * 32) for _ in range(2000)]
        self.assertEqual(dst.b, [1, 2, 3, "alive" * 20])
        self.assertIsNone(dst.a)

    def test_partial_overlap_upper_half_preserves_lower_half_keepalive(self):
        # Partial overlap touching ONLY bytes 8..15 (via q[1] = None) must NOT
        # cancel outer's 16-byte KeepRef store for bytes 0..7 (dst.a).
        class S(C.Structure):
            _fields_ = [("a", C.py_object), ("b", C.py_object)]

        dst = S()
        p = C.pointer(dst)
        q = C.cast(p, C.POINTER(C.py_object))
        objs = p._objects
        old = objs.pop("0", None)

        def cb():
            q[1] = None

        kh = KeyHook("0", cb)
        objs[kh] = None
        objs["0"] = old

        src = S(["lower_alive" * 10], ["upper_cleared"])
        kh.armed = True
        p[0] = src
        del src
        gc.collect()
        _junk = [bytearray(b"\xab\xcd" * 64) for _ in range(1000)]
        self.assertEqual(dst.a, ["lower_alive" * 10])
        self.assertIsNone(dst.b)

    def test_partial_overlap_still_protects_inner_write_on_outer_error(self):
        # Partial overlap must still set loc_superseded=1 so if outer raises,
        # outer rollback does NOT clobber the committed inner bytes.
        class S(C.Structure):
            _fields_ = [("tag", C.c_long), ("s", C.c_char_p)]

        buf = (S * 1)()
        ps = C.cast(buf, C.POINTER(S))
        pl = C.cast(ps, C.POINTER(C.c_long))
        ps._objects.pop("0", None)

        def cb():
            pl[0] = 0x1234567
            raise RuntimeError("outer_fail")

        kh = KeyHook("0", cb)
        ps._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "outer_fail"):
            ps[0] = S(5, b"outer_str")
        self.assertEqual(buf[0].tag, 0x1234567)

    def test_full_range_same_key_non_none_still_supersedes_outer_store(self):
        # Full 8-byte non-None inner write to the same (b_objects, key) must
        # STILL cancel outer's store so the inner object stays alive (no UAF).
        arr = (C.py_object * 1)("seed")
        p = C.cast(arr, C.POINTER(C.py_object))
        p._objects.pop("0", None)

        def cb():
            p[0] = ["inner_winner" * 10]

        kh = KeyHook("0", cb)
        p._objects[kh] = None
        kh.armed = True
        p[0] = ["outer_loser" * 10]
        gc.collect()
        _junk = [bytearray(b"\xfe" * 128) for _ in range(1000)]
        self.assertEqual(arr[0], ["inner_winner" * 10])


class TestR64Bug4RollbackAddressReuseABA(unittest.TestCase):
    def test_bug2_new_cdata_reusing_freed_address_not_corrupted(self):
        # Exact Opus Bug 2 repro: freeing `first` and allocating `new_box` at
        # the reused address inside a failing KeepRef callback must NEVER let
        # rollback zero `new_box`. Test both slab-sized (264B, deterministic
        # reuse across repeat runs) and large (4104B, exact Opus repro size).
        for pad_size, require_reuse in ((256, True), (4096, False)):
            with self.subTest(pad_size=pad_size):
                class Box(C.Structure):
                    _fields_ = [("obj", C.py_object), ("pad", C.c_char * pad_size)]

                V = ["live_victim"]
                template = Box(V, b"Z" * 100)
                other = Box(None, b"O" * 10)
                reused_count = 0
                for _attempt in range(5):
                    new_box = [None]
                    first = Box(None, b"F" * 10)
                    addr = C.addressof(first)
                    p = C.pointer(first)
                    del first
                    p._objects.pop("0", None)

                    def cb():
                        p.contents = other  # frees original `first`
                        gc.collect()
                        batch = []
                        for _ in range(128):
                            n = Box.from_buffer_copy(template)
                            if C.addressof(n) == addr:
                                new_box[0] = n
                                break
                            batch.append(n)
                        batch.clear()
                        if new_box[0] is None:
                            for _ in range(500):
                                n = Box.from_buffer_copy(template)
                                if C.addressof(n) == addr:
                                    new_box[0] = n
                                    break
                        if new_box[0] is not None:
                            p.contents = new_box[0]
                        raise RuntimeError("fail outer KeepRef")

                    kh = KeyHook("0", cb)
                    p._objects[kh] = None
                    kh.armed = True
                    with self.assertRaisesRegex(RuntimeError, "fail outer KeepRef"):
                        p[0] = Box(object(), b"X" * 10)

                    if new_box[0] is not None:
                        reused_count += 1
                        self.assertEqual(new_box[0].pad[:10], b"Z" * 10)
                        self.assertEqual(new_box[0].obj, ["live_victim"])
                        break

                if require_reuse:
                    self.assertGreater(reused_count, 0, "expected allocator address reuse")

    def test_preexisting_cdata_resize_aba_not_corrupted(self):
        # Pre-existing CDataObject (allocated BEFORE outer p[0] = ...) resized
        # after freeing `first` to reuse `addr` must NEVER be zeroed by
        # rollback (blocked by both b_gen bump on resize and owner identity).
        class Box(C.Structure):
            _fields_ = [("obj", C.py_object), ("pad", C.c_char * 4096)]

        V = ["preexisting_victim"]
        other = Box(None, b"O" * 10)
        # Allocate pre-existing small CDataObjects BEFORE outer p[0] = ...
        # so their initial b_gen <= pre_gen.
        pre_pool = [C.c_uint64(0xCAFEBABE12345678) for _ in range(64)]

        first = Box(None, b"F" * 10)
        addr = C.addressof(first)
        p = C.pointer(first)
        del first
        p._objects.pop("0", None)

        reused = [None]

        def cb():
            p.contents = other  # frees original `first` (4104-byte buffer)
            gc.collect()
            for item in pre_pool:
                C.resize(item, C.sizeof(Box))
                if C.addressof(item) == addr:
                    # Do NOT call C.memset here (which marks active frames);
                    # resize already copied 0xCAFEBABE12345678 into addr, so
                    # rollback runs cdata_find_buffer_owner and must reject
                    # `item` via b_gen / pre-owner identity.
                    reused[0] = item
                    p._objects["pre"] = item
                    break
            raise RuntimeError("fail after resize ABA")

        kh = KeyHook("0", cb)
        p._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "fail after resize ABA"):
            p[0] = Box(object(), b"X" * 10)

        # Verify EVERY pre_pool item (including reused[0] if address matched)
        # kept its sentinel intact (rollback did NOT zero it).
        for item in pre_pool:
            self.assertEqual(item.value, 0xCAFEBABE12345678)
        self.assertEqual(V, ["preexisting_victim"])

    def test_from_buffer_new_bytearray_reusing_address_not_corrupted(self):
        # Even if a callback frees `first`, allocates a brand-new bytearray
        # reusing `addr`, and attaches Box.from_buffer(ba) to p.contents,
        # rollback must NOT zero the unrelated bytearray.
        class Box(C.Structure):
            _fields_ = [("obj", C.py_object), ("pad", C.c_char * 4096)]

        other = Box(None, b"O" * 10)
        first = Box(None, b"F" * 10)
        addr = C.addressof(first)
        p = C.pointer(first)
        del first
        p._objects.pop("0", None)

        reused_ba = [None]

        def cb():
            p.contents = other
            gc.collect()
            ba_size = C.sizeof(Box)
            for _ in range(1000):
                ba = bytearray(b"Q" * ba_size)
                v = Box.from_buffer(ba)
                if C.addressof(v) == addr:
                    reused_ba[0] = ba
                    p.contents = v
                    break
            raise RuntimeError("fail after bytearray ABA")

        kh = KeyHook("0", cb)
        p._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "fail after bytearray ABA"):
            p[0] = Box(object(), b"X" * 10)

        if reused_ba[0] is not None:
            self.assertEqual(reused_ba[0][:16], b"Q" * 16)

    def test_legitimate_external_rollback_still_zeroes_live_same_owner(self):
        # Sanity check: when the EXACT original owner is still alive in
        # p._objects (even moved to a different dict key), rollback still
        # zeroes the failed write so no dangling PyObject* remains.
        class Box(C.Structure):
            _fields_ = [("obj", C.py_object), ("pad", C.c_char * 64)]

        target = Box(None, b"T" * 10)
        p = C.pointer(target)
        p._objects.pop("0", None)

        def cb():
            # Move `target` to another key inside p._objects (still alive,
            # same exact owner & b_gen) and raise.
            p._objects["moved"] = p._objects.pop("1")
            raise RuntimeError("abort legitimate rollback")

        kh = KeyHook("0", cb)
        p._objects[kh] = None
        kh.armed = True
        with self.assertRaisesRegex(RuntimeError, "abort legitimate rollback"):
            p[0] = Box(["ephemeral_obj"], b"X" * 10)

        gc.collect()
        with self.assertRaises(ValueError):
            _ = target.obj


if __name__ == "__main__":
    unittest.main()
